/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* sound.cpp - Sound Emulation
**  Copyright (C) 2015-2021 Mednafen Team
**
** This program is free software; you can redistribute it and/or
** modify it under the terms of the GNU General Public License
** as published by the Free Software Foundation; either version 2
** of the License, or (at your option) any later version.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with this program; if not, write to the Free Software Foundation, Inc.,
** 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
*/

// TODO: Bus between SCU and SCSP looks to be 8-bit, maybe implement that, but
// first test to see how the bus access cycle(s) work with respect to reading from
// registers whose values may change between the individual byte reads.
// (May not be worth emulating if it could possibly trigger problems in games)

#include <mednafen/mednafen.h>
#include <atomic> // PERFDIAG diag7
#include <condition_variable> // PERFDIAG diag7
#include <deque> // PERFDIAG diag7
#include <mutex> // PERFDIAG diag7
#include <thread> // PERFDIAG diag7
#include <mednafen/resampler/resampler.h>
#include <mednafen/hw_cpu/m68k/m68k.h>
#include <mednafen/jump.h>

#ifndef MDFN_SSFPLAY_COMPILE
#include "ss.h"
#include "perfdiag6.h" // PERFDIAG diag6 (diagnostic-only)
#include "sound.h"
#include "scu.h"
#include "cdb.h"

