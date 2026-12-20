/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* ss.h:
**  Copyright (C) 2015-2020 Mednafen Team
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

#ifndef __MDFN_SS_SS_H
#define __MDFN_SS_SS_H

#include <mednafen/types.h>
#include <atomic> // PERFDIAG diag8
#include <mutex> // PERFDIAG diag8

#include <trio/trio.h>

using namespace Mednafen;

namespace MDFN_IEN_SS
{
 constexpr unsigned
  SS_DBG_ERROR     = (1U <<  0),
  SS_DBG_WARNING   = (1U <<  1),

  SS_DBG_M68K 	   = (1U <<  2),

  SS_DBG_SH2  	   = (1U <<  3),
  SS_DBG_SH2_REGW  = (1U <<  4),
  SS_DBG_SH2_CACHE = (1U <<  5),
  SS_DBG_SH2_CACHE_NOISY = (1U << 6),
  SS_DBG_SH2_EXCEPT= (1U <<  7),
  SS_DBG_SH2_DMARACE=(1U <<  8),

  SS_DBG_SCU  	   = (1U <<  9),
  SS_DBG_SCU_REGW  = (1U << 10),
  SS_DBG_SCU_INT   = (1U << 11),
  //SS_DBG_SCU_TIMER = (1U << 12),
  SS_DBG_SCU_DSP   = (1U << 13),

  SS_DBG_SMPC 	   = (1U << 14),
  SS_DBG_SMPC_REGW = (1U << 15),

  SS_DBG_BIOS	   = (1U << 16),

  SS_DBG_CDB  	   = (1U << 17),
  SS_DBG_CDB_REGW  = (1U << 18),

  SS_DBG_VDP1 	   = (1U << 19),
  SS_DBG_VDP1_REGW = (1U << 20),
  SS_DBG_VDP1_VRAMW= (1U << 21),
  SS_DBG_VDP1_FBW  = (1U << 22),
  SS_DBG_VDP1_RACE = (1U << 23),

  SS_DBG_VDP2 	   = (1U << 24),
  SS_DBG_VDP2_REGW = (1U << 25),

  SS_DBG_SCSP 	   = (1U << 26),
  SS_DBG_SCSP_REGW = (1U << 27),
  SS_DBG_SCSP_MOBUF= (1U << 28);
#ifdef MDFN_ENABLE_DEV_BUILD
 MDFN_HIDE extern uint32 ss_dbg_mask;
#else
 enum { ss_dbg_mask = 0 };
#endif

#if 1
 enum
 {
  HORRIBLEHACK_NOSH2DMALINE106	 = (1U << 0),
  HORRIBLEHACK_NOSH2DMAPENALTY   = (1U << 1),
  HORRIBLEHACK_VDP1VRAM5000FIX	 = (1U << 2),
  HORRIBLEHACK_VDP1RWDRAWSLOWDOWN= (1U << 3),
  HORRIBLEHACK_VDP1INSTANT	 = (1U << 4),
  /*HORRIBLEHACK_SCUINTDELAY	 = (1U << 5),*/
 };
 MDFN_HIDE extern uint32 ss_horrible_hacks;
#endif

#ifdef MDFN_ENABLE_DEV_BUILD
 void SS_DBG(uint32 which, const char* format, ...);
 void SS_DBGTI(uint32 which, const char* format, ...);
#else
 static INLINE void SS_DBG(uint32 which, const char* format, ...) { }
 static INLINE void SS_DBGTI(uint32 which, const char* format, ...) { }
#endif

 template<unsigned which>
 static void SS_DBG_Wrap(const char* format, ...) noexcept
 {
  if(ss_dbg_mask & which)
  {
   va_list ap;

   va_start(ap, format);

   trio_vprintf(format, ap);

   va_end(ap);
  }
 }

 typedef int32 sscpu_timestamp_t;

 class SH7095;

 MDFN_HIDE extern SH7095 CPU[2];	// for smpc.cpp