namespace MDFN_IEN_SS
{
#else
namespace MDFN_IEN_SSFPLAY
{
#endif

#include "scsp.h"

static SS_SCSP SCSP;
static void (*MIDI_Out)(uint8);

static M68K SoundCPU(true);
static int64 run_until_time;	// 32.32
static int32 next_scsp_time;

static std::atomic<uint32> clock_ratio; // PERFDIAG diag7: written on main, read on SCSP worker
static sscpu_timestamp_t lastts;

static MDFN_jmp_buf jbuf;

static std::atomic<bool> soundMuted; // PERFDIAG diag7: written on main, read on SCSP worker
static int16 IBuffer[1024][2];
static uint32 IBufferCount;
static SpeexResamplerState* resampler = NULL;
static int last_rate;
static uint32 last_quality;

// PERFDIAG diag7 (diagnostic-only): optional SCSP worker thread.
// When enabled, SOUND_Update() and main-side SCSP register writes are
// queued (in emulated-time order) to a dedicated thread that runs the
// 68k + SCSP DSP/slots; the main thread only blocks when the worker
// lags more than kDiagLagLimit SH-2 cycles behind, or at explicit
// sync points (register read, audio flush, timestamp rebase, state
// save/load, reset of timestamps). SCSP->main interrupts are deferred
// to the next SOUND_Update() call on the main thread (SCU state is not
// thread-safe). Sound RAM is still accessed directly by the SH-2s via
// the physical memory map, so RAM accesses race with the worker
// (accepted for this diagnostic; data is eventually consistent).
#ifndef MDFN_SSFPLAY_COMPILE
static std::atomic<bool> diagThreadEnabled{false};
static std::atomic<int> diagMainIntPending{-1}; // -1 none, 0/1 state
struct DiagOp
{
 enum Type : uint8 { OP_UPDATE, OP_WRITE8, OP_WRITE16, OP_RESET, OP_RESET68K, OP_RESETSCSP, OP_SET68KACTIVE } type;
 sscpu_timestamp_t ts = 0;
 uint32 addr = 0;
 uint32 value = 0;
 bool flag = false;
};
static std::mutex diagMutex;
static std::condition_variable diagWorkCV;
static std::condition_variable diagDoneCV;
static std::deque<DiagOp> diagQueue;
static std::thread diagWorker;
static bool diagWorkerRunning = false;
static bool diagWorkerBusy = false;
static bool diagWorkerStop = false;
static sscpu_timestamp_t diagQueuedTS = 0;    // latest update target queued
static sscpu_timestamp_t diagCompletedTS = 0; // latest update target finished
static constexpr sscpu_timestamp_t kDiagLagLimit = 120000; // ~1/4 frame of SH-2 cycles
static sscpu_timestamp_t SOUND_Update_Inline(sscpu_timestamp_t timestamp);
static void DiagWorkerMain(void);
static void DiagEnsureWorker(void)
{
 std::lock_guard<std::mutex> lock(diagMutex);
 if(!diagWorkerRunning)
 {
  diagWorkerStop = false;
  diagWorker = std::thread(DiagWorkerMain);
  diagWorkerRunning = true;
 }
}
// Block until the queue is empty and the worker is idle. Main thread only.
static void DiagDrain(void)
{
 if(!diagThreadEnabled.load(std::memory_order_relaxed))
  return;
 PerfDiag6::Scope perfDiag6Scope(PerfDiag6::B_SCSPWAIT);
 std::unique_lock<std::mutex> lock(diagMutex);
 diagDoneCV.wait(lock, []{ return diagQueue.empty() && !diagWorkerBusy; });
}
static void DiagStopWorker(void)
{
 {
  std::lock_guard<std::mutex> lock(diagMutex);
  if(!diagWorkerRunning)
   return;
  diagWorkerStop = true;
 }
 diagWorkCV.notify_all();
 if(diagWorker.joinable())
  diagWorker.join();
 std::lock_guard<std::mutex> lock(diagMutex);
 diagWorkerRunning = false;
 diagQueue.clear();
}
static void DiagEnqueue(const DiagOp& op)
{
 DiagEnsureWorker();
 {
  std::lock_guard<std::mutex> lock(diagMutex);
  // Coalesce consecutive update ops: only the latest target matters.
  if(op.type == DiagOp::OP_UPDATE && !diagQueue.empty() && diagQueue.back().type == DiagOp::OP_UPDATE)
   diagQueue.back().ts = op.ts;
  else
   diagQueue.push_back(op);
  if(op.type == DiagOp::OP_UPDATE && op.ts > diagQueuedTS)
   diagQueuedTS = op.ts;
 }
 diagWorkCV.notify_one();
}
// Apply a deferred SCSP->main interrupt state on the main thread.
static void DiagApplyMainInt(void)
{
 int pending = diagMainIntPending.exchange(-1, std::memory_order_relaxed);
 if(pending >= 0)
  SCU_SetInt(SCU_INT_SCSP, pending != 0);
}
void SOUND_SetDiagThread(bool enabled)
{
 if(enabled == diagThreadEnabled.load(std::memory_order_relaxed))
  return;
 if(enabled)
 {
  diagThreadEnabled.store(true, std::memory_order_relaxed);
  DiagEnsureWorker();
 }
 else
 {
  DiagDrain();
  diagThreadEnabled.store(false, std::memory_order_relaxed);
  DiagStopWorker();
  DiagApplyMainInt();
 }
}
#else
void SOUND_SetDiagThread(bool) {}
#endif

static INLINE void SCSP_SoundIntChanged(SS_SCSP* s, unsigned level)
{
 SoundCPU.SetIPL(level);
}

static INLINE void SCSP_MainIntChanged(SS_SCSP* s, bool state)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 // PERFDIAG diag7: SCU state is not thread-safe; when the SCSP runs
 // on the worker thread, defer to the main thread.
 if(diagThreadEnabled.load(std::memory_order_relaxed))
  diagMainIntPending.store(state ? 1 : 0, std::memory_order_relaxed);
 else
  SCU_SetInt(SCU_INT_SCSP, state);
 #endif
}

#include "scsp.inc"

//
//
template<typename T, bool TA_STV>
static MDFN_FASTCALL T SoundCPU_BusRead(uint32 A);

template<bool TA_STV>
static MDFN_FASTCALL uint16 SoundCPU_BusReadInstr(uint32 A);

template<typename T, bool TA_STV>
static MDFN_FASTCALL void SoundCPU_BusWrite(uint32 A, T V);

template<bool TA_STV>
static MDFN_FASTCALL void SoundCPU_BusRMW(uint32 A, uint8 (MDFN_FASTCALL *cb)(M68K*, uint8));
static MDFN_FASTCALL unsigned SoundCPU_BusIntAck(uint8 level);
static MDFN_FASTCALL void SoundCPU_BusRESET(bool state);
//
//
void SOUND_SetMIDIOutput(void (*p)(uint8))
{
 MIDI_Out = p;
}

void SOUND_Init(bool stv_mapping)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 #endif
 memset(IBuffer, 0, sizeof(IBuffer));
 IBufferCount = 0;

 last_rate = -1;
 last_quality = ~0U;

 run_until_time = 0;
 next_scsp_time = 0;
 lastts = 0;

 MIDI_Out = nullptr;

 if(stv_mapping)
 {
  SoundCPU.BusRead8 = SoundCPU_BusRead<uint8, true>;
  SoundCPU.BusRead16 = SoundCPU_BusRead<uint16, true>;

  SoundCPU.BusWrite8 = SoundCPU_BusWrite<uint8, true>;
  SoundCPU.BusWrite16 = SoundCPU_BusWrite<uint16, true>;

  SoundCPU.BusReadInstr = SoundCPU_BusReadInstr<true>;

  SoundCPU.BusRMW = SoundCPU_BusRMW<true>;
 }
 else
 {
  SoundCPU.BusRead8 = SoundCPU_BusRead<uint8, false>;
  SoundCPU.BusRead16 = SoundCPU_BusRead<uint16, false>;

  SoundCPU.BusWrite8 = SoundCPU_BusWrite<uint8, false>;
  SoundCPU.BusWrite16 = SoundCPU_BusWrite<uint16, false>;

  SoundCPU.BusReadInstr = SoundCPU_BusReadInstr<false>;

  SoundCPU.BusRMW = SoundCPU_BusRMW<false>;
 }

 SoundCPU.BusIntAck = SoundCPU_BusIntAck;
 SoundCPU.BusRESET = SoundCPU_BusRESET;

 #ifndef MDFN_SSFPLAY_COMPILE
 SoundCPU.DBG_Warning = SS_DBG_Wrap<SS_DBG_WARNING | SS_DBG_M68K>;
 SoundCPU.DBG_Verbose = SS_DBG_Wrap<SS_DBG_M68K>;
 #endif

 SS_SetPhysMemMap(0x05A00000, 0x05A7FFFF, SCSP.GetRAMPtr(), 0x80000, true);
 // TODO: MEM4B: SS_SetPhysMemMap(0x05A00000, 0x05AFFFFF, SCSP.GetRAMPtr(), 0x40000, true);
}

uint8 SOUND_PeekRAM(uint32 A)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 #endif
 return ne16_rbo_be<uint8>(SCSP.GetRAMPtr(), A & 0x7FFFF);
}

void SOUND_PokeRAM(uint32 A, uint8 V)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 #endif
 ne16_wbo_be<uint8>(SCSP.GetRAMPtr(), A & 0x7FFFF, V);
}

uint64 SOUND_PeekMPROG(uint32 A)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 #endif
 return SCSP.PeekMPROG(A);
}

void SOUND_PokeMPROG(uint32 A, uint64 V)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 #endif
 SCSP.PokeMPROG(A, V);
}

uint32 SOUND_PeekTEMPRel(uint32 A)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 #endif
 return SCSP.PeekTEMPRel(A);
}

void SOUND_PokeTEMPRel(uint32 A, uint32 V)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 #endif
 SCSP.PokeTEMPRel(A, V);
}

uint32 SOUND_PeekMEMS(uint32 A)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 #endif
 return SCSP.PeekMEMS(A);
}

void SOUND_PokeMEMS(uint32 A, uint32 V)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 #endif
 SCSP.PokeMEMS(A, V);
}


static INLINE void ResetTS_68K(void)
{
 next_scsp_time -= SoundCPU.timestamp;
 run_until_time -= (int64)SoundCPU.timestamp << 32;
 SoundCPU.timestamp = 0;
}

void SOUND_AdjustTS(const int32 delta)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7: frame-end sync point
 DiagApplyMainInt();
 // Timestamps rebase here; reset lag accounting.
 {
  std::lock_guard<std::mutex> lock(diagMutex);
  diagQueuedTS = diagCompletedTS = 0;
 }
 #endif
 ResetTS_68K();
 //
 //
 lastts += delta;
}

void SOUND_Reset(bool powering_up)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 if(diagThreadEnabled.load(std::memory_order_relaxed))
 {
  DiagOp op; op.type = DiagOp::OP_RESET; op.flag = powering_up; // PERFDIAG diag7
  DiagEnqueue(op);
  return;
 }
 #endif
 SCSP.Reset(powering_up);
 SoundCPU.Reset(powering_up);
}