 MDFN_HIDE extern thread_local int32 SH7095_mem_timestamp; // PERFDIAG diag8: per-thread (master/slave worker)
 // PERFDIAG diag8 (diagnostic-only): SH2 slave parallel worker
 extern std::atomic<bool> DiagSH2Parallel;
 extern std::mutex DiagSH2IOMutex;
 void SS_SetDiagSH2Parallel(bool enabled);
 inline bool DiagSH2ParallelEnabled() { return DiagSH2Parallel.load(std::memory_order_relaxed); }
 // PERFDIAG diag9 (diagnostic-only): SH2 dynarec spike (arm64 only;
 // session-only, default off). Defined in ss.cpp.
 extern std::atomic<bool> DiagSH2Dynarec;
 void SS_SetDiagSH2Dynarec(bool enabled);
 inline bool DiagSH2DynarecEnabled() { return DiagSH2Dynarec.load(std::memory_order_relaxed); }
 bool DiagSH2DynarecActive(void); // toggle on + initialized + code buffer executable
 void DiagSH2DynarecWriteNotify(uint32 start, uint32 length);
 void DiagSH2DynarecVramWrite(int r, uint32 addr, uint32 size);
extern int DiagSH2DynarecBogusEvents; // PERFDIAG diag10
extern int DiagSH2DynarecWatchdogEvents; // PERFDIAG diag10
extern int DiagSH2DynarecIOYields; // PERFDIAG diag13
extern int DiagSH2DynarecIOTimeFixes; // PERFDIAG diag14: bus accesses re-timestamped from cc
extern int DiagSH2DynarecIOTimeMax; // PERFDIAG diag14: largest elapsed-cycles correction
// PERFDIAG diag16: before SCU DMA starts / VDP1 drawing starts, run the
// lagging SH-2 up to the other CPU's timestamp (interpreter Steps), so a
// transfer/draw cannot read a buffer the other CPU is still filling in
// guest time. Counters below feed the PERFDIAG2 log line.
void DiagSH2DynarecCatchUpOther(void); // PERFDIAG diag16
extern long long DiagSH2DynarecVdp1CpuBytes; // PERFDIAG diag16: VDP1 VRAM write bytes by path
extern long long DiagSH2DynarecVdp1ScuDmaBytes; // PERFDIAG diag16 (incl. SCU DSP DMA)
extern long long DiagSH2DynarecVdp1Sh2DmaBytes; // PERFDIAG diag16
extern int DiagSH2DynarecScuDmaStarts; // PERFDIAG diag16
extern int DiagSH2DynarecCatchUps; // PERFDIAG diag16: catch-ups that advanced a CPU
extern long long DiagSH2DynarecCatchUpCycles; // PERFDIAG diag16
extern int DiagSH2DynarecCatchUpMax; // PERFDIAG diag16: largest single catch-up, cycles
extern int DiagSH2DynarecCatchUpSkipped; // PERFDIAG diag16: lagging CPU was the executing one
extern int DiagSH2DynarecDiag24BusCatch; // PERFDIAG diag24: bus-glue catch-up calls
extern long long DiagSH2DynarecDiag24Pull[2]; // PERFDIAG diag24: wait-state pull-up cycles per CPU
extern int DiagSH2DynarecDiag24LagMax[2]; // PERFDIAG diag24: max mem_timestamp lead at slice exit
extern int DiagSH2DynarecDiag25BulkCatch; // PERFDIAG diag25: non-IO bus-glue catch-up calls
extern int DiagSH2DynarecDiag25LagOver256[2]; // PERFDIAG diag25: slices where diag24's 256 pull cap would have hidden dilation
// PERFDIAG diag17: isolation toggles for the VF2 face-band corruption
// (diag13-16 timing fixes did not cure it). Master/slave interpreter-only
// separates instruction-semantics bugs per CPU from dual-CPU timing races;
// tiny slice (8 cycles) separates timing races from semantics. Session-only.
void SS_SetDiagSH2DynarecMasterInterp(bool enabled); // PERFDIAG diag17
void SS_SetDiagSH2DynarecSlaveInterp(bool enabled); // PERFDIAG diag17
void SS_SetDiagSH2DynarecTinySlice(bool enabled); // PERFDIAG diag17
extern unsigned DiagSH2DynarecVdp1Hash; // PERFDIAG diag17: FNV-1a over VDP1 VRAM writes (addr+data+path)
extern long long DiagSH2DynarecVdp1HashWrites; // PERFDIAG diag17
// PERFDIAG diag18: asymmetric master slice; diag19: default 32 (proven
// band-free), toggles widen master to 48/96 for threshold/A-B, and
// slice re-entry glue is lazy (purge/pipeline/resume). Session-only.
void SS_SetDiagSH2DynarecMasterSlice48(bool enabled); // PERFDIAG diag19
void SS_SetDiagSH2DynarecMasterSlice96(bool enabled); // PERFDIAG diag19
// PERFDIAG diag20: speed-side slice granularity 512/1024 (both CPUs);
// default remains master 32 with overshoot caps. Session-only.
void SS_SetDiagSH2DynarecSlice512(bool enabled); // PERFDIAG diag20
void SS_SetDiagSH2DynarecSlice1024(bool enabled); // PERFDIAG diag20
void SS_SetDiagSH2DynarecSlice2048(bool enabled); // PERFDIAG diag21
void SS_SetDiagSH2DynarecSlaveFirst(bool enabled); // PERFDIAG diag21: slave slice before master each RunLoop iteration
int DiagSH2DynarecSlaveFirstValue(void); // PERFDIAG diag21 (perf log)
void SS_SetDiagSH2DynarecMemWait1(bool enabled); // diag48: +1 nominal cycle per memory instruction
void SS_SetDiagSH2DynarecMemWait2(bool enabled); // PERFDIAG diag26: +2 nominal cycles per memory instruction (default on)
void SS_SetDiagSH2DynarecMemWait4(bool enabled); // PERFDIAG diag26: +4 probe (priority over +2); both off = diag25
void SS_SetDiagSH2DynarecMemWait8(bool enabled); // PERFDIAG diag33: +8 default (priority over +4)
int DiagSH2DynarecDiag33Lead64Value(void); // PERFDIAG diag33 (perf log)
int DiagSH2DynarecMemWaitValue(void); // PERFDIAG diag26 (perf log)
int Diag49CacheFixFlags(void); // diag49 (perf log): per-game cachefix flags for the loaded disc
int Diag49CacheFixDrops(void); // diag49 (perf log): Astal mask-variable stores dropped
extern int DiagSH2DynarecDiag27MemWaitChanges; // PERFDIAG diag27 (perf log): MemWait charge changes applied
void SS_SetDiagSH2DynarecVdp2Boundary(bool enabled); // PERFDIAG diag28: interpreter-step near VDP2 events (default on)
extern int DiagSH2DynarecDiag28Vdp2BoundarySteps; // PERFDIAG diag28 (perf log)
void SS_SetDiagSH2DynarecIntYield(bool enabled); // PERFDIAG diag29: yield slice on interrupt assertion (default on)
extern int DiagSH2DynarecDiag29IntYields; // PERFDIAG diag29 (perf log)
void SS_SetDiagSH2DynarecIdleSkipOff(bool enabled); // PERFDIAG diag30: disable dynarec idle-loop skipping (TO window probe, default off)
void SS_SetDiagSH2DynarecVdp2EventOrder(bool enabled); // PERFDIAG diag31: unclamp bus-access guest time so due events fire before VDP2 writes (default on)
extern int DiagSH2DynarecDiag31OverAccesses; // PERFDIAG diag31 (perf log): unclamped overshoot bus accesses
extern int DiagSH2DynarecDiag31KickClamped; // PERFDIAG diag31 (perf log): accesses kept clamped after a kick yield
extern int DiagSH2DynarecDiag31Vdp2EventWrites; // PERFDIAG diag31 (perf log): VDP2 writes at/after the VDP2 event time
extern int DiagSH2DynarecDiag31MaxOvershoot; // PERFDIAG diag31 (perf log): max access overshoot cycles past the slice budget
void SS_SetDiagSH2DynarecMasterLead64(bool enabled); // PERFDIAG diag32: cap master slice at 64 (default on, TO window probe)
extern int DiagSH2DynarecDiag32Vdp2Writes[2]; // PERFDIAG diag32 (perf log): VDP2 writes by master/slave via bus glue
extern int DiagSH2DynarecDiag32Inversions; // PERFDIAG diag32 (perf log): VDP2 writes guest-time-inverted vs other CPU
extern int DiagSH2DynarecDiag32MaxInversion; // PERFDIAG diag32 (perf log): max inversion cycles
// PERFDIAG diag30: VDP2 write-stream + cache-array counters for the perf
// log, so a Master-Interp on/off pair of runs to the same TO scene can be
// compared: identical hashes/counts => writes are the same and only their
// timing/rendering differs; diverging hashes => semantics/cache path.
extern unsigned Diag30Vdp2RegHash; // PERFDIAG diag30: FNV-1a over (reg, value) of every VDP2 register write
extern long long Diag30Vdp2RegWrites; // PERFDIAG diag30
extern unsigned Diag30Vdp2WinHash; // PERFDIAG diag30: same, window registers 0xC0-0xDE only
extern long long Diag30Vdp2WinWrites; // PERFDIAG diag30
extern unsigned Diag30Vdp2VramHash; // PERFDIAG diag30: FNV-1a over (addr, data) of VDP2 VRAM writes (line-window table path)
extern long long Diag30Vdp2VramWrites; // PERFDIAG diag30
extern unsigned short Diag30Vdp2WinRegs[8]; // PERFDIAG diag30: last WPSX0/WPSY0/WPEX0/WPEY0/WCTLA/LWTA0H/LWTA0L/WCTLB values
extern long long Diag30CacheArrayReads; // PERFDIAG diag30: direct cache address/data array reads (both CPUs)
extern long long Diag30CacheArrayWrites; // PERFDIAG diag30
extern long long Diag30CacheAssocPurges; // PERFDIAG diag30
extern long long Diag30CcrWrites; // PERFDIAG diag30
extern int Diag30CcrLast[2]; // PERFDIAG diag30: last CCR value per CPU (-1 = never written)
// PERFDIAG diag34: MemWait +8 (diag33) did not fix TO's window either, and
// the steps/frame comparison behind it was a pseudo-count (consumed/2 for
// slices vs real instructions for the interpreter), so +8 is default OFF
// again (+4). Remaining candidates are instruction semantics and the
// direct-mapped-RAM future-read. Decisive measurement first: bucket VDP2
// window-register and VRAM writes by CRT line (VBlank vs active display)
// and count distinct VRAM addresses written per log interval. Master
// Interp on/off in the same scene: writes landing in active display only
// with dynarec => write timing vs scanline; same buckets but different
// distinct-address coverage => table content/addressing (semantics).
extern long long Diag34WinVbWrites; // PERFDIAG diag34
extern long long Diag34WinActWrites; // PERFDIAG diag34
extern long long Diag34VramVbWrites; // PERFDIAG diag34
extern long long Diag34VramActWrites; // PERFDIAG diag34
extern long long Diag34WinLineSum; // PERFDIAG diag34: sum of CRT lines of active window writes
int Diag34VramDistinctCountAndClear(void); // PERFDIAG diag34
extern unsigned char Diag34VramBitmap[0x8000]; // PERFDIAG diag34
// PERFDIAG diag35: diag34 buckets were identical Master-Interp on/off
// (window writes 4800/300 frames, all at avg CRT line 233.0, distinct
// VRAM halfwords 99329 both), and d29intyield/d31over never incremented
// in the TO scene, so those fixes never fired there. Two additions:
// (1) Race Yield: bulk bus writes advance SH7095_mem_timestamp by their
// write-finish backlog inside a slice while generated code keeps
// executing at nominal cc time, so VDP2 line events can fire and queue
// DRAW_LINE ahead of table writes whose guest time precedes those lines
// (the interpreter's timestamp follows mem_timestamp, keeping execution
// and the event timeline locked). Yield the slice when mem_timestamp
// runs >128 cycles ahead of the access guest time.
// (2) interval-reset write-stream hashes: diag30 hashes are cumulative
// from boot, so equal counts never proved equal content. d35 hashes
// reset at every perf-log interval; same scene on/off must match.
void SS_SetDiagSH2DynarecRaceYield(bool enabled); // PERFDIAG diag35: yield when event timeline races ahead of slice guest time (default on)
extern int DiagSH2DynarecDiag35RaceYields; // PERFDIAG diag35 (perf log)
extern int DiagSH2DynarecDiag35RaceMax; // PERFDIAG diag35 (perf log): max mem_timestamp lead over slice guest time at a bus access
extern unsigned Diag35RegHash; // PERFDIAG diag35: interval FNV-1a, VDP2 register writes
extern long long Diag35RegWrites; // PERFDIAG diag35
extern unsigned Diag35WinHash; // PERFDIAG diag35: interval, window registers only
extern long long Diag35WinWrites; // PERFDIAG diag35
extern unsigned Diag35VramHash; // PERFDIAG diag35: interval, VDP2 VRAM writes
extern long long Diag35VramWrites; // PERFDIAG diag35
void Diag35ResetIntervalHashes(void); // PERFDIAG diag35: called by the perf log after printing
// PERFDIAG diag36: all remaining TO-window candidates as toggles in one
// build (Race Yield fired on device, window unchanged). (1) Strict RAM
// Sync: cap compiled blocks at 32 insns + slave callcap 0, bounding the
// direct-mapped WorkRAM future-read lead that nominal slice caps never
// bounded (d20ovm ~400). (2) Semantics Guard: blocks end before
// COMPLEX/SYSTEM/MULTDIV insns and the glue interpreter-Steps them.
// (3) VDP2 Sync Draw: drain the render queue after every DRAW_LINE, so
// line rendering cannot race live VRAM/CRAM state. All default ON;
// turn one off at a time to isolate. d36strict/sem/vsync in perf log.
void SS_SetDiagSH2DynarecStrictRamSync(bool enabled); // PERFDIAG diag36
void SS_SetDiagStrictCap(int cap); // diag74: Strict RAM Sync block cap 4/8/16/32/64/128 (default 32), hard-flushes blocks
int Diag74StrictCapValue(void); // diag74 (perf log)
void SS_SetDiagSH2DynarecSemanticsGuard(bool enabled); // PERFDIAG diag36
void SS_SetDiagSH2DynarecNoConstProp(bool enabled); // diag50: PC-relative pool loads not folded to constants (default ON)
void SS_SetDiagSpinYield(bool enabled); // diag58 A: master spin-loop yield to next event (default OFF)
void SS_SetDiagMasterCycleCap(bool enabled); // diag58 B: cap master cycles/frame (default OFF, menu=240k)
void SS_SetDiagMasterCycleCapK(int kcyc); // diag61: cap=<k cycles>, 0=OFF
int Diag61CapKValue(void); // diag61 (perf log)
void Diag58FrameTick(void); // diag58: once per Emulate frame
int Diag58FixValue(void); // diag58: bit0 spin yield, bit1 cycle cap
extern long long Diag58SpinYields; // diag58 (perf log)
extern long long Diag58CapSkips; // diag58 (perf log)
int Diag50NoConstPropValue(void); // diag50 (perf log)
void SS_SetDiagSH2DynarecDmaSync(bool enabled); // diag51: catch-up at SH2 DMA event + SCU DMA end (default ON)
int Diag51DmaSyncValue(void); // diag51 (perf log)
int Diag51Vdp2BoundaryValue(void); // diag51 (perf log)
void Diag51DmaSyncCatchUp(void); // diag51: DMA-sync catch-up (scu.inc SCU_DoDMAEnd, SH_DMA_EventHandler)
extern int Diag51DmaSyncCatchUps; // diag51 (perf log)
extern long long Diag51CcrWrites[2]; // diag51: per-CPU [master, slave]
extern long long Diag51CacheAddrReads[2]; // diag51
extern long long Diag51CacheAddrWrites[2]; // diag51
extern long long Diag51CacheDataReads[2]; // diag51
extern long long Diag51CacheDataWrites[2]; // diag51
extern long long Diag51CacheAssocPurges[2]; // diag51
// diag52: interval-reset behaviour counters for Master-Interp on/off
// comparison of the same movie scene (reset by the perf log after
// printing, like diag35). Hashes are FNV-1a over (addr, data) or DMA
// parameters in host order; counts/bytes are per log interval.
extern unsigned Diag52Vdp2VramHash; // diag52: VDP2 VRAM writes (vdp2.cpp RW path, all sources incl. DMA)
extern long long Diag52Vdp2VramWrites; // diag52
extern long long Diag52Vdp2VramBytes; // diag52
extern unsigned Diag52Vdp1Hash; // diag52: VDP1 VRAM+FB writes (vdp1.cpp Write8/16_DB)
extern long long Diag52Vdp1Writes; // diag52
extern long long Diag52Vdp1Bytes; // diag52
extern unsigned Diag52ScuDmaHash; // diag52: SCU DMA starts, hash of (level, src, dst, len, indirect)
extern long long Diag52ScuDmaStarts; // diag52
extern long long Diag52ScuDmaBytes; // diag52: direct-mode byte counts only (indirect lengths unknown at start)
extern unsigned Diag52ShDmaHash[2]; // diag52: SH2 DMA starts per CPU [master, slave], hash of (ch, SAR, DAR, TCR, CHCR)
extern long long Diag52ShDmaStarts[2]; // diag52
extern long long Diag52ShDmaBytes[2]; // diag52: TCR * transfer size at start
extern long long Diag52IntAssert[32]; // diag52: SCU interrupt assertion rising edges by SCU_INT_* index (16 = CD/HIRQ, 16-31 = A-Bus ext)
extern long long Diag52IntFetch[2]; // diag52: interrupt vector fetches taken [master, slave]
extern long long Diag52FrtReads[2]; // diag52: FRT register reads per CPU (on-chip low 0x10-0x19)
extern long long Diag52WdtReads[2]; // diag52: WDT register reads per CPU (on-chip low 0x80-0x8F)
extern unsigned Diag52CdHash; // diag52: CD data-transfer FIFO reads, hash of data words in order
extern long long Diag52CdReads; // diag52
extern long long Diag52CdBytes; // diag52
extern long long Diag52CdHirqReads; // diag52: HIRQ register reads (polling)
void Diag52ResetInterval(void); // diag52: called by the perf log after printing
// diag53: cumulative twins of the diag52 counters (never interval-reset;
// zeroed on SS_Reset) so Master-Interp on/off runs can be compared at
// equal guest frame counts despite different host speeds. Frame count is
// Emulate() calls since reset, incremented by Main.cc.
extern long long Diag53FrameCount; // diag53
extern unsigned Diag53CumVdp2Hash; extern long long Diag53CumVdp2Writes; extern long long Diag53CumVdp2Bytes; // diag53
extern unsigned Diag53CumVdp1Hash; extern long long Diag53CumVdp1Writes; extern long long Diag53CumVdp1Bytes; // diag53
extern unsigned Diag53CumScuDmaHash; extern long long Diag53CumScuDmaStarts; extern long long Diag53CumScuDmaBytes; // diag53
extern unsigned Diag53CumCdHash; extern long long Diag53CumCdReads; extern long long Diag53CumCdBytes; // diag53
extern long long Diag53CumIntFetch[2]; // diag53
extern long long Diag53CumFrtReads[2]; extern long long Diag53CumWdtReads[2]; // diag53
void Diag53ResetCumulative(void); // diag53: called from SS_Reset and state load
extern int Diag53StateMarkerPending; // diag53: Main prints D52STATE marker before next frame
int Diag53MasterInterpValue(void); // diag53: mint= in D52FRAME line
extern long long Diag54Rd[2][6]; // diag54: cumulative register reads per CPU [master,slave] x [vdp2reg, tvstat, scu, cd, smpc, vdp1reg]
extern long long Diag54CumVBAssert[2]; // diag54: cumulative SCU VBIN/VBOUT assertion rising edges
int Diag54MasterSRMask(void); // diag54: master SR.I sampled at D52FRAME print
// diag55: master FRT value progression + master PC histograms (slice-start
// sampling and CD FIFO read), cumulative, zeroed with diag53 counters.
extern long long Diag55FrtDeltaSum; // diag55: sum of (FRC - prev FRC) & 0xFFFF over master FRC reads
extern unsigned Diag55FrtLast; // diag55: last master FRC value read
extern long long Diag55FrtValReads; // diag55: master FRC (0x12) reads
void Diag55NoteMasterFrc(unsigned frc); // diag55
void Diag55SampleMasterPC(unsigned pc); // diag55: slice-start PC histogram
void Diag55NoteCdRead(void); // diag55: histogram of master PC at CD FIFO reads
void Diag55FormatHist(char* buf, unsigned bufsize, int which); // diag55: which 0=pc sample, 1=cd pc; top8 "addr:count,..."
void Diag56FormatDump(char* buf, unsigned bufsize); // diag56: 16-bit word dump of CD-read loop / wait loop / mint-only PC areas (High WorkRAM)
// diag57: watch the RAM flag the Astal movie wait loop spins on
// (060032d8: mov.l @(0xa0,pc),r0 / mov.l @r0,r0 / cmp/eq #1,r0 / bt).
// Pool word at 0600337c holds the flag address. Per-frame sample of the
// flag value + transition count, plus write-watch aggregation
// (cpu:pc:newval:count) via page protection forcing dynarec stores on
// that page through the stub/bus path.
extern unsigned Diag57FlagAddr; // diag57: pool pointer value (0 = unresolved)
extern unsigned Diag57FlagVal; // diag57: last per-frame sampled flag value
extern long long Diag57FlagTrans; // diag57: per-frame sample transitions
extern long long Diag57FlagWrites; // diag57: hooked writes overlapping the flag
void Diag57FrameSample(void); // diag57: called by Main.cc once per Emulate frame
void Diag57FormatWrites(char* buf, unsigned bufsize);
void Diag62NoteVectorFetch(unsigned vec); // diag62
void Diag62FormatGate(char* buf, unsigned bufsize); // diag62 // diag57: top8 "m/s:pc:val:count,..."
// diag63: L0 SCU DMA timing (Astal movie flag frequency gate).
// Start = SH7095_mem_timestamp at CheckDMAStart (committed only when the
// transfer actually activates); end = SCU_DoDMAEnd entry timestamp vs
// DMALevel[0].FinishTime (modelled completion). Sub-transfers = direct
// start or each indirect table entry, with byte counts. Cumulative,
// zeroed with diag53 counters (SS_Reset + state load). Stored timestamps
// are rebased via Diag63AdjustTS from SCU_AdjustTS (per-frame -end_ts).
void Diag63NoteL0Start(int start_ts, int indirect); // diag63
void Diag63NoteL0SubTransfer(unsigned bytes, int indirect_table, unsigned dst); // diag63 // diag67: +dst
void Diag63NoteL0End(int int_ts, int finish_ts); // diag63
void Diag63AdjustTS(int delta); // diag63
void Diag63Format(char* buf, unsigned bufsize); // diag63
// diag67: VBlank-phase measurement (measurement only). Phase origin =
// VBIN rising edge (VDP2 event timestamp); DMA-start / flag-write phase
// uses SH7095_mem_timestamp (same clock as diag63 start_ts). 16 bins over
// the measured VBIN period. Also: buffer-number long at 06011bdc sampled
// at VBIN (value hist + frame-parity x value-parity), and L0 DMA dst
// 64KB-band hist split by frame parity. Zeroed with diag53 counters.
void Diag67NoteVbin(int ts); // diag67: from VDP2::Update on Out_VB rising
void Diag67AdjustTS(int delta); // diag67: per-frame timestamp rebase
void Diag67Format(char* buf, unsigned bufsize); // diag67: d67ph= in D52FRAME
// diag64: timing-only SH2 data cache for the dynarec (tag/LRU model per
// CPU in the bus glue, data read/written directly in physical RAM so
// visibility is unchanged; charges interpreter-equivalent hit / miss
// line-fill / cache-through / write-through-serialization timing into
// SH7095_mem_timestamp). Default OFF. Toggling hard-flushes compiled
// blocks and traps all direct-mapped RAM accesses into the glue.
// Compare tcache ON + MemWait 0 (replacement) vs OFF + MemWait+4
// (default); diag-cmd hook: tcache=0|1 mw=0|1|2|4|8.
void SS_SetDiagTcache(bool enabled); // diag64
int Diag64TcacheValue(void); // diag64 (perf log)
void SS_SetDiagTcScale(int percent); // diag66: charge unit-price scale % (diag-cmd tcscale=)
int Diag66TcScaleValue(void); // diag66 (perf log)
void SS_SetDiagTcWho(int who); // diag67: 0=both CPUs charged, 1=master only, 2=slave only (diag-cmd tcwho=)
int Diag67TcWhoValue(void); // diag67 (perf log)
void SS_SetDiagVcache(bool enabled); // diag68: data-cache visibility (line data/CCR/purge/write-through/array) on diag64 shadow; implies tcache; diag-cmd vcache=0|1
int Diag68VcacheValue(void); // diag68 (perf log)
void SS_SetDiagVcWho(int who); // diag70: visibility scope 0=both CPUs (diag68/69), 1=master only, 2=slave only (diag-cmd vcwho=); timing charge stays both-CPU
int Diag70VcWhoValue(void); // diag70 (perf log)
void SS_SetDiagVcSync(bool enabled); // diag71: unify shadow/real cache at slice<->Step transitions for vcwho-visible CPUs (diag-cmd vcsync=0|1, default OFF = diag70)
int Diag71VcSyncValue(void); // diag71 (perf log)
void SS_SetDiagVcBios(bool enabled); // diag71: exclude BIOS region (kind=0) from visibility, timing/tag charge unchanged (diag-cmd vcbios=0|1, default OFF)
int Diag71VcBiosValue(void); // diag71 (perf log)
void SS_SetDiagTcWhere(int h, int o); // diag72: master charge scale split handler(SR.I=15)/other %; 0,0=off (diag-cmd tcwhere=h,o)
int Diag72TcWhereHValue(void); // diag72 (perf log)
int Diag72TcWhereOValue(void); // diag72 (perf log)
void SS_SetDiagDmaEndDelay(int cycles); // diag72: defer SCU L0 DMA completion notification (diag-cmd dmaend=)
int Diag72DmaEndDelayValue(void); // diag72 (perf log)
void SS_SetDiagVbSync(bool enabled); // diag72: peer catch-up before VBIN assertion (diag-cmd vbsync=0|1)
int Diag72VbSyncValue(void); // diag72 (perf log)
void Diag72NoteDmaEndDelayed(void); // diag72: scu.inc counter
void Diag72VbSyncCatchUp(void); // diag72: scu.inc SCU_SetHBVB
void Diag64AdjustTS(int delta); // diag64: per-frame timestamp rebase
void Diag64Format(char* buf, unsigned bufsize); // diag64: d64tc= in D52FRAME
void SS_SetDiagVdp2SyncDraw(bool enabled); // PERFDIAG diag36
int Diag36StrictValue(void); // PERFDIAG diag36 (perf log)
int Diag36SemanticsValue(void); // PERFDIAG diag36 (perf log)
extern int Diag36SemanticsSteps; // PERFDIAG diag36 (perf log)
extern int Diag36Vdp2SyncDraws; // PERFDIAG diag36 (perf log)
int DiagSH2DynarecDiag27FlushCount(void); // PERFDIAG diag27 (perf log): hard flushes (no dirty-block restore)
int DiagSH2DynarecMasterSlackValue(void); // PERFDIAG diag18/19/20 (perf log)
int DiagSH2DynarecSlaveSlackValue(void); // PERFDIAG diag20 (perf log)
extern int DiagSH2DynarecDiag20MaxOvershoot[2]; // PERFDIAG diag20 (perf log)
extern int DiagSH2DynarecDiag20Over32[2]; // PERFDIAG diag20 (perf log)
extern int DiagSH2DynarecDiag19Purges; // PERFDIAG diag19 (perf log)
extern int DiagSH2DynarecDiag19Slices; // PERFDIAG diag19 (perf log)
extern int DiagSH2DynarecDiag19ResumeSkips; // PERFDIAG diag19 (perf log)
// PERFDIAG diag11: CPU/SCU state snapshot for the perf log, refreshed at
// the end of every dynarec RunLoop (frame) and captured separately when
// the watchdog trips, so a stage-transition hang shows where each CPU
// is waiting and which interrupts are pending/masked.
struct DiagSH2DynarecSnapshot
{
 uint32 pc[2];
 uint32 epending[2];
 uint32 sr[2];
 uint32 pipe_id[2];
 uint8 irl[2];
 uint8 standby[2]; // Standby flag
 uint8 sbycr[2];
 uint8 active[2]; // timestamp != SS_EVENT_DISABLED_TS
 uint8 cooldown[2]; // interpreter cooldown frames remaining (capped)
 uint8 ftcsr[2]; // FRT status (bit7 = input capture pending)
 uint8 tier[2];
 uint8 ccr[2];
 uint32 scu_iasserted;
 uint32 scu_ipending;
 uint32 scu_imask;
 uint8 scu_ilevel;
};
extern DiagSH2DynarecSnapshot DiagSH2DynarecSnap; // PERFDIAG diag11
extern DiagSH2DynarecSnapshot DiagSH2DynarecWatchSnap; // PERFDIAG diag11
extern int DiagSH2DynarecWatchSnapValid; // PERFDIAG diag11
extern int DiagSH2DynarecWatchCPU; // PERFDIAG diag12
extern int DiagSH2DynarecKickWrites; // PERFDIAG diag11: FRT-trigger writes while dynarec active
extern int DiagSH2DynarecKickMerged; // PERFDIAG diag11: of those, ICI already pending (merged wake-up)