void SOUND_Reset68K(void)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 if(diagThreadEnabled.load(std::memory_order_relaxed))
 {
  DiagOp op; op.type = DiagOp::OP_RESET68K; // PERFDIAG diag7
  DiagEnqueue(op);
  return;
 }
 #endif
 SoundCPU.Reset(false);
}

void SOUND_ResetSCSP(void)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 if(diagThreadEnabled.load(std::memory_order_relaxed))
 {
  DiagOp op; op.type = DiagOp::OP_RESETSCSP; // PERFDIAG diag7
  DiagEnqueue(op);
  return;
 }
 #endif
 SCSP.Reset(false);
}

void SOUND_Kill(void)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 DiagStopWorker();
 #endif
 if(resampler)
 {
  speex_resampler_destroy(resampler);  
  resampler = NULL;
 }
}

void SOUND_SetMuted(bool muted)
{
 soundMuted = muted;
}

void SOUND_Set68KActive(bool active)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 if(diagThreadEnabled.load(std::memory_order_relaxed))
 {
  DiagOp op; op.type = DiagOp::OP_SET68KACTIVE; op.flag = active; // PERFDIAG diag7
  DiagEnqueue(op);
  return;
 }
 #endif
 SoundCPU.SetExtHalted(!active);
}

uint16 SOUND_Read16(uint32 A)
{
 uint16 ret;
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7: register read is a sync point
 DiagApplyMainInt();
 #endif

 SCSP.RW<uint16, false>(A, ret);

 return ret;
}

void SOUND_Write8(uint32 A, uint8 V)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 if(diagThreadEnabled.load(std::memory_order_relaxed))
 {
  DiagOp op; op.type = DiagOp::OP_WRITE8; op.addr = A; op.value = V; // PERFDIAG diag7
  DiagEnqueue(op);
  return;
 }
 #endif
 SCSP.RW<uint8, true>(A, V);
}

void SOUND_Write16(uint32 A, uint16 V)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 if(diagThreadEnabled.load(std::memory_order_relaxed))
 {
  DiagOp op; op.type = DiagOp::OP_WRITE16; op.addr = A; op.value = V; // PERFDIAG diag7
  DiagEnqueue(op);
  return;
 }
 #endif
 SCSP.RW<uint16, true>(A, V);
}

static NO_INLINE void RunSCSP(void)
{
 CDB_GetCDDA(SCSP.GetEXTSPtr());
 //
 //
 int16* const bp = IBuffer[IBufferCount];
 if(soundMuted)
 {
  SCSP.RunSample<int16, true>(bp, MIDI_Out);
  bp[0] = bp[1] = 0;
 }
 else
  SCSP.RunSample(bp, MIDI_Out);
 //bp[0] = rand();
 //bp[1] = rand();
 bp[0] = (bp[0] * 27 + 16) >> 5;
 bp[1] = (bp[1] * 27 + 16) >> 5;

/*
 // TODO?  Need to measure frequency response more reliably first, ideally after capacitor
 // replacement.  Should probably be controlled by a boolean setting, too.
 for(unsigned lr = 0; lr < 2; lr++)
 {
  static int32 filt[2];
  filt[lr] += (((int64)(int32)((uint32)bp[lr] << 16) - filt[lr]) * 60500) >> 16;
  bp[lr] = filt[lr] >> 16;
 }
*/

 IBufferCount = (IBufferCount + 1) & 1023;
 next_scsp_time += 256;
}

// Ratio between SH-2 clock and 68K clock (sound clock / 2)
void SOUND_SetClockRatio(uint32 ratio)
{
 clock_ratio = ratio;
}

static sscpu_timestamp_t SOUND_Update_Inline(sscpu_timestamp_t timestamp)
{
 run_until_time += ((uint64)(timestamp - lastts) * clock_ratio.load(std::memory_order_relaxed));
 lastts = timestamp;
 //
 //
 MDFN_setjmp(jbuf);

 if(MDFN_LIKELY(SoundCPU.timestamp < (run_until_time >> 32)))
 {
  do
  {
   int32 next_time = std::min<int32>(next_scsp_time, run_until_time >> 32);

   SoundCPU.Run(next_time);

   if(SoundCPU.timestamp >= next_scsp_time)
    RunSCSP();
  } while(MDFN_LIKELY(SoundCPU.timestamp < (run_until_time >> 32)));
 }
 else
 {
  while(next_scsp_time < (run_until_time >> 32))
   RunSCSP();
 }

 return timestamp + 128;	// FIXME
}