 void SS_RequestMLExit(void);
 void SS_RequestEHLExit(void);
 void ForceEventUpdates(const sscpu_timestamp_t timestamp);

 enum
 {
  SS_EVENT__SYNFIRST = 0,

  SS_EVENT_SH2_M_DMA,
  SS_EVENT_SH2_S_DMA,

  SS_EVENT_SCU_DMA,
  SS_EVENT_SCU_DSP,

  SS_EVENT_SMPC,

  SS_EVENT_VDP1,
  SS_EVENT_VDP2,

  SS_EVENT_CDB,

  SS_EVENT_SOUND,

  SS_EVENT_CART,

  SS_EVENT_MIDSYNC,
  //
  //
  //
  /* SS_EVENT_SCU_INT, */

  SS_EVENT__SYNLAST,
  SS_EVENT__COUNT,
 };

 typedef sscpu_timestamp_t (*ss_event_handler)(const sscpu_timestamp_t timestamp);

 struct event_list_entry
 {
  sscpu_timestamp_t event_time;
  event_list_entry *prev;
  event_list_entry *next;
  ss_event_handler event_handler;
 };

 MDFN_HIDE extern event_list_entry events[SS_EVENT__COUNT];

 enum : sscpu_timestamp_t { SS_EVENT_DISABLED_TS = 0x7FFFFFFF };

 void SS_SetEventNT(event_list_entry* e, const sscpu_timestamp_t next_timestamp);

 // Call from init code, or power/reset code, as appropriate.
 // (length is in units of bytes, not 16-bit units)
 //
 // is_writeable is mostly for cheat stuff.
 void SS_SetPhysMemMap(uint32 Astart, uint32 Aend, uint16* ptr, uint32 length, bool is_writeable = false) MDFN_COLD;

 void SS_Reset(bool powering_up) MDFN_COLD;
}

#endif