#ifndef MDFN_SSFPLAY_COMPILE
// PERFDIAG diag7: worker thread body. Executes queued ops in order;
// update ops run the 68k + SCSP up to the queued emulated timestamp.
static void DiagWorkerMain(void)
{
 for(;;)
 {
  DiagOp op;
  {
   std::unique_lock<std::mutex> lock(diagMutex);
   diagWorkCV.wait(lock, []{ return diagWorkerStop || !diagQueue.empty(); });
   if(diagWorkerStop && diagQueue.empty())
    return;
   op = diagQueue.front();
   diagQueue.pop_front();
   diagWorkerBusy = true;
  }
  const uint64_t workStart = PerfDiag6::nowTicks();
  switch(op.type)
  {
   case DiagOp::OP_UPDATE: SOUND_Update_Inline(op.ts); break;
   case DiagOp::OP_WRITE8: { uint8 v = (uint8)op.value; SCSP.RW<uint8, true>(op.addr, v); } break;
   case DiagOp::OP_WRITE16: { uint16 v = (uint16)op.value; SCSP.RW<uint16, true>(op.addr, v); } break;
   case DiagOp::OP_RESET: SCSP.Reset(op.flag); SoundCPU.Reset(op.flag); break;
   case DiagOp::OP_RESET68K: SoundCPU.Reset(false); break;
   case DiagOp::OP_RESETSCSP: SCSP.Reset(false); break;
   case DiagOp::OP_SET68KACTIVE: SoundCPU.SetExtHalted(!op.flag); break;
  }
  PerfDiag6::accScspWork.fetch_add(PerfDiag6::nowTicks() - workStart, std::memory_order_relaxed);
  {
   std::lock_guard<std::mutex> lock(diagMutex);
   diagWorkerBusy = false;
   if(op.type == DiagOp::OP_UPDATE && op.ts > diagCompletedTS)
    diagCompletedTS = op.ts;
  }
  diagDoneCV.notify_all();
 }
}
#endif

sscpu_timestamp_t SOUND_Update(sscpu_timestamp_t timestamp)
{
 PerfDiag6::Scope perfDiag6Scope(PerfDiag6::B_SCSP); // PERFDIAG diag6 (main-side cost when threaded)
 #ifndef MDFN_SSFPLAY_COMPILE
 if(diagThreadEnabled.load(std::memory_order_relaxed))
 {
  // PERFDIAG diag7: queue the update for the worker; block only if
  // it lags more than kDiagLagLimit emulated cycles behind.
  DiagApplyMainInt();
  {
   std::unique_lock<std::mutex> lock(diagMutex);
   if(timestamp - diagCompletedTS > kDiagLagLimit)
   {
    PerfDiag6::Scope waitScope(PerfDiag6::B_SCSPWAIT);
    diagDoneCV.wait(lock, [&]{ return timestamp - diagCompletedTS <= kDiagLagLimit || diagQueue.empty(); });
   }
  }
  DiagOp op; op.type = DiagOp::OP_UPDATE; op.ts = timestamp;
  DiagEnqueue(op);
  return timestamp + 128;
 }
 #endif
 return SOUND_Update_Inline(timestamp);
}

void SOUND_StartFrame(double rate, uint32 quality)
{
 if((int)rate != last_rate || quality != last_quality)
 {
  int err = 0;

  if(resampler)
  {
   speex_resampler_destroy(resampler);
   resampler = NULL;
  }

  if((int)rate && (int)rate != 44100)
  {
   resampler = speex_resampler_init(2, 44100, (int)rate, quality, &err);
  }

  last_rate = (int)rate;
  last_quality = quality;
 }
}

int32 SOUND_FlushOutput(int16* SoundBuf, const int32 SoundBufMaxSize, const bool reverse)
{
 PerfDiag6::Scope perfDiag6Scope(PerfDiag6::B_SNDFLUSH); // PERFDIAG diag6
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7: IBuffer must be complete before flushing
 DiagApplyMainInt();
 #endif
 if(!SoundBuf)
 {
  // Audio muted/skipped by the frontend (e.g. fast-forward pacing):
  // discard buffered samples instead of writing to a null buffer.
  IBufferCount = 0;
  return 0;
 }

 if(reverse)
 {
  for(unsigned lr = 0; lr < 2; lr++)
  {
   int16* p0 = &IBuffer[0][lr];
   int16* p1 = &IBuffer[IBufferCount - 1][lr];
   unsigned count = IBufferCount >> 1;

   while(MDFN_LIKELY(count--))
   {
    std::swap(*p0, *p1);

    p0 += 2;
    p1 -= 2;
   }
  }
 }
 
 if(last_rate == 44100)
 {
  int32 ret = IBufferCount;

  memcpy(SoundBuf, IBuffer, IBufferCount * 2 * sizeof(int16));
  IBufferCount = 0;

  return(ret);
 }
 else if(resampler)
 {
  spx_uint32_t in_len; // "Number of input samples in the input buffer. Returns the number of samples processed. This is all per-channel."
  spx_uint32_t out_len; // "Size of the output buffer. Returns the number of samples written. This is all per-channel."

  in_len = IBufferCount;
  out_len = SoundBufMaxSize;

  speex_resampler_process_interleaved_int(resampler, (const spx_int16_t *)IBuffer, &in_len, (spx_int16_t *)SoundBuf, &out_len);

  assert(in_len <= IBufferCount);

  if((IBufferCount - in_len) > 0)
   memmove(IBuffer, IBuffer + in_len, (IBufferCount - in_len) * sizeof(int16) * 2);

  IBufferCount -= in_len;

  return(out_len);
 }
 else
 {
  IBufferCount = 0;
  return 0;
 }
}

void SOUND_StateAction(StateMem* sm, const unsigned load, const bool data_only)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7: state must be quiescent
 DiagApplyMainInt();
 #endif
 SFORMAT StateRegs[] =
 {
  SFVAR(next_scsp_time),
  SFVAR(run_until_time),

  SFEND
 };

 //
 next_scsp_time -= SoundCPU.timestamp;
 run_until_time -= (int64)SoundCPU.timestamp << 32;

 MDFNSS_StateAction(sm, load, data_only, StateRegs, "SOUND");

 next_scsp_time += SoundCPU.timestamp;
 run_until_time += (int64)SoundCPU.timestamp << 32;
 //

 SoundCPU.StateAction(sm, load, data_only, "M68K");
 SCSP.StateAction(sm, load, data_only, "SCSP");
}

//
//
//
template<typename T, bool TA_STV>
static MDFN_FASTCALL T SoundCPU_BusRead(uint32 A)
{
 if(MDFN_UNLIKELY(A & (0xE00000 | (sizeof(T) - 1))))
 {
  SoundCPU.timestamp += 4;

  if(A & (sizeof(T) - 1))
   SoundCPU.SignalAddressError(A, 0x3);
  else if(TA_STV && !(A & 0x800000))
  {
   SS_DBG(SS_DBG_WARNING, "[M68K BUS] Unknown %u-byte read from 0x%06x\n", (unsigned)sizeof(T), A & 0xFFFFFF);

   return (T)-1;
  }
  else
   SoundCPU.SignalDTACKHalted(A);

  MDFN_longjmp(jbuf);
 }
 //
 T ret;

 SoundCPU.timestamp += 4;

 if(MDFN_UNLIKELY(SoundCPU.timestamp >= next_scsp_time))
  RunSCSP();

 SCSP.RW<T, false>(A & 0x1FFFFF, ret);

 SoundCPU.timestamp += 2;

 return ret;
}

template<bool TA_STV>
static MDFN_FASTCALL uint16 SoundCPU_BusReadInstr(uint32 A)
{
 if(MDFN_UNLIKELY(A & 0xE00001))
 {
  SoundCPU.timestamp += 4;

  if(A & 1)
   SoundCPU.SignalAddressError(A, 0x2);
  else if(TA_STV && !(A & 0x800000))
  {
   SS_DBG(SS_DBG_WARNING, "[M68K BUS] Unknown %u-byte read from 0x%06x\n", (unsigned)sizeof(uint16), A & 0xFFFFFF);

   return 0xFFFF;
  }
  else
   SoundCPU.SignalDTACKHalted(A);

  MDFN_longjmp(jbuf);
 }
 //
 uint16 ret;

 SoundCPU.timestamp += 4;

 //if(MDFN_UNLIKELY(SoundCPU.timestamp >= next_scsp_time))
 // RunSCSP();

 SCSP.RW<uint16, false>(A & 0x1FFFFF, ret);

 SoundCPU.timestamp += 2;

 return ret;
}

template<typename T, bool TA_STV>
static MDFN_FASTCALL void SoundCPU_BusWrite(uint32 A, T V)
{
 if(MDFN_UNLIKELY(A & (0xE00000 | (sizeof(T) - 1))))
 {
  SoundCPU.timestamp += 4;

  if(A & (sizeof(T) - 1))
   SoundCPU.SignalAddressError(A, 0x1);
  else if(TA_STV && !(A & 0x800000))
  {
   SS_DBG(SS_DBG_WARNING, "[M68K BUS] Unknown %u-byte write of 0x%0*x to 0x%06x\n", (unsigned)sizeof(T), (int)sizeof(T) * 2, V, A & 0xFFFFFF);

   return;
  }
  else
   SoundCPU.SignalDTACKHalted(A);

  MDFN_longjmp(jbuf);
 }
 //
 SoundCPU.timestamp += 2;

 if(MDFN_UNLIKELY(SoundCPU.timestamp >= next_scsp_time))
  RunSCSP();

 SoundCPU.timestamp += 2;

 SCSP.RW<T, true>(A & 0x1FFFFF, V);
 SoundCPU.timestamp += 2;
}

template<bool TA_STV>
static MDFN_FASTCALL void SoundCPU_BusRMW(uint32 A, uint8 (MDFN_FASTCALL *cb)(M68K*, uint8))
{
 if(MDFN_UNLIKELY(A & 0xE00000))
 {
  if(TA_STV && !(A & 0x800000))
  {
   uint8 tmp;

   SS_DBG(SS_DBG_WARNING, "[M68K BUS] Unknown RMW from/to 0x%06x\n", A & 0xFFFFFF);

   SoundCPU.timestamp += 2;
   //
   tmp = 0xFF;
   //
   tmp = cb(&SoundCPU, tmp);

   SoundCPU.timestamp += 4;
   //
   
   //
   SoundCPU.timestamp += 2;

   return;
  }

  SoundCPU.timestamp += 4;
  SoundCPU.SignalDTACKHalted(A);
  MDFN_longjmp(jbuf);
 }
 //
 uint8 tmp;

 SoundCPU.timestamp += 4;

 if(MDFN_UNLIKELY(SoundCPU.timestamp >= next_scsp_time))
  RunSCSP();

 SCSP.RW<uint8, false>(A & 0x1FFFFF, tmp);

 tmp = cb(&SoundCPU, tmp);

 SoundCPU.timestamp += 6;

 SCSP.RW<uint8, true>(A & 0x1FFFFF, tmp);

 SoundCPU.timestamp += 2;
}

static MDFN_FASTCALL unsigned SoundCPU_BusIntAck(uint8 level)
{
 SoundCPU.timestamp += 10;

 return M68K::BUS_INT_ACK_AUTO;
}

static MDFN_FASTCALL void SoundCPU_BusRESET(bool state)
{
 //SS_DBG(SS_DBG_WARNING, "[M68K] RESET: %d @ time %d\n", state, SoundCPU.timestamp);
 if(state)
 {
  SoundCPU.Reset(false);
 }
}

uint32 SOUND_GetSCSPRegister(const unsigned id, char* const special, const uint32 special_len)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 #endif
 return SCSP.GetRegister(id, special, special_len);
}

void SOUND_SetSCSPRegister(const unsigned id, const uint32 value)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 #endif
 SCSP.SetRegister(id, value);
}

uint32 SOUND_GetM68KRegister(const unsigned id, char* const special, const uint32 special_len)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 #endif
 return SoundCPU.GetRegister(id, special, special_len);
}

void SOUND_SetM68KRegister(const unsigned id, const uint32 value)
{
 #ifndef MDFN_SSFPLAY_COMPILE
 DiagDrain(); // PERFDIAG diag7
 #endif
 SoundCPU.SetRegister(id, value);
}


}

