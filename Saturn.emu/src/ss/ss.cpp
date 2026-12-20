/******************************************************************************/
/* Mednafen Sega Saturn Emulation Module                                      */
/******************************************************************************/
/* ss.cpp - Saturn Core Emulation and Support Functions
**  Copyright (C) 2015-2023 Mednafen Team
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

// WARNING: Be careful with 32-bit access to 16-bit space, bus locking, etc. in respect to DMA and event updates(and where they can occur).

#include <mednafen/mednafen.h>
#include <mednafen/cdrom/CDInterface.h>
#include <mednafen/general.h>
#include <mednafen/FileStream.h>
#include <mednafen/compress/GZFileStream.h>
#include <mednafen/mempatcher.h>
#include <mednafen/hash/sha256.h>
#include <mednafen/hash/md5.h>
#include <mednafen/Time.h>
#include <emuframework/EmuSystem.hh>

#include <bitset>
#include <atomic> // PERFDIAG diag8
#include <condition_variable> // PERFDIAG diag8
#include <mutex> // PERFDIAG diag8
#include <thread> // PERFDIAG diag8
#if defined(__ANDROID__)
#include <pthread.h> // PERFDIAG diag8
#include <sched.h> // PERFDIAG diag8
#endif

#include <trio/trio.h>

#if defined(HAVE_SSE2_INTRINSICS)
 #include <xmmintrin.h>
 #include <emmintrin.h>
#endif

using namespace Mednafen;

#include "ss.h"
#include "perfdiag6.h" // PERFDIAG diag6 (diagnostic-only)
#include "sound.h"
#include "scsp.h"	// For debug.inc
#include "smpc.h"
#include "stvio.h"
#include "cdb.h"
#include "vdp1.h"
#include "vdp2.h"
#include "scu.h"
#include "cart.h"
#include "db.h"

namespace MDFN_IEN_SS
{

enum
{
 MIDI_IO_NONE = 0,
 MIDI_IO_STDOUT
};

static sscpu_timestamp_t MidSync(const sscpu_timestamp_t timestamp);

#ifdef MDFN_ENABLE_DEV_BUILD
uint32 ss_dbg_mask;
static std::bitset<0x200> BWMIgnoreAddr[2]; // 0=read, 1=write

void SS_DBG(uint32 which, const char* format, ...)
{
 if(MDFN_LIKELY(!(ss_dbg_mask & which)))
  return;
 //
 va_list ap;
 va_start(ap, format);
 trio_vprintf(format, ap);
 va_end(ap);
}

void SS_DBGTI(uint32 which, const char* format, ...)
{
 if(MDFN_LIKELY(!(ss_dbg_mask & which)))
  return;
 //
 va_list ap;
 va_start(ap, format);
 trio_vprintf(format, ap);
 va_end(ap);
 //
 trio_printf(" @Line=0x%03x, HPos=0x%03x, memts=%d\n", VDP2::PeekLine(), VDP2::PeekHPos(), SH7095_mem_timestamp);
}
#endif
static std::vector<CDInterface*> DBGCDInterfaces;
//
//
//
uint32 ss_horrible_hacks;

static bool NeedEmuICache;
// PERFDIAG diag6 (diagnostic-only): accumulator definitions
namespace PerfDiag6
{
 uint64_t acc[B_COUNT] = {};
 uint64_t cnt[B_COUNT] = {};
 uint64_t stepsM = 0;
 uint64_t stepsS = 0;
 std::atomic<uint64_t> accRend{0};
 std::atomic<uint64_t> accScspWork{0}; // PERFDIAG diag7
 std::atomic<uint64_t> accSh2Work{0}; // PERFDIAG diag8
 std::atomic<uint64_t> stepsSAtomic{0}; // PERFDIAG diag8
 thread_local Scope* Scope::top = nullptr;
 Snapshot snapshot()
 {
  Snapshot sn;
  for(unsigned i = 0; i < B_COUNT; i++) { sn.acc[i] = acc[i]; sn.cnt[i] = cnt[i]; }
  sn.acc[B_VDP2REND] = accRend.load(std::memory_order_relaxed);
  sn.acc[B_SCSPWORK] = accScspWork.load(std::memory_order_relaxed); // PERFDIAG diag7
  sn.acc[B_SH2WORK] = accSh2Work.load(std::memory_order_relaxed); // PERFDIAG diag8
  sn.stepsM = stepsM;
  sn.stepsS = stepsS;
  sn.freq = tickFreq();
  return sn;
 }
}
static const uint8 BRAM_Init_Data[0x10] = { 0x42, 0x61, 0x63, 0x6b, 0x55, 0x70, 0x52, 0x61, 0x6d, 0x20, 0x46, 0x6f, 0x72, 0x6d, 0x61, 0x74 };

static void SaveBackupRAM(void);
static void LoadBackupRAM(void);
static void SaveCartNV(void);
static void LoadCartNV(void);
static void SaveSTVEEPROM(void);
static void LoadSTVEEPROM(void);
static void SaveRTC(void);
static void LoadRTC(void);

static MDFN_COLD void BackupBackupRAM(void);
static MDFN_COLD void BackupCartNV(void);

#include "sh7095.h"

static uint8 SCU_MSH2VectorFetch(void);
static uint8 SCU_SSH2VectorFetch(void);

static void INLINE MDFN_HOT CheckEventsByMemTS(void);

SH7095 CPU[2]{ {"SH2-M", SS_EVENT_SH2_M_DMA, SCU_MSH2VectorFetch}, {"SH2-S", SS_EVENT_SH2_S_DMA, SCU_SSH2VectorFetch}};
static uint16 BIOSROM[524288 / sizeof(uint16)];
static uint16 WorkRAML[1024 * 1024 / sizeof(uint16)];
static uint16 WorkRAMH[1024 * 1024 / sizeof(uint16)];	// Effectively 32-bit in reality, but 16-bit here because of CPU interpreter design(regarding fastmap).
static uint8 BackupRAM[32768];
static uint8 BackupRAM_StateHelper[32768];
static bool BackupRAM_Dirty;
static int64 BackupRAM_SaveDelay;
static int64 CartNV_SaveDelay;

#define SH7095_EXT_MAP_GRAN_BITS 16
static uintptr_t SH7095_FastMap[1U << (32 - SH7095_EXT_MAP_GRAN_BITS)];

thread_local int32 SH7095_mem_timestamp; // PERFDIAG diag8
static uint32 SH7095_BusLock;
static uint32 SH7095_DB;
#include "scu.inc"

#include "debug.inc"

static sha256_digest BIOS_SHA256;	// SHA-256 hash of the currently-loaded BIOS; used for save state sanity checks.
int ActiveCartType;		// Used in save states.
static std::vector<CDInterface*> *cdifs = NULL;
static std::bitset<1U << (27 - SH7095_EXT_MAP_GRAN_BITS)> FMIsWriteable;
static uint16 fmap_dummy[(1U << SH7095_EXT_MAP_GRAN_BITS) / sizeof(uint16)];

/*
 SH-2 external bus address map:
  CS0: 0x00000000...0x01FFFFFF (16-bit)
	0x00000000...0x000FFFFF: BIOS ROM (R)
	0x00100000...0x0017FFFF: SMPC (R/W; 8-bit mapped as 16-bit)
	0x00180000...0x001FFFFF: Backup RAM(32KiB) (R/W; 8-bit mapped as 16-bit)
	0x00200000...0x003FFFFF: Low RAM(1MiB) (R/W)
	0x01000000...0x017FFFFF: Slave FRT Input Capture Trigger (W)
	0x01800000...0x01FFFFFF: Master FRT Input Capture Trigger (W)

  CS1: 0x02000000...0x03FFFFFF (SCU managed)
	0x02000000...0x03FFFFFF: A-bus CS0 (R/W)

  CS2: 0x04000000...0x05FFFFFF (SCU managed)
	0x04000000...0x04FFFFFF: A-bus CS1 (R/W)
	0x05000000...0x057FFFFF: A-bus Dummy
	0x05800000...0x058FFFFF: A-bus CS2 (R/W)
	0x05A00000...0x05AFFFFF: SCSP RAM (R/W)
	0x05B00000...0x05BFFFFF: SCSP Registers (R/W)
	0x05C00000...0x05C7FFFF: VDP1 VRAM (R/W)
	0x05C80000...0x05CFFFFF: VDP1 FB RAM (R/W; swappable between two framebuffers, but may be temporarily unreadable at swap time)
	0x05D00000...0x05D7FFFF: VDP1 Registers (R/W)
	0x05E00000...0x05EFFFFF: VDP2 VRAM (R/W)
	0x05F00000...0x05F7FFFF: VDP2 CRAM (R/W; 8-bit writes are illegal)
	0x05F80000...0x05FBFFFF: VDP2 Registers (R/W; 8-bit writes are illegal)
	0x05FE0000...0x05FEFFFF: SCU Registers (R/W)
	0x05FF0000...0x05FFFFFF: SCU Debug/Test Registers (R/W)

  CS3: 0x06000000...0x07FFFFFF
	0x06000000...0x07FFFFFF: High RAM/SDRAM(1MiB) (R/W)
*/
//
// Never add anything to SH7095_mem_timestamp when DMAHax is true.
//
// When BurstHax is true and we're accessing high work RAM, don't add anything.
//
void Diag57NoteBusWrite(unsigned addr, unsigned size); // diag57: fwd (defined with diag53 counters)
static void Diag67NoteFlagWrite(unsigned v); // diag67: fwd
template<typename T, bool IsWrite>
static INLINE void BusRW_DB_CS0(const uint32 A, uint32& DB, const bool BurstHax, int32* SH2DMAHax)
{
 //
 // Low(and kinda slow) work RAM 
 //
 if(A >= 0x00200000 && A <= 0x003FFFFF)
 {
  if(!SH2DMAHax)
   SH7095_mem_timestamp += 7;
  else
   *SH2DMAHax += 7;

  //
  // VA0 and VA1 don't map DRAM in the upper 1MiB of the 2MiB region, and return 0xFFFF(~0) on reads.
  // VA2 mirrors DRAM into the upper 1MiB for both reads and writes, which incidentally breaks "Myst" in the generator room due to
  //	it trying to load a file that's too large to fit, wrapping around and corrupting essential data in the process.
  // VA3+ behavior is untested.
  //
  // VA0/VA1 behavior is emulated here.
  //
  if(MDFN_UNLIKELY(A & 0x100000))
  {
   if(IsWrite)
    SS_DBG(SS_DBG_WARNING, "[RAM] %zu-byte write of 0x%08x to revision-dependent address 0x%08x\n", sizeof(T), DB >> (((A & 1) ^ (2 - sizeof(T))) << 3), A);
   else
   {
    SS_DBG(SS_DBG_WARNING, "[RAM] %zu-byte read from revision-dependent address 0x%08x\n", sizeof(T), A);
    DB = DB | 0xFFFF;
   }

   return;
  }

  if(IsWrite)
  {
   ne16_wbo_be<T>(WorkRAML, A & 0xFFFFF, DB >> (((A & 1) ^ (2 - sizeof(T))) << 3));
   Diag57NoteBusWrite(A, sizeof(T)); // diag57
  }
  else
   DB = (DB & 0xFFFF0000) | ne16_rbo_be<uint16>(WorkRAML, A & 0xFFFFE);

  return;
 }

 //
 // BIOS ROM
 //
 if(A >= 0x00000000 && A <= 0x000FFFFF)
 {
  if(!SH2DMAHax)
   SH7095_mem_timestamp += 8;
  else
   *SH2DMAHax += 8;

  if(!IsWrite) 
   DB = (DB & 0xFFFF0000) | ne16_rbo_be<uint16>(BIOSROM, A & 0x7FFFE);

  return;
 }

 //
 // SMPC
 //
 if(A >= 0x00100000 && A <= 0x0017FFFF)
 {
  const uint32 SMPC_A = (A & 0x7F) >> 1;

  if(!SH2DMAHax)
  {
   // SH7095_mem_timestamp += 2;
   CheckEventsByMemTS();
  }

  if(IsWrite)
  {
   if(sizeof(T) == 2 || (A & 1))
    SMPC_Write(SH7095_mem_timestamp, SMPC_A, DB);
  }
  else
   DB = (DB & 0xFFFF0000) | 0xFF00 | SMPC_Read(SH7095_mem_timestamp, SMPC_A);

  return;
 }

 //
 // Backup RAM
 //
 if(A >= 0x00180000 && A <= 0x001FFFFF)
 {
  if(!SH2DMAHax)
   SH7095_mem_timestamp += 8;
  else
   *SH2DMAHax += 8;

  if(IsWrite)
  {
   if(sizeof(T) != 1 || (A & 1))
   {
    uint8* const brp = &BackupRAM[(A >> 1) & 0x7FFF];

    if(*brp != (uint8)DB)
    {
     *brp = (uint8)DB;
     BackupRAM_Dirty = true;
     EmuEx::gSystem().onBackupMemoryWritten(0x1);
    }
   }
  }
  else
   DB = (DB & 0xFFFF0000) | 0xFF00 | BackupRAM[(A >> 1) & 0x7FFF];

  return;
 }

 //
 // FRT trigger region
 //
 if(A >= 0x01000000 && A <= 0x01FFFFFF)
 {
  if(!SH2DMAHax)
   SH7095_mem_timestamp += 8;
  else
   *SH2DMAHax += 8;

  if(IsWrite)
  {
   if(sizeof(T) != 1)
   {
    const unsigned c = ((A >> 23) & 1) ^ 1;

    // PERFDIAG diag11: count wake-ups and merged wake-ups (ICI already
    // pending) while the dynarec is active; a merged wake-up can make
    // the woken CPU miss an SGL command.
    if(DiagSH2DynarecActive())
    {
     DiagSH2DynarecKickWrites++;
     if(CPU[c].FRT.FTCSR & 0x80)
      DiagSH2DynarecKickMerged++;
    }
    CPU[c].SetFTI(true);
    CPU[c].SetFTI(false);
   }
  }
  return;
 }

 //
 // FIXME: Run ST-V hardware test for correct region size and other characteristics.
 //
 //if(A >= 0x00400000 && A <= 0x0047FFFF && ActiveCartType == CART_STV)
 if(A >= 0x00400000 && A <= 0x0040007F && ActiveCartType == CART_STV)
 {
  const uint32 IOGA_A = (A & 0x7F) >> 1;

  if(IsWrite)
  {
   if(sizeof(T) == 2 || (A & 1))
    STVIO_WriteIOGA(SH7095_mem_timestamp, IOGA_A, DB);
  }
  else
   DB = ((DB & 0xFFFF0000) | 0xFF00 | STVIO_ReadIOGA(SH7095_mem_timestamp, IOGA_A));

  return;
 }
 //
 //
 //
 if(!SH2DMAHax)
  SH7095_mem_timestamp += 4;
 else
  *SH2DMAHax += 4;

 if(IsWrite)
  SS_DBG(SS_DBG_WARNING, "[SH2 BUS] Unknown %zu-byte write of 0x%08x to 0x%08x\n", sizeof(T), DB >> (((A & 1) ^ (2 - sizeof(T))) << 3), A);
 else
  SS_DBG(SS_DBG_WARNING, "[SH2 BUS] Unknown %zu-byte read from 0x%08x\n", sizeof(T), A);
}

template<typename T, bool IsWrite>
static INLINE void BusRW_DB_CS12(const uint32 A, uint32& DB, const bool BurstHax, int32* SH2DMAHax)
{
 //
 // CS1 and CS2: SCU
 //
 if(!IsWrite)
  DB = 0;

 SCU_FromSH2_BusRW_DB<T, IsWrite>(A, &DB, SH2DMAHax);
}

template<typename T, bool IsWrite>
static INLINE void BusRW_DB_CS3(const uint32 A, uint32& DB, const bool BurstHax, int32* SH2DMAHax)
{
 //
 // CS3: High work RAM/SDRAM, 0x06000000 ... 0x07FFFFFF
 //
 //  Timing is handled in BSC_BusWrite() and BSC_BusRead() in sh7095.inc
 //
 if(!IsWrite || sizeof(T) == 4)
  ne16_rwbo_be<uint32, IsWrite>(WorkRAMH, A & 0xFFFFC, &DB);
 else
  ne16_wbo_be<T>(WorkRAMH, A & 0xFFFFF, DB >> (((A & 3) ^ (4 - sizeof(T))) << 3));
 if(IsWrite) Diag57NoteBusWrite(A, sizeof(T)); // diag57
}

//
//
//
static MDFN_COLD uint8 CheatMemRead(uint32 A)
{
 A &= (1U << 27) - 1;

 return ne16_rbo_be<uint8>(SH7095_FastMap[A >> SH7095_EXT_MAP_GRAN_BITS], A);
}

static MDFN_COLD void CheatMemWrite(uint32 A, uint8 V)
{
 A &= (1U << 27) - 1;

 if(FMIsWriteable[A >> SH7095_EXT_MAP_GRAN_BITS])
 {
  ne16_wbo_be<uint8>(SH7095_FastMap[A >> SH7095_EXT_MAP_GRAN_BITS], A, V);

  // PERFDIAG diag9: cheat writes can overwrite compiled code
  if(A >= 0x00200000 && A < 0x00300000)
   DiagSH2DynarecWriteNotify(A, 1);
  else if(A >= 0x06000000 && A < 0x08000000)
   DiagSH2DynarecWriteNotify(0x06000000 | (A & 0xFFFFF), 1);
  else if(A >= 0x05C00000 && A < 0x05C80000)
   DiagSH2DynarecVramWrite(0, A - 0x05C00000, 1);
  else if(A >= 0x05E00000 && A < 0x05F00000)
   DiagSH2DynarecVramWrite(1, (A - 0x05E00000) & 0x7FFFF, 1);
  for(unsigned c = 0; c < 2; c++)
  {
   if(CPU[c].CCR & SH7095::CCR_CE)
   {
    for(uint32 Abase = 0x00000000; Abase < 0x20000000; Abase += 0x08000000)
    {
     CPU[c].Cache_WriteUpdate<uint8>(Abase + A, V);
    }
   }
  }
 }
}
//
//
//
static void SetFastMemMap(uint32 Astart, uint32 Aend, uint16* ptr, uint32 length, bool is_writeable)
{
 const uint64 Abound = (uint64)Aend + 1;
 assert((Astart & ((1U << SH7095_EXT_MAP_GRAN_BITS) - 1)) == 0);
 assert((Abound & ((1U << SH7095_EXT_MAP_GRAN_BITS) - 1)) == 0);
 assert((length & ((1U << SH7095_EXT_MAP_GRAN_BITS) - 1)) == 0);
 assert(length > 0);
 assert(length <= (Abound - Astart));

 for(uint64 A = Astart; A < Abound; A += (1U << SH7095_EXT_MAP_GRAN_BITS))
 {
  uintptr_t tmp = (uintptr_t)ptr + ((A - Astart) % length);

  if(A < (1U << 27))
   FMIsWriteable[A >> SH7095_EXT_MAP_GRAN_BITS] = is_writeable;

  SH7095_FastMap[A >> SH7095_EXT_MAP_GRAN_BITS] = tmp - A;
 }
}

static MDFN_COLD void InitFastMemMap(void)
{
 for(unsigned i = 0; i < sizeof(fmap_dummy) / sizeof(fmap_dummy[0]); i++)
 {
  fmap_dummy[i] = 0;
 }

 FMIsWriteable.reset();
 MDFNMP_Init(1ULL << SH7095_EXT_MAP_GRAN_BITS, (1ULL << 27) / (1ULL << SH7095_EXT_MAP_GRAN_BITS));

 for(uint64 A = 0; A < 1ULL << 32; A += (1U << SH7095_EXT_MAP_GRAN_BITS))
 {
  SH7095_FastMap[A >> SH7095_EXT_MAP_GRAN_BITS] = (uintptr_t)fmap_dummy - A;
 }
}

void SS_SetPhysMemMap(uint32 Astart, uint32 Aend, uint16* ptr, uint32 length, bool is_writeable)
{
 assert(Astart < 0x20000000);
 assert(Aend < 0x20000000);

 if(!ptr)
 {
  ptr = fmap_dummy;
  length = sizeof(fmap_dummy);
 }

 for(uint32 Abase = 0; Abase < 0x40000000; Abase += 0x20000000)
  SetFastMemMap(Astart + Abase, Aend + Abase, ptr, length, is_writeable);
}

#include "sh7095.inc"

//
// Running is:
//   0 at end of (emulation) frame
//
//   1 during normal execution
//
//  -1 when we need to temporarily break out of the execution loop to
//     e.g. handle turning the slave CPU on or off, which we can't
//     safely do from an event handler due to the event handler
//     potentially being called from deep within the memory read/write
//     functions.
//
static int Running;
event_list_entry events[SS_EVENT__COUNT];
static sscpu_timestamp_t next_event_ts;

template<unsigned c>
static sscpu_timestamp_t SH_DMA_EventHandler(sscpu_timestamp_t et)
{
 PerfDiag6::Scope perfDiag6Scope(PerfDiag6::B_SHDMA); // PERFDIAG diag6
 if(et < SH7095_mem_timestamp)
 {
  //printf("SH-2 DMA %d reschedule %d->%d\n", c, et, SH7095_mem_timestamp);
  return SH7095_mem_timestamp;
 }

 // Must come after the (et < SH7095_mem_timestamp) check.
 if(MDFN_UNLIKELY(SH7095_BusLock))
  return et + 1;

 Diag51DmaSyncCatchUp(); // diag51: DMA Sync (default ON), see flag comment below

 return CPU[c].DMA_Update(et);
}

//
//
//

static MDFN_COLD void InitEvents(void)
{
 for(unsigned i = 0; i < SS_EVENT__COUNT; i++)
 {
  if(i == SS_EVENT__SYNFIRST)
   events[i].event_time = 0;
  else if(i == SS_EVENT__SYNLAST)
   events[i].event_time = 0x7FFFFFFF;
  else
   events[i].event_time = 0; //SS_EVENT_DISABLED_TS;

  events[i].prev = (i > 0) ? &events[i - 1] : NULL;
  events[i].next = (i < (SS_EVENT__COUNT - 1)) ? &events[i + 1] : NULL;
 }

 events[SS_EVENT_SH2_M_DMA].event_handler = &SH_DMA_EventHandler<0>;
 events[SS_EVENT_SH2_S_DMA].event_handler = &SH_DMA_EventHandler<1>;

 events[SS_EVENT_SCU_DMA].event_handler = SCU_UpdateDMA;
 events[SS_EVENT_SCU_DSP].event_handler = SCU_UpdateDSP;
 /*events[SS_EVENT_SCU_INT].event_handler = SCU_UpdateInt;*/

 events[SS_EVENT_SMPC].event_handler = SMPC_Update;

 events[SS_EVENT_VDP1].event_handler = VDP1::Update;
 events[SS_EVENT_VDP2].event_handler = VDP2::Update;

 events[SS_EVENT_CDB].event_handler = CDB_Update;

 events[SS_EVENT_SOUND].event_handler = SOUND_Update;

 events[SS_EVENT_CART].event_handler = CART_GetEventHandler();

 events[SS_EVENT_MIDSYNC].event_handler = MidSync;
 //
 //
 SS_SetEventNT(&events[SS_EVENT_MIDSYNC], SS_EVENT_DISABLED_TS);
}

static void RebaseTS(const sscpu_timestamp_t timestamp)
{
 for(unsigned i = 0; i < SS_EVENT__COUNT; i++)
 {
  if(i == SS_EVENT__SYNFIRST || i == SS_EVENT__SYNLAST)
   continue;

  assert(events[i].event_time > timestamp);

  if(events[i].event_time != SS_EVENT_DISABLED_TS)
   events[i].event_time -= timestamp;
 }

 next_event_ts = events[SS_EVENT__SYNFIRST].next->event_time;
}

void SS_SetEventNT(event_list_entry* e, const sscpu_timestamp_t next_timestamp)
{
#ifdef MDFN_ENABLE_DEV_BUILD
 if(next_timestamp < SS_EVENT_DISABLED_TS && (next_timestamp < 0 || next_timestamp >= 0x40000000))
 {
  fprintf(stderr, "Event %u, bad next timestamp 0x%08x\n", (unsigned)(e - events), next_timestamp);
  abort();
 }
#endif

 if(next_timestamp < e->event_time)
 {
  event_list_entry *fe = e;

  do
  {
   fe = fe->prev;
  } while(next_timestamp < fe->event_time);

  // Remove this event from the list, temporarily of course.
  e->prev->next = e->next;
  e->next->prev = e->prev;

  // Insert into the list, just after "fe".
  e->prev = fe;
  e->next = fe->next;
  fe->next->prev = e;
  fe->next = e;

  e->event_time = next_timestamp;
 }
 else if(next_timestamp > e->event_time)
 {
  event_list_entry *fe = e;

  do
  {
   fe = fe->next;
  } while(next_timestamp > fe->event_time);

  // Remove this event from the list, temporarily of course
  e->prev->next = e->next;
  e->next->prev = e->prev;

  // Insert into the list, just BEFORE "fe".
  e->prev = fe->prev;
  e->next = fe;
  fe->prev->next = e;
  fe->prev = e;

  e->event_time = next_timestamp;
 }

 next_event_ts = ((Running > 0) ? events[SS_EVENT__SYNFIRST].next->event_time : 0);
}

// Called from debug.cpp too.
void ForceEventUpdates(const sscpu_timestamp_t timestamp)
{
#ifdef MDFN_ENABLE_DEV_BUILD
 for(unsigned i = SS_EVENT__SYNFIRST + 1; i < SS_EVENT__SYNLAST; i++)
 {
  if(events[i].event_time > events[i].next->event_time)
  {
   printf("%u=%u, %u=%u\n", i, events[i].event_time, (unsigned)(events[i].next - events), events[i].next->event_time);
   abort();
  }
 }
#endif

 for(unsigned c = 0; c < 2; c++)
  CPU[c].ForceInternalEventUpdates();

 for(unsigned evnum = SS_EVENT__SYNFIRST + 1; evnum < SS_EVENT__SYNLAST; evnum++)
 {
  if(events[evnum].event_time != SS_EVENT_DISABLED_TS)
   SS_SetEventNT(&events[evnum], events[evnum].event_handler(timestamp));
 }

 next_event_ts = ((Running > 0) ? events[SS_EVENT__SYNFIRST].next->event_time : 0);
}

static INLINE bool EventHandler(const sscpu_timestamp_t timestamp)
{
 event_list_entry *e;

 while(timestamp >= (e = events[SS_EVENT__SYNFIRST].next)->event_time)	// If Running = 0, EventHandler() may be called even if there isn't an event per-se, so while() instead of do { ... } while
 {
#ifdef MDFN_ENABLE_DEV_BUILD
  const sscpu_timestamp_t etime = e->event_time;
#endif
  sscpu_timestamp_t nt;

  // PERFDIAG diag6: cartridge handler has no single entry point to
  // instrument, so time it here; other handlers time themselves.
  if(MDFN_UNLIKELY(e == &events[SS_EVENT_CART]))
  {
   PerfDiag6::Scope perfDiag6Scope(PerfDiag6::B_CART);
   nt = e->event_handler(e->event_time);
  }
  else
   nt = e->event_handler(e->event_time);

#ifdef MDFN_ENABLE_DEV_BUILD
  if(MDFN_UNLIKELY(nt <= etime))
  {
   fprintf(stderr, "which=%d event_time=%d nt=%d timestamp=%d\n", (int)(e - events), etime, nt, timestamp);
   assert(nt > etime);
  }
#endif

  SS_SetEventNT(e, nt);
 }

 return Running > 0;
}

static void NO_INLINE MDFN_HOT CheckEventsByMemTS_Sub(void)
{
 EventHandler(SH7095_mem_timestamp);
}

static thread_local bool DiagSH2IsWorkerFwd = false; // PERFDIAG diag8 (set via DiagSH2IsWorker below)
static void INLINE CheckEventsByMemTS(void)
{
 if(MDFN_UNLIKELY(SH7095_mem_timestamp >= next_event_ts && !DiagSH2IsWorkerFwd)) // PERFDIAG diag8: events only on main thread
 {
  //puts("Woot");
  CheckEventsByMemTS_Sub();
 }
}

void SS_RequestEHLExit(void)
{
 if(Running)
 {
  Running = -1;
  next_event_ts = 0;
 }
}

void SS_RequestMLExit(void)
{
 Running = 0;
 next_event_ts = 0;
}

// PERFDIAG diag8 (diagnostic-only): slave SH-2 parallel worker.
// The slave runs on a dedicated thread in chunks of DiagSH2ChunkCycles
// emulation cycles; the main thread runs the master + events for the
// same chunk and then waits for the slave to reach the chunk target.
// Shared RAM/BIOS accesses are unlocked (aligned accesses race benignly
// for a diagnostic); IO-region accesses (SMPC, FRT triggers, A/B-bus:
// SCU/VDP1/VDP2/SCSP/CDB) are serialized with DiagSH2IOMutex in
// ExtBusRead/Write_INLINE. Events only run on the main thread
// (CheckEventsByMemTS is suppressed on the worker), so the slave can
// run past event times within a chunk: that timing slop, plus races
// on interrupt/DMA state set from the main thread, is the accuracy
// loss being measured. SH7095_mem_timestamp is thread_local so each
// CPU keeps its own bus timestamp.
std::atomic<bool> DiagSH2Parallel{false}; // PERFDIAG diag8
std::mutex DiagSH2IOMutex; // PERFDIAG diag8
static constexpr sscpu_timestamp_t DiagSH2ChunkCycles = 16384; // PERFDIAG diag8
namespace
{
 std::mutex diagSH2Mutex;
 std::condition_variable diagSH2Cv;
 std::thread diagSH2Worker;
 bool diagSH2WorkerStarted = false;
 bool diagSH2JobPending = false;
 bool diagSH2JobDone = true;
 sscpu_timestamp_t diagSH2Target = 0;
 bool diagSH2Icache = false;
 uint32_t diagSH2Steps = 0;

 void DiagSH2WorkerMain()
 {
  DiagSH2IsWorkerFwd = true; // PERFDIAG diag8
#if defined(__ANDROID__)
  // PERFDIAG diag8: pin to big cores (CPU6/7 on Dimensity 700);
  // diag7's unpinned worker may have landed on a little core.
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(6, &set);
  CPU_SET(7, &set);
  sched_setaffinity(0, sizeof(set), &set); // PERFDIAG diag8
#endif
  for(;;)
  {
   sscpu_timestamp_t target;
   bool icache;
   {
    std::unique_lock<std::mutex> lock(diagSH2Mutex);
    diagSH2Cv.wait(lock, [] { return diagSH2JobPending; });
    target = diagSH2Target;
    icache = diagSH2Icache;
    diagSH2JobPending = false;
   }
   const uint64_t workStart = PerfDiag6::nowTicks();
   uint32_t steps = 0;
   if(CPU[1].timestamp != SS_EVENT_DISABLED_TS)
   {
    SH7095_mem_timestamp = CPU[1].timestamp;
    if(icache)
     CPU[1].RunSlaveUntil(target);
    else
    {
     while(CPU[1].timestamp < target && CPU[1].timestamp != SS_EVENT_DISABLED_TS)
     {
      CPU[1].Step<1, false, false>();
      steps++;
     }
    }
   }
   PerfDiag6::accSh2Work.fetch_add(PerfDiag6::nowTicks() - workStart, std::memory_order_relaxed);
   {
    std::lock_guard<std::mutex> lock(diagSH2Mutex);
    diagSH2Steps = steps;
    diagSH2JobDone = true;
   }
   diagSH2Cv.notify_all();
  }
 }

 void DiagSH2StartSlave(sscpu_timestamp_t target, bool icache)
 {
  if(!diagSH2WorkerStarted)
  {
   diagSH2WorkerStarted = true;
   diagSH2Worker = std::thread(DiagSH2WorkerMain);
   diagSH2Worker.detach();
  }
  {
   std::lock_guard<std::mutex> lock(diagSH2Mutex);
   diagSH2Target = target;
   diagSH2Icache = icache;
   diagSH2JobDone = false;
   diagSH2JobPending = true;
  }
  diagSH2Cv.notify_all();
 }

 uint32_t DiagSH2WaitSlave()
 {
  const uint64_t waitStart = PerfDiag6::nowTicks();
  uint32_t steps;
  {
   std::unique_lock<std::mutex> lock(diagSH2Mutex);
   diagSH2Cv.wait(lock, [] { return diagSH2JobDone; });
   steps = diagSH2Steps;
  }
  PerfDiag6::acc[PerfDiag6::B_SH2WAIT] += PerfDiag6::nowTicks() - waitStart;
  PerfDiag6::cnt[PerfDiag6::B_SH2WAIT]++;
  return steps;
 }
} // namespace

void SS_SetDiagSH2Parallel(bool enabled) // PERFDIAG diag8
{
 DiagSH2Parallel.store(enabled, std::memory_order_relaxed);
}


// PERFDIAG diag9 (diagnostic-only): SH2 dynarec spike, stage 1.
// The recompiler is Yabanjin's (a Yabause fork) sh2_dynarec, copied into
// ss/dynarec/ (GPL-2.0-or-later, headers retained there). Instead of its
// whole-frame loop, Mednafen's RunLoop runs one CPU at a time in slices
// of at most DiagSH2DynarecSlack cycles (DynarecRunSlice + DynarecFRTExec
// settlement), syncing Mednafen SH7095 state in/out around each slice.
// Design choices for the spike:
//  - Memory: BIOS/Low/High work RAM are direct-mapped by the dynarec
//    (Mednafen's uint16 arrays already have the T2 halfword-swap layout
//    it expects); everything else, on-chip registers included, goes
//    through MappedMemory*Nocache below into Mednafen's bus with the
//    data cache bypassed (CacheEnabled=false), so no cache behaviour is
//    reproduced anywhere. The cache data array is not direct-mapped
//    (yabsys.sh2_cache_enabled=1); accesses reach Mednafen's cache array
//    handling through the bus glue.
//  - Interrupts/exceptions: the dynarec interrupt queue is kept empty.
//    Entry requires EPending==0 and a normal (non-pseudo, non-delay-slot)
//    Pipe_ID; otherwise one interpreter Step runs and the state is
//    re-evaluated. Interrupts that become pending during a slice are
//    taken by the interpreter pseudo-op after the slice (Pipe_ID is
//    rebuilt with EPending OR'd in, as DoID does), so interrupt latency
//    is up to one slice and SCU vector-fetch side effects stay Mednafen's.
//  - Timing: cc is reset to 0 before each slice; after DynarecFRTExec
//    settles kick/left/owed, consumed cycles = budget + cc. That covers
//    the normal, idle-loop (cc masked to 0..3), SLEEP (cc=0, PC stays at
//    the SLEEP) and kick-yield (cc=YAB_CALLCAP, leftover in left) exits.
//    SH2TimersExec is a no-op here; FRT/WDT are advanced from the Mednafen
//    timestamp after the slice instead. Bus accesses inside a slice see
//    the slice-start CPU timestamp (exact guest time is not available in
//    the stubs), so IO/event timing within a slice is approximate;
//    SH7095_mem_timestamp only moves forward and events still fire from
//    CheckEventsByMemTS during bus accesses.
//  - Self-modifying code: generated stores to code pages invalidate via
//    the dynarec's own page protection; DMA/SCU/cheat writes notify
//    through DiagSH2DynarecWriteNotify/VramWrite (BSC_BusWrite, scu.inc,
//    CheatMemWrite). Reset/state-load/close invalidate all pages.
//  - SLEEP with SBYCR standby enabled, Standby, pseudo-ops and delay-slot
//    states stay on the interpreter. Code outside BIOS/Low/High RAM and
//    VDP1/VDP2 VRAM is not compilable: entry falls back to the
//    interpreter, but a jump from compiled code into such a region hits
//    the dynarec's bogus BRA-self loop (known spike limitation).
//  - Takes precedence over diag8 SH2 Parallel when both toggles are on
//    (the parallel branch is skipped), so generated code only ever runs
//    on the emulation thread.
std::atomic<bool> DiagSH2Dynarec{true}; // PERFDIAG diag9; diag27: test builds start with dynarec ON (matches system.ccm default)
int DiagSH2DynarecBogusEvents = 0; // PERFDIAG diag10 (read by Main.cc log)
int DiagSH2DynarecWatchdogEvents = 0; // PERFDIAG diag10
int DiagSH2DynarecIOYields = 0; // PERFDIAG diag13: cumulative VDP register-write slice yields (perf log)
int DiagSH2DynarecIOTimeFixes = 0; // PERFDIAG diag14 (perf log)
int DiagSH2DynarecIOTimeMax = 0; // PERFDIAG diag14 (perf log)
long long DiagSH2DynarecVdp1CpuBytes = 0; // PERFDIAG diag16 (perf log)
long long DiagSH2DynarecVdp1ScuDmaBytes = 0; // PERFDIAG diag16 (perf log)
long long DiagSH2DynarecVdp1Sh2DmaBytes = 0; // PERFDIAG diag16 (perf log)
int DiagSH2DynarecScuDmaStarts = 0; // PERFDIAG diag16 (perf log)
int DiagSH2DynarecCatchUps = 0; // PERFDIAG diag16 (perf log)
long long DiagSH2DynarecCatchUpCycles = 0; // PERFDIAG diag16 (perf log)
int DiagSH2DynarecCatchUpMax = 0; // PERFDIAG diag16 (perf log)
int DiagSH2DynarecCatchUpSkipped = 0; // PERFDIAG diag16 (perf log)
int DiagSH2DynarecDiag24BusCatch = 0; // PERFDIAG diag24: bus-glue catch-up calls (perf log)
long long DiagSH2DynarecDiag24Pull[2] = {0, 0}; // PERFDIAG diag24: wait-state pull-up cycles per CPU (perf log)
int DiagSH2DynarecDiag24LagMax[2] = {0, 0}; // PERFDIAG diag24: max mem_timestamp lead at slice exit (perf log)
int DiagSH2DynarecDiag25BulkCatch = 0; // PERFDIAG diag25: non-IO bus-glue catch-up calls (perf log)
int DiagSH2DynarecDiag25LagOver256[2] = {0, 0}; // PERFDIAG diag25: slices where diag24's 256 pull cap would have hidden dilation (perf log)
unsigned DiagSH2DynarecVdp1Hash = 2166136261U; // PERFDIAG diag17: FNV-1a offset basis
long long DiagSH2DynarecVdp1HashWrites = 0; // PERFDIAG diag17 (perf log)
static std::atomic<bool> diag17MasterInterp{false}; // PERFDIAG diag17
static std::atomic<bool> diag17SlaveInterp{false}; // PERFDIAG diag17
static std::atomic<bool> diag17TinySlice{false}; // PERFDIAG diag17
void SS_SetDiagSH2DynarecMasterInterp(bool enabled) { diag17MasterInterp.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag17
int Diag53MasterInterpValue(void) { return diag17MasterInterp.load(std::memory_order_relaxed) ? 1 : 0; } // diag53
// diag58: movie-fix candidates (both default OFF, session-only).
// A) Spin Yield: if the master starts slices at the same PC many times
//    in a row (RAM-flag spin like Astal's 060032d8 wait), advance its
//    timestamp to the slice bound (next event) without executing, so
//    the event/interrupt that clears the flag fires instead of the
//    master burning guest time spinning.
// B) Master Cycle Cap: cap master dynarec cycles per Emulate frame at
//    ~half a frame (240k of ~470k); once over, skip execution (advance
//    to bound) for the rest of the frame. Overshoot debt is carried
//    into the next frame's cap. Experiment to pace the master like
//    the interpreter (movie transfers ~2x/frame in dynarec).
static std::atomic<bool> diag58SpinYield{false}; // diag58
static std::atomic<int> diag58MasterCycleCapK{0}; // diag61: cap in k cycles/frame, 0=OFF
static long long diag58MasterCycles = 0; // diag58/61: this frame
static long long diag58CapDebt = 0; // diag58/61: overshoot carried over
void SS_SetDiagSpinYield(bool e) { diag58SpinYield.store(e, std::memory_order_relaxed); } // diag58
void SS_SetDiagMasterCycleCap(bool e) { diag58MasterCycleCapK.store(e ? 240 : 0, std::memory_order_relaxed); } // diag58/61: menu bool = 240k
void SS_SetDiagMasterCycleCapK(int k) { diag58MasterCycleCapK.store(k < 0 ? 0 : k, std::memory_order_relaxed); diag58MasterCycles = 0; diag58CapDebt = 0; } // diag61: hook cap=<k>, 1=240 compat handled in Main.cc
int Diag61CapKValue(void) { return diag58MasterCycleCapK.load(std::memory_order_relaxed); } // diag61 (perf log)
long long Diag58SpinYields = 0; // diag58 (perf log)
long long Diag58CapSkips = 0; // diag58 (perf log)
int Diag58FixValue(void) { return (diag58SpinYield.load(std::memory_order_relaxed) ? 1 : 0) | (diag58MasterCycleCapK.load(std::memory_order_relaxed) > 0 ? 2 : 0); } // diag58/61
static unsigned diag58SpinPC = 0; // diag58
static int diag58SpinCount = 0; // diag58
void Diag58FrameTick(void) // diag58: once per Emulate frame (Main.cc)
{
 const long long capK = diag58MasterCycleCapK.load(std::memory_order_relaxed); // diag61
 const long long cap = capK * 1000 - diag58CapDebt;
 diag58CapDebt = (capK > 0 && diag58MasterCycles > cap) ? diag58MasterCycles - cap : 0;
 if(diag58CapDebt > capK * 500) diag58CapDebt = capK * 500; // diag61: debt clamp cap/2
 diag58MasterCycles = 0;
}
void SS_SetDiagSH2DynarecSlaveInterp(bool enabled) { diag17SlaveInterp.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag17
void SS_SetDiagSH2DynarecTinySlice(bool enabled) { diag17TinySlice.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag17
static bool diagSH2DynarecInitDone = false; // PERFDIAG diag9
static bool diagSH2DynarecNeedInvalidate = false; // PERFDIAG diag9
static constexpr sscpu_timestamp_t DiagSH2DynarecSlack = 96; // PERFDIAG diag9; diag11: 512->128, diag12: 256, diag13: 160, diag15: 96 (narrower dual-CPU race window for DMA-vs-slave buffer fills; diag13/14 total ~14.6ms leaves headroom)
static sscpu_timestamp_t Diag17Slack(void) { return diag17TinySlice.load(std::memory_order_relaxed) ? 8 : DiagSH2DynarecSlack; } // PERFDIAG diag17
// PERFDIAG diag18: asymmetric slice. Diag17 isolation: Master Interp and
// Tiny Slice (8) both fixed VF2's face bands, so the race is master-led:
// RunLoop always runs the master first, so within one 96-cycle master
// slice it can write a mailbox/flag in direct-mapped WorkRAM and then
// read/consume a buffer the slave has not filled yet in host order
// (in guest time the slave fills it during those 96 cycles). The slave
// never leads the master at a loop top, so only the master's lead needs
// shrinking: master slack 16 by default, slave stays 96, keeping most
// of the slice re-entry saving. Toggles widen the master slice to 32/96
// to find the threshold / A-B against diag17 behaviour.
// PERFDIAG diag19: device result was 32 fixes the bands, 96 brings them
// back, but 32 cost total 19.1-21.7ms (SH2 ~11.0ms) vs diag12's
// 13.6-15.6ms at slack 256. The slave's effective slice is the master's
// lead (catch-up bound = master timestamp), so at master 32 both CPUs
// re-enter ~6,500 slices/frame each (~13k total) and per-slice glue
// dominates. diag19 keeps the proven master slack 32 as the DEFAULT
// and cuts the re-entry cost instead (lazy cache purge, lazy pipeline
// rebuild, resume-IP reuse, conditional FRT update; see below).
// Toggles widen to 48 (threshold probe) / 96 (known-bad A-B).
static std::atomic<bool> diag19MasterSlice48{false}; // PERFDIAG diag19
static std::atomic<bool> diag19MasterSlice96{false}; // PERFDIAG diag19
void SS_SetDiagSH2DynarecMasterSlice48(bool enabled) { diag19MasterSlice48.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag19
void SS_SetDiagSH2DynarecMasterSlice96(bool enabled) { diag19MasterSlice96.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag19
// PERFDIAG diag20: speed-side slice granularity toggles (512/1024). The
// default stays the band-fix side (master 32 with the diag20 overshoot
// caps); these widen BOTH CPUs' slice cap so the speed/band trade-off
// can be measured on device (bands accepted as a fast-mode compatibility
// cost is a possible product call). Priority: Tiny8 > 1024 > 512 > 96
// > 48 > 32. The applied value is in the perf log (d19mslack/d20slack).
static std::atomic<bool> diag20Slice512{true}; // PERFDIAG diag20; diag22: 512 is the fast-mode default candidate (VF2 total ~13ms, 2048 crashes/glitches, slave-first no effect), so it starts ON; turning it off returns to the narrow master-32 probe
static std::atomic<bool> diag20Slice1024{false}; // PERFDIAG diag20
static std::atomic<bool> diag21Slice2048{false}; // PERFDIAG diag21
void SS_SetDiagSH2DynarecSlice512(bool enabled) { diag20Slice512.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag20
void SS_SetDiagSH2DynarecSlice1024(bool enabled) { diag20Slice1024.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag20
void SS_SetDiagSH2DynarecSlice2048(bool enabled) { diag21Slice2048.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag21: widest speed-side probe (FF headroom); priority Tiny8 > 2048 > 1024 > 512
// PERFDIAG diag21: slave-first execution order probe. The face-band race
// is master-led (master consumes a buffer before the slave fills it in
// host order); running the slave slice first each iteration and letting
// the master catch up inverts the lead, so if order is the root cause
// the bands should clear even at wide slice granularity (512/1024/2048).
static std::atomic<bool> diag21SlaveFirst{false}; // PERFDIAG diag21
void SS_SetDiagSH2DynarecSlaveFirst(bool enabled) { diag21SlaveFirst.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag21
int DiagSH2DynarecSlaveFirstValue(void) { return diag21SlaveFirst.load(std::memory_order_relaxed) ? 1 : 0; } // PERFDIAG diag21 (perf log)
// PERFDIAG diag26: memory-instruction cycle charge (see diag26_memwait in
// sh2_dynarec.c). diag24/25 fixed bus ordering/wait accounting (VF2 face
// bands gone, TO display partly fixed) but TO's fast-forward scene stayed:
// direct-mapped WorkRAM accesses bypass the bus, so the dynarec charges
// only nominal cache-hit cycles (1 per load/store) where the interpreter
// in DATA cache mode pays cache-miss line fills, cache-through waits and
// write serialization. CPU-timed logic therefore runs too many iterations
// per guest frame. +2 is the default, +4 a stronger probe, both off
// restores diag25 exactly for A/B. The charge is baked into compiled
// blocks, so changing it invalidates everything.
static std::atomic<bool> diag48MemWait1{false}; // diag48: MemWait selector
static std::atomic<bool> diag26MemWait2{false}; // diag49: +4 default restored (diag48 device verdict: below +4 is wrong)
static std::atomic<bool> diag26MemWait4{true}; // PERFDIAG diag26; diag49: default again
static std::atomic<bool> diag33MemWait8{false}; // PERFDIAG diag34: +8 did not fix TO, back to +4 default // PERFDIAG diag33: +8 default (TO window: master steps/frame ~216k dynarec vs ~103-145k interp at +4, nominal cycles still undercharged; diag32 lead64 was applied in log lines 1-6 then tiny/512 A/B, window unfixed, slave VDP2 writes 0 so inversion theory rejected)
static std::atomic<bool> diag28Vdp2Boundary{false}; // PERFDIAG diag28; diag51 default ON probe rejected on device (heavy, no change); diag52: default OFF again
static std::atomic<bool> diag29IntYield{false}; // PERFDIAG diag38: rejected, default OFF
int DiagSH2DynarecDiag29IntYields = 0; // PERFDIAG diag29 (perf log)
void SS_SetDiagSH2DynarecIntYield(bool enabled) { diag29IntYield.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag29
// PERFDIAG diag30: TO window still garbled after diag28 (event-boundary
// overshoot) and diag29 (interrupt delivery) were both rejected on
// device; Master Interp still fixes it. Cache-bypass audit: in DATA
// cache mode the interpreter reads region-0 through the data cache
// (write-through, Cache_WriteUpdate on stores, no coherence with DMA /
// other-CPU writes until a purge), while generated code reads/writes
// direct-mapped WorkRAM physical memory and never maintains cache tags
// or data (Diag19PurgeCache invalidates all tags before any Step, so
// Steps cannot read stale lines, but guest-visible cache state --
// address/data array reads, CCR, associative purge -- and cache-hit vs
// physical timing differ). Whether TO's window path touches any of that
// is unknown, so diag30 measures instead of guessing: VDP2 register /
// window-register / VRAM write-stream hashes (vdp2.cpp, all paths incl.
// DMA and interpreter Steps) plus cache-array/CCR counters
// (sh7095.inc), comparable between Master-Interp on/off runs to the
// same scene. It also adds an Idle Skip Off toggle: idle-loop skipping
// is the other dynarec-only mechanism that can silently drop guest
// iterations (counter/poll loops compiled to a slice-end jump), which
// Master Interp would also mask. Changing it hard-flushes blocks
// (idle stubs are baked in), reusing the diag27 flush.
unsigned Diag30Vdp2RegHash = 2166136261U; // PERFDIAG diag30
long long Diag30Vdp2RegWrites = 0; // PERFDIAG diag30
unsigned Diag30Vdp2WinHash = 2166136261U; // PERFDIAG diag30
long long Diag30Vdp2WinWrites = 0; // PERFDIAG diag30
unsigned Diag30Vdp2VramHash = 2166136261U; // PERFDIAG diag30
long long Diag30Vdp2VramWrites = 0; // PERFDIAG diag30
unsigned short Diag30Vdp2WinRegs[8] = {0, 0, 0, 0, 0, 0, 0, 0}; // PERFDIAG diag30
long long Diag30CacheArrayReads = 0; // PERFDIAG diag30
long long Diag30CacheArrayWrites = 0; // PERFDIAG diag30
long long Diag30CacheAssocPurges = 0; // PERFDIAG diag30
long long Diag30CcrWrites = 0; // PERFDIAG diag30
int Diag30CcrLast[2] = {-1, -1}; // PERFDIAG diag30
long long Diag34WinVbWrites = 0; // PERFDIAG diag34 (see ss.h)
long long Diag34WinActWrites = 0; // PERFDIAG diag34
long long Diag34VramVbWrites = 0; // PERFDIAG diag34
long long Diag34VramActWrites = 0; // PERFDIAG diag34
long long Diag34WinLineSum = 0; // PERFDIAG diag34
unsigned char Diag34VramBitmap[0x8000]; // PERFDIAG diag34: 512KB VRAM / 2 bytes, 1 bit each (vdp2.cpp sets)
int Diag34VramDistinctCountAndClear(void) // PERFDIAG diag34
{
 int n = 0;
 for(unsigned i = 0; i < sizeof(Diag34VramBitmap); i++)
 {
  n += __builtin_popcount(Diag34VramBitmap[i]);
  Diag34VramBitmap[i] = 0;
 }
 return n;
}
// PERFDIAG diag35: see ss.h. Race-yield toggle/counters and the
// interval-reset VDP2 write-stream hashes (vdp2.cpp feeds them).
static std::atomic<bool> diag35RaceYield{false}; // PERFDIAG diag38: rejected, default OFF
void SS_SetDiagSH2DynarecRaceYield(bool enabled) { diag35RaceYield.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag35
int DiagSH2DynarecDiag35RaceYields = 0; // PERFDIAG diag35 (perf log)
int DiagSH2DynarecDiag35RaceMax = 0; // PERFDIAG diag35 (perf log)
unsigned Diag35RegHash = 2166136261U; // PERFDIAG diag35
long long Diag35RegWrites = 0; // PERFDIAG diag35
unsigned Diag35WinHash = 2166136261U; // PERFDIAG diag35
long long Diag35WinWrites = 0; // PERFDIAG diag35
unsigned Diag35VramHash = 2166136261U; // PERFDIAG diag35
long long Diag35VramWrites = 0; // PERFDIAG diag35
void Diag35ResetIntervalHashes(void) // PERFDIAG diag35
{
 Diag35RegHash = 2166136261U;
 Diag35RegWrites = 0;
 Diag35WinHash = 2166136261U;
 Diag35WinWrites = 0;
 Diag35VramHash = 2166136261U;
 Diag35VramWrites = 0;
}
static std::atomic<bool> diag30IdleSkipOff{false}; // PERFDIAG diag30
static std::atomic<bool> diag36StrictRamSync{true}; // PERFDIAG diag36 (see ss.h)
static std::atomic<int> diag74StrictCap{128}; // diag75: Strict block cap insns, default 128 (0 = Off)
static std::atomic<bool> diag36SemanticsGuard{false}; // PERFDIAG diag37: default off (ruled out in diag36)
int Diag36SemanticsSteps = 0; // PERFDIAG diag36 (perf log)
int Diag36StrictValue(void) { return diag36StrictRamSync.load(std::memory_order_relaxed) ? 1 : 0; } // PERFDIAG diag36
int Diag74StrictCapValue(void) { return diag74StrictCap.load(std::memory_order_relaxed); } // diag74 (perf log)
int Diag36SemanticsValue(void) { return diag36SemanticsGuard.load(std::memory_order_relaxed) ? 1 : 0; } // PERFDIAG diag36
// PERFDIAG diag31: diag30 showed the VDP2 write stream (content, count,
// final window regs) is identical with Master Interp on/off, so only
// write timing vs the render queue differs. Code audit: a slice is
// bounded by next_event_ts, but generated code overshoots the budget
// (block-end cc checks; d20ovm up to ~800), and DiagSH2DynarecSyncBusTS
// clamps the access guest time to the slice end, so a VDP2 write issued
// after the VDP2 line event in guest time is timestamped before it.
// BBusRW_DB does CheckEventsByMemTS() before the write, but the clamped
// mem_timestamp has not reached the event, so the write is queued to
// the render thread (WWQ COMMAND_WRITE) before the DRAW_LINE the event
// would have queued; the interpreter instead fires EventHandler
// between Steps and queues the line first. Fix: do not clamp elapsed
// to the budget (cap overshoot at 1024 as a sanity bound), so
// mem_timestamp reaches the true guest time and the existing
// CheckEventsByMemTS in the B-bus/SMPC/SCU paths fires due events
// before the access lands. Exception: after a kick yield the stub
// rewrites cc to KICK_CC=256 (synthetic, not guest time), so accesses
// later in that slice must keep the diag14 clamp; emit_kick_yield sets
// diag31_kick_taint[slave] when it does that rewrite, cleared at slice
// start. Toggle default ON for A/B; counters in the perf log
// (d31over = unclamped overshoot accesses, d31kick = kick-clamped,
// d31vdp2 = VDP2 writes whose guest time had reached the VDP2 event,
// d31max = max overshoot cycles seen).
static std::atomic<bool> diag31Vdp2EventOrder{false}; // PERFDIAG diag38: rejected, default OFF
int DiagSH2DynarecDiag31OverAccesses = 0; // PERFDIAG diag31 (perf log)
int DiagSH2DynarecDiag31KickClamped = 0; // PERFDIAG diag31 (perf log)
int DiagSH2DynarecDiag31Vdp2EventWrites = 0; // PERFDIAG diag31 (perf log)
int DiagSH2DynarecDiag31MaxOvershoot = 0; // PERFDIAG diag31 (perf log)
void SS_SetDiagSH2DynarecVdp2EventOrder(bool enabled) { diag31Vdp2EventOrder.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag31
// PERFDIAG diag32: diag31 event-order fix fired on device (d31vdp2=766)
// but TO's window stayed garbled. Audit of the remaining candidates:
// SCU DMA is unused in this scene (d16scustart=0, d16v1scu=0 in the
// diag31 log), and the VDP2 render queue (WWQ) is strictly FIFO with
// each push publishing writeIdx immediately, so queue reordering cannot
// occur. What remains is master lead: generated code writes direct-mapped
// WorkRAM with no bus glue and no peer catch-up, so within a 512-cycle
// master slice the slave (catch-up Steps and its own slice) reads RAM
// state from up to 512 cycles in its guest future, and VDP2 writes from
// the two CPUs can land in guest-time-inverted order. Master Interp
// (instruction-granularity interleaving) masks both. diag32 caps the
// master slice at 64 (slave stays 512; toggle default ON, OFF returns
// to the diag31 fast-mode bundle for A/B) and counts VDP2 writes per
// CPU plus guest-time inversions between them, so the log shows whether
// the window path is slave-written / inverted and whether the cap
// removes the inversions. d32lead = applied master slack.
static std::atomic<bool> diag32MasterLead64{false}; // PERFDIAG diag35: lead-64 rejected on device, back to fast-mode 512 default // PERFDIAG diag32
void SS_SetDiagSH2DynarecMasterLead64(bool enabled) { diag32MasterLead64.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag32
int DiagSH2DynarecDiag32Vdp2Writes[2] = {0, 0}; // PERFDIAG diag32 (perf log)
int DiagSH2DynarecDiag32Inversions = 0; // PERFDIAG diag32 (perf log)
int DiagSH2DynarecDiag32MaxInversion = 0; // PERFDIAG diag32 (perf log)
static int32 diag32LastVdp2WriteTS[2] = {-1, -1}; // PERFDIAG diag32
extern "C" int diag30_idle_skip_off; // PERFDIAG diag30 (sh2_dynarec.c; setter below, after diag27NeedHardFlush)
extern "C" int diag36_strict_ram_sync; // PERFDIAG diag36 (sh2_dynarec.c)
extern "C" int diag74_strict_cap; // diag74 (sh2_dynarec.c)
extern "C" int diag36_semantics_guard; // PERFDIAG diag36 (sh2_dynarec.c)
int DiagSH2DynarecDiag28Vdp2BoundarySteps = 0; // PERFDIAG diag28 (perf log)
void SS_SetDiagSH2DynarecVdp2Boundary(bool enabled) { diag28Vdp2Boundary.store(enabled, std::memory_order_relaxed); } // PERFDIAG diag28
extern "C" int diag26_memwait; // PERFDIAG diag26 (sh2_dynarec.c; arm64 only, setters below are inert elsewhere via the value function)
extern "C" int diag49_cachefix_drops; // diag49 (sh2_dynarec.c; arm64 only)
extern "C" int diag49_cachefix_flags(void); // diag49 (sh2_dynarec.c; arm64 only)
// PERFDIAG diag27: a MemWait change needs a hard flush, not the usual
// invalidate: get_addr/clean_blocks restore dirty blocks verbatim when the
// source is unmodified, so diag26's invalidate kept running blocks with the
// old baked-in charge (MemWait off still behaved as +2 on device, and the
// mixed charge state brought the TO display bug back). The flush runs at
// the next DiagSH2DynarecEnsureInit (frame boundary, menu is paused).
static bool diag27NeedHardFlush = false; // PERFDIAG diag27
int DiagSH2DynarecDiag27MemWaitChanges = 0; // PERFDIAG diag27 (perf log)
extern "C" int diag27_flush_count; // PERFDIAG diag27 (sh2_dynarec.c)
extern "C" void diag27_flush_blocks(void); // PERFDIAG diag27 (sh2_dynarec.c)
int DiagSH2DynarecDiag27FlushCount(void) // PERFDIAG diag27 (perf log)
{
#if defined(__aarch64__)
 return diag27_flush_count;
#else
 return 0;
#endif
}
static void Diag26ApplyMemWait(void) // PERFDIAG diag26
{
 const int v = diag33MemWait8.load(std::memory_order_relaxed) ? 8 : diag26MemWait4.load(std::memory_order_relaxed) ? 4 : diag26MemWait2.load(std::memory_order_relaxed) ? 2 : diag48MemWait1.load(std::memory_order_relaxed) ? 1 : 0; // diag48
#if defined(__aarch64__)
 if(diag26_memwait != v)
 {
  diag26_memwait = v;
  DiagSH2DynarecDiag27MemWaitChanges++; // PERFDIAG diag27
  if(diagSH2DynarecInitDone)
   diag27NeedHardFlush = true; // PERFDIAG diag27: compiled blocks carry the old charge and dirty-block restore would keep them
 }
#endif
}
void SS_SetDiagSH2DynarecMemWait1(bool enabled) { diag48MemWait1.store(enabled, std::memory_order_relaxed); Diag26ApplyMemWait(); } // diag48
void SS_SetDiagSH2DynarecMemWait2(bool enabled) { diag26MemWait2.store(enabled, std::memory_order_relaxed); Diag26ApplyMemWait(); } // PERFDIAG diag26
void SS_SetDiagSH2DynarecMemWait4(bool enabled) { diag26MemWait4.store(enabled, std::memory_order_relaxed); Diag26ApplyMemWait(); } // PERFDIAG diag26
void SS_SetDiagSH2DynarecMemWait8(bool enabled) { diag33MemWait8.store(enabled, std::memory_order_relaxed); Diag26ApplyMemWait(); } // PERFDIAG diag33
int DiagSH2DynarecMemWaitValue(void) { return diag33MemWait8.load(std::memory_order_relaxed) ? 8 : diag26MemWait4.load(std::memory_order_relaxed) ? 4 : diag26MemWait2.load(std::memory_order_relaxed) ? 2 : diag48MemWait1.load(std::memory_order_relaxed) ? 1 : 0; } // PERFDIAG diag26/33 (perf log)
int Diag49CacheFixFlags(void) // diag49 (perf log): 1=Astal MASKVAR, 2=slave icache, 0=off
{
#if defined(__aarch64__)
 return diag49_cachefix_flags();
#else
 return 0;
#endif
}
int Diag49CacheFixDrops(void) // diag49 (perf log): slave mask-variable stores dropped so far
{
#if defined(__aarch64__)
 return diag49_cachefix_drops;
#else
 return 0;
#endif
}

// diag50: No Const Prop probe. PC-relative pool loads folded to
// compile-time constants are baked into blocks, so toggling needs the
// diag27 hard flush (dirty-block restore would keep folded blocks).
extern "C" int diag50_no_const_prop; // diag50 (sh2_dynarec.c; arm64 only)
void SS_SetDiagSH2DynarecNoConstProp(bool enabled) // diag50
{
#if defined(__aarch64__)
 if(diag50_no_const_prop != (enabled ? 1 : 0))
 {
  diag50_no_const_prop = enabled ? 1 : 0;
  if(diagSH2DynarecInitDone)
   diag27NeedHardFlush = true; // flush at next frame boundary (menu paused)
 }
#else
 (void)enabled;
#endif
}
int Diag50NoConstPropValue(void) // diag50 (perf log)
{
#if defined(__aarch64__)
 return diag50_no_const_prop;
#else
 return 0;
#endif
}
// diag51: DMA sync probe (movie mosaic; cachefix/TinySlice/NoConstProp/
// MemWait/IntYield/IdleSkipOff/SemanticsGuard all rejected on device,
// only Master Interp fixes it, mosaic aligns periodically). SCU DMA
// start already catches the lagging CPU up unconditionally (diag16,
// CheckDMAStart in scu.inc) and stays that way in both toggle states,
// so diag50 behaviour is the OFF baseline. ON adds: (1) catch-up before
// each SH2 DMA event transfer (SH_DMA_EventHandler below; the diag20-era
// removal left SH2 DMA reading buffers in host order while the other CPU
// could be a slice behind in guest time), and (2) catch-up at SCU DMA
// end before the completion interrupt (SCU_DoDMAEnd in scu.inc).
// DiagSH2DynarecCatchUpOther carries the recursion guard and the
// executing-CPU skip, so nested/event contexts are safe.
static std::atomic<bool> diag51DmaSync{false}; // diag51 probe rejected on device (no change); diag52: default OFF
void SS_SetDiagSH2DynarecDmaSync(bool enabled) { diag51DmaSync.store(enabled, std::memory_order_relaxed); } // diag51
int Diag51DmaSyncValue(void) { return diag51DmaSync.load(std::memory_order_relaxed) ? 1 : 0; } // diag51 (perf log)
int Diag51Vdp2BoundaryValue(void) { return diag28Vdp2Boundary.load(std::memory_order_relaxed) ? 1 : 0; } // diag51 (perf log)
int Diag51DmaSyncCatchUps = 0; // diag51 (perf log): DMA-sync catch-up calls that advanced the lagging CPU
// diag51: per-CPU guest-visible cache counters (sh7095.inc increments;
// diag30 aggregates stay). [0]=master, [1]=slave.
long long Diag51CcrWrites[2] = {0, 0}; // diag51
long long Diag51CacheAddrReads[2] = {0, 0}; // diag51
long long Diag51CacheAddrWrites[2] = {0, 0}; // diag51
long long Diag51CacheDataReads[2] = {0, 0}; // diag51
long long Diag51CacheDataWrites[2] = {0, 0}; // diag51
long long Diag51CacheAssocPurges[2] = {0, 0}; // diag51
// diag52: interval-reset behaviour counters (see ss.h). Hooks: vdp2.cpp
// (VRAM), vdp1.cpp (VRAM/FB), scu.inc (SCU DMA starts, interrupt
// assertions, vector fetches), sh7095.inc (SH2 DMA starts, FRT/WDT
// reads), cdb.cpp (CD FIFO/HIRQ reads).
unsigned Diag52Vdp2VramHash = 2166136261U; // diag52
long long Diag52Vdp2VramWrites = 0; // diag52
long long Diag52Vdp2VramBytes = 0; // diag52
unsigned Diag52Vdp1Hash = 2166136261U; // diag52
long long Diag52Vdp1Writes = 0; // diag52
long long Diag52Vdp1Bytes = 0; // diag52
unsigned Diag52ScuDmaHash = 2166136261U; // diag52
long long Diag52ScuDmaStarts = 0; // diag52
long long Diag52ScuDmaBytes = 0; // diag52
unsigned Diag52ShDmaHash[2] = {2166136261U, 2166136261U}; // diag52
long long Diag52ShDmaStarts[2] = {0, 0}; // diag52
long long Diag52ShDmaBytes[2] = {0, 0}; // diag52
long long Diag52IntAssert[32] = {}; // diag52
long long Diag52IntFetch[2] = {0, 0}; // diag52
long long Diag52FrtReads[2] = {0, 0}; // diag52
long long Diag52WdtReads[2] = {0, 0}; // diag52
unsigned Diag52CdHash = 2166136261U; // diag52
long long Diag52CdReads = 0; // diag52
long long Diag52CdBytes = 0; // diag52
long long Diag52CdHirqReads = 0; // diag52
void Diag52ResetInterval(void) // diag52
{
 Diag52Vdp2VramHash = 2166136261U; Diag52Vdp2VramWrites = 0; Diag52Vdp2VramBytes = 0;
 Diag52Vdp1Hash = 2166136261U; Diag52Vdp1Writes = 0; Diag52Vdp1Bytes = 0;
 Diag52ScuDmaHash = 2166136261U; Diag52ScuDmaStarts = 0; Diag52ScuDmaBytes = 0;
 for(int i = 0; i < 2; i++)
 {
  Diag52ShDmaHash[i] = 2166136261U; Diag52ShDmaStarts[i] = 0; Diag52ShDmaBytes[i] = 0;
  Diag52IntFetch[i] = 0; Diag52FrtReads[i] = 0; Diag52WdtReads[i] = 0;
 }
 for(int i = 0; i < 32; i++)
  Diag52IntAssert[i] = 0;
 Diag52CdHash = 2166136261U; Diag52CdReads = 0; Diag52CdBytes = 0; Diag52CdHirqReads = 0;
}
// diag53: cumulative twins (see ss.h)
long long Diag53FrameCount = 0; // diag53
int Diag53StateMarkerPending = 0; // diag53
unsigned Diag53CumVdp2Hash = 2166136261U; long long Diag53CumVdp2Writes = 0; long long Diag53CumVdp2Bytes = 0; // diag53
unsigned Diag53CumVdp1Hash = 2166136261U; long long Diag53CumVdp1Writes = 0; long long Diag53CumVdp1Bytes = 0; // diag53
unsigned Diag53CumScuDmaHash = 2166136261U; long long Diag53CumScuDmaStarts = 0; long long Diag53CumScuDmaBytes = 0; // diag53
unsigned Diag53CumCdHash = 2166136261U; long long Diag53CumCdReads = 0; long long Diag53CumCdBytes = 0; // diag53
long long Diag53CumIntFetch[2] = {0, 0}; // diag53
long long Diag53CumFrtReads[2] = {0, 0}; long long Diag53CumWdtReads[2] = {0, 0}; // diag53
long long Diag54Rd[2][6] = {}; // diag54
long long Diag54CumVBAssert[2] = {0, 0}; // diag54
int Diag54MasterSRMask(void) { return (CPU[0].SR >> 4) & 0xF; } // diag54
long long Diag55FrtDeltaSum = 0; unsigned Diag55FrtLast = 0; long long Diag55FrtValReads = 0; // diag55
static int Diag55FrtHaveLast = 0; // diag55
void Diag55NoteMasterFrc(unsigned frc) // diag55
{
 if(Diag55FrtHaveLast)
  Diag55FrtDeltaSum += (frc - Diag55FrtLast) & 0xFFFF;
 Diag55FrtLast = frc; Diag55FrtHaveLast = 1; Diag55FrtValReads++;
}
struct Diag55HistEntry { unsigned addr; long long count; }; // diag55
static Diag55HistEntry Diag55Hist[2][256]; // diag55: [0]=master slice-start PC, [1]=master PC at CD FIFO read
static void Diag55HistAdd(int which, unsigned addr) // diag55
{
 Diag55HistEntry* h = Diag55Hist[which];
 for(int i = 0; i < 256; i++)
 {
  if(h[i].count && h[i].addr == addr) { h[i].count++; return; }
  if(!h[i].count) { h[i].addr = addr; h[i].count = 1; return; }
 }
}
void Diag55SampleMasterPC(unsigned pc) { Diag55HistAdd(0, pc); } // diag55
extern "C" uint32 master_pc; // diag56: dynarec virtual PC (sh2_dynarec.c); CPU[0].PC is only synced at slice end, so mid-slice it still holds the slice-start PC + 4
int Diag56DynarecExecCPU = -1; // diag56: which CPU is inside DynarecRunSlice (-1 = none)
void Diag55NoteCdRead(void) // diag55; diag56: mid-slice CPU[0].PC is stale (slice-start + 4), the live virtual PC is master_pc
{
 Diag55HistAdd(1, Diag56DynarecExecCPU == 0 ? master_pc : CPU[0].PC - 4);
}
void Diag55FormatHist(char* buf, unsigned bufsize, int which) // diag55
{
 Diag55HistEntry top[8] = {};
 for(int i = 0; i < 256; i++)
 {
  Diag55HistEntry e = Diag55Hist[which][i];
  if(!e.count) continue;
  for(int j = 0; j < 8; j++)
   if(e.count > top[j].count) { Diag55HistEntry t = top[j]; top[j] = e; e = t; }
 }
 unsigned pos = 0;
 if(bufsize) buf[0] = 0;
 for(int j = 0; j < 8 && top[j].count; j++)
 {
  int n = snprintf(buf + pos, bufsize - pos, "%s%08x:%lld", j ? "," : "", top[j].addr, top[j].count);
  if(n < 0 || (unsigned)n >= bufsize - pos) break;
  pos += (unsigned)n;
 }
 if(!pos && bufsize > 1) { buf[0] = '-'; buf[1] = 0; }
}
void Diag56FormatDump(char* buf, unsigned bufsize) // diag56: instruction areas around the CD-read loop (060ef99x), the wait loop (060032d8/de) and the mint=1-only PCs (060e778a, 0600b0c2); 16-bit BE words from High WorkRAM
{
 static const struct { uint32 start, end; } ranges[] = {
  {0x060ef980, 0x060ef9c0}, {0x06003200, 0x06003300}, {0x06003900, 0x06003a00}, {0x06003370, 0x060033a0}, // diag62: flag writer areas + diag57 pool
  {0x060e7760, 0x060e77c0}, {0x0600b090, 0x0600b0e0},
 };
 unsigned pos = 0;
 if(bufsize) buf[0] = 0;
 for(auto &r : ranges)
 {
  int n = snprintf(buf + pos, bufsize - pos, "%s%08x:", pos ? " " : "", r.start);
  if(n < 0 || (unsigned)n >= bufsize - pos) return;
  pos += (unsigned)n;
  for(uint32 a = r.start; a < r.end; a += 2)
  {
   n = snprintf(buf + pos, bufsize - pos, " %04x", ne16_rbo_be<uint16>(WorkRAMH, a & 0xFFFFE));
   if(n < 0 || (unsigned)n >= bufsize - pos) return;
   pos += (unsigned)n;
  }
 }
}

// diag57: flag watch (see ss.h). The flag address comes from the literal
// pool word at 0600337c; until it points into WorkRAM the watch stays
// unresolved. Writes are hooked in the bus WorkRAM paths below
// (Diag57NoteBusWrite), which both the interpreter and the dynarec store
// stub (MappedMemoryWrite*Nocache) pass through; page protection
// (diag57_protect in sh2_dynarec.c) forces direct-mapped dynarec stores
// on the flag page onto that path. DMA writes bypass the hook; the
// per-frame sample still catches their value transitions.
unsigned Diag57FlagAddr = 0; // diag57
unsigned Diag57FlagVal = 0; // diag57
long long Diag57FlagTrans = 0; // diag57
long long Diag57FlagWrites = 0; // diag57
static int Diag57HaveSample = 0; // diag57
struct Diag57WriteEntry { int cpu; unsigned pc; unsigned val; long long count; }; // diag57
static Diag57WriteEntry Diag57Writes[128]; // diag57
// diag62: gate identification for flag 0600b464 writers.
// - PR (return address) + SR.I at each flag write, per written value
// - master SCU interrupt vector fetch histogram
// - master PC arrivals in writer areas 06003200-06003300 / 06003900-06003a00
//   (slice-start PC in dynarec, exact PC in Step/Master Interp)
extern "C" int master_reg[22]; // diag62: fwd (sh2_dynarec.c)
struct Diag62Entry { unsigned key; unsigned val; long long count; };
static Diag62Entry Diag62PrHist[64];
static Diag62Entry Diag62ArrHist[128];
static long long Diag62VecFetch[256];
static long long Diag62SrI[2][16];
static long long Diag62Arr[2];
static void Diag62HistAdd(Diag62Entry* h, int n, unsigned key, unsigned val)
{
 for(int i = 0; i < n; i++)
 {
  if(h[i].count && h[i].key == key && h[i].val == val) { h[i].count++; return; }
  if(!h[i].count) { h[i].key = key; h[i].val = val; h[i].count = 1; return; }
 }
}
void Diag62NoteVectorFetch(unsigned vec) { Diag62VecFetch[vec & 0xFF]++; } // diag62
void Diag62NoteMasterPC(unsigned pc) // diag62
{
 pc &= 0x0FFFFFFF;
 if(pc >= 0x06003200 && pc < 0x06003300) { Diag62Arr[0]++; Diag62HistAdd(Diag62ArrHist, 128, pc, 0); }
 else if(pc >= 0x06003900 && pc < 0x06003a00) { Diag62Arr[1]++; Diag62HistAdd(Diag62ArrHist, 128, pc, 1); }
}
static void Diag62FormatTop(char* buf, unsigned bufsize, unsigned* pos, Diag62Entry* h, int n, int topn, const char* tag)
{
 Diag62Entry top[16] = {};
 for(int i = 0; i < n; i++)
 {
  if(!h[i].count) continue;
  Diag62Entry e = h[i];
  for(int j = 0; j < topn; j++)
   if(e.count > top[j].count) { Diag62Entry t = top[j]; top[j] = e; e = t; }
 }
 int m = snprintf(buf + *pos, bufsize - *pos, " %s=", tag);
 if(m < 0 || (unsigned)m >= bufsize - *pos) return;
 *pos += (unsigned)m;
 int wrote = 0;
 for(int j = 0; j < topn && top[j].count; j++)
 {
  m = snprintf(buf + *pos, bufsize - *pos, "%s%x:%08x:%lld", wrote ? "," : "", top[j].val, top[j].key, top[j].count);
  if(m < 0 || (unsigned)m >= bufsize - *pos) return;
  *pos += (unsigned)m; wrote = 1;
 }
 if(!wrote && *pos + 1 < bufsize) { buf[(*pos)++] = '-'; buf[*pos] = 0; }
}
void Diag62FormatGate(char* buf, unsigned bufsize) // diag62
{
 unsigned pos = 0;
 if(bufsize) buf[0] = 0;
 int m = snprintf(buf, bufsize, "arr=%lld/%lld sri0=", Diag62Arr[0], Diag62Arr[1]);
 if(m < 0 || (unsigned)m >= bufsize) return;
 pos = (unsigned)m;
 for(int v = 0; v < 2; v++)
 {
  int wrote = 0;
  for(int i = 0; i < 16; i++) if(Diag62SrI[v][i])
  {
   m = snprintf(buf + pos, bufsize - pos, "%s%d:%lld", wrote ? "," : "", i, Diag62SrI[v][i]);
   if(m < 0 || (unsigned)m >= bufsize - pos) return;
   pos += (unsigned)m; wrote = 1;
  }
  if(!wrote && pos + 1 < bufsize) { buf[pos++] = '-'; buf[pos] = 0; }
  if(v == 0)
  {
   m = snprintf(buf + pos, bufsize - pos, " sri1=");
   if(m < 0 || (unsigned)m >= bufsize - pos) return;
   pos += (unsigned)m;
  }
 }
 // vector fetch top6
 {
  Diag62Entry vh[256] = {};
  for(int i = 0; i < 256; i++) if(Diag62VecFetch[i]) { vh[i].key = (unsigned)i; vh[i].val = 0; vh[i].count = Diag62VecFetch[i]; }
  Diag62FormatTop(buf, bufsize, &pos, vh, 256, 6, "vec");
 }
 Diag62FormatTop(buf, bufsize, &pos, Diag62PrHist, 64, 8, "pr");
 Diag62FormatTop(buf, bufsize, &pos, Diag62ArrHist, 128, 8, "arrpc");
}
static void Diag62Reset(void)
{
 memset(Diag62PrHist, 0, sizeof(Diag62PrHist));
 memset(Diag62ArrHist, 0, sizeof(Diag62ArrHist));
 memset(Diag62VecFetch, 0, sizeof(Diag62VecFetch));
 memset(Diag62SrI, 0, sizeof(Diag62SrI));
 Diag62Arr[0] = Diag62Arr[1] = 0;
}
extern "C" void diag57_set_watch(unsigned addr); // diag57: sh2_dynarec.c page protection
extern "C" uint32 slave_pc; // diag57: dynarec virtual PC (master_pc declared above)
extern int diag16ExecCPU; // diag57: fwd decl, definition below (diag16)
static unsigned Diag57ReadLongAt(unsigned a) // diag57: BE long from WorkRAMH/L, 0 outside
{
 a &= 0x0FFFFFFF;
 if(a >= 0x06000000 && a < 0x08000000)
  return ((unsigned)ne16_rbo_be<uint16>(WorkRAMH, a & 0xFFFFE) << 16) | ne16_rbo_be<uint16>(WorkRAMH, (a + 2) & 0xFFFFE);
 if(a >= 0x00200000 && a < 0x00300000)
  return ((unsigned)ne16_rbo_be<uint16>(WorkRAML, a & 0xFFFFE) << 16) | ne16_rbo_be<uint16>(WorkRAML, (a + 2) & 0xFFFFE);
 return 0;
}
static int Diag57AddrSane(unsigned a) // diag57
{
 a &= 0x0FFFFFFF;
 return (a >= 0x06000000 && a < 0x08000000) || (a >= 0x00200000 && a < 0x00300000);
}
void Diag57FrameSample(void) // diag57
{
 unsigned ptr = Diag57ReadLongAt(0x0600337c);
 if(!Diag57AddrSane(ptr)) return;
 if(ptr != Diag57FlagAddr)
 {
  Diag57FlagAddr = ptr;
  Diag57HaveSample = 0;
  diag57_set_watch(ptr & 0x0FFFFFFF);
 }
 unsigned v = Diag57ReadLongAt(ptr);
 if(Diag57HaveSample && v != Diag57FlagVal) Diag57FlagTrans++;
 Diag57FlagVal = v;
 Diag57HaveSample = 1;
}
void Diag57NoteBusWrite(unsigned addr, unsigned size) // diag57: called after the write lands
{
 if(!Diag57FlagAddr) return;
 unsigned a = addr & 0x0FFFFFFF, f = Diag57FlagAddr & 0x0FFFFFFF;
 // Normalise WorkRAM mirrors so cache-through/cached aliases match.
 if(a >= 0x06000000 && a < 0x08000000) a = 0x06000000 | (a & 0xFFFFF);
 if(f >= 0x06000000 && f < 0x08000000) f = 0x06000000 | (f & 0xFFFFF);
 if(a + size <= f || a >= f + 4) return;
 Diag57FlagWrites++;
 unsigned v = Diag57ReadLongAt(Diag57FlagAddr);
 Diag67NoteFlagWrite(v); // diag67: flag 0/1 write phase vs VBIN
 { // diag62: caller (PR) + interrupt mask level at flag write (master only expected)
  unsigned pr = (Diag56DynarecExecCPU == 0) ? (unsigned)master_reg[21] : (unsigned)CPU[0].PR;
  unsigned sr = (Diag56DynarecExecCPU == 0) ? (unsigned)master_reg[16] : (unsigned)CPU[0].SR;
  Diag62HistAdd(Diag62PrHist, 64, pr, v & 1);
  Diag62SrI[v & 1][(sr >> 4) & 0xF]++;
 }
 int cpu = Diag56DynarecExecCPU;
 unsigned pc;
 if(cpu >= 0)
  pc = cpu ? slave_pc : master_pc;
 else
 {
  cpu = diag16ExecCPU;
  pc = (cpu >= 0 && cpu < 2) ? CPU[cpu].PC - 4 : 0;
  if(cpu < 0 || cpu > 1) cpu = 2; // DMA/other
 }
 for(int i = 0; i < 128; i++)
 {
  Diag57WriteEntry& e = Diag57Writes[i];
  if(e.count && e.cpu == cpu && e.pc == pc && e.val == v) { e.count++; return; }
  if(!e.count) { e.cpu = cpu; e.pc = pc; e.val = v; e.count = 1; return; }
 }
}
void Diag57FormatWrites(char* buf, unsigned bufsize) // diag57
{
 Diag57WriteEntry top[8] = {};
 for(int i = 0; i < 128; i++)
 {
  Diag57WriteEntry e = Diag57Writes[i];
  if(!e.count) continue;
  for(int j = 0; j < 8; j++)
   if(e.count > top[j].count) { Diag57WriteEntry t = top[j]; top[j] = e; e = t; }
 }
 unsigned pos = 0;
 if(bufsize) buf[0] = 0;
 for(int j = 0; j < 8 && top[j].count; j++)
 {
  int n = snprintf(buf + pos, bufsize - pos, "%s%c:%08x:%x:%lld", j ? "," : "",
   top[j].cpu == 0 ? 'm' : top[j].cpu == 1 ? 's' : '?', top[j].pc, top[j].val, top[j].count);
  if(n < 0 || (unsigned)n >= bufsize - pos) break;
  pos += (unsigned)n;
 }
 if(!pos && bufsize > 1) { buf[0] = '-'; buf[1] = 0; }
}

// diag63: L0 SCU DMA timing aggregates (see ss.h). durfin = FinishTime -
// start (modelled DMA duration from Read/WriteOverhead accounting),
// durint = DoDMAEnd-entry mem_timestamp - start (interrupt assertion),
// lag = durint - durfin (delivery lateness; negative = forced finish),
// intv = start-to-start interval, gap = start - previous FinishTime
// (idle/CPU-side time between DMAs). bsub = bytes/sub-transfer (direct
// or indirect table entry), bstart = bytes/completed DMA start.
static void Diag67NotePhase(int series, int ts); // diag67: fwd
static void Diag67NoteDst(unsigned dst, unsigned bytes); // diag67: fwd
static long long Diag63Starts = 0, Diag63Ends = 0, Diag63OrphanEnds = 0; // diag63
static long long Diag63DirStarts = 0, Diag63IndStarts = 0; // diag63
static long long Diag63Subs = 0, Diag63DirSubs = 0, Diag63IndSubs = 0; // diag63
static long long Diag63Bytes = 0, Diag63DirBytes = 0, Diag63IndBytes = 0; // diag63
static long long Diag63DurFinSum = 0, Diag63DurFinMax = 0; // diag63
static long long Diag63DurIntSum = 0, Diag63DurIntMax = 0; // diag63
static long long Diag63LagSum = 0, Diag63LagMin = 0, Diag63LagMax = 0; // diag63
static long long Diag63IntvSum = 0, Diag63IntvCnt = 0, Diag63IntvMax = 0; // diag63
static long long Diag63GapSum = 0, Diag63GapCnt = 0; // diag63
static long long Diag63BytesPerStartSum = 0, Diag63BytesPerStartMax = 0; // diag63
static int Diag63HavePending = 0, Diag63PendingStart = 0; // diag63
static long long Diag63PendingBytes = 0, Diag63PreBytes = 0; // diag63: Pre = first indirect table counted before start commit
static int Diag63HavePrevStart = 0, Diag63PrevStart = 0; // diag63
static int Diag63HavePrevFinish = 0, Diag63PrevFinish = 0; // diag63
void Diag63AdjustTS(int delta) // diag63: per-frame timestamp rebase
{
 if(Diag63HavePending) Diag63PendingStart += delta;
 if(Diag63HavePrevStart) Diag63PrevStart += delta;
 if(Diag63HavePrevFinish) Diag63PrevFinish += delta;
}
void Diag63NoteL0SubTransfer(unsigned bytes, int indirect_table, unsigned dst) // diag63 // diag67: +dst
{
 Diag67NoteDst(dst, bytes); // diag67: dst 64KB band x frame parity
 Diag63Subs++; Diag63Bytes += bytes;
 if(indirect_table) { Diag63IndSubs++; Diag63IndBytes += bytes; }
 else { Diag63DirSubs++; Diag63DirBytes += bytes; }
 if(Diag63HavePending) Diag63PendingBytes += bytes;
 else Diag63PreBytes += bytes; // diag63: adopted by Diag63NoteL0Start
}
void Diag63NoteL0Start(int start_ts, int indirect) // diag63
{
 Diag67NotePhase(0, start_ts); // diag67: L0 DMA start phase vs VBIN
 Diag63Starts++;
 if(indirect) Diag63IndStarts++; else Diag63DirStarts++;
 if(Diag63HavePrevStart)
 {
  long long intv = (long long)start_ts - Diag63PrevStart;
  Diag63IntvSum += intv; Diag63IntvCnt++;
  if(intv > Diag63IntvMax) Diag63IntvMax = intv;
 }
 if(Diag63HavePrevFinish)
 {
  Diag63GapSum += (long long)start_ts - Diag63PrevFinish;
  Diag63GapCnt++;
 }
 Diag63PrevStart = start_ts; Diag63HavePrevStart = 1;
 Diag63PendingStart = start_ts; Diag63HavePending = 1;
 Diag63PendingBytes = Diag63PreBytes; Diag63PreBytes = 0;
}
void Diag63NoteL0End(int int_ts, int finish_ts) // diag63
{
 Diag63Ends++;
 Diag63PrevFinish = finish_ts; Diag63HavePrevFinish = 1;
 if(!Diag63HavePending) { Diag63OrphanEnds++; return; } // diag63: active in loaded state
 long long durfin = (long long)finish_ts - Diag63PendingStart;
 long long durint = (long long)int_ts - Diag63PendingStart;
 long long lag = durint - durfin;
 Diag63DurFinSum += durfin; if(durfin > Diag63DurFinMax) Diag63DurFinMax = durfin;
 Diag63DurIntSum += durint; if(durint > Diag63DurIntMax) Diag63DurIntMax = durint;
 if(Diag63Ends - Diag63OrphanEnds == 1) { Diag63LagMin = lag; Diag63LagMax = lag; }
 else { if(lag < Diag63LagMin) Diag63LagMin = lag; if(lag > Diag63LagMax) Diag63LagMax = lag; }
 Diag63LagSum += lag;
 Diag63BytesPerStartSum += Diag63PendingBytes;
 if(Diag63PendingBytes > Diag63BytesPerStartMax) Diag63BytesPerStartMax = Diag63PendingBytes;
 Diag63HavePending = 0; Diag63PendingBytes = 0;
}
static void Diag63Reset(void) // diag63
{
 Diag63Starts = Diag63Ends = Diag63OrphanEnds = 0;
 Diag63DirStarts = Diag63IndStarts = 0;
 Diag63Subs = Diag63DirSubs = Diag63IndSubs = 0;
 Diag63Bytes = Diag63DirBytes = Diag63IndBytes = 0;
 Diag63DurFinSum = Diag63DurFinMax = Diag63DurIntSum = Diag63DurIntMax = 0;
 Diag63LagSum = Diag63LagMin = Diag63LagMax = 0;
 Diag63IntvSum = Diag63IntvCnt = Diag63IntvMax = 0;
 Diag63GapSum = Diag63GapCnt = 0;
 Diag63BytesPerStartSum = Diag63BytesPerStartMax = 0;
 Diag63HavePending = Diag63HavePrevStart = Diag63HavePrevFinish = 0;
 Diag63PendingBytes = Diag63PreBytes = 0;
}
void Diag63Format(char* buf, unsigned bufsize) // diag63: avg/sum/max triples, cycles unless bytes
{
 long long done = Diag63Ends - Diag63OrphanEnds;
 auto avg = [](long long sum, long long n) { return n ? (double)sum / (double)n : 0.0; };
 snprintf(buf, bufsize,
  "n=%lld/%lld orph=%lld sub=%lld bytes=%lld bsub=%.1f bstart=%.1f/%lld durfin=%.1f/%lld/%lld durint=%.1f/%lld/%lld lag=%.1f/%lld/%lld intv=%.1f/%lld/%lld/%lld gap=%.1f/%lld/%lld dir=%lld/%lld/%lld ind=%lld/%lld/%lld",
  Diag63Starts, Diag63Ends, Diag63OrphanEnds, Diag63Subs, Diag63Bytes,
  avg(Diag63Bytes, Diag63Subs), avg(Diag63BytesPerStartSum, done), Diag63BytesPerStartMax,
  avg(Diag63DurFinSum, done), Diag63DurFinSum, Diag63DurFinMax,
  avg(Diag63DurIntSum, done), Diag63DurIntSum, Diag63DurIntMax,
  avg(Diag63LagSum, done), Diag63LagMin, Diag63LagMax,
  avg(Diag63IntvSum, Diag63IntvCnt), Diag63IntvSum, Diag63IntvCnt, Diag63IntvMax,
  avg(Diag63GapSum, Diag63GapCnt), Diag63GapSum, Diag63GapCnt,
  Diag63DirStarts, Diag63DirSubs, Diag63DirBytes,
  Diag63IndStarts, Diag63IndSubs, Diag63IndBytes);
}

// diag67: VBlank-phase histograms (see ss.h). Series: 0=L0 DMA start,
// 1=flag write 0, 2=flag write 1 (other values counted in uo denominator
// only via flag-other). Bins are phase*16/period with period measured
// from successive VBIN edges (fallback 477000 until two edges seen);
// phase<0 / >=period clamp to edge bins and bump under/over.
static int Diag67HaveVbin = 0, Diag67LastVbinTs = 0; // diag67
static long long Diag67VbCount = 0, Diag67Period = 0; // diag67
static long long Diag67Bins[3][16]; // diag67
static long long Diag67PhaseSum[3], Diag67PhaseCnt[3]; // diag67
static long long Diag67Under = 0, Diag67Over = 0, Diag67FlagOther = 0; // diag67
struct Diag67BufEntry { unsigned val; long long count; }; // diag67
static Diag67BufEntry Diag67BufHist[32]; // diag67: 06011bdc long at VBIN
static long long Diag67BufPar[2][2]; // diag67: [frame parity][value parity]
struct Diag67DstEntry { unsigned band; long long count; long long bytes; }; // diag67
static Diag67DstEntry Diag67DstHist[2][48]; // diag67: [frame parity] dst>>16
static void Diag67NotePhase(int series, int ts) // diag67
{
 if(!Diag67HaveVbin) return;
 long long period = Diag67Period > 0 ? Diag67Period : 477000;
 long long phase = (long long)ts - Diag67LastVbinTs;
 if(phase < 0) { Diag67Under++; phase = 0; }
 if(phase >= period) { Diag67Over++; phase = period - 1; }
 Diag67Bins[series][(int)(phase * 16 / period)]++;
 Diag67PhaseSum[series] += phase; Diag67PhaseCnt[series]++;
}
void Diag67NoteVbin(int ts) // diag67
{
 if(Diag67HaveVbin)
 {
  long long per = (long long)ts - Diag67LastVbinTs;
  if(per > 100000 && per < 1000000) Diag67Period = per;
 }
 Diag67LastVbinTs = ts; Diag67HaveVbin = 1;
 unsigned buf = Diag57ReadLongAt(0x06011bdc); // diag67: buffer number (literal pool in 060039xx handler)
 Diag67BufPar[Diag67VbCount & 1][buf & 1]++;
 for(int i = 0; i < 32; i++)
 {
  if(Diag67BufHist[i].count && Diag67BufHist[i].val == buf) { Diag67BufHist[i].count++; break; }
  if(!Diag67BufHist[i].count) { Diag67BufHist[i].val = buf; Diag67BufHist[i].count = 1; break; }
 }
 Diag67VbCount++;
}
void Diag67AdjustTS(int delta) // diag67
{
 if(Diag67HaveVbin) Diag67LastVbinTs += delta;
}
static void Diag67NoteFlagWrite(unsigned v) // diag67: from Diag57NoteBusWrite
{
 if(v == 0) Diag67NotePhase(1, SH7095_mem_timestamp);
 else if(v == 1) Diag67NotePhase(2, SH7095_mem_timestamp);
 else Diag67FlagOther++;
}
static void Diag67NoteDst(unsigned dst, unsigned bytes) // diag67: from Diag63NoteL0SubTransfer
{
 unsigned band = (dst & 0x07FFFFFF) >> 16;
 Diag67DstEntry* h = Diag67DstHist[Diag67VbCount & 1];
 for(int i = 0; i < 48; i++)
 {
  if(h[i].count && h[i].band == band) { h[i].count++; h[i].bytes += bytes; return; }
  if(!h[i].count) { h[i].band = band; h[i].count = 1; h[i].bytes = bytes; return; }
 }
}
static void Diag67Reset(void) // diag67
{
 Diag67HaveVbin = 0; Diag67VbCount = 0; Diag67Period = 0;
 memset(Diag67Bins, 0, sizeof(Diag67Bins));
 memset(Diag67PhaseSum, 0, sizeof(Diag67PhaseSum));
 memset(Diag67PhaseCnt, 0, sizeof(Diag67PhaseCnt));
 Diag67Under = Diag67Over = Diag67FlagOther = 0;
 memset(Diag67BufHist, 0, sizeof(Diag67BufHist));
 memset(Diag67BufPar, 0, sizeof(Diag67BufPar));
 memset(Diag67DstHist, 0, sizeof(Diag67DstHist));
}
static void Diag67FmtSeries(char* buf, unsigned bufsize, unsigned* pos, const char* tag, int series) // diag67
{
 int n = snprintf(buf + *pos, bufsize - *pos, " %s=", tag);
 if(n < 0 || (unsigned)n >= bufsize - *pos) return;
 *pos += (unsigned)n;
 for(int i = 0; i < 16; i++)
 {
  n = snprintf(buf + *pos, bufsize - *pos, "%s%lld", i ? "," : "", Diag67Bins[series][i]);
  if(n < 0 || (unsigned)n >= bufsize - *pos) return;
  *pos += (unsigned)n;
 }
 n = snprintf(buf + *pos, bufsize - *pos, "/%.0f/%lld",
  Diag67PhaseCnt[series] ? (double)Diag67PhaseSum[series] / (double)Diag67PhaseCnt[series] : 0.0,
  Diag67PhaseCnt[series]);
 if(n > 0 && (unsigned)n < bufsize - *pos) *pos += (unsigned)n;
}
void Diag67Format(char* buf, unsigned bufsize) // diag67: bins16/meanPhase/count per series
{
 unsigned pos = 0;
 if(bufsize) buf[0] = 0;
 int n = snprintf(buf, bufsize, "per=%lld vb=%lld", Diag67Period, Diag67VbCount);
 if(n < 0 || (unsigned)n >= bufsize) return;
 pos = (unsigned)n;
 Diag67FmtSeries(buf, bufsize, &pos, "dma", 0);
 Diag67FmtSeries(buf, bufsize, &pos, "flag0", 1);
 Diag67FmtSeries(buf, bufsize, &pos, "flag1", 2);
 // buffer value top6
 Diag67BufEntry top[6] = {};
 for(int i = 0; i < 32; i++)
 {
  Diag67BufEntry e = Diag67BufHist[i];
  if(!e.count) continue;
  for(int j = 0; j < 6; j++)
   if(e.count > top[j].count) { Diag67BufEntry t = top[j]; top[j] = e; e = t; }
 }
 n = snprintf(buf + pos, bufsize - pos, " buf=");
 if(n < 0 || (unsigned)n >= bufsize - pos) return;
 pos += (unsigned)n;
 for(int j = 0; j < 6 && top[j].count; j++)
 {
  n = snprintf(buf + pos, bufsize - pos, "%s%08x:%lld", j ? "," : "", top[j].val, top[j].count);
  if(n < 0 || (unsigned)n >= bufsize - pos) return;
  pos += (unsigned)n;
 }
 if(!top[0].count) { n = snprintf(buf + pos, bufsize - pos, "-"); if(n > 0 && (unsigned)n < bufsize - pos) pos += (unsigned)n; }
 n = snprintf(buf + pos, bufsize - pos, " bufpar=%lld,%lld,%lld,%lld",
  Diag67BufPar[0][0], Diag67BufPar[0][1], Diag67BufPar[1][0], Diag67BufPar[1][1]);
 if(n < 0 || (unsigned)n >= bufsize - pos) return;
 pos += (unsigned)n;
 for(int par = 0; par < 2; par++)
 {
  Diag67DstEntry dtop[6] = {};
  for(int i = 0; i < 48; i++)
  {
   Diag67DstEntry e = Diag67DstHist[par][i];
   if(!e.count) continue;
   for(int j = 0; j < 6; j++)
    if(e.bytes > dtop[j].bytes) { Diag67DstEntry t = dtop[j]; dtop[j] = e; e = t; }
  }
  n = snprintf(buf + pos, bufsize - pos, " dst%c=", par ? 'O' : 'E');
  if(n < 0 || (unsigned)n >= bufsize - pos) return;
  pos += (unsigned)n;
  for(int j = 0; j < 6 && dtop[j].count; j++)
  {
   n = snprintf(buf + pos, bufsize - pos, "%s%03x:%lld/%lld", j ? "," : "", dtop[j].band, dtop[j].count, dtop[j].bytes);
   if(n < 0 || (unsigned)n >= bufsize - pos) return;
   pos += (unsigned)n;
  }
  if(!dtop[0].count) { n = snprintf(buf + pos, bufsize - pos, "-"); if(n > 0 && (unsigned)n < bufsize - pos) pos += (unsigned)n; }
 }
 snprintf(buf + pos, bufsize - pos, " uo=%lld/%lld fother=%lld", Diag67Under, Diag67Over, Diag67FlagOther);
}
void Diag64Reset(void); // diag64: defined with the timing-cache model below
void Diag68SyncFromCpu(void); // diag68: defined below
void Diag53ResetCumulative(void) // diag53
{
 Diag53FrameCount = 0;
 Diag53CumVdp2Hash = 2166136261U; Diag53CumVdp2Writes = 0; Diag53CumVdp2Bytes = 0;
 Diag53CumVdp1Hash = 2166136261U; Diag53CumVdp1Writes = 0; Diag53CumVdp1Bytes = 0;
 Diag53CumScuDmaHash = 2166136261U; Diag53CumScuDmaStarts = 0; Diag53CumScuDmaBytes = 0;
 Diag53CumCdHash = 2166136261U; Diag53CumCdReads = 0; Diag53CumCdBytes = 0;
 for(int i = 0; i < 2; i++) { Diag53CumIntFetch[i] = 0; Diag53CumFrtReads[i] = 0; Diag53CumWdtReads[i] = 0; }
 for(int i = 0; i < 2; i++) { Diag54CumVBAssert[i] = 0; for(int j = 0; j < 6; j++) Diag54Rd[i][j] = 0; } // diag54
 Diag55FrtDeltaSum = 0; Diag55FrtLast = 0; Diag55FrtValReads = 0; Diag55FrtHaveLast = 0; // diag55
 memset(Diag55Hist, 0, sizeof(Diag55Hist)); // diag55
 Diag57FlagTrans = 0; Diag57FlagWrites = 0; Diag57HaveSample = 0; memset(Diag57Writes, 0, sizeof(Diag57Writes)); // diag57
 Diag62Reset(); // diag62
 Diag63Reset(); // diag63
 Diag67Reset(); // diag67
 Diag64Reset(); // diag64: purge timing-cache tags + counters with the guest
 Diag58SpinYields = 0; Diag58CapSkips = 0; diag58MasterCycles = 0; diag58CapDebt = 0; diag58SpinCount = 0; // diag58
}
int DiagSH2DynarecDiag33Lead64Value(void) { return diag32MasterLead64.load(std::memory_order_relaxed) ? 1 : 0; } // PERFDIAG diag33 (perf log): explicit flag, d32lead alone was misread
void SS_SetDiagSH2DynarecIdleSkipOff(bool enabled) // PERFDIAG diag30
{
 diag30IdleSkipOff.store(enabled, std::memory_order_relaxed);
#if defined(__aarch64__)
 if(diag30_idle_skip_off != (enabled ? 1 : 0))
 {
  diag30_idle_skip_off = enabled ? 1 : 0;
  if(diagSH2DynarecInitDone)
   diag27NeedHardFlush = true; // PERFDIAG diag30: idle stubs are baked into compiled blocks
 }
#endif
}
void SS_SetDiagSH2DynarecStrictRamSync(bool enabled) // PERFDIAG diag36
{
 diag36StrictRamSync.store(enabled, std::memory_order_relaxed);
#if defined(__aarch64__)
 if(diag36_strict_ram_sync != (enabled ? 1 : 0))
 {
  diag36_strict_ram_sync = enabled ? 1 : 0;
  if(diagSH2DynarecInitDone)
   diag27NeedHardFlush = true; // PERFDIAG diag36: block length/callcap baked into compiled blocks
 }
#endif
}
void SS_SetDiagStrictCap(int cap) // diag75: 4/8/16/32/64/128/256/512/0(Off), default 128
{
 if(cap != 0 && cap != 4 && cap != 8 && cap != 16 && cap != 32 && cap != 64 && cap != 128 && cap != 256 && cap != 512) cap = 128;
 diag74StrictCap.store(cap, std::memory_order_relaxed);
#if defined(__aarch64__)
 if(diag74_strict_cap != cap)
 {
  diag74_strict_cap = cap;
  if(diagSH2DynarecInitDone)
   diag27NeedHardFlush = true; // diag74: block length baked into compiled blocks
 }
#endif
}
void SS_SetDiagSH2DynarecSemanticsGuard(bool enabled) // PERFDIAG diag36
{
 diag36SemanticsGuard.store(enabled, std::memory_order_relaxed);
#if defined(__aarch64__)
 if(diag36_semantics_guard != (enabled ? 1 : 0))
 {
  diag36_semantics_guard = enabled ? 1 : 0;
  if(diagSH2DynarecInitDone)
   diag27NeedHardFlush = true; // PERFDIAG diag36: guard cuts baked into compiled blocks
 }
#endif
}
int DiagSH2DynarecMasterSlackValue(void) // PERFDIAG diag18/19/20 (perf log)
{
 if(diag17TinySlice.load(std::memory_order_relaxed)) return 8;
 if(diag32MasterLead64.load(std::memory_order_relaxed)) return 64; // PERFDIAG diag32: master-lead cap overrides the wide fast-mode slices
 if(diag21Slice2048.load(std::memory_order_relaxed)) return 2048; // PERFDIAG diag21
 if(diag20Slice1024.load(std::memory_order_relaxed)) return 1024; // PERFDIAG diag20
 if(diag20Slice512.load(std::memory_order_relaxed)) return 512; // PERFDIAG diag20
 if(diag19MasterSlice96.load(std::memory_order_relaxed)) return 96;
 if(diag19MasterSlice48.load(std::memory_order_relaxed)) return 48;
 return 32; // PERFDIAG diag19: proven band-free value is now the default
}
int DiagSH2DynarecSlaveSlackValue(void) // PERFDIAG diag20 (perf log)
{
 if(diag17TinySlice.load(std::memory_order_relaxed)) return 8;
 if(diag21Slice2048.load(std::memory_order_relaxed)) return 2048; // PERFDIAG diag21: slave cap follows
 if(diag20Slice1024.load(std::memory_order_relaxed)) return 1024; // PERFDIAG diag20: slave cap follows, else it re-enters every 96 while catching up
 if(diag20Slice512.load(std::memory_order_relaxed)) return 512; // PERFDIAG diag20
 return DiagSH2DynarecSlack;
}
// PERFDIAG diag20: overshoot stats (consumed - granted budget) per CPU,
// for the perf log: max and count of slices overshooting by >32 cycles.
int DiagSH2DynarecDiag20MaxOvershoot[2] = {0, 0}; // PERFDIAG diag20 (perf log)
int DiagSH2DynarecDiag20Over32[2] = {0, 0}; // PERFDIAG diag20 (perf log)
int DiagSH2DynarecDiag19Purges = 0; // PERFDIAG diag19 (perf log)
int DiagSH2DynarecDiag19Slices = 0; // PERFDIAG diag19 (perf log)
int DiagSH2DynarecDiag19ResumeSkips = 0; // PERFDIAG diag19 (perf log)
template<unsigned which>
static sscpu_timestamp_t Diag18Slack(void) // PERFDIAG diag18
{
 if(diag17TinySlice.load(std::memory_order_relaxed)) return 8;
 return which == 0 ? (sscpu_timestamp_t)DiagSH2DynarecMasterSlackValue() : (sscpu_timestamp_t)DiagSH2DynarecSlaveSlackValue(); // PERFDIAG diag20
}

void SS_SetDiagSH2Dynarec(bool enabled) // PERFDIAG diag9
{
 if(enabled && diagSH2DynarecInitDone)
  diagSH2DynarecNeedInvalidate = true; // RAM may have changed while off
 DiagSH2Dynarec.store(enabled, std::memory_order_relaxed);
}

#if defined(__aarch64__)
// PERFDIAG diag9: mirror of the shim types in ss/dynarec/shim.h (the C
// dynarec and linkage_arm64.s link against these symbols).
struct DiagSH2DynarecSH2
{
 struct { uint8 vector; uint8 level; } interrupts[50];
 uint32 NumberOfInterrupts;
 uint8 DataArray[0x1000];
 uint8 isIdle;
 uint8 isSleeping;
};
struct DiagSH2DynarecYabsys
{
 uint32 DecilineStop;
 uint32 DecilineUsec;
 uint32 SH2CycleFrac;
 uint32 UsecFrac;
 int LineCount;
 int MaxLineCount;
 int VBlankLineCount;
 int IsSSH2Running;
 int emulatebios;
 int sh2_cache_enabled;
};
static DiagSH2DynarecSH2 diagSH2DynarecSH2[2]; // PERFDIAG diag9
static sscpu_timestamp_t diagSH2DynarecSliceStartTS = 0; // PERFDIAG diag9
static int32 diagSH2DynarecSliceBudget = 0; // PERFDIAG diag14: cycles granted to the running slice

extern "C" {
DiagSH2DynarecSH2* MSH2 = nullptr; // PERFDIAG diag9
DiagSH2DynarecSH2* SSH2 = nullptr; // PERFDIAG diag9
extern DiagSH2DynarecSH2* CurrentSH2; // PERFDIAG diag9 (defined in sh2_dynarec.c, maintained by linkage)
uint8* BiosRom = nullptr; // PERFDIAG diag9
uint8* LowWram = nullptr; // PERFDIAG diag9
uint8* HighWram = nullptr; // PERFDIAG diag9
uint8* Vdp1Ram = nullptr; // PERFDIAG diag9 (unused; shadow fills via DynarecGlueVramByte)
uint8* Vdp2Ram = nullptr; // PERFDIAG diag9 (unused; see above)
DiagSH2DynarecYabsys yabsys; // PERFDIAG diag9
void* cdip = nullptr; // diag49: points at diag49Cdip below once a disc is loaded (cachefix on)
/* diag49: Yabause per-game cachefix (Astal mask variable, Dark Savior /
   Dragon Force II slave icache) keys off cdip->itemnum, the disc product
   number. Mednafen reads the same string as sgid in LoadCD (header offset
   0x20, version suffix trimmed; DB_Lookup matches it with strcmp, so the
   format is identical). Exact match only, so no other title can trip it. */
static char diag49ItemNum[16 + 1] = { 0 };
static struct { const char* itemnum; } diag49Cdip = { diag49ItemNum };
extern int diag49_cachefix_drops; // diag49 (sh2_dynarec.c; arm64 only)
extern int diag49_cachefix_flags(void); // diag49 (sh2_dynarec.c; arm64 only)
extern void diag49_cachefix_reset(void); // diag49 (sh2_dynarec.c; arm64 only)
static void Diag49SetItemNum(const char* sgid) // diag49
{
 std::strncpy(diag49ItemNum, sgid ? sgid : "", sizeof(diag49ItemNum) - 1);
 diag49ItemNum[sizeof(diag49ItemNum) - 1] = 0;
 cdip = diag49ItemNum[0] ? (void*)&diag49Cdip : nullptr;
#if defined(__aarch64__)
 diag49_cachefix_reset(); // flags are cached in the dynarec; recompute for this disc
#endif
}
extern int sh2_dynarec_init_failed; // PERFDIAG diag9
extern int drc_bogus_count; // PERFDIAG diag10
extern int drc_ioyield_count; // PERFDIAG diag13
extern void diag29_int_yield(int slave); // PERFDIAG diag29 (sh2_dynarec.c)
extern int diag31_kick_taint[2]; // PERFDIAG diag31 (sh2_dynarec.c; set by emit_kick_yield)
extern uint32 drc_bogus_last_addr; // PERFDIAG diag10
void DynarecFrameTick(void); // PERFDIAG diag10
// PERFDIAG diag10: bogus-block blacklist + no-progress watchdog state.
// A blacklisted PC runs on the interpreter (one Step, then dynarec may
// resume past it); a watchdog trip invalidates everything and puts that
// CPU on the interpreter for a cooldown. Slow beats frozen/crashed.
static uint32 diagSH2DynarecBlacklist[2][16];
static unsigned diagSH2DynarecBlacklistPos[2];
static int diagSH2DynarecCooldownFrames[2];
static uint32 diagSH2DynarecWatchPC[2];
static unsigned diagSH2DynarecWatchRepeat[2];
extern int vram_shadow_any; // PERFDIAG diag9
extern int master_reg[22], slave_reg[22]; // PERFDIAG diag9 (linkage .bss)
extern int master_cc, slave_cc; // PERFDIAG diag9
extern uint32 master_pc, slave_pc; // PERFDIAG diag9
void sh2_dynarec_init(void); // PERFDIAG diag9
void invalidate_all_pages(void); // PERFDIAG diag9
void DynarecMapDataArrays(void); // PERFDIAG diag9
int DynarecRunSlice(int slave, uint32 cycles); // PERFDIAG diag9 (linkage_arm64.s)
void DynarecFRTExec(uint32 cycles); // PERFDIAG diag9
void SH2DynarecSetPC(DiagSH2DynarecSH2* context, uint32 value); // PERFDIAG diag9
void SH2DynarecWriteNotify(uint32 start, uint32 length); // PERFDIAG diag9
void SH2DynarecVramWrite(int r, uint32 addr, uint32 size); // PERFDIAG diag9

// PERFDIAG diag9: stubs for dynarec dependencies Mednafen handles itself.
void ScuMasterTookInterrupt(uint8, uint8) { } // queue stays empty; never called
void SH2TimersExec(DiagSH2DynarecSH2*, uint32) { } // FRT/WDT advance via Mednafen timestamp
void BiosHandleFunc(DiagSH2DynarecSH2*) { } // emulatebios=0; never called
void YabReleasePages(void*, uintptr_t) { }
void YabSetError(int, const char* string) { printf("dynarec: %s\n", string); }

uint8 DynarecGlueVramByte(int r, uint32 off) // PERFDIAG diag9
{
 return r ? VDP2::PeekVRAM(off) : VDP1::PeekVRAM(off);
}
} // extern "C"

bool DiagSH2DynarecActive(void) // PERFDIAG diag9
{
 return DiagSH2DynarecEnabled() && diagSH2DynarecInitDone && !sh2_dynarec_init_failed;
}

// PERFDIAG diag11: snapshot capture (see ss.h). SCU statics come from
// scu.inc, included above in this translation unit.
DiagSH2DynarecSnapshot DiagSH2DynarecSnap;
DiagSH2DynarecSnapshot DiagSH2DynarecWatchSnap;
int DiagSH2DynarecWatchSnapValid = 0;
int DiagSH2DynarecWatchCPU = -1; // PERFDIAG diag12: which CPU tripped the watchdog
int DiagSH2DynarecKickWrites = 0; // PERFDIAG diag11
int DiagSH2DynarecKickMerged = 0; // PERFDIAG diag11
static void DiagSH2DynarecCapture(DiagSH2DynarecSnapshot& s)
{
 for(unsigned c = 0; c < 2; c++)
 {
  s.pc[c] = CPU[c].PC - 4;
  s.epending[c] = CPU[c].EPending;
  s.sr[c] = CPU[c].SR;
  s.pipe_id[c] = CPU[c].Pipe_ID;
  s.irl[c] = CPU[c].IRL;
  s.standby[c] = CPU[c].Standby ? 1 : 0;
  s.sbycr[c] = CPU[c].SBYCR;
  s.active[c] = (CPU[c].timestamp != SS_EVENT_DISABLED_TS) ? 1 : 0;
  s.cooldown[c] = (uint8)std::min(255, diagSH2DynarecCooldownFrames[c]);
  s.ftcsr[c] = CPU[c].FRT.FTCSR;
  s.tier[c] = CPU[c].FRT.TIER;
  s.ccr[c] = CPU[c].CCR;
 }
 DiagSH2DynarecIOYields = drc_ioyield_count; // PERFDIAG diag13
 s.scu_iasserted = IAsserted;
 s.scu_ipending = IPending;
 s.scu_imask = IMask;
 s.scu_ilevel = ILevel;
}

// PERFDIAG diag11: generated code accesses WorkRAM directly, bypassing
// both CPUs' data caches, while interpreter Steps (interrupt handlers,
// fallback) read through the cache in DATA mode. A flag written by
// generated code can therefore read stale in an interrupt handler.
// Purging both caches' tags at slice exit keeps the two views coherent;
// data-array contents are left intact for direct-access reads.
static void DiagSH2DynarecPurgeCaches(void)
{
 for(unsigned c = 0; c < 2; c++)
  for(unsigned entry = 0; entry < 64; entry++)
   for(unsigned way = 0; way < 4; way++)
    CPU[c].Cache[entry].Tag[way] |= 1;
}

// PERFDIAG diag19: lazy slice-exit bookkeeping. At master slack 32 the
// glue runs ~13k times/frame; the diag11 purge above alone is 512
// read-modify-writes strided over 128 80-byte cache entries (10 KB of
// tag array) per slice, and the pipeline rebuild adds two FastMap
// fetches plus a 64 KB InstrDecodeTab lookup. Neither result is read
// by generated code: the cache is only consulted by interpreter Steps
// (generated code bypasses it, DMA/VDP read RAM directly), and
// Pipe_ID/Pipe_IF only by Steps. So slice exit now only records
// dirtiness; the purge/rebuild happen once, right before the next
// interpreter Step of that CPU (RunOrStep fallback, catch-up, state
// save, or a non-dynarec RunLoop). Interpreter writes are write-through
// (Cache_WriteUpdate + ExtBusWrite), so a Step never leaves RAM stale
// for generated code; it only makes the OTHER CPU's cache stale.
static bool diag19CacheDirty[2] = {false, false}; // PERFDIAG diag19
static bool diag19PipeDirty[2] = {false, false}; // PERFDIAG diag19
static uint32 diag19PipePC[2] = {0, 0}; // PERFDIAG diag19: next_pc at slice exit
static uint32 diag19ResumePC[2] = {0, 0}; // PERFDIAG diag19
static bool diag19ResumeValid[2] = {false, false}; // PERFDIAG diag19
static int diag19ResumeGen[2] = {0, 0}; // PERFDIAG diag19
static bool diag19BlacklistAny[2] = {false, false}; // PERFDIAG diag19
extern "C" int diag19_dynarec_gen; // PERFDIAG diag19: bumped by dynarec invalidation (sh2_dynarec.c)
// PERFDIAG diag20: overshoot carry. A slice ends at the first cc check at
// or past the budget, so consumed = budget + overshoot where overshoot is
// bounded by the straight-line segment since the previous check (and, for
// the slave, its 256 callcap). The previous slice's overshoot is deducted
// from the next granted budget, so in a steady loop consumed stays at the
// nominal slack instead of slack+segment. This restores, in glue terms,
// the cc carry the original frame loop had and diag9's cc=0 reset dropped.
static int diag20OvershootCarry[2] = {0, 0}; // PERFDIAG diag20

static bool Diag71SyncActiveCpu(unsigned which); // diag71: defined with the shadow model below
static void Diag71BeforeStep(unsigned which); // diag71: shadow -> real cache before interpreter Steps
static void Diag71BeforeSlice(unsigned which); // diag71: real cache -> shadow before a dynarec slice
static void Diag19PurgeCache(unsigned which) // PERFDIAG diag19
{
 if(Diag71SyncActiveCpu(which)) // diag71: shadow is copied into the real cache instead of purging it
 {
  diag19CacheDirty[which] = false;
  return;
 }
 if(!diag19CacheDirty[which])
  return;
 diag19CacheDirty[which] = false;
 DiagSH2DynarecDiag19Purges++;
 for(unsigned entry = 0; entry < 64; entry++)
  for(unsigned way = 0; way < 4; way++)
   CPU[which].Cache[entry].Tag[way] |= 1;
}

// PERFDIAG diag19: materialize everything slice exit deferred, right
// before an interpreter Step of this CPU. No-op when the CPU last ran
// on the interpreter (flags clear), so fallback-heavy paths pay only
// two flag checks. If PC no longer matches the slice-exit PC, the CPU
// was reset/reloaded externally and its pipeline is already valid.
static void Diag19BeforeStep(unsigned which) // PERFDIAG diag19
{
 Diag19PurgeCache(which);
 if(!diag19PipeDirty[which])
  return;
 diag19PipeDirty[which] = false;
 SH7095& cpu = CPU[which];
 if(cpu.PC - 4 != diag19PipePC[which])
  return;
 const uint32 next_pc = diag19PipePC[which];
 if(cpu.timestamp >= cpu.FRT_WDT_NextTS) // PERFDIAG diag19: deferred FRT/WDT update
 {
  cpu.FRT_WDT_Update();
  cpu.FRT_WDT_Recalc_NET();
 }
 cpu.RecalcPendingIntPEX();
 cpu.PC = next_pc + 4;
 auto fetch16 = [which](uint32 addr) -> uint16 {
  if((int32)addr < 0)
   return CPU[which].Cache_ReadDataArray<uint16>(addr);
  if(addr & 1)
   return 0x0009;
  if((SH7095_FastMap[addr >> SH7095_EXT_MAP_GRAN_BITS] + (addr & ~((1U << SH7095_EXT_MAP_GRAN_BITS) - 1))) == (uintptr_t)fmap_dummy)
   return 0x0009;
  return *(uint16*)(SH7095_FastMap[addr >> SH7095_EXT_MAP_GRAN_BITS] + addr);
 };
 const uint16 instr = fetch16(next_pc);
 cpu.Pipe_ID = instr | ((uint32)InstrDecodeTab[instr] << 24) | cpu.EPending;
 cpu.Pipe_IF = fetch16(next_pc + 2);
 if(cpu.MA_until < cpu.timestamp)
  cpu.MA_until = cpu.timestamp;
 if(cpu.MM_until < cpu.timestamp)
  cpu.MM_until = cpu.timestamp;
 for(unsigned i = 0; i < 16; i++)
  if(cpu.WB_until[i] > cpu.timestamp)
   cpu.WB_until[i] = cpu.timestamp;
 if(cpu.write_finish_timestamp > cpu.timestamp)
  cpu.write_finish_timestamp = cpu.timestamp;
 if(cpu.BSC.sdram_finish_time > cpu.timestamp)
  cpu.BSC.sdram_finish_time = cpu.timestamp;
 if(cpu.BSC.last_mem_time > cpu.timestamp)
  cpu.BSC.last_mem_time = cpu.timestamp;
}

// PERFDIAG diag19: a non-dynarec RunLoop (toggle off, ICache, debug,
// diag8 parallel) Steps both CPUs, so materialize both first.
static void Diag19BeforeInterpRunLoop(void) // PERFDIAG diag19
{
 Diag19BeforeStep(0);
 Diag19BeforeStep(1);
 Diag71BeforeStep(0); // diag71: saved/interpreter cache must be the shadow's, not a purged one
 Diag71BeforeStep(1); // diag71
}

// PERFDIAG diag19: state save must capture a coherent cache/pipeline;
// state load replaces both, so drop all deferred bookkeeping.
static void Diag19StateAction(bool load) // PERFDIAG diag19
{
 if(load)
 {
  diag19CacheDirty[0] = diag19CacheDirty[1] = false;
  diag19PipeDirty[0] = diag19PipeDirty[1] = false;
  diag19ResumeValid[0] = diag19ResumeValid[1] = false;
 }
 else
  Diag19BeforeInterpRunLoop();
}

// PERFDIAG diag16: which CPU is executing right now (-1 = event/DMA
// context, both CPU states synced in CPU[]). Set around dynarec slices,
// interpreter fallback Steps and catch-up Steps in RunOrStep/CatchUpOther.
// The executing CPU's architectural state may live in host registers /
// master_reg/slave_reg (slice) or mid-instruction (Step), so it must
// never be stepped reentrantly; the other CPU's state is fully synced.
int diag16ExecCPU = -1; // PERFDIAG diag16 (diag57: fwd-declared above)
static bool diag16InCatchUp = false; // PERFDIAG diag16: recursion guard

// PERFDIAG diag16: forced other-CPU catch-up before SCU DMA start
// (CheckDMAStart, scu.inc) and VDP1 draw start (StartDrawing, vdp1.cpp).
// diag13/14/15 yields/timestamping could not fix VF2's face bands: the
// DMA/draw itself started while the other CPU was up to a slice
// (96 cycles + overshoot) behind in host order, so it read a buffer the
// other CPU had not finished filling in guest time. Here the lagging
// CPU is advanced to the ahead CPU's timestamp first, restoring the
// interpreter's ordering (master bus accesses advance the slave).
// Catch-up runs interpreter Steps, never a nested dynarec slice: nested
// generated code would share CurrentSH2, the slice start/budget globals
// and the compiler, and a bogus-block invalidation inside it could
// invalidate the outer block still on the stack. The lag is at most one
// slice, so the Step cost is bounded (~50 steps per trigger).
// Both directions: master-triggered sync ops catch the slave up; a
// slave-triggered op while the master is ahead needs nothing (master
// writes are already in memory) and is counted as skipped, since the
// lagging CPU is the executing one and cannot be stepped reentrantly.
void DiagSH2DynarecCatchUpOther(void) // PERFDIAG diag16
{
 if(diag16InCatchUp || !DiagSH2DynarecActive())
  return;
 if(CPU[1].timestamp == SS_EVENT_DISABLED_TS)
  return; // slave off: nothing to catch up
 const unsigned lag = (CPU[1].timestamp < CPU[0].timestamp) ? 1 : 0;
 const sscpu_timestamp_t target = CPU[lag ^ 1].timestamp;
 if(CPU[lag].timestamp >= target)
  return;
 if((int)lag == diag16ExecCPU)
 {
  DiagSH2DynarecCatchUpSkipped++; // PERFDIAG diag16
  return;
 }
 diag16InCatchUp = true;
 const int prevExec = diag16ExecCPU;
 diag16ExecCPU = (int)lag;
 // PERFDIAG diag16: generated code writes WorkRAM directly, bypassing
 // the lagging CPU's data cache; purge so catch-up Steps cannot read a
 // stale line filled by an earlier catch-up in the same outer slice.
 // PERFDIAG diag19: lazy form (purge + pipeline rebuild only if the
 // lagging CPU actually has deferred slice-exit bookkeeping).
 Diag19BeforeStep(lag);
 Diag71BeforeStep(lag); // diag71: catch-up Steps run on the shadow's cache state
 const sscpu_timestamp_t start = CPU[lag].timestamp;
 unsigned iter = 0;
 while(CPU[lag].timestamp < target &&
       CPU[lag].timestamp != SS_EVENT_DISABLED_TS && iter < 8192)
 {
  if(lag)
   CPU[1].Step<1, false, false>();
  else
   CPU[0].Step<0, false, false>();
  iter++;
 }
 // PERFDIAG diag19: catch-up writes stale the other cache, and the
 // lagging cache it just filled goes stale with the outer slice's next
 // RAM write; mark both (was diag16's unconditional purge).
 diag19CacheDirty[lag] = true;
 diag19CacheDirty[lag ^ 1] = true;
 diag16ExecCPU = prevExec;
 diag16InCatchUp = false;
 const int32 advanced = (CPU[lag].timestamp == SS_EVENT_DISABLED_TS)
  ? (int32)(target - start) : (int32)(CPU[lag].timestamp - start);
 if(advanced > 0)
 {
  DiagSH2DynarecCatchUps++;
  DiagSH2DynarecCatchUpCycles += advanced;
  if(advanced > DiagSH2DynarecCatchUpMax)
   DiagSH2DynarecCatchUpMax = advanced;
 }
}

// diag72: phase-focus toggles (all default = diag71 behaviour).
// tcwhere=h,o: master charge scale split by context -- h applies while
// SR.I==15 (interrupt handler, e.g. SCU L0 DMA completion handler
// that toggles the movie buffer), o elsewhere (CD copy / main loop).
// 0,0 = off (tcscale everywhere). Slave always tcscale. Rationale:
// diag66/67 total charge matched mint gap/transfer yet flag0 phase
// sat ~63k cycles late (bin12 vs mint bin9-10); thinning handler
// charge and thickening copy charge should pull the toggle earlier
// at constant total. dmaend=<cycles>: defer SCU L0 DMA completion
// (interrupt + chain check) by that many guest cycles (scu.inc).
// vbsync=1: catch the lagging CPU up before VBIN assertion.
static std::atomic<int> diag72TcWhereH{0}; // diag72
static std::atomic<int> diag72TcWhereO{0}; // diag72
static std::atomic<int> diag72DmaEndDelay{0}; // diag72
static std::atomic<bool> diag72VbSync{false}; // diag72
static long long diag72ChargeH = 0, diag72ChargeO = 0; // diag72: master charge split
static long long diag72DmaEndDelayed = 0, diag72VbSyncCatchUps = 0; // diag72
void SS_SetDiagTcWhere(int h, int o) { diag72TcWhereH.store(h < 0 ? 0 : h > 1600 ? 1600 : h, std::memory_order_relaxed); diag72TcWhereO.store(o < 0 ? 0 : o > 1600 ? 1600 : o, std::memory_order_relaxed); } // diag72
int Diag72TcWhereHValue(void) { return diag72TcWhereH.load(std::memory_order_relaxed); } // diag72
int Diag72TcWhereOValue(void) { return diag72TcWhereO.load(std::memory_order_relaxed); } // diag72
void SS_SetDiagDmaEndDelay(int cycles) { diag72DmaEndDelay.store(cycles < 0 ? 0 : cycles > 100000 ? 100000 : cycles, std::memory_order_relaxed); } // diag72
int Diag72DmaEndDelayValue(void) { return diag72DmaEndDelay.load(std::memory_order_relaxed); } // diag72
void SS_SetDiagVbSync(bool enabled) { diag72VbSync.store(enabled, std::memory_order_relaxed); } // diag72
int Diag72VbSyncValue(void) { return diag72VbSync.load(std::memory_order_relaxed) ? 1 : 0; } // diag72
void Diag72NoteDmaEndDelayed(void) { diag72DmaEndDelayed++; } // diag72: scu.inc

// diag51: DMA Sync entry point for SH2 DMA event + SCU DMA end. No-op
// when the toggle is OFF or dynarec is inactive (CatchUpOther checks).
void Diag51DmaSyncCatchUp(void) // diag51
{
 if(!diag51DmaSync.load(std::memory_order_relaxed))
  return;
 const int before = DiagSH2DynarecCatchUps;
 DiagSH2DynarecCatchUpOther();
 if(DiagSH2DynarecCatchUps != before)
  Diag51DmaSyncCatchUps++;
}

void Diag72VbSyncCatchUp(void) // diag72: VBIN-edge peer catch-up (scu.inc SCU_SetHBVB)
{
 if(!diag72VbSync.load(std::memory_order_relaxed))
  return;
 const int before = DiagSH2DynarecCatchUps;
 DiagSH2DynarecCatchUpOther();
 if(DiagSH2DynarecCatchUps != before)
  diag72VbSyncCatchUps++;
}

void DiagSH2DynarecWriteNotify(uint32 start, uint32 length) // PERFDIAG diag9
{
 diag19CacheDirty[0] = diag19CacheDirty[1] = true; // PERFDIAG diag19: DMA/cheat RAM writes stale both caches
 if(DiagSH2DynarecActive())
  SH2DynarecWriteNotify(start, length);
}

void DiagSH2DynarecVramWrite(int r, uint32 addr, uint32 size) // PERFDIAG diag9
{
 diag19CacheDirty[0] = diag19CacheDirty[1] = true; // PERFDIAG diag19: see WriteNotify
 if(DiagSH2DynarecActive() && vram_shadow_any)
  SH2DynarecVramWrite(r, addr, size);
}

static void DiagSH2DynarecInvalidateAll(void) // PERFDIAG diag9
{
 if(diagSH2DynarecInitDone && !sh2_dynarec_init_failed)
  invalidate_all_pages();
}

// PERFDIAG diag9: lazy init on first use with the toggle on, so the OFF
// path never mprotects or touches the 24 MB of dynarec .bss. On mprotect
// failure the dynarec stays disabled and the interpreter runs as usual.
static bool DiagSH2DynarecEnsureInit(void)
{
 if(!DiagSH2DynarecEnabled())
  return false;
 if(diagSH2DynarecInitDone)
 {
  if(sh2_dynarec_init_failed)
   return false;
  if(diag27NeedHardFlush) // PERFDIAG diag27: MemWait charge changed; no dirty-block restore
  {
   diag27NeedHardFlush = false;
   diagSH2DynarecNeedInvalidate = false;
   diag27_flush_blocks();
  }
  else if(diagSH2DynarecNeedInvalidate)
  {
   diagSH2DynarecNeedInvalidate = false;
   invalidate_all_pages();
  }
  return true;
 }
 diagSH2DynarecInitDone = true;
 diagSH2DynarecNeedInvalidate = false;
 diag27NeedHardFlush = false; // PERFDIAG diag27: fresh compile picks up the current charge
 BiosRom = (uint8*)BIOSROM;
 LowWram = (uint8*)WorkRAML;
 HighWram = (uint8*)WorkRAMH;
 Vdp1Ram = nullptr;
 Vdp2Ram = nullptr;
 yabsys = DiagSH2DynarecYabsys{};
 yabsys.sh2_cache_enabled = 1; // data array via bus glue, not direct-mapped
 yabsys.emulatebios = 0;
 yabsys.IsSSH2Running = 1;
 cdip = diag49ItemNum[0] ? (void*)&diag49Cdip : nullptr; // diag49: cachefix itemnum (set in LoadCD)
 MSH2 = &diagSH2DynarecSH2[0];
 SSH2 = &diagSH2DynarecSH2[1];
 CurrentSH2 = MSH2;
 sh2_dynarec_init();
 if(sh2_dynarec_init_failed)
 {
  printf("dynarec: code buffer mprotect failed, dynarec disabled\n");
  return false;
 }
 DynarecMapDataArrays(); // dataarray_map = {-1, -1} with cache_enabled=1
 return true;
}

// diag65: make diag64's charge additive to guest time. Diag64 only
// raised SH7095_mem_timestamp; nominal cc kept counting from where it
// was, so the lead was overlapped by later nominal execution and only
// the residual lead at slice exit was pulled into cpu.timestamp
// (diag24/25). The interpreter instead stalls its timestamp at
// MA_until and counts later instructions from there. Here, after each
// bus-glue access while tcache is on, any mem_timestamp lead over the
// access's effective guest time (slice start + nominal elapsed +
// debt already taken) is converted into per-slice debt: later access
// timestamps include it (SyncBusTS) and slice exit adds it to
// consumed, so the stall is not absorbed by nominal catch-up. The
// slice-exit pull then only takes the residual lead, as before.
int Diag64TcacheValue(void); // diag64: defined with the model below
// diag67: charge distribution across CPUs. diag66 scale350 (both CPUs
// charged) matched mint gap/transfer yet mosaic remained; the slave's
// debt total was ~40% of the master's despite zero slave writes, via
// the shared SH7095_mem_timestamp lead. tcwho: 0=both, 1=master only,
// 2=slave only (excluded CPU traps to glue but is not charged, like
// the slave in a Master Interp run).
static std::atomic<int> diag67TcWho{0}; // diag67
void SS_SetDiagTcWho(int who) { diag67TcWho.store(who < 0 ? 0 : who > 2 ? 2 : who, std::memory_order_relaxed); } // diag67
int Diag67TcWhoValue(void) { return diag67TcWho.load(std::memory_order_relaxed); } // diag67
static bool Diag67ChargeCpu(unsigned which) // diag67
{
 const int who = diag67TcWho.load(std::memory_order_relaxed);
 return who == 0 || who == (int)which + 1;
}
static int32 diag65Debt[2] = {0, 0}; // diag65: stall debt taken in the running slice
static long long diag65DebtTotal[2] = {0, 0}; // diag65: cumulative, for d64tc log
template<unsigned which>
static void Diag65AbsorbLead(void) // diag65
{
 if(!Diag64TcacheValue() || diag16ExecCPU != (int)which || !Diag67ChargeCpu(which)) // diag67
  return;
 const int cc = which ? slave_cc : master_cc;
 int32 elapsed = diagSH2DynarecSliceBudget + cc;
 if(elapsed < 0)
  elapsed = 0;
 if(elapsed > diagSH2DynarecSliceBudget)
  elapsed = diagSH2DynarecSliceBudget;
 const int32 lead = (int32)(SH7095_mem_timestamp -
  (diagSH2DynarecSliceStartTS + elapsed + diag65Debt[which]));
 if(lead > 0)
 {
  diag65Debt[which] += lead;
  diag65DebtTotal[which] += lead;
  if(lead > 256)
   diag29_int_yield((int)which); // diag65: huge lead still yields for events
 }
}

// PERFDIAG diag9: bus glue. which comes from the SH2_struct the dynarec
// passes (CurrentSH2, set by linkage before generated code runs), so
// on-chip/IO accesses land on the right CPU. CacheEnabled=false for
// every region: no data-cache reproduction in the spike.
// PERFDIAG diag14: timestamp a bus access at its guest time inside the
// slice instead of the slice start. diag13's yield-after-write could not
// fix the write itself: VDP1/VDP2/SCSP register writes (and status reads)
// were applied up to a whole slice (160 cycles) early, because the glue
// only knew the slice-start timestamp. The generated stubs now store the
// cycle counter (cc, counting up from -budget) to its slot before calling
// out (assem_arm64.c emit_store_cc_diag14), so elapsed = budget + cc is
// the access's offset into the slice (ccadj bookkeeping makes it accurate
// to a few cycles). Clamped to the slice: a kick yield rewrites cc to
// KICK_CC, and a long straight-line block can overshoot the budget before
// its next cycle check; neither may push the access past the slice end
// (which is bounded by the next event, preserving event order).
template<unsigned which>
static void DiagSH2DynarecSyncBusTS(void)
{
 SH7095& cpu = CPU[which];
 const int cc = which ? slave_cc : master_cc;
 int32 elapsed = diagSH2DynarecSliceBudget + cc;
 if(elapsed < 0)
  elapsed = 0;
 else if(elapsed > diagSH2DynarecSliceBudget)
 {
  // PERFDIAG diag31: genuine overshoot keeps its guest time (see
  // diag31Vdp2EventOrder) unless cc is the synthetic KICK_CC a kick
  // yield rewrote it to; then keep the diag14 clamp.
  const int32 overshoot = elapsed - diagSH2DynarecSliceBudget;
  if(overshoot > DiagSH2DynarecDiag31MaxOvershoot)
   DiagSH2DynarecDiag31MaxOvershoot = overshoot;
  if(diag31Vdp2EventOrder.load(std::memory_order_relaxed) && !diag31_kick_taint[which])
  {
   DiagSH2DynarecDiag31OverAccesses++;
   if(overshoot > 1024) // PERFDIAG diag31: sanity cap, segment overshoot is far below this
    elapsed = diagSH2DynarecSliceBudget + 1024;
  }
  else
  {
   if(diag31_kick_taint[which])
    DiagSH2DynarecDiag31KickClamped++; // PERFDIAG diag31
   elapsed = diagSH2DynarecSliceBudget;
  }
 }
 if(elapsed > 0)
 {
  DiagSH2DynarecIOTimeFixes++;
  if(elapsed > DiagSH2DynarecIOTimeMax)
   DiagSH2DynarecIOTimeMax = elapsed;
 }
 if(Diag64TcacheValue() && diag16ExecCPU == (int)which)
  elapsed += diag65Debt[which]; // diag65: stall debt is guest time already spent
 const sscpu_timestamp_t ts = diagSH2DynarecSliceStartTS + elapsed;
 if(cpu.timestamp < ts)
  cpu.timestamp = ts;
 if(SH7095_mem_timestamp < cpu.timestamp)
  SH7095_mem_timestamp = cpu.timestamp;
}

// PERFDIAG diag24: fundamental glue audit. The interpreter runs the
// slave up to the master's timestamp before every master bus access
// (CHECK_EXIT_RESUME / NeedSlaveCall in sh7095.inc), so an IO access
// always observes the other CPU's guest-time-earlier work. The dynarec
// glue used NeedSlaveCall=0 and direct-mapped RAM, so the executing CPU
// could issue VDP/SCU/SMPC/SCSP accesses while the other CPU was up to
// a slice behind in host order; the lagging CPU's earlier-in-guest-time
// register/buffer writes then landed afterwards and overwrote them
// (VF2 face bands, TO transparent window). diag16 only caught up at
// SCU DMA / VDP1 draw start. Restore the interpreter ordering for
// IO-region accesses (bulk VRAM excluded): catch the other CPU up to
// this access's guest timestamp before applying it.
static bool Diag24IsIORegion(uint32 addr) // PERFDIAG diag24
{
 const uint32 a = addr & 0x1FFFFFFF;
 return (addr >> 29) == 7 || // on-chip registers
        (a >= 0x00100000 && a < 0x00180000) || // SMPC
        (a >= 0x01000000 && a < 0x02000000) || // FRT trigger
        (a >= 0x05890000 && a < 0x058A0000) || // CD block
        (a >= 0x05B00000 && a < 0x05C00000) || // SCSP registers
        (a >= 0x05D00000 && a < 0x05D80000) || // VDP1 registers
        (a >= 0x05F00000 && a < 0x05FC0000) || // VDP2 CRAM + registers
        (a >= 0x05FE0000 && a < 0x06000000);   // SCU registers
}
static void Diag24BusCatchUp(uint32 addr) // PERFDIAG diag24
{
 // PERFDIAG diag25: diag24 fixed VF2's face bands but TO (transparent
 // background window, fast-forward feel, repeated Start input) was
 // unchanged. TO is a 2D title whose per-frame drawing path goes
 // through the bulk regions diag24 excluded (VDP1/VDP2 VRAM window and
 // line-scroll tables, SCSP RAM), so the lagging CPU's earlier-in-
 // guest-time bulk writes could still land after the executing CPU's
 // later ones. Direct-mapped BIOS/WorkRAM never reaches this glue, so
 // catching up on EVERY bus-glue access is exactly the interpreter's
 // ordering (CHECK_EXIT_RESUME before every master bus access) with no
 // region list to miss a path. CatchUpOther early-outs when the other
 // CPU is already caught up or off; the cost is interpreter-stepping
 // the lag, bounded by the slice, and the perf log total shows it.
 if(Diag24IsIORegion(addr))
  DiagSH2DynarecDiag24BusCatch++;
 else
  DiagSH2DynarecDiag25BulkCatch++; // PERFDIAG diag25
 DiagSH2DynarecCatchUpOther();
}


// PERFDIAG diag29: interrupt-assertion yield. diag28's VDP2-boundary
// stepping made VF2 very heavy (VDP2 events fire every line, so ~128
// interpreter steps per line) and TO's window stayed garbled, so it is
// default OFF now. Next candidate: interrupt delivery delay. The
// interpreter takes an interrupt at the next instruction boundary, but
// generated code only sees EPending at slice entry (CanRun) and exit
// (RecalcPendingIntPEX): an interrupt asserted mid-slice (event fired
// from a bus access, SCU/VDP2 HBlank/VBlank, FRT) or unmasked mid-slice
// (SR mask lowered in generated code, cpu.SR stale until exit) waits up
// to a whole 512-cycle slice, so a handler programming VDP2 window /
// line-scroll registers runs late. Master Interp fixing TO is
// consistent with this. After every bus-glue access, sync SR from the
// register file, recalc pending interrupts, and if one is now pending
// for the executing CPU, kick-yield the slice (same mechanism as diag13
// IO yield; read stubs now honour kick too). Cost is bounded by
// interrupt frequency, not line frequency. Toggle for A/B; d29intyield
// counts yields in the perf log.
template<unsigned which>
static void Diag29CheckInterrupt(void) // PERFDIAG diag29
{
 if(!diag29IntYield.load(std::memory_order_relaxed))
  return;
 if(diag16ExecCPU != (int)which)
  return; // catch-up Steps / event context: interpreter ordering already
 SH7095& cpu = CPU[which];
 cpu.SR = (uint32)(which ? slave_reg : master_reg)[16] & 0x3F3;
 cpu.RecalcPendingIntPEX();
 if(cpu.EPending)
 {
  DiagSH2DynarecDiag29IntYields++;
  diag29_int_yield((int)which);
 }
}

// PERFDIAG diag35: event-timeline race yield (see ss.h). Called after
// every bus-glue access: if the shared mem_timestamp (advanced by bus
// wait states and the B-bus write-finish backlog) has run more than 128
// cycles ahead of this access's guest time (slice start + elapsed),
// kick-yield so slice exit pulls cpu.timestamp up to mem_timestamp and
// due events interleave with execution as they do for the interpreter,
// instead of firing en masse ahead of guest-time-earlier writes.
template<unsigned which>
static void Diag35CheckRace(void) // PERFDIAG diag35
{
 if(diag16ExecCPU != (int)which)
  return; // catch-up Steps / event context: interpreter ordering already
 const int cc = which ? slave_cc : master_cc;
 int32 elapsed = diagSH2DynarecSliceBudget + cc;
 if(elapsed < 0)
  elapsed = 0;
 const int32 lead = (int32)(SH7095_mem_timestamp - (diagSH2DynarecSliceStartTS + elapsed));
 if(lead > DiagSH2DynarecDiag35RaceMax)
  DiagSH2DynarecDiag35RaceMax = lead;
 if(lead > 128 && diag35RaceYield.load(std::memory_order_relaxed))
 {
  DiagSH2DynarecDiag35RaceYields++;
  diag29_int_yield((int)which); // PERFDIAG diag35: same kick mechanism as diag29
 }
}

// diag64: timing-only SH2 data cache. Background: Astal's movie mosaic
// in fast mode (Master Interp clean, ~1.9x transfer rate); diag63
// showed the SCU L0 DMA itself is identically timed in both modes and
// the whole difference is the completion->next-start gap (~5,000 vs
// ~9,494 cycles per 640B chunk), i.e. the copy/interrupt-handler side
// executes ~28 cycles/long too cheap in the dynarec. MemWait+4 flat
// per memory instruction does not cover cache-miss line fills,
// cache-through waits, write-through serialization and MA_until
// load-use stalls. This model reproduces Mednafen's interpreter
// DATA-cache timing (sh7095.inc MemRead/MemWrite + BSC_BusRead/Write)
// as tag/LRU state only: data is read/written directly in physical
// RAM, so visibility is exactly the current dynarec's (no stale-line
// semantics). Both CPUs keep tags (the slave is dynarec too and its
// timing matters in VF2-class titles; cost is the same code path).
//
// While ON, generated code traps into this glue on every BIOS/Low/High
// WorkRAM access (memory_map trap bits + can_direct_* off +
// store-same-value fast path off in sh2_dynarec.c/assem_arm64.c).
// RAM accesses then bypass MemReadRT/MemWriteRT (which would charge
// cache-through waits on every access, hits included) and charge the
// shadow model into SH7095_mem_timestamp; slice exit already pulls
// cpu.timestamp up to mem_timestamp (diag24/25), and a kick yield
// bounds the mem_timestamp lead over nominal slice time to ~256
// cycles so events/interrupts/other CPU interleave. Non-RAM accesses
// (CD/VDP/SCU/on-chip/array/purge) keep the existing bus path and its
// timing unchanged; region-0 IO cache fills are not modelled (games
// use the cache-through mirror for IO, whose wait the bus path
// already charges; a region-0 IO read would fill+hit in the
// interpreter and average out to a similar per-access wait).
//
// Modelled, per CPU, following sh7095.inc:
//  - 64 entries x 4 ways x 16B, ATM = A & (0x7FFFF<<10), entry
//    (A>>4)&0x3F, LRU update/replace tables verbatim, CCR CE/OD/TW
//    read live from CPU[which].CCR (ID is instruction-side; mint's
//    FetchIF with EmulateICache=false does not fill the data cache
//    either, so instruction fetch is unmodelled on both sides).
//  - Read hit: MA_until = max(MA_until, ts+1). Read miss (CE, !OD):
//    line fill, MA_until = mem_end+1 where the fill wait is the
//    interpreter's: High WorkRAM (CS3) first long +7, burst longs +0
//    (sdram_finish honoured); Low WorkRAM (CS0) 4 longs x 2 halves
//    x +7 = +56 (CS0 ignores BurstHax); BIOS 4 x 2 x +8 = +64.
//    OD set or CE clear or cache-through mirror: single bus read
//    wait (High +7, Low +7/+14, BIOS +8/+16 by size), no fill.
//  - Write: cache update on hit only (no allocate, LRU on hit),
//    always write-through: MA_until = max(MA_until, ts+1,
//    write_finish+1); High: mem = max(mem, sdram_finish)+2,
//    sdram_finish = mem+2 (back-to-back stores serialize ~4 apart);
//    Low/BIOS: mem += 7/8 per halfword. write_finish = mem_end.
//  - BSC last_mem adjustments (+1 read-after-write region change /
//    write-after-read same timestamp) approximated with shadow state.
//  - Associative purge (region 2/5) invalidates the matching shadow
//    tag; CCR CP write purges all shadow tags + LRU. Address/data
//    array accesses (region 3/4/6) are NOT synced into the shadow
//    tags (timing-only deviation; data-array RAM use keeps bus
//    timing). DMA/other-CPU writes do not invalidate tags (the
//    interpreter has no coherence there either; data is direct so
//    nothing goes stale). Interpreter Steps (handlers, mint) use the
//    real cache and do not update shadow tags. Tags purge on state
//    load/reset and on toggle.
//  - ts is the access guest time (slice start + elapsed, SyncBusTS);
//    effective ts stalls to shadow MA_until like FetchIF does.
//    mem_timestamp is raised to at least MA_until after each access
//    so slice-exit pull and later IO timestamps see the stall.
// MemWait relation: the charge replaces MemWait's flat average;
// compare tcache ON + MemWait 0 vs OFF + MemWait+4 (default), with
// ON + MemWait+4 as the combined probe. PCREL pool loads folded by
// constant propagation still bypass (existing deviation; MemWait
// charged them nominally, tcache+mw0 does not).
extern "C" int diag64_tcache; // diag64 (sh2_dynarec.c)
extern "C" void diag64_tcache_apply_map(void); // diag64 (sh2_dynarec.c)
static std::atomic<bool> diag64Tcache{false}; // diag64
static std::atomic<int> diag66TcScale{100}; // diag66: charge unit-price scale, percent (100 = diag64/65)
// diag68: data-cache visibility on top of diag64 tags/timing. When ON
// (implies tcache trap path), RAM reads return the shadow line data
// (hit = possibly stale vs DMA/other-CPU writes, miss+fill = line
// loaded from physical RAM), writes update the line on hit and always
// write through to physical RAM, CCR CE/OD/TW and associative/CCR
// purge act on the shadow exactly as diag64, and address/data array
// accesses (regions 3/4/6) operate on the shadow instead of the
// interpreter cache. Model follows Mednafen sh7095.inc MemRead/
// MemWrite (DATA mode, no CacheBypassHack) and Yabause sh2cache:
// 64x4x16B, write-through no-allocate, no coherence from DMA/other
// CPU. Deviations: instruction fetch unmodelled (as mint DATA),
// interpreter Steps (catch-up/mint) still use the real cache purged
// by Diag19BeforeStep, region-0 non-RAM fills unmodelled.
static std::atomic<bool> diag68Vcache{false}; // diag68
// diag70: visibility scope. diag69 both-CPU visibility stopped Astal's
// movie (black screen, stale reads present; master/slave sync flag
// apparently waited on a stale line forever). vcwho isolates which
// CPU's visibility is needed / which one stalls: 0=both (diag68/69),
// 1=master only, 2=slave only. Only visibility is gated (line-data
// read return, line update on write hit, shadow array access); the
// excluded CPU reads/writes physical RAM (coherent) and its array
// accesses fall through to the interpreter cache, while tag/timing
// charge stays both-CPU exactly as diag69 so the comparison is pure.
static std::atomic<int> diag70VcWho{0}; // diag70
void SS_SetDiagVcWho(int who) { diag70VcWho.store(who < 0 ? 0 : who > 2 ? 2 : who, std::memory_order_relaxed); } // diag70
int Diag70VcWhoValue(void) { return diag70VcWho.load(std::memory_order_relaxed); } // diag70
static bool Diag70VisibleCpu(unsigned which) // diag70
{
 if(!diag68Vcache.load(std::memory_order_relaxed)) return false;
 const int who = diag70VcWho.load(std::memory_order_relaxed);
 return who == 0 || who == (int)which + 1;
}
// diag71: diag70 isolated the stall to master visibility (vcwho=1
// black-screen stop, vcwho=2 progresses, slave stale=0; master stale
// top = addr-0 BIOS line, master array writes 721). Prime suspect:
// two incoherent caches. Dynarec slices read/write the shadow, but
// interpreter Steps (interrupt handlers, catch-up, mint) run on the
// real cache, which Diag19BeforeStep purges first, and nothing copies
// Step effects back: a handler's flag write (write-miss = no allocate
// in the purged real cache), associative/CCR purge (no-op on already
// invalid real tags), or array access never reaches the shadow, so
// the resumed slice can spin on a stale line forever. vcsync=1 makes
// one cache: at slice->Step transitions the shadow (tags/LRU/data) is
// copied into the real cache (Diag19 purge suppressed for that CPU),
// Steps then read/write/purge/array-access the true guest cache, and
// at the next Step->slice transition the real cache is copied back
// into the shadow. Copies happen only on transitions (realAuth flag),
// never per Step, so catch-up loops and mint pay nothing until a
// slice actually resumes; visibility vs DMA/other-CPU writes stays
// exactly as incoherent as the interpreter's. One-way real->shadow
// copying after each Step was rejected: the real cache is purged
// before Steps, so it would wipe the shadow (= visibility off in
// disguise, confounded with vcwho=2) and still miss write-miss/purge
// effects. Toggle at a state-load boundary (auto-test71 does: vcache
// reset + Diag68SyncFromCpu re-establish shadow==real, realAuth=0).
// Default OFF = diag70 behaviour bit-for-bit.
// vcbios=1 is the cheap probe beside it: BIOS-region (kind=0) accesses
// read/write physical ROM only, excluded from visibility like a
// vcwho-excluded CPU, while tag/timing charge is unchanged. The
// addr-0 stale line cannot be ROM changing under the cache; it is
// write-hit/array scratchpad data in the shadow. If vcbios alone
// un-stalls vcwho=1, that line was the spin target; if not, the
// stale line is in RAM and vcsync is the discriminating test. Array
// accesses (regions 3/4/6) stay on the shadow either way.
static std::atomic<bool> diag71VcSync{false}; // diag71
static std::atomic<bool> diag71VcBios{false}; // diag71
static bool diag71RealAuth[2] = {false, false}; // diag71: real cache authoritative (Steps ran since last copy to shadow)
static long long diag71SyncToReal[2] = {0, 0}; // diag71: transition copy counts (perf log)
static long long diag71SyncToShadow[2] = {0, 0}; // diag71
void SS_SetDiagVcSync(bool enabled) { diag71VcSync.store(enabled, std::memory_order_relaxed); } // diag71
int Diag71VcSyncValue(void) { return diag71VcSync.load(std::memory_order_relaxed) ? 1 : 0; } // diag71
void SS_SetDiagVcBios(bool enabled) { diag71VcBios.store(enabled, std::memory_order_relaxed); } // diag71
int Diag71VcBiosValue(void) { return diag71VcBios.load(std::memory_order_relaxed) ? 1 : 0; } // diag71
static bool Diag71SyncActiveCpu(unsigned which) // diag71
{
 return diag71VcSync.load(std::memory_order_relaxed) && Diag70VisibleCpu(which);
}
static bool Diag71VisibleKind(unsigned which, int kind) // diag71: vcwho scope + vcbios exclusion
{
 if(kind == 0 && diag71VcBios.load(std::memory_order_relaxed)) return false;
 return Diag70VisibleCpu(which);
}
struct Diag64Cpu // diag64
{
 uint32 tag[64][4];
 uint8 data[64][4][16]; // diag68: line data, guest byte order (BE)
 uint8 lru[64];
 int32 ma_until, write_finish, sdram_finish, last_mem_time;
 uint32 last_mem_addr;
 int last_mem_type;
 uint32 last_line; // last-line fast path: region-0 line address + way
 int last_way;
 long long rd_hit, rd_miss, rd_thr, wr_hit, wr_miss, wr_thr, charge;
 long long stale_rd, array_rd, array_wr; // diag68
 uint32 stale_addr[16]; long long stale_addr_cnt[16]; // diag70: top stale-read line addrs
};
static Diag64Cpu diag64Cpu[2]; // diag64
static long long Diag64Kicks = 0; // diag64
static const struct { uint8 AND, OR; } Diag64LruUpdate[4] = { // diag64: verbatim sh7095.inc
 { (1 << 2) | (1 << 1) | (1 << 0), (0 << 5) | (0 << 4) | (0 << 3) },
 { (1 << 4) | (1 << 3) | (1 << 0), (1 << 5) | (0 << 2) | (0 << 1) },
 { (1 << 5) | (1 << 3) | (1 << 1), (1 << 4) | (1 << 2) | (0 << 0) },
 { (1 << 5) | (1 << 4) | (1 << 2), (1 << 3) | (1 << 1) | (1 << 0) },
};
static const int8 Diag64LruReplace[0x40] = { // diag64: verbatim sh7095.inc
 0x03, 0x02,   -1, 0x02, 0x03,   -1, 0x01, 0x01,   -1, 0x02,   -1, 0x02,   -1,   -1, 0x01, 0x01,
 0x03,   -1,   -1,   -1, 0x03,   -1, 0x01, 0x01,   -1,   -1,   -1,   -1,   -1,   -1, 0x01, 0x01,
 0x03, 0x02,   -1, 0x02, 0x03,   -1,   -1,   -1,   -1, 0x02,   -1, 0x02,   -1,   -1,   -1,   -1,
 0x03,   -1,   -1,   -1, 0x03,   -1,   -1,   -1, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};
static void Diag64PurgeCpu(Diag64Cpu& c) // diag64
{
 for(unsigned e = 0; e < 64; e++)
 {
  c.lru[e] = 0;
  for(unsigned w = 0; w < 4; w++)
   c.tag[e][w] |= 1; // invalid bit, as SetCCR purge
 }
 c.last_line = 0xFFFFFFFFU;
 c.last_way = -1;
}
void Diag64Reset(void) // diag64: state load/reset (Diag53ResetCumulative)
{
 for(unsigned i = 0; i < 2; i++)
 {
  Diag64Cpu& c = diag64Cpu[i];
  memset(c.tag, 0, sizeof(c.tag));
  Diag64PurgeCpu(c);
  c.ma_until = c.write_finish = c.sdram_finish = c.last_mem_time = -1000000000;
  c.last_mem_addr = 0;
  c.last_mem_type = 0;
  c.rd_hit = c.rd_miss = c.rd_thr = c.wr_hit = c.wr_miss = c.wr_thr = c.charge = 0;
  c.stale_rd = c.array_rd = c.array_wr = 0; // diag68
  memset(c.stale_addr, 0, sizeof(c.stale_addr)); memset(c.stale_addr_cnt, 0, sizeof(c.stale_addr_cnt)); // diag70
  memset(c.data, 0, sizeof(c.data)); // diag68
 }
 Diag64Kicks = 0;
 diag71RealAuth[0] = diag71RealAuth[1] = false; // diag71: shadow authoritative after reset/load
 diag71SyncToReal[0] = diag71SyncToReal[1] = 0; // diag71
 diag71SyncToShadow[0] = diag71SyncToShadow[1] = 0; // diag71
 diag65Debt[0] = diag65Debt[1] = 0; // diag65
 diag65DebtTotal[0] = diag65DebtTotal[1] = 0; // diag65
 diag72ChargeH = diag72ChargeO = 0; // diag72
 diag72DmaEndDelayed = diag72VbSyncCatchUps = 0; // diag72
}
// diag68: copy the interpreter cache (tags/LRU/data) into the shadow.
// Needed on state load: the savestate restores the real cache, and
// guest code (slave data-array scratchpad, purge patterns) assumes
// those lines exist; a cold shadow black-screened Astal's movie
// (diag68 first run: CD reads 0, flag stuck). Mednafen Data is native
// endian longs at NE32ASU8-adjusted offsets; per-long native read +
// BE byte store gives the shadow's guest byte order.
static void Diag71SyncRealToShadow(unsigned i) // diag71: one CPU, real cache -> shadow
{
  Diag64Cpu& c = diag64Cpu[i];
  for(unsigned e = 0; e < 64; e++)
  {
   c.lru[e] = CPU[i].Cache_LRU[e];
   for(unsigned w = 0; w < 4; w++)
   {
    c.tag[e][w] = CPU[i].Cache[e].Tag[w];
    for(unsigned o = 0; o < 16; o += 4)
    {
     uint32 v;
     memcpy(&v, &CPU[i].Cache[e].Data[w][o], 4);
     c.data[e][w][o + 0] = (uint8)(v >> 24);
     c.data[e][w][o + 1] = (uint8)(v >> 16);
     c.data[e][w][o + 2] = (uint8)(v >> 8);
     c.data[e][w][o + 3] = (uint8)v;
    }
   }
  }
  c.last_line = 0xFFFFFFFFU;
  c.last_way = -1;
}
static void Diag71SyncShadowToReal(unsigned i) // diag71: one CPU, shadow -> real cache (inverse byte transform)
{
 Diag64Cpu& c = diag64Cpu[i];
 for(unsigned e = 0; e < 64; e++)
 {
  CPU[i].Cache_LRU[e] = c.lru[e];
  for(unsigned w = 0; w < 4; w++)
  {
   CPU[i].Cache[e].Tag[w] = c.tag[e][w];
   for(unsigned o = 0; o < 16; o += 4)
   {
    const uint32 v = ((uint32)c.data[e][w][o + 0] << 24) | ((uint32)c.data[e][w][o + 1] << 16) |
                     ((uint32)c.data[e][w][o + 2] << 8) | (uint32)c.data[e][w][o + 3];
    memcpy(&CPU[i].Cache[e].Data[w][o], &v, 4);
   }
  }
 }
}
void Diag68SyncFromCpu(void) // diag68
{
 Diag71SyncRealToShadow(0); // diag71: shared per-CPU copy
 Diag71SyncRealToShadow(1); // diag71
 diag71RealAuth[0] = diag71RealAuth[1] = false; // diag71: shadow == restored real cache
}
static void Diag71BeforeStep(unsigned which) // diag71: slice -> Step transition
{
 if(!Diag71SyncActiveCpu(which) || diag71RealAuth[which])
  return; // consecutive Steps already run on the authoritative real cache
 Diag71SyncShadowToReal(which);
 diag71SyncToReal[which]++;
 diag71RealAuth[which] = true;
}
static void Diag71BeforeSlice(unsigned which) // diag71: Step -> slice transition
{
 if(!Diag71SyncActiveCpu(which) || !diag71RealAuth[which])
  return; // shadow already authoritative
 Diag71SyncRealToShadow(which);
 diag71SyncToShadow[which]++;
 diag71RealAuth[which] = false;
}
void Diag64AdjustTS(int delta) // diag64: per-frame rebase, beside SH7095_mem_timestamp
{
 for(unsigned i = 0; i < 2; i++)
 {
  Diag64Cpu& c = diag64Cpu[i];
  if(c.ma_until > -100000000) c.ma_until += delta;
  if(c.write_finish > -100000000) c.write_finish += delta;
  if(c.sdram_finish > -100000000) c.sdram_finish += delta;
  if(c.last_mem_time > -100000000) c.last_mem_time += delta;
 }
}
int Diag64TcacheValue(void) { return diag64Tcache.load(std::memory_order_relaxed) ? 1 : 0; } // diag64
int Diag66TcScaleValue(void) { return diag66TcScale.load(std::memory_order_relaxed); } // diag66
void SS_SetDiagTcScale(int percent) // diag66: clamp to a sane probe range
{
 if(percent < 25) percent = 25;
 if(percent > 1600) percent = 1600;
 diag66TcScale.store(percent, std::memory_order_relaxed);
}
void SS_SetDiagTcache(bool enabled) // diag64
{
 diag64Tcache.store(enabled, std::memory_order_relaxed);
#if defined(__aarch64__)
 if(diag64_tcache != (enabled ? 1 : 0))
 {
  diag64_tcache = enabled ? 1 : 0;
  Diag64Reset(); // diag64: cold tags on either transition
  if(diagSH2DynarecInitDone)
  {
   diag64_tcache_apply_map(); // diag64: trap/untrap RAM pages now
   diag27NeedHardFlush = true; // diag64: can_direct/store fast path are baked into blocks
  }
 }
#endif
}
int Diag68VcacheValue(void) { return diag68Vcache.load(std::memory_order_relaxed) ? 1 : 0; } // diag68
void SS_SetDiagVcache(bool enabled) // diag68
{
 if(enabled)
  SS_SetDiagTcache(true); // diag68: visibility needs the trap path (also cold-resets)
 diag68Vcache.store(enabled, std::memory_order_relaxed);
 Diag64Reset(); // diag68: cold tags+data on either transition
 if(enabled)
  Diag68SyncFromCpu(); // diag68: keep data-array scratchpad contents
}
void Diag64Format(char* buf, unsigned bufsize) // diag64
{
 int n70 = snprintf(buf, bufsize, "tc=%d mw=%d scale=%d who=%d vc=%d vcwho=%d vcsync=%d vcbios=%d sync=%lld/%lld,%lld/%lld m=%lld/%lld/%lld,%lld/%lld/%lld,%lld s=%lld/%lld/%lld,%lld/%lld/%lld,%lld kick=%lld debt=%lld/%lld stale=%lld/%lld arr=%lld/%lld,%lld/%lld",
  Diag64TcacheValue(), DiagSH2DynarecMemWaitValue(), Diag66TcScaleValue(), Diag67TcWhoValue(), Diag68VcacheValue(), Diag70VcWhoValue(), Diag71VcSyncValue(), Diag71VcBiosValue(), diag71SyncToReal[0], diag71SyncToShadow[0], diag71SyncToReal[1], diag71SyncToShadow[1], // diag66 // diag67 // diag68 // diag70 // diag71
  diag64Cpu[0].rd_hit, diag64Cpu[0].rd_miss, diag64Cpu[0].rd_thr,
  diag64Cpu[0].wr_hit, diag64Cpu[0].wr_miss, diag64Cpu[0].wr_thr, diag64Cpu[0].charge,
  diag64Cpu[1].rd_hit, diag64Cpu[1].rd_miss, diag64Cpu[1].rd_thr,
  diag64Cpu[1].wr_hit, diag64Cpu[1].wr_miss, diag64Cpu[1].wr_thr, diag64Cpu[1].charge,
  Diag64Kicks, diag65DebtTotal[0], diag65DebtTotal[1], diag64Cpu[0].stale_rd, diag64Cpu[1].stale_rd, diag64Cpu[0].array_rd, diag64Cpu[0].array_wr, diag64Cpu[1].array_rd, diag64Cpu[1].array_wr); // diag65 // diag68
 // diag70: top stale-read line addresses per CPU (slave spin target).
 for(unsigned i = 0; i < 2 && n70 > 0 && (unsigned)n70 < bufsize; i++)
 {
  int idx[16]; for(int j = 0; j < 16; j++) idx[j] = j;
  for(int a = 0; a < 16; a++) for(int b = a + 1; b < 16; b++)
   if(diag64Cpu[i].stale_addr_cnt[idx[b]] > diag64Cpu[i].stale_addr_cnt[idx[a]]) { int t = idx[a]; idx[a] = idx[b]; idx[b] = t; }
  n70 += snprintf(buf + n70, bufsize - n70, " staleaddr%c=", i ? 's' : 'm');
  bool any = false;
  for(int j = 0; j < 4; j++)
  {
   const int k = idx[j];
   if(!diag64Cpu[i].stale_addr_cnt[k]) break;
   if((unsigned)n70 >= bufsize) break;
   n70 += snprintf(buf + n70, bufsize - n70, "%s%08x:%lld", any ? "," : "", diag64Cpu[i].stale_addr[k], diag64Cpu[i].stale_addr_cnt[k]);
   any = true;
  }
  if(!any && (unsigned)n70 < bufsize) n70 += snprintf(buf + n70, bufsize - n70, "-");
 }
 if(n70 > 0 && (unsigned)n70 < bufsize) // diag72
  n70 += snprintf(buf + n70, bufsize - n70, " ph=%d,%d chg=%lld/%lld de=%d/%lld vb=%d/%lld",
   Diag72TcWhereHValue(), Diag72TcWhereOValue(), diag72ChargeH, diag72ChargeO,
   Diag72DmaEndDelayValue(), diag72DmaEndDelayed, Diag72VbSyncValue(), diag72VbSyncCatchUps);
}
// diag64: RAM ranges the dynarec direct-maps (memory_map), cached and
// cache-through mirrors. Returns 0=BIOS, 1=Low, 2=High, -1=not RAM;
// through=1 for the 0x2xxxxxxx mirror.
static int Diag64RamKind(uint32 addr, int& through) // diag64
{
 through = 0;
 if(addr < 0x00100000) return 0;
 if(addr >= 0x00200000 && addr < 0x00300000) return 1;
 if(addr >= 0x06000000 && addr < 0x08000000) return 2;
 if(addr >= 0x20200000 && addr < 0x20300000) { through = 1; return 1; }
 if(addr >= 0x26000000 && addr < 0x28000000) { through = 1; return 2; }
 return -1;
}
static int Diag64FindWay(Diag64Cpu& c, uint32 addr, uint32 atm) // diag64
{
 const unsigned ena = (addr >> 4) & 0x3F;
 if(c.last_way >= 0 && (addr & ~0xFU) == c.last_line && c.tag[ena][c.last_way] == atm)
  return c.last_way; // diag64: last-line fast path (validated against the tag)
 for(int w = 0; w < 4; w++)
  if(c.tag[ena][w] == atm)
  {
   c.last_line = addr & ~0xFU;
   c.last_way = w;
   return w;
  }
 return -1;
}
template<unsigned which>
static void Diag64KickCheck(void) // diag64: bound mem_timestamp lead like diag35
{
 if(diag16ExecCPU != (int)which)
  return;
 const int cc = which ? slave_cc : master_cc;
 int32 elapsed = diagSH2DynarecSliceBudget + cc;
 if(elapsed < 0) elapsed = 0;
 if(elapsed > diagSH2DynarecSliceBudget) elapsed = diagSH2DynarecSliceBudget;
 elapsed += diag65Debt[which]; // diag65: debt already taken is not new lead
 if(SH7095_mem_timestamp - (diagSH2DynarecSliceStartTS + elapsed) > 256)
 {
  Diag64Kicks++;
  diag29_int_yield((int)which);
 }
}
// diag64: charge one RAM access. kind/through from Diag64RamKind,
// size = access bytes. Updates shadow MA/write_finish/sdram/last_mem
// and raises SH7095_mem_timestamp to cover the stall.
template<unsigned which>
static int Diag64Charge(uint32 addr, int kind, int through, unsigned size, bool is_write, bool& filled) // diag64 // diag68: returns hit/filled way or -1
{
 filled = false; // diag68
 int result_way = -1; // diag68
 if(!Diag67ChargeCpu(which) && !diag68Vcache.load(std::memory_order_relaxed)) return -1; // diag67: excluded CPU uncharged // diag68: vcache needs tag/data on both CPUs, tcwho ignored then
 Diag64Cpu& c = diag64Cpu[which];
 const int32 mem_before = SH7095_mem_timestamp;
 const int32 ts = std::max<int32>(CPU[which].timestamp, c.ma_until); // FetchIF MA stall
 const uint8 ccr = CPU[which].CCR;
 const bool cacheable = !through && (ccr & SH7095::CCR_CE);
 const uint32 atm = addr & (0x7FFFFU << 10);
 const unsigned ena = (addr >> 4) & 0x3F;
 // Bus waits (sh7095.inc BSC_BusRead/Write + BusRW_DB_CS0/CS3).
 // diag66: diag65 combined (tc1/mw4) only reached gap ~6,000 of the
 // ~9,494 target, so the unit price itself is short (or part of the
 // handler path never traps). Scale the miss-fill / through /
 // write-through waits by tcscale percent to find the price that
 // lands the gap; hit MA (+1) is not scaled.
 int scale = diag66TcScale.load(std::memory_order_relaxed); // diag66
 bool diag72Handler = false; // diag72
 if(which == 0 && (diag72TcWhereH.load(std::memory_order_relaxed) || diag72TcWhereO.load(std::memory_order_relaxed))) // diag72
 {
  diag72Handler = (((unsigned)master_reg[16] >> 4) & 0xF) == 0xF; // diag72: SR.I==15 in handler
  scale = diag72Handler ? diag72TcWhereH.load(std::memory_order_relaxed) : diag72TcWhereO.load(std::memory_order_relaxed); // diag72
 }
 const int half_wait = (kind == 0) ? 8 : 7; // BIOS / Low per 16-bit half
 const int single_wait = (((kind == 2) ? (is_write ? 2 : 7)
                       : half_wait * (size == 4 ? 2 : 1)) * scale + 50) / 100; // diag66
 const int fill_wait = (((kind == 2) ? 7 : half_wait * 8) * scale + 50) / 100; // diag66: CS3 burst +0; CS0 ignores BurstHax
 if(!is_write)
 {
  int way = cacheable ? Diag64FindWay(c, addr, atm) : -1;
  if(way >= 0) // hit
  {
   result_way = way; // diag68
   c.rd_hit++;
   c.lru[ena] = (c.lru[ena] & Diag64LruUpdate[way].AND) | Diag64LruUpdate[way].OR;
   c.ma_until = std::max<int32>(c.ma_until, ts + 1);
  }
  else
  {
   const bool fill = cacheable && !(ccr & SH7095::CCR_OD);
   int32 mem = std::max<int32>(SH7095_mem_timestamp, ts);
   if(mem == c.last_mem_time && ((c.last_mem_addr ^ (addr & 0x7FFFFFFU)) & 0x06000000U))
    mem++; // BSC_BusRead last_mem adjustment
   if(kind == 2 && mem < c.sdram_finish)
    mem = c.sdram_finish;
   mem += fill ? fill_wait : single_wait;
   if(fill)
   {
    c.rd_miss++;
    way = Diag64LruReplace[c.lru[ena] & ((ccr & SH7095::CCR_TW) ? 0x1 : 0x3F)];
    if(way >= 0)
    {
     result_way = way; filled = true; // diag68
     c.tag[ena][way] = atm;
     c.lru[ena] = (c.lru[ena] & Diag64LruUpdate[way].AND) | Diag64LruUpdate[way].OR;
     c.last_line = addr & ~0xFU;
     c.last_way = way;
    }
   }
   else
    c.rd_thr++;
   c.ma_until = std::max<int32>(c.ma_until, mem + 1);
   c.last_mem_addr = addr & 0x7FFFFFFU;
   c.last_mem_type = 1;
   c.last_mem_time = mem;
   if(SH7095_mem_timestamp < mem)
    SH7095_mem_timestamp = mem;
  }
 }
 else
 {
  int way = cacheable ? Diag64FindWay(c, addr, atm) : -1;
  if(way >= 0)
  {
   result_way = way; // diag68
   c.wr_hit++;
   c.lru[ena] = (c.lru[ena] & Diag64LruUpdate[way].AND) | Diag64LruUpdate[way].OR;
  }
  else if(cacheable)
   c.wr_miss++; // no allocate
  else
   c.wr_thr++;
  c.ma_until = std::max<int32>(c.ma_until, std::max<int32>(ts + 1, c.write_finish + 1));
  int32 mem = std::max<int32>(SH7095_mem_timestamp, ts);
  if(mem == c.last_mem_time && c.last_mem_type)
   mem++; // BSC_BusWrite last_mem adjustment
  if(kind == 2 && mem < c.sdram_finish)
   mem = c.sdram_finish;
  mem += single_wait;
  if(kind == 2)
   c.sdram_finish = mem + (2 * scale + 50) / 100; // diag66: write-through serialization price
  c.write_finish = mem;
  c.last_mem_addr = addr & 0x7FFFFFFU;
  c.last_mem_type = 0;
  c.last_mem_time = mem;
  if(SH7095_mem_timestamp < mem)
   SH7095_mem_timestamp = mem;
 }
 if(SH7095_mem_timestamp < c.ma_until)
  SH7095_mem_timestamp = c.ma_until; // slice-exit pull + IO timestamps see the stall
 if(SH7095_mem_timestamp > mem_before)
 {
  c.charge += SH7095_mem_timestamp - mem_before;
  if(which == 0) { if(diag72Handler) diag72ChargeH += SH7095_mem_timestamp - mem_before; else diag72ChargeO += SH7095_mem_timestamp - mem_before; } // diag72
 }
 Diag64KickCheck<which>();
 return result_way; // diag68
}
template<unsigned which, typename T>
static T Diag64RamRead(uint32 addr, int kind) // diag64: direct physical read, visibility unchanged
{
 if(kind == 2) return ne16_rbo_be<T>(WorkRAMH, addr & 0xFFFFF);
 if(kind == 1) return ne16_rbo_be<T>(WorkRAML, addr & 0xFFFFF);
 return ne16_rbo_be<T>(BIOSROM, addr & 0x7FFFF);
}
template<unsigned which, typename T>
static void Diag64RamWrite(uint32 addr, int kind, T val) // diag64
{
 if(kind == 2) ne16_wbo_be<T>(WorkRAMH, addr & 0xFFFFF, val);
 else if(kind == 1) ne16_wbo_be<T>(WorkRAML, addr & 0xFFFFF, val);
 // BIOS writes are ignored by the bus (timing still charged).
 Diag57NoteBusWrite(addr, sizeof(T)); // diag57: flag watch hook, as in BusRW_DB_CS0/CS3
}

// diag68: shadow line data accessors (guest byte order).
template<typename T>
static T Diag68LineRead(const uint8* line, uint32 addr) // diag68
{
 const uint8* b = line + (addr & 0xF);
 if(sizeof(T) == 1) return (T)b[0];
 if(sizeof(T) == 2) return (T)(((unsigned)b[0] << 8) | b[1]);
 return (T)(((uint32)b[0] << 24) | ((uint32)b[1] << 16) | ((uint32)b[2] << 8) | b[3]);
}
template<typename T>
static void Diag68LineWrite(uint8* line, uint32 addr, T val) // diag68
{
 uint8* b = line + (addr & 0xF);
 if(sizeof(T) == 1) b[0] = (uint8)val;
 else if(sizeof(T) == 2) { b[0] = (uint8)(val >> 8); b[1] = (uint8)val; }
 else { b[0] = (uint8)(val >> 24); b[1] = (uint8)(val >> 16); b[2] = (uint8)(val >> 8); b[3] = (uint8)val; }
}
template<unsigned which>
static void Diag68FillLine(uint32 addr, int kind, int way) // diag68: load 16B line from physical RAM
{
 Diag64Cpu& c = diag64Cpu[which];
 const unsigned ena = (addr >> 4) & 0x3F;
 const uint32 base = addr & ~0xFU;
 for(unsigned i = 0; i < 16; i += 4)
 {
  const uint32 v = Diag64RamRead<which, uint32>(base + i, kind);
  Diag68LineWrite<uint32>(c.data[ena][way], i, v);
 }
}
// diag68: address/data array access on the shadow (regions 3/4/6),
// formulas verbatim from sh7095.inc Cache_*Array.
template<unsigned which, typename T>
static T Diag68ArrayRead(uint32 addr) // diag68
{
 Diag64Cpu& c = diag64Cpu[which];
 c.array_rd++;
 const unsigned ena = (addr >> 4) & 0x3F;
 if((addr >> 29) == 3)
 {
  const unsigned way = (CPU[which].CCR >> 6) & 0x3;
  return (T)((c.tag[ena][way] & (0x7FFFFU << 10)) | ((~c.tag[ena][way] & 1) << 2) | (c.lru[ena] << 4));
 }
 const unsigned way = (addr >> 10) & 0x3;
 return Diag68LineRead<T>(c.data[ena][way], addr);
}
template<unsigned which, typename T>
static void Diag68ArrayWrite(uint32 addr, T val) // diag68
{
 Diag64Cpu& c = diag64Cpu[which];
 c.array_wr++;
 const unsigned ena = (addr >> 4) & 0x3F;
 if((addr >> 29) == 3)
 {
  const unsigned way = (CPU[which].CCR >> 6) & 0x3;
  c.tag[ena][way] = (addr & (0x7FFFFU << 10)) | (!(addr & 0x4));
  c.lru[ena] = (val >> 4) & 0x3F;
  c.last_way = -1;
 }
 else
 {
  const unsigned way = (addr >> 10) & 0x3;
  Diag68LineWrite<T>(c.data[ena][way], addr, val);
 }
}

template<unsigned which, typename T>
static T DiagSH2DynarecBusRead(uint32 addr)
{
 SH7095& cpu = CPU[which];
 DiagSH2DynarecSyncBusTS<which>(); // PERFDIAG diag14
 if(diag64Tcache.load(std::memory_order_relaxed)) // diag64
 {
  int through;
  const int kind = Diag64RamKind(addr, through);
  if(kind >= 0)
  {
   // diag64: was direct-mapped before, so no diag24 catch-up (that
   // would change ordering vs the diag63 baseline); charge shadow
   // cache timing and read physical RAM directly.
   bool filled = false; // diag68
   const int way = Diag64Charge<which>(addr, kind, through, sizeof(T), false, filled); // diag68
   Diag65AbsorbLead<which>(); // diag65
   if(Diag71VisibleKind(which, kind) && way >= 0) // diag68: visibility // diag70: vcwho scope // diag71: vcbios
   {
    if(filled)
     Diag68FillLine<which>(addr, kind, way);
    Diag64Cpu& c = diag64Cpu[which];
    const T ret = Diag68LineRead<T>(c.data[(addr >> 4) & 0x3F][way], addr);
    if(!filled && ret != Diag64RamRead<which, T>(addr, kind))
    {
     c.stale_rd++; // diag68: hit returned a value physical RAM no longer holds
     const uint32 la = addr & ~0xFU; // diag70: top stale line addrs
     int slot = -1, empty = -1, minslot = 0;
     for(int j = 0; j < 16; j++)
     {
      if(c.stale_addr_cnt[j] && c.stale_addr[j] == la) { slot = j; break; }
      if(!c.stale_addr_cnt[j] && empty < 0) empty = j;
      if(c.stale_addr_cnt[j] < c.stale_addr_cnt[minslot]) minslot = j;
     }
     if(slot < 0) { slot = empty >= 0 ? empty : minslot; c.stale_addr[slot] = la; c.stale_addr_cnt[slot] = 0; }
     c.stale_addr_cnt[slot]++;
    }
    return ret;
   }
   return Diag64RamRead<which, T>(addr, kind);
  }
  if(Diag70VisibleCpu(which) && // diag68: shadow array access // diag70: vcwho scope
     ((addr >> 29) == 3 || (addr >> 29) == 4 || (addr >> 29) == 6))
  {
   Diag65AbsorbLead<which>();
   return Diag68ArrayRead<which, T>(addr);
  }
  if((addr >> 29) == 2 || (addr >> 29) == 5) // diag64: associative purge, shadow tag too
  {
   Diag64Cpu& c = diag64Cpu[which];
   const uint32 atm = addr & (0x7FFFFU << 10);
   const unsigned ena = (addr >> 4) & 0x3F;
   for(int w = 0; w < 4; w++)
    if(c.tag[ena][w] == atm)
     c.tag[ena][w] |= 1;
   if((addr & ~0xFU) == c.last_line)
    c.last_way = -1;
  }
 }
 Diag24BusCatchUp(addr); // PERFDIAG diag24
 T ret;
 switch(addr >> 29)
 {
  case 0: ret = cpu.MemReadRT<which, 0, false, T, 0, false, false>(addr); break;
  case 1: ret = cpu.MemReadRT<which, 0, false, T, 1, false, false>(addr); break;
  case 2: ret = cpu.MemReadRT<which, 0, false, T, 2, false, false>(addr); break;
  case 3: ret = cpu.MemReadRT<which, 0, false, T, 3, false, false>(addr); break;
  case 4: ret = cpu.MemReadRT<which, 0, false, T, 4, false, false>(addr); break;
  case 5: ret = cpu.MemReadRT<which, 0, false, T, 5, false, false>(addr); break;
  case 6: ret = cpu.MemReadRT<which, 0, false, T, 6, false, false>(addr); break;
  default: ret = cpu.MemReadRT<which, 0, false, T, 7, false, false>(addr); break;
 }
 Diag29CheckInterrupt<which>(); // PERFDIAG diag29
 Diag35CheckRace<which>(); // PERFDIAG diag35
 Diag65AbsorbLead<which>(); // diag65: bus wait lead becomes stall debt
 return ret;
}

template<unsigned which, typename T>
static void DiagSH2DynarecBusWrite(uint32 addr, T val)
{
 SH7095& cpu = CPU[which];
 DiagSH2DynarecSyncBusTS<which>(); // PERFDIAG diag14
 if(diag64Tcache.load(std::memory_order_relaxed)) // diag64
 {
  int through;
  const int kind = Diag64RamKind(addr, through);
  if(kind >= 0)
  {
   bool filled = false; // diag68
   const int way = Diag64Charge<which>(addr, kind, through, sizeof(T), true, filled); // diag64: see BusRead // diag68
   Diag65AbsorbLead<which>(); // diag65
   if(Diag71VisibleKind(which, kind) && way >= 0) // diag68: update line on hit // diag70: vcwho scope // diag71: vcbios
    Diag68LineWrite<T>(diag64Cpu[which].data[(addr >> 4) & 0x3F][way], addr, val);
   Diag64RamWrite<which, T>(addr, kind, val); // diag68: always write through
   return;
  }
  if(Diag70VisibleCpu(which) && // diag68: shadow array access // diag70: vcwho scope
     ((addr >> 29) == 3 || (addr >> 29) == 4 || (addr >> 29) == 6))
  {
   Diag65AbsorbLead<which>();
   Diag68ArrayWrite<which, T>(addr, val);
   return;
  }
  if((addr >> 29) == 2 || (addr >> 29) == 5) // diag64: associative purge, shadow tag too
  {
   Diag64Cpu& c = diag64Cpu[which];
   const uint32 atm = addr & (0x7FFFFU << 10);
   const unsigned ena = (addr >> 4) & 0x3F;
   for(int w = 0; w < 4; w++)
    if(c.tag[ena][w] == atm)
     c.tag[ena][w] |= 1;
   if((addr & ~0xFU) == c.last_line)
    c.last_way = -1;
  }
  else if((addr >> 29) == 7 && (addr & 0xFF) == 0x92 && (val & SH7095::CCR_CP)) // diag64: CCR purge
   Diag64PurgeCpu(diag64Cpu[which]);
 }
 Diag24BusCatchUp(addr); // PERFDIAG diag24
 // PERFDIAG diag31: count VDP2-region writes issued at/after the VDP2
 // event time; with diag31 on, CheckEventsByMemTS in BBusRW_DB queues
 // the due DRAW_LINE(s) before this write reaches the render queue.
 if(diag31Vdp2EventOrder.load(std::memory_order_relaxed) &&
    (addr & 0x1FFFFFFF) >= 0x05E00000 && (addr & 0x1FFFFFFF) < 0x05FC0000 &&
    events[SS_EVENT_VDP2].event_time != SS_EVENT_DISABLED_TS &&
    SH7095_mem_timestamp >= events[SS_EVENT_VDP2].event_time)
  DiagSH2DynarecDiag31Vdp2EventWrites++;
 // PERFDIAG diag32: VDP2 writes per CPU + guest-time inversion vs the
 // other CPU's last VDP2 write (see diag32MasterLead64).
 if((addr & 0x1FFFFFFF) >= 0x05E00000 && (addr & 0x1FFFFFFF) < 0x05FC0000)
 {
  DiagSH2DynarecDiag32Vdp2Writes[which]++;
  const int32 otherTS = diag32LastVdp2WriteTS[which ^ 1];
  if(otherTS >= 0 && (int32)SH7095_mem_timestamp < otherTS)
  {
   DiagSH2DynarecDiag32Inversions++;
   if(otherTS - (int32)SH7095_mem_timestamp > DiagSH2DynarecDiag32MaxInversion)
    DiagSH2DynarecDiag32MaxInversion = otherTS - (int32)SH7095_mem_timestamp;
  }
  diag32LastVdp2WriteTS[which] = (int32)SH7095_mem_timestamp;
 }
 switch(addr >> 29)
 {
  case 0: cpu.MemWriteRT<which, 0, T, 0, false>(addr, val); break;
  case 1: cpu.MemWriteRT<which, 0, T, 1, false>(addr, val); break;
  case 2: cpu.MemWriteRT<which, 0, T, 2, false>(addr, val); break;
  case 3: cpu.MemWriteRT<which, 0, T, 3, false>(addr, val); break;
  case 4: cpu.MemWriteRT<which, 0, T, 4, false>(addr, val); break;
  case 5: cpu.MemWriteRT<which, 0, T, 5, false>(addr, val); break;
  case 6: cpu.MemWriteRT<which, 0, T, 6, false>(addr, val); break;
  default: cpu.MemWriteRT<which, 0, T, 7, false>(addr, val); break;
 }
 Diag29CheckInterrupt<which>(); // PERFDIAG diag29
 Diag35CheckRace<which>(); // PERFDIAG diag35
 Diag65AbsorbLead<which>(); // diag65: bus wait lead becomes stall debt
}

extern "C" {
// PERFDIAG diag9: MappedMemory*Nocache entry points for the dynarec.
uint8 MappedMemoryReadByteNocache(DiagSH2DynarecSH2* sh, uint32 addr)
{ return (sh == SSH2) ? DiagSH2DynarecBusRead<1, uint8>(addr) : DiagSH2DynarecBusRead<0, uint8>(addr); }
uint16 MappedMemoryReadWordNocache(DiagSH2DynarecSH2* sh, uint32 addr)
{ return (sh == SSH2) ? DiagSH2DynarecBusRead<1, uint16>(addr) : DiagSH2DynarecBusRead<0, uint16>(addr); }
uint32 MappedMemoryReadLongNocache(DiagSH2DynarecSH2* sh, uint32 addr)
{ return (sh == SSH2) ? DiagSH2DynarecBusRead<1, uint32>(addr) : DiagSH2DynarecBusRead<0, uint32>(addr); }
void MappedMemoryWriteByteNocache(DiagSH2DynarecSH2* sh, uint32 addr, uint8 val)
{ if(sh == SSH2) DiagSH2DynarecBusWrite<1, uint8>(addr, val); else DiagSH2DynarecBusWrite<0, uint8>(addr, val); }
void MappedMemoryWriteWordNocache(DiagSH2DynarecSH2* sh, uint32 addr, uint16 val)
{ if(sh == SSH2) DiagSH2DynarecBusWrite<1, uint16>(addr, val); else DiagSH2DynarecBusWrite<0, uint16>(addr, val); }
void MappedMemoryWriteLongNocache(DiagSH2DynarecSH2* sh, uint32 addr, uint32 val)
{ if(sh == SSH2) DiagSH2DynarecBusWrite<1, uint32>(addr, val); else DiagSH2DynarecBusWrite<0, uint32>(addr, val); }
} // extern "C"

// PERFDIAG diag9: may this CPU enter generated code right now?
template<unsigned which>
static bool DiagSH2DynarecCanRun(const SH7095& cpu)
{
 if(which == 0 && diag17MasterInterp.load(std::memory_order_relaxed)) // PERFDIAG diag17
  return false;
 if(which == 1 && diag17SlaveInterp.load(std::memory_order_relaxed)) // PERFDIAG diag17
  return false;
 if(diagSH2DynarecCooldownFrames[which] > 0) // PERFDIAG diag10
  return false;
 if(diag19BlacklistAny[which]) // PERFDIAG diag19: skip scan until first bogus block
  for(unsigned i = 0; i < 16; i++) // PERFDIAG diag10
   if(diagSH2DynarecBlacklist[which][i] == cpu.PC - 4)
    return false;
 if(cpu.timestamp == SS_EVENT_DISABLED_TS)
  return false;
 if(cpu.EPending)
  return false;
 if(!diag19PipeDirty[which] && (cpu.Pipe_ID >> 24) >= 0x7e) // pseudo-op or delay-slot state; PERFDIAG diag19: deferred pipeline is normal by construction
  return false;
 if(cpu.Standby || (cpu.SBYCR & 0x80)) // SLEEP standby entry is interpreter-only
  return false;
 const uint32 pc = cpu.PC - 4;
 if(pc & 1)
  return false;
 const uint32 a = pc & ~0x20000000U; // strip cache-through bit
 // PERFDIAG diag36: semantics guard at slice entry. Blocks end before
 // suspect insns (sh2_dynarec.c), so entry PC can be one; Step it on
 // the interpreter instead of compiling/running it in generated code.
 if(diag36SemanticsGuard.load(std::memory_order_relaxed) &&
    (a < 0x00100000 || (a >= 0x00200000 && a < 0x00300000) || (a >= 0x06000000 && a < 0x08000000)))
 {
  const uint16 op = (a < 0x00100000) ? ne16_rbo_be<uint16>(BIOSROM, a & 0x7FFFE)
                  : (a < 0x00300000) ? ne16_rbo_be<uint16>(WorkRAML, a & 0xFFFFE)
                                     : ne16_rbo_be<uint16>(WorkRAMH, a & 0xFFFFE);
  const bool suspect = (op & 0xF00F) == 0x3004 || // DIV1
                       (op & 0xF00F) == 0x000F || // MAC.L
                       (op & 0xF00F) == 0x400F || // MAC.W
                       (op & 0xF00F) == 0x0007 || // MUL.L
                       (op & 0xF00F) == 0x2007 || // DIV0S
                       (op & 0xF00F) == 0x200E || (op & 0xF00F) == 0x200F || // MULU.W/MULS.W
                       (op & 0xF00F) == 0x3005 || (op & 0xF00F) == 0x300D || // DMULU.L/DMULS.L
                       (op & 0xF0FF) == 0x401B || // TAS.B
                       op == 0x0009 || op == 0x001B || op == 0x002B || // DIV0U/SLEEP/RTE
                       (op & 0xFF00) == 0xC300; // TRAPA
  if(suspect)
  {
   Diag36SemanticsSteps++;
   return false;
  }
 }
 return a < 0x00100000 ||
        (a >= 0x00200000 && a < 0x00300000) ||
        (a >= 0x06000000 && a < 0x08000000) ||
        (a & 0xFFF80000) == 0x05C00000 ||
        (a & 0xFFF00000) == 0x05E00000;
}

// PERFDIAG diag9: run one CPU for up to (bound - timestamp) cycles of
// generated code, or one interpreter Step when it cannot enter (or the
// budget is already spent). steps counts interpreter steps plus a
// consumed/2 pseudo-step estimate for slices, keeping the PERFDIAG2
// master/slave split meaningful.
template<unsigned which>
static void DiagSH2DynarecRunOrStep(sscpu_timestamp_t bound, uint32_t& steps)
{
 SH7095& cpu = CPU[which];
 if(cpu.timestamp == SS_EVENT_DISABLED_TS)
  return;
 // PERFDIAG diag12: cap every slice at Slack cycles. The slave's bound is
 // the master's timestamp, which can leap far ahead on DMA/event handling;
 // an uncapped slave slice then runs thousands of cycles with no events or
 // interrupts delivered, racing past command/flag handshakes (stage-load
 // transition failure) and into stale state (boot crashes).
 const sscpu_timestamp_t budget0 = std::min<sscpu_timestamp_t>(bound, cpu.timestamp + Diag18Slack<which>()) - cpu.timestamp; // PERFDIAG diag18
 // PERFDIAG diag20: deduct the previous slice's overshoot (see
 // diag20OvershootCarry). Only for full-size slices; near an event the
 // bound already limits the lead. Floor of 4 keeps progress guaranteed.
 sscpu_timestamp_t budget = budget0;
 if(budget >= 16 && diag20OvershootCarry[which] > 0)
 {
  budget -= diag20OvershootCarry[which];
  if(budget < 4)
   budget = 4;
 }
 // PERFDIAG diag28: TO's whole VDP2 window is still garbled while VF2
 // is clean. Remaining ordering difference vs the interpreter: a slice
 // bounded by the next event can still overshoot past it (block-end cc
 // checks), so a VBlank/HBlank interrupt handler that programs the
 // VDP2 window/line-scroll registers runs late and its writes land
 // after lines they were meant to precede have been queued. The
 // interpreter stops at the event. Restore that boundary for VDP2
 // events only: within 128 cycles of the VDP2 event, interpreter-Step
 // instead of slicing. Other events (SCSP etc.) keep slicing, so the
 // speed cost is bounded; d28vdp2step counts the steps taken.
 const bool diag28NearVdp2 = diag28Vdp2Boundary.load(std::memory_order_relaxed) &&
  events[SS_EVENT_VDP2].event_time != SS_EVENT_DISABLED_TS &&
  events[SS_EVENT_VDP2].event_time > cpu.timestamp &&
  events[SS_EVENT_VDP2].event_time - cpu.timestamp <= 128;
 if(diag28NearVdp2)
  DiagSH2DynarecDiag28Vdp2BoundarySteps++;
 if(budget <= 0 || diag28NearVdp2 || !DiagSH2DynarecCanRun<which>(cpu))
 {
  if(which == 0) { static unsigned d55step = 0; if((++d55step & 511) == 0) Diag55SampleMasterPC(cpu.PC - 4); } // diag55: thinned Step-path sampling (Master Interp)
  if(which == 0) Diag62NoteMasterPC(cpu.PC - 4); // diag62: exact Step PC
  Diag19BeforeStep(which); // PERFDIAG diag19: materialize deferred purge/pipeline
  Diag71BeforeStep(which); // diag71: handler Step sees the shadow's cache, effects copy back at next slice
  diag16ExecCPU = (int)which; // PERFDIAG diag16: mid-Step state is not reentrant
  cpu.Step<which, false, false>();
  diag16ExecCPU = -1; // PERFDIAG diag16
  diag19CacheDirty[which ^ 1] = true; // PERFDIAG diag19: Step writes stale the other cache
  steps++;
  return;
 }
 DiagSH2DynarecSH2* const shim = &diagSH2DynarecSH2[which];
 int* const reg = which ? slave_reg : master_reg;
 memcpy(reg, cpu.R, 16 * sizeof(int)); // PERFDIAG diag19
 reg[16] = (int)cpu.SR;
 reg[17] = (int)cpu.GBR;
 reg[18] = (int)cpu.VBR;
 reg[19] = (int)cpu.MACH;
 reg[20] = (int)cpu.MACL;
 reg[21] = (int)cpu.PR;
 shim->NumberOfInterrupts = 0; // interrupts stay Mednafen's (see header comment)
 shim->isIdle = 0;
 shim->isSleeping = 0;
 const sscpu_timestamp_t start_ts = cpu.timestamp;
 const uint32 diag10_start_pc = cpu.PC - 4; // PERFDIAG diag10
 if(which == 0) Diag55SampleMasterPC(diag10_start_pc); // diag55: slice-start PC sampling
 if(which == 0) Diag62NoteMasterPC(diag10_start_pc); // diag62
 if(which == 0 && (diag58SpinYield.load(std::memory_order_relaxed) || diag58MasterCycleCapK.load(std::memory_order_relaxed) > 0)) // diag58/61
 {
  bool skip = false;
  if(diag58MasterCycleCapK.load(std::memory_order_relaxed) > 0 && diag58MasterCycles >= (long long)diag58MasterCycleCapK.load(std::memory_order_relaxed) * 1000 - diag58CapDebt) // diag61
  { skip = true; Diag58CapSkips++; } // diag58 B
  if(diag58SpinYield.load(std::memory_order_relaxed))
  {
   if(diag10_start_pc == diag58SpinPC) diag58SpinCount++;
   else { diag58SpinPC = diag10_start_pc; diag58SpinCount = 0; }
   if(diag58SpinCount >= 8 && !skip) { skip = true; Diag58SpinYields++; diag58SpinCount = 0; } // diag58 A
  }
  if(skip && bound > cpu.timestamp)
  {
   cpu.timestamp = bound; // diag58: yield to next event without executing
   steps++;
   return;
  }
 }
 const int diag10_bogus_before = drc_bogus_count; // PERFDIAG diag10
 diagSH2DynarecSliceStartTS = start_ts;
 diagSH2DynarecSliceBudget = (int32)budget; // PERFDIAG diag14
 diag65Debt[which] = 0; // diag65: stall debt is per-slice
 if(SH7095_mem_timestamp < start_ts)
  SH7095_mem_timestamp = start_ts;
 // PERFDIAG diag20: resume-IP reuse (diag19) DISABLED. Root cause of
 // "bands fixed first time, back afterwards": a cc stub for an internal
 // branch adds `count` (ccadj compensation) to cc before slice exit and
 // subtracts it again in the stub continuation after resume. That pair
 // assumes the original frame loop's cc carry; diag9 glue resets cc=0
 // and DynarecRunSlice subtracts the fresh budget, so resuming into the
 // continuation grants count extra cycles on top of the budget (count =
 // cycles from the last unconditional jump to the branch, easily tens to
 // hundreds). The first slice at a PC takes the SetPC path (exact
 // budget); every later slice at the same PC resumed with the extra
 // grant, so the master lead grew past the nominal 32 only once the
 // select-screen code was warm. Always SetPC (diag18 behaviour); the
 // hash lookup cost is accepted and offset by the diag20 catch-up
 // removal. diag19Resume* state is kept but unused.
 (void)diag19ResumeValid[which]; // PERFDIAG diag20
 Diag71BeforeSlice(which); // diag71: Step effects (fills/writes/purges/array) enter the shadow
 SH2DynarecSetPC(shim, cpu.PC - 4); // may compile the entry block
 DiagSH2DynarecDiag19Slices++; // PERFDIAG diag19
 (which ? slave_cc : master_cc) = 0;
 diag31_kick_taint[which] = 0; // PERFDIAG diag31: cc is genuine guest time until a kick yield rewrites it
 diag16ExecCPU = (int)which; // PERFDIAG diag16: state in host regs during slice
 Diag56DynarecExecCPU = (int)which; // diag56
 DynarecRunSlice(which, (uint32)budget);
 Diag56DynarecExecCPU = -1; // diag56
 diag16ExecCPU = -1; // PERFDIAG diag16
 DynarecFRTExec((uint32)budget); // settle kick/left/owed into cc
 const int cc = which ? slave_cc : master_cc;
 const int64 nominal_consumed = (int64)budget + cc; // diag65: before stall debt
 int64 consumed = nominal_consumed;
 if(Diag64TcacheValue())
  consumed += diag65Debt[which]; // diag65: stall debt is guest time spent
 if(consumed < 1)
  consumed = 1;
 { // PERFDIAG diag20: overshoot carry + stats (see diag20OvershootCarry)
  const int64 overshoot = nominal_consumed - (int64)budget; // diag65: debt is not overshoot
  diag20OvershootCarry[which] = overshoot > 0 ? (int)std::min<int64>(overshoot, 64) : 0;
  if(overshoot > DiagSH2DynarecDiag20MaxOvershoot[which])
   DiagSH2DynarecDiag20MaxOvershoot[which] = (int)overshoot;
  if(overshoot > 32)
   DiagSH2DynarecDiag20Over32[which]++;
 }
 steps += (uint32_t)(consumed / 2);
 if(which == 0) diag58MasterCycles += consumed; // diag58
 if(cpu.timestamp == SS_EVENT_DISABLED_TS)
 {
  diag19ResumeValid[which] = false; // PERFDIAG diag19
  diag19PipeDirty[which] = false; // PERFDIAG diag19
  return; // slave turned off by an event during the slice; state already reset
 }
 memcpy(cpu.R, reg, 16 * sizeof(int)); // PERFDIAG diag19
 cpu.SR = (uint32)reg[16] & 0x3F3;
 cpu.GBR = (uint32)reg[17];
 cpu.VBR = (uint32)reg[18];
 cpu.MACH = (uint32)reg[19];
 cpu.MACL = (uint32)reg[20];
 cpu.PR = (uint32)reg[21];
 const sscpu_timestamp_t end_ts = start_ts + (sscpu_timestamp_t)consumed;
 if(cpu.timestamp < end_ts)
  cpu.timestamp = end_ts;
 // PERFDIAG diag24: charge bus wait states to the executing CPU. Bus
 // glue accesses advance the shared SH7095_mem_timestamp by their wait
 // states (LowRAM +7, BIOS +8, SCU/VDP paths, slave penalty), and the
 // interpreter's cpu.timestamp follows it (instruction fetch sets
 // timestamp = SH7095_mem_timestamp), so wait time is guest time the
 // CPU does not execute through. The glue only set cpu.timestamp to
 // start+consumed, leaving it permanently behind the event timeline:
 // the CPU then executes extra instructions per frame period (TO
 // fast-forward feel + repeated Start input on a light title, while
 // host-bound VF2 merely races). Pull cpu.timestamp up to
 // mem_timestamp, capped at 256 cycles per slice so an event/DMA jump
 // of mem_timestamp cannot skip unbounded execution; the uncapped lag
 // is logged (d24lag) to check the cap is not hiding dilation.
 if(SH7095_mem_timestamp > cpu.timestamp)
 {
  const int32 lag = SH7095_mem_timestamp - cpu.timestamp;
  if(lag > DiagSH2DynarecDiag24LagMax[which])
   DiagSH2DynarecDiag24LagMax[which] = lag;
  // PERFDIAG diag25: pull the FULL lag, no 256 cap. diag24's cap left
  // cpu.timestamp permanently behind the event timeline whenever one
  // slice accumulated >256 wait cycles (bulk VRAM/SCSP uploads in a
  // 512-cycle slice do), so the CPU kept executing extra instructions
  // per frame period -- TO's fast-forward/repeated-input symptom
  // survived diag24 while VF2 (host-bound, fewer waits per slice)
  // was fixed. The interpreter's timestamp follows mem_timestamp
  // without a cap; if an event/DMA jump pushed mem_timestamp past
  // the slice bound, eff_ts already takes the max and the event
  // handler fires next, same as the interpreter path. Slices where
  // the old cap would have bitten are counted (d25lag256).
  if(lag > 256)
   DiagSH2DynarecDiag25LagOver256[which]++; // PERFDIAG diag25
  cpu.timestamp += lag;
  DiagSH2DynarecDiag24Pull[which] += lag;
 }
 // Normalize the pipeline: PC = next execution PC + 4, Pipe_ID/Pipe_IF
 // refetched (non-FULL FetchIF semantics), EPending folded into Pipe_ID
 // exactly as DoID does so the interpreter pseudo-op takes it next.
 const uint32 next_pc = which ? slave_pc : master_pc;
 // PERFDIAG diag10: a bogus BRA-self block was compiled during this slice
 // and the CPU is sitting in it. Blacklist the address (interpreter Steps
 // there), drop the cached loop, and count it for the perf log.
 if(drc_bogus_count != diag10_bogus_before)
 {
  DiagSH2DynarecBogusEvents++;
  diag19BlacklistAny[which] = true; // PERFDIAG diag19
  diag19ResumeValid[which] = false; // PERFDIAG diag19
  const uint32 bad = drc_bogus_last_addr;
  diagSH2DynarecBlacklist[which][diagSH2DynarecBlacklistPos[which]++ & 15] = bad;
  if(next_pc != bad)
   diagSH2DynarecBlacklist[which][diagSH2DynarecBlacklistPos[which]++ & 15] = next_pc;
  SH2DynarecWriteNotify(bad & ~0xFFFU, 0x1000);
  printf("dynarec: bogus block cpu%u addr=%08x next=%08x, blacklisted\n", which, bad, next_pc);
 }
 // PERFDIAG diag12: watchdog removed. A legit idle/polling loop returns
 // the same start/end PC every slice (idle-yield design), so it tripped
 // on normal waits (slave SR IMASK=F polling a mailbox flag; VF2 log
 // dynwatch=1 with kick=0) and its invalidate-all/blacklist/cooldown
 // churned timing during loads. Bogus BRA-self blocks are detected and
 // blacklisted separately above (dynbogus).
 // PERFDIAG diag12: recalc pending interrupts before the next entry
 // check, so an interrupt unmasked inside the slice is seen by CanRun
 // (EPending) and taken by the interpreter pseudo-op immediately, not
 // after one more slice that may re-mask it.
 // PERFDIAG diag19: FRT/WDT update only when its next-event time was
 // crossed (or never computed). FRT_WDT_NextTS is the absolute time of
 // the next OCR/WDT event; register writes/reads and SetFTI update and
 // recalc it themselves at bus-access time, and Step checks the same
 // condition, so skipping while timestamp < NextTS changes nothing
 // observable. Pipeline rebuild and cache purge are deferred to
 // Diag19BeforeStep (see diag19 state above).
 if(cpu.timestamp >= cpu.FRT_WDT_NextTS || cpu.FRT_WDT_NextTS == 0x7FFFFFFF)
 {
  cpu.FRT_WDT_Update();
  cpu.FRT_WDT_Recalc_NET();
 }
 cpu.RecalcPendingIntPEX(); // SR mask may have changed inside the slice
 cpu.PC = next_pc + 4;
 cpu.Pipe_ID = 0x0009; // PERFDIAG diag19: placeholder NOP until Diag19BeforeStep rebuilds
 diag19PipeDirty[which] = true; // PERFDIAG diag19
 diag19PipePC[which] = next_pc; // PERFDIAG diag19
 diag19CacheDirty[0] = diag19CacheDirty[1] = true; // PERFDIAG diag19: generated RAM writes stale both caches
 if(!diag19BlacklistAny[which] || drc_bogus_count == diag10_bogus_before) // PERFDIAG diag19
 {
  diag19ResumeValid[which] = true; // PERFDIAG diag19
  diag19ResumePC[which] = next_pc; // PERFDIAG diag19
  diag19ResumeGen[which] = diag19_dynarec_gen; // PERFDIAG diag19
 }
}
#else
// PERFDIAG diag9: dynarec is arm64-only; elsewhere the toggle is inert.
DiagSH2DynarecSnapshot DiagSH2DynarecSnap; // PERFDIAG diag11
DiagSH2DynarecSnapshot DiagSH2DynarecWatchSnap; // PERFDIAG diag11
int DiagSH2DynarecWatchSnapValid = 0; // PERFDIAG diag11
int DiagSH2DynarecWatchCPU = -1; // PERFDIAG diag12
int DiagSH2DynarecKickWrites = 0; // PERFDIAG diag11
int DiagSH2DynarecKickMerged = 0; // PERFDIAG diag11
bool DiagSH2DynarecActive(void) { return false; }
static void DynarecFrameTick(void) { } // non-arm64 stub (RunLoop reference)
static int diagSH2DynarecCooldownFrames[2] = {0, 0}; // non-arm64 stub
static void DiagSH2DynarecCapture(DiagSH2DynarecSnapshot&) { } // non-arm64 stub
static void Diag49SetItemNum(const char*) { } // non-arm64 stub (cachefix is dynarec-only)
void Diag51DmaSyncCatchUp(void) { } // non-arm64 stub
void SS_SetDiagTcWhere(int, int) { } // non-arm64 stub
void SS_SetDiagDmaEndDelay(int) { } // non-arm64 stub
int Diag72DmaEndDelayValue(void) { return 0; } // non-arm64 stub
void SS_SetDiagVbSync(bool) { } // non-arm64 stub
void Diag72NoteDmaEndDelayed(void) { } // non-arm64 stub
void Diag72VbSyncCatchUp(void) { } // non-arm64 stub
static void Diag19BeforeInterpRunLoop(void) { } // PERFDIAG diag19
static void Diag19StateAction(bool) { } // PERFDIAG diag19
void DiagSH2DynarecCatchUpOther(void) { } // PERFDIAG diag16
void SS_SetDiagTcache(bool) { } // diag64 (non-arm64 stub)
int Diag64TcacheValue(void) { return 0; } // diag64 (non-arm64 stub)
void SS_SetDiagTcScale(int) { } // diag66 (non-arm64 stub)
int Diag66TcScaleValue(void) { return 100; } // diag66 (non-arm64 stub)
void SS_SetDiagTcWho(int) { } // diag67 (non-arm64 stub)
void SS_SetDiagVcache(bool) { } // diag68 (non-arm64 stub)
void Diag68SyncFromCpu(void) { } // diag68 (non-arm64 stub)
int Diag68VcacheValue(void) { return 0; } // diag68 (non-arm64 stub)
void SS_SetDiagVcWho(int) { } // diag70 (non-arm64 stub)
int Diag70VcWhoValue(void) { return 0; } // diag70 (non-arm64 stub)
void SS_SetDiagVcSync(bool) { } // diag71 (non-arm64 stub)
int Diag71VcSyncValue(void) { return 0; } // diag71 (non-arm64 stub)
void SS_SetDiagVcBios(bool) { } // diag71 (non-arm64 stub)
int Diag71VcBiosValue(void) { return 0; } // diag71 (non-arm64 stub)
int Diag67TcWhoValue(void) { return 0; } // diag67 (non-arm64 stub)
void Diag64Reset(void) { } // diag64 (non-arm64 stub)
void Diag64AdjustTS(int) { } // diag64 (non-arm64 stub)
void Diag64Format(char* buf, unsigned bufsize) { snprintf(buf, bufsize, "tc=0"); } // diag64 (non-arm64 stub)
void DiagSH2DynarecWriteNotify(uint32, uint32) { }
void DiagSH2DynarecVramWrite(int, uint32, uint32) { }
static void DiagSH2DynarecInvalidateAll(void) { }
static bool DiagSH2DynarecEnsureInit(void) { return false; }
template<unsigned which>
static void DiagSH2DynarecRunOrStep(sscpu_timestamp_t, uint32_t& steps)
{
 CPU[which].Step<which, false, false>();
 steps++;
}
#endif

#if defined(__GNUC__) && !defined(__clang__)
 #pragma GCC push_options
 #pragma GCC optimize("O2,no-unroll-loops,no-peel-loops,no-crossjumping")
#endif
template<bool EmulateICache, bool DebugMode>
static INLINE int32 RunLoop_INLINE(EmulateSpecStruct* espec)
{
 sscpu_timestamp_t eff_ts = 0;
 uint32_t perfDiag6StepsM = 0, perfDiag6StepsS = 0; // PERFDIAG diag6

 for(unsigned c = 0; c < 2; c++)
  CPU[c].SetDebugMode(DebugMode);

 // PERFDIAG diag19: interpreter paths Step both CPUs; materialize any
 // deferred cache purge / pipeline rebuild from dynarec slices first.
 if(EmulateICache || DebugMode || !DiagSH2DynarecEnabled())
  Diag19BeforeInterpRunLoop();
 // PERFDIAG diag9 (diagnostic-only): SH2 dynarec slices (see the glue
 // above). Non-FULL, non-Debug only; takes precedence over diag8.
 if(!EmulateICache && !DebugMode && DiagSH2DynarecEnsureInit())
 {
  DynarecFrameTick(); // PERFDIAG diag10: per-frame dynarec maintenance
  for(unsigned c = 0; c < 2; c++) // PERFDIAG diag10
   if(diagSH2DynarecCooldownFrames[c] > 0)
    diagSH2DynarecCooldownFrames[c]--;
  do
  {
   SMPC_ProcessSlaveOffOn();
   Running = true;
   ForceEventUpdates(eff_ts);
   do
   {
    const uint64_t perfDiag6SegStart = PerfDiag6::nowTicks();
    const uint64_t perfDiag6SegBuckets = PerfDiag6::bucketSum();
    while(MDFN_LIKELY(eff_ts < next_event_ts && Running > 0))
    {
     // PERFDIAG diag21: slave-first order probe (see diag21SlaveFirst).
     // Slave runs its slice first (bound = eff + slave slack, capped at
     // the next event), then the master catches up to the slave's
     // timestamp, inverting the usual master lead. Falls back to the
     // normal order while the slave is off/disabled. EHL-exit requests
     // (Running <= 0) stop both sides, as in the normal order.
     if(diag21SlaveFirst.load(std::memory_order_relaxed) && CPU[1].timestamp != SS_EVENT_DISABLED_TS)
     {
      const sscpu_timestamp_t bound = std::min<sscpu_timestamp_t>(next_event_ts, eff_ts + Diag18Slack<1>()); // PERFDIAG diag21
      while(MDFN_LIKELY(Running > 0 && CPU[1].timestamp != SS_EVENT_DISABLED_TS && CPU[1].timestamp < bound))
       DiagSH2DynarecRunOrStep<1>(bound, perfDiag6StepsS);
      while(MDFN_LIKELY(Running > 0 && CPU[1].timestamp != SS_EVENT_DISABLED_TS && CPU[0].timestamp < CPU[1].timestamp))
      {
       DiagSH2DynarecRunOrStep<0>(CPU[1].timestamp, perfDiag6StepsM);
       CPU[0].DMA_BusTimingKludge();
      }
      if(CPU[1].timestamp == SS_EVENT_DISABLED_TS && Running > 0)
      {
       // Slave turned off mid-iteration: advance the master normally
       // so eff_ts still reaches the next event.
       const sscpu_timestamp_t mbound = std::min<sscpu_timestamp_t>(next_event_ts, eff_ts + Diag18Slack<0>()); // PERFDIAG diag21
       DiagSH2DynarecRunOrStep<0>(mbound, perfDiag6StepsM);
       CPU[0].DMA_BusTimingKludge();
      }
     }
     else
     {
      const sscpu_timestamp_t bound = std::min<sscpu_timestamp_t>(next_event_ts, eff_ts + Diag18Slack<0>()); // PERFDIAG diag18
      DiagSH2DynarecRunOrStep<0>(bound, perfDiag6StepsM);
      CPU[0].DMA_BusTimingKludge();
      // PERFDIAG diag11: do not run the slave after an EHL-exit request
      // (e.g. SSHOFF pending); the outer loop processes slave off/on.
      while(MDFN_LIKELY(Running > 0 && CPU[1].timestamp != SS_EVENT_DISABLED_TS && CPU[0].timestamp > CPU[1].timestamp))
       DiagSH2DynarecRunOrStep<1>(CPU[0].timestamp, perfDiag6StepsS);
     }
     eff_ts = CPU[0].timestamp;
     if(SH7095_mem_timestamp > eff_ts)
      eff_ts = SH7095_mem_timestamp;
     else
      SH7095_mem_timestamp = eff_ts;
    }
    PerfDiag6::acc[PerfDiag6::B_SH2] += (PerfDiag6::nowTicks() - perfDiag6SegStart) - (PerfDiag6::bucketSum() - perfDiag6SegBuckets);
    PerfDiag6::cnt[PerfDiag6::B_SH2]++;
   } while(MDFN_LIKELY(EventHandler(eff_ts)));
  } while(MDFN_LIKELY(Running != 0));
  DiagSH2DynarecCapture(DiagSH2DynarecSnap); // PERFDIAG diag11: per-frame snapshot for perf log
  PerfDiag6::stepsM += perfDiag6StepsM;
  PerfDiag6::stepsS += perfDiag6StepsS;
  return eff_ts;
 }

 // PERFDIAG diag8 (diagnostic-only): slave SH-2 on a worker thread,
 // chunk-synchronized with the master (see DiagSH2WorkerMain above).
 if(!DebugMode && DiagSH2ParallelEnabled())
 {
  do
  {
   SMPC_ProcessSlaveOffOn();
   Running = true;
   ForceEventUpdates(eff_ts);
   for(;;)
   {
    const sscpu_timestamp_t chunkTarget = eff_ts + DiagSH2ChunkCycles;
    DiagSH2StartSlave(chunkTarget, EmulateICache);
    const uint64_t perfDiag6SegStart = PerfDiag6::nowTicks();
    const uint64_t perfDiag6SegBuckets = PerfDiag6::bucketSum();
    do
    {
     CPU[0].Step<0, EmulateICache, false>();
     perfDiag6StepsM++;
     CPU[0].DMA_BusTimingKludge();
     eff_ts = CPU[0].timestamp;
     if(SH7095_mem_timestamp > eff_ts)
      eff_ts = SH7095_mem_timestamp;
     else
      SH7095_mem_timestamp = eff_ts;
    } while(MDFN_LIKELY(eff_ts < next_event_ts && eff_ts < chunkTarget));
    PerfDiag6::acc[PerfDiag6::B_SH2] += (PerfDiag6::nowTicks() - perfDiag6SegStart) - (PerfDiag6::bucketSum() - perfDiag6SegBuckets);
    PerfDiag6::cnt[PerfDiag6::B_SH2]++;
    perfDiag6StepsS += DiagSH2WaitSlave();
    if(eff_ts >= next_event_ts && !EventHandler(eff_ts))
     break;
   }
  } while(MDFN_LIKELY(Running != 0));
  PerfDiag6::stepsM += perfDiag6StepsM;
  PerfDiag6::stepsS += perfDiag6StepsS;
  return eff_ts;
 }

 //printf("%d %d\n", SH7095_mem_timestamp, CPU[0].timestamp);
 do
 {
  SMPC_ProcessSlaveOffOn();
  //
  //
  Running = true;
  ForceEventUpdates(eff_ts);
  do
  {
   // PERFDIAG diag6: time the CPU segment (until next event); component
   // bucket time accumulated inside (nested event calls from memory
   // handlers) is subtracted so SH2 is the residual.
   const uint64_t perfDiag6SegStart = PerfDiag6::nowTicks();
   const uint64_t perfDiag6SegBuckets = PerfDiag6::bucketSum();
   do
   {
    if(DebugMode)
    {
     DBG_SetEffTS(eff_ts);
     DBG_CPUHandler<0>();
    }

    CPU[0].Step<0, EmulateICache, DebugMode>();
    perfDiag6StepsM++; // PERFDIAG diag6
    CPU[0].DMA_BusTimingKludge();

    if(EmulateICache)
    {
     if(DebugMode)
      CPU[1].RunSlaveUntil_Debug(CPU[0].timestamp);
     else
      CPU[1].RunSlaveUntil(CPU[0].timestamp);
    }
    else
    {
     while(MDFN_LIKELY(CPU[0].timestamp > CPU[1].timestamp))
     {
      if(DebugMode)
       DBG_CPUHandler<1>();

      CPU[1].Step<1, false, DebugMode>();
      perfDiag6StepsS++; // PERFDIAG diag6
     }
    }

    eff_ts = CPU[0].timestamp;
    if(SH7095_mem_timestamp > eff_ts)
     eff_ts = SH7095_mem_timestamp;
    else
     SH7095_mem_timestamp = eff_ts;
   } while(MDFN_LIKELY(eff_ts < next_event_ts));
   // PERFDIAG diag6: close CPU segment accounting
   PerfDiag6::acc[PerfDiag6::B_SH2] += (PerfDiag6::nowTicks() - perfDiag6SegStart) - (PerfDiag6::bucketSum() - perfDiag6SegBuckets);
   PerfDiag6::cnt[PerfDiag6::B_SH2]++;
  } while(MDFN_LIKELY(EventHandler(eff_ts)));
 } while(MDFN_LIKELY(Running != 0));
 PerfDiag6::stepsM += perfDiag6StepsM; // PERFDIAG diag6
 PerfDiag6::stepsS += perfDiag6StepsS;

 //printf(" End: %d %d -- %d\n", SH7095_mem_timestamp, CPU[0].timestamp, eff_ts);
 return eff_ts;
}

template<bool EmulateICache>
static NO_INLINE MDFN_HOT int32 RunLoop(EmulateSpecStruct* espec)
{
 return RunLoop_INLINE<EmulateICache, false>(espec);
}

template<bool EmulateICache>
static NO_INLINE MDFN_COLD int32 RunLoop_Debug(EmulateSpecStruct* espec)
{
 return RunLoop_INLINE<EmulateICache, true>(espec);
}

#if defined(__GNUC__) && !defined(__clang__)
 #pragma GCC pop_options
#endif

// Must not be called within an event or read/write handler.
void SS_Reset(bool powering_up)
{
 Diag53ResetCumulative(); // diag53: frame/cumulative counters restart with the guest
 SH7095_BusLock = 0;

 if(powering_up)
 {
  memset(WorkRAML, 0x00, sizeof(WorkRAML));	// TODO: Check
  memset(WorkRAMH, 0x00, sizeof(WorkRAMH));	// TODO: Check
 }

 if(powering_up)
 {
  CPU[0].TruePowerOn();
  CPU[1].TruePowerOn();
 }

 SCU_Reset(powering_up);
 CPU[0].Reset(powering_up);

 if(ActiveCartType == CART_STV)
  STVIO_Reset(powering_up);	// Must call before SMPC_Reset();

 SMPC_Reset(powering_up);

 VDP1::Reset(powering_up);
 VDP2::Reset(powering_up);

 CDB_Reset(powering_up);

 SOUND_Reset(powering_up);

 CART_Reset(powering_up);

 DiagSH2DynarecInvalidateAll(); // PERFDIAG diag9
}

static EmulateSpecStruct* espec;
static bool AllowMidSync;
static int32 cur_clock_div;

static int64 UpdateInputLastBigTS;
static INLINE void UpdateSMPCInput(const sscpu_timestamp_t timestamp)
{
 int32 elapsed_time = (((int64)timestamp * cur_clock_div * 1000 * 1000) - UpdateInputLastBigTS) / (MDFNGameInfo->MasterClock / MDFN_MASTERCLOCK_FIXED(1));

 UpdateInputLastBigTS += (int64)elapsed_time * (MDFNGameInfo->MasterClock / MDFN_MASTERCLOCK_FIXED(1));

 if(ActiveCartType == CART_STV)
  STVIO_UpdateInput(elapsed_time);

 SMPC_UpdateInput(elapsed_time);
}

static sscpu_timestamp_t MidSync(const sscpu_timestamp_t timestamp)
{
 PerfDiag6::Scope perfDiag6Scope(PerfDiag6::B_MIDSYNC); // PERFDIAG diag6
 //printf("MidSync request(allowed=%d) @%d line=%d\n", AllowMidSync, timestamp, VDP2::PeekLine());

 if(AllowMidSync)
 {
  //
  // Don't call SOUND_Update() here, it's not necessary and will subtly alter emulation behavior from the perspective of the emulated program
  // (which is not a problem in and of itself, but it's preferable to keep settings from altering emulation behavior when they don't need to).
  //
  //printf("MidSync: %d\n", VDP2::PeekLine());
  if(!espec->NeedSoundReverse)
  {
   espec->SoundBufSize += SOUND_FlushOutput(espec->SoundBuf + (espec->SoundBufSize * 2), espec->SoundBufMaxSize - espec->SoundBufSize, espec->NeedSoundReverse);
   espec->MasterCycles = timestamp * cur_clock_div;
  }
  //printf("%d\n", espec->SoundBufSize);

  SMPC_UpdateOutput();
  //
  //
  MDFN_MidSync(espec);
  //
  //
  UpdateSMPCInput(timestamp);

  AllowMidSync = false;
 }

 return SS_EVENT_DISABLED_TS;
}

static void Emulate(EmulateSpecStruct* espec_arg)
{
 // PERFDIAG diag6: frame total + residual accounting
 const uint64_t perfDiag6FrameStart = PerfDiag6::nowTicks();
 const uint64_t perfDiag6FrameSH2 = PerfDiag6::acc[PerfDiag6::B_SH2];
 const uint64_t perfDiag6FrameBuckets = PerfDiag6::bucketSum();
 int32 end_ts;

 espec = espec_arg;
 AllowMidSync = true;
 MDFNGameInfo->mouse_sensitivity = MDFN_GetSettingF("ss.input.mouse_sensitivity");

 cur_clock_div = SMPC_StartFrame(espec);
 UpdateSMPCInput(0);
 VDP2::StartFrame(espec, cur_clock_div == 61);
 SOUND_StartFrame(espec->SoundRate / espec->soundmultiplier, MDFN_GetSettingUI("ss.scsp.resamp_quality"));
 SOUND_SetMuted(!espec->SoundBuf);
 CART_SetCPUClock(MDFNGameInfo->MasterClock / MDFN_MASTERCLOCK_FIXED(1), cur_clock_div);
 espec->SoundBufSize = 0;
 espec->MasterCycles = 0;
 espec->soundmultiplier = 1;
 //
 //
 //
#ifdef WANT_DEBUGGER
 #define RLTDAT(eic) RunLoop_Debug<eic>
#else
 #define RLTDAT(eic) RunLoop<eic>
#endif
 static int32 (*const rltab[2][2])(EmulateSpecStruct*) =
 {
  //DebugMode=false  DebugMode=true
  { RunLoop<false>, RLTDAT(false) },	// EmulateICache=false
  { RunLoop<true>,  RLTDAT(true)  },	// EmulateICache=true
 };
#undef RLTDAT
 end_ts = rltab[NeedEmuICache][DBG_NeedCPUHooks()](espec);
 assert(end_ts >= 0);
 ForceEventUpdates(end_ts);
 //
 SMPC_EndFrame(espec, end_ts);
 //
 //
 //
 RebaseTS(end_ts);

 CDB_ResetTS();
 SOUND_AdjustTS(-end_ts);
 VDP1::AdjustTS(-end_ts);
 VDP2::AdjustTS(-end_ts);
 SMPC_ResetTS();
 SCU_AdjustTS(-end_ts);
 CART_AdjustTS(-end_ts);

 UpdateInputLastBigTS -= (int64)end_ts * cur_clock_div * 1000 * 1000;
 //
 SH7095_mem_timestamp -= end_ts; // Update before CPU[n].AdjustTS()
 Diag64AdjustTS(-end_ts); // diag64: shadow MA/write_finish/sdram timestamps rebase with it
 //
 for(unsigned c = 0; c < 2; c++)
  CPU[c].AdjustTS(-end_ts);

 //printf("B=% 7d M=% 7d S=% 7d\n", SH7095_mem_timestamp, CPU[0].timestamp, CPU[1].timestamp);
 //
 //
 //
 espec->MasterCycles = end_ts * cur_clock_div;
 espec->SoundBufSize += SOUND_FlushOutput(espec->SoundBuf + (espec->SoundBufSize * 2), espec->SoundBufMaxSize - espec->SoundBufSize, espec->NeedSoundReverse);
 espec->NeedSoundReverse = false;
 MDFN_MidSync(espec); // finish audio output
 //
 //
 //
 SMPC_UpdateOutput();
 //
 //
 //
 // PERFDIAG diag6: close frame accounting
 {
  const uint64_t total = PerfDiag6::nowTicks() - perfDiag6FrameStart;
  const uint64_t accounted = (PerfDiag6::acc[PerfDiag6::B_SH2] - perfDiag6FrameSH2) + (PerfDiag6::bucketSum() - perfDiag6FrameBuckets);
  PerfDiag6::acc[PerfDiag6::B_TOTAL] += total;
  PerfDiag6::acc[PerfDiag6::B_OTHER] += (total > accounted) ? (total - accounted) : 0;
  PerfDiag6::cnt[PerfDiag6::B_TOTAL]++;
 }
}

static void OutputMIDI(uint8 v)
{
 if(v != 0x1B)
 {
  fputc(v, stdout);
  fflush(stdout);
 }
}

//
//
//

static MDFN_COLD void Cleanup(void)
{
 CART_Kill();

 DBG_Kill();
 VDP1::Kill();
 VDP2::Kill();
 SOUND_Kill();
 CDB_Kill();

 DBGCDInterfaces.clear();
 cdifs = NULL;
}

static MDFN_COLD bool IsSaturnDisc(const uint8* sa32k)
{
 if(sha256(&sa32k[0x100], 0xD00) != "96b8ea48819cfa589f24c40aa149c224c420dccf38b730f00156efe25c9bbc8f"_sha256)
  return false;

 if(memcmp(&sa32k[0], "SEGA SEGASATURN ", 16))
  return false;

 return true;
}

static INLINE void CalcGameID(uint8* id_out16, uint8* fd_id_out16, char* sgid, char* sgname, char* sgarea)
{
 std::unique_ptr<uint8[]> buf(new uint8[2048]);
 md5_context mctx;

 mctx.starts();

 for(size_t x = 0; x < cdifs->size(); x++)
 {
  auto* c = (*cdifs)[x];
  CDUtility::TOC toc;

  c->ReadTOC(&toc);

  mctx.update_u32_as_lsb(toc.first_track);
  mctx.update_u32_as_lsb(toc.last_track);
  mctx.update_u32_as_lsb(toc.disc_type);

  for(unsigned i = 1; i <= 100; i++)
  {
   const auto& t = toc.tracks[i];

   mctx.update_u32_as_lsb(t.adr);
   mctx.update_u32_as_lsb(t.control);
   mctx.update_u32_as_lsb(t.lba);
   mctx.update_u32_as_lsb(t.valid);
  }

  for(unsigned i = 0; i < 512; i++)
  {
   if(c->ReadSectors(buf.get(), i, 1) >= 0x1)
   {
    if(i == 0)
    {
     char* tmp;
     memcpy(sgid, &buf[0x20], 16);
     sgid[16] = 0;
     if((tmp = strrchr(sgid, 'V')))
     {
      do
      {
       *tmp = 0;
      } while(tmp-- != sgid && (signed char)*tmp <= 0x20);
     }
     memcpy(sgname, &buf[0x60], 0x70);
     sgname[0x70] = 0;
     MDFN_zapctrlchars(sgname);
     MDFN_trim(sgname);

     memcpy(sgarea, &buf[0x40], 0x10);
     sgarea[0x10] = 0;
     MDFN_zapctrlchars(sgarea);
     MDFN_trim(sgarea);
    }

    mctx.update(buf.get(), 2048);
   }
  }

  if(x == 0)
  {
   md5_context fd_mctx = mctx;
   fd_mctx.finish(fd_id_out16);
  }
 }

 mctx.finish(id_out16);
}

//
// Remember to rebuild region database in db.cpp if changing the order of entries in this table(and be careful about game id collisions, e.g. with some Korean games).
//
static const struct
{
 const char c;
 const char* str;	// Community-defined region string that may appear in filename.
 unsigned region;
 const char* secstr;
} region_strings[] =
{
 // Listed in order of preference for multi-region games.
 { 'U', "USA", SMPC_AREA_NA,		"For USA and CANADA." },
 { 'J', "Japan", SMPC_AREA_JP,		"For JAPAN." },
 { 'K', "Korea", SMPC_AREA_KR,		"For KOREA." },

 { 'E', "Europe", SMPC_AREA_EU_PAL,	"For EUROPE." },
 { 'E', "Germany", SMPC_AREA_EU_PAL,	"For EUROPE." },
 { 'E', "France", SMPC_AREA_EU_PAL,	"For EUROPE." },
 { 'E', "Spain", SMPC_AREA_EU_PAL,	"For EUROPE." },

 { 'B', "Brazil", SMPC_AREA_CSA_NTSC,	"For BRAZIL." },

 { 'T', nullptr, SMPC_AREA_ASIA_NTSC,	"For TAIWAN and PHILIPINES." },
 { 'A', nullptr, SMPC_AREA_ASIA_PAL,	"For ASIA PAL area." },
 { 'L', nullptr, SMPC_AREA_CSA_PAL,	"For LATIN AMERICA." },
};

static INLINE uint64 GetPossibleRegions(const uint8* buf)
{
 uint64 cret = 0;
 uint64 sret = 0;

 for(unsigned i = 0; i < 16; i++)
 {
  for(auto const& rs : region_strings)
  {
   if(rs.c == buf[0x40 + i])
   {
    cret |= (uint64)1 << rs.region;
    break;
   }
  }
 }

 for(unsigned i = 0; i < 8; i++)
 {
  const uint8* const p = buf + 0xE00 + (i << 5);

  for(auto const& rs : region_strings)
  {
   uint8 td[32];

   memset(td, 0x20, sizeof(td));
   MDFN_en32msb(td + 0, 0xA00E0009);
   memcpy(td + 4, rs.secstr, std::min<size_t>(sizeof(td) - 4, strlen(rs.secstr)));

   //printf("[%.28s] [%.28s]\n", p + 4, td + 4);

   if(!memcmp(p, td, 32))
   {
    sret |= (uint64)1 << rs.region;
    break;
   }
  }
 }

 //printf("%016llx %016llx\n", (unsigned long long)cret, (unsigned long long)sret);

 return cret & sret;
}

// *region must remain unmodified when returning false
static INLINE bool GetRegion(unsigned* const region, const uint64 possible_regions)
{
 for(auto const& rs : region_strings)
 {
  if(possible_regions & ((uint64)1 << rs.region))
  {
   *region = rs.region;
   return true;
  }
 }

 return false;
}

static INLINE bool DetectRegion(unsigned* const region)
{
 std::unique_ptr<uint8[]> buf(new uint8[2048 * 16]);
 uint64 possible_regions = 0;

 for(auto& c : *cdifs)
 {
  if(c->ReadSectors(buf.get(), 0, 16) != 0x1)
   continue;

  if(!IsSaturnDisc(buf.get()))
   continue;

  possible_regions = GetPossibleRegions(buf.get());
  break;
 }

 return GetRegion(region, possible_regions);
}
#if 0
static MDFN_COLD bool DetectRegionByFN(const std::string& fn, unsigned* const region)
{
 std::string ss = fn;
 size_t cp_pos;
 uint64 possible_regions = 0;

 while((cp_pos = ss.rfind(')')) != std::string::npos && cp_pos > 0)
 {
  ss.resize(cp_pos);
  //
  size_t op_pos = ss.rfind('(');

  if(op_pos != std::string::npos)
  {
   for(auto const& rs : region_strings)
   {
    if(!rs.str)
     continue;

    size_t rs_pos = ss.find(rs.str, op_pos + 1);

    if(rs_pos != std::string::npos)
    {
     bool leading_ok = true;
     bool trailing_ok = true;

     for(size_t i = rs_pos - 1; i > op_pos; i--)
     {
      if(ss[i] == ',')
       break;
      else if(ss[i] != ' ')
      {
       leading_ok = false;
       break;
      }
     }

     for(size_t i = rs_pos + strlen(rs.str); i < ss.size(); i++)
     {
      if(ss[i] == ',')
       break;
      else if(ss[i] != ' ')
      {
       trailing_ok = false;
       break;
      }
     }

     if(leading_ok && trailing_ok)
      possible_regions |= (uint64)1 << rs.region;
    }
   }
  }
 }

 for(auto const& rs : region_strings)
 {
  if(possible_regions & ((uint64)1 << rs.region))
  {
   *region = rs.region;
   return true;
  }
 }

 return false;
}
#endif
static void MDFN_COLD InitCommon(unsigned cpucache_emumode, unsigned horrible_hacks, const unsigned cart_type, const unsigned smpc_area, Stream* boot_cart_rom_stream, GameFile* gf, const STVGameInfo* sgi = nullptr)
{
 const char* cart_rom_path_sname = nullptr;

 //
 // Handle debug overrides for CPU cache emulation mode and horrible hacks.
 //
 {
  unsigned ov_cpucache_emumode = MDFN_GetSettingUI("ss.dbg_cem");
  unsigned ov_horrible_hacks = MDFN_GetSettingMultiM("ss.dbg_hh");

  if(ov_cpucache_emumode != CPUCACHE_EMUMODE__COUNT)
   cpucache_emumode = ov_cpucache_emumode;

  if(ov_horrible_hacks != (unsigned)-1)
   horrible_hacks = ov_horrible_hacks;
 }

#ifdef MDFN_ENABLE_DEV_BUILD
 ss_dbg_mask = MDFN_GetSettingMultiM("ss.dbg_mask") | SS_DBG_ERROR;

 static const uint32 addrs[] =
 {
  0x280, 0x300, 0x304, 0x308, 0x30C, 0x310, 0x314, 0x318, 0x31C, 0x320, 0x324, 0x330, 0x334, 0x340, 0x344, 0x348,
  0x34C, 0x354, 0x358
 };

 static const uint32 wr_addrs[] = { 0x250, 0x348 };

 for(size_t i = 0; i < sizeof(addrs) / sizeof(addrs[0]); i++)
  BWMIgnoreAddr[0][addrs[i] & 0x1FF] = true;

 for(size_t i = 0; i < sizeof(wr_addrs) / sizeof(wr_addrs[0]); i++)
  BWMIgnoreAddr[1][wr_addrs[i] & 0x1FF] = true;
#endif

 //
 {
  const struct
  {
   unsigned mode;
   const char* name;
  } CPUCacheEmuModes[] =
  {
   { CPUCACHE_EMUMODE_DATA_CB,	_("Data only, with high-level bypass") },
   { CPUCACHE_EMUMODE_DATA,	_("Data only") },
   { CPUCACHE_EMUMODE_FULL,	_("Full") },
  };
  const char* cem = _("Unknown");

  for(auto const& ceme : CPUCacheEmuModes)
  {
   if(ceme.mode == cpucache_emumode)
   {
    cem = ceme.name;
    break;
   }
  }
  MDFN_printf(_("CPU Cache Emulation Mode: %s\n"), cem);
 }
 //
 if(horrible_hacks)
  MDFN_printf(_("Horrible hacks: %s\n"), DB_GetHHDescriptions(horrible_hacks).c_str());
 //
 {
  MDFN_printf(_("Region: 0x%01x\n"), smpc_area);
  const struct
  {
   const unsigned type;
   const char* name;
   const char* rom_path_sname;
  } CartNames[] =
  {
   { CART_NONE, _("None"), nullptr },

   { CART_BACKUP_MEM, _("Backup Memory"), nullptr },
   { CART_EXTRAM_1M, _("1MiB Extended RAM"), nullptr },
   { CART_EXTRAM_4M, _("4MiB Extended RAM"), nullptr },
   { CART_KOF95, _("King of Fighters '95 ROM"), "ss.cart.kof95_path" },
   { CART_ULTRAMAN, _("Ultraman ROM"), "ss.cart.ultraman_path" },
   { CART_AR4MP, _("Action Replay 4M Plus"), "ss.cart.satar4mp_path" },
   { CART_CS1RAM_16M, _("16MiB CS1 RAM"), nullptr },
   { CART_NLMODEM, _("Netlink Modem"), nullptr },
   { CART_BOOTROM, _("Bootable ROM"), nullptr }, 

   { CART_STV, _("ST-V"), nullptr },
  };
  const char* cn = _("Unknown");

  for(auto const& cne : CartNames)
  {
   if(cne.type == cart_type)
   {
    cn = cne.name;
    cart_rom_path_sname = cne.rom_path_sname;
    break;
   }
  }
  MDFN_printf(_("Cart: %s\n"), cn);
 }
 //
 NeedEmuICache = (cpucache_emumode == CPUCACHE_EMUMODE_FULL);
 for(unsigned c = 0; c < 2; c++)
 {
  CPU[c].Init((cpucache_emumode == CPUCACHE_EMUMODE_FULL), (cpucache_emumode == CPUCACHE_EMUMODE_DATA_CB));
  CPU[c].SetMD5((bool)c);
 }
 SH7095_mem_timestamp = 0;
 SH7095_DB = 0;

 ss_horrible_hacks = horrible_hacks;

 //
 // Initialize backup memory.
 // 
 if(cart_type == CART_STV)
 {
  memset(BackupRAM, 0x00, sizeof(BackupRAM));
 }
 else
 {
  memset(BackupRAM, 0x00, sizeof(BackupRAM));
  for(unsigned i = 0; i < 0x40; i++)
   BackupRAM[i] = BRAM_Init_Data[i & 0x0F];
 }

 // Call InitFastMemMap() before functions like SOUND_Init()
 InitFastMemMap();
 SS_SetPhysMemMap(0x00000000, 0x000FFFFF, BIOSROM, sizeof(BIOSROM));
 SS_SetPhysMemMap(0x00200000, 0x003FFFFF, WorkRAML, sizeof(WorkRAML), true);
 SS_SetPhysMemMap(0x06000000, 0x07FFFFFF, WorkRAMH, sizeof(WorkRAMH), true);
 MDFNMP_RegSearchable(0x00200000, sizeof(WorkRAML));
 MDFNMP_RegSearchable(0x06000000, sizeof(WorkRAMH));

 {
  std::unique_ptr<FileStream> cart_rom_stream;

  if(cart_rom_path_sname)
  {
   const std::string cart_rom_path = MDFN_MakeFName(MDFNMKF_FIRMWARE, 0, MDFN_GetSettingS(cart_rom_path_sname));

   try
   {
    cart_rom_stream.reset(new FileStream(cart_rom_path, FileStream::MODE_READ));
   }
   catch(MDFN_Error &)
   {
    throw MDFN_Error(0, _("Cartridge ROM file could not be opened. Please select it again in Options➔File Paths."));
   }
  }

  CART_Init(cart_type, cart_rom_stream ? cart_rom_stream.get() : boot_cart_rom_stream, gf, sgi);
  ActiveCartType = cart_type;
 }
 //
 //
 //
 const bool PAL = (smpc_area & SMPC_AREA__PAL_MASK) && (cart_type != CART_STV);
 const int32 MasterClock = PAL ? 1734687500 : 1746818182;	// NTSC: 1746818181.8181818181, PAL: 1734687500-ish
 const char* biospath_sname;
 int sls = MDFN_GetSettingI(PAL ? "ss.slstartp" : "ss.slstart");
 int sle = MDFN_GetSettingI(PAL ? "ss.slendp" : "ss.slend");
 const uint64 vdp2_affinity = MDFN_GetSettingUI("ss.affinity.vdp2");

 if(PAL)
 {
  sls += 16;
  sle += 16;
 }

 if(sls > sle)
  std::swap(sls, sle);

 if(cart_type == CART_STV)
 {
  if(smpc_area == SMPC_AREA_JP || smpc_area == SMPC_AREA_ASIA_NTSC)
   biospath_sname = "ss.bios_stv_jp";
  else if(smpc_area == SMPC_AREA_EU_PAL)
   biospath_sname = "ss.bios_stv_eu";
  else
   biospath_sname = "ss.bios_stv_na";
 }
 else
 {
  if(smpc_area == SMPC_AREA_JP || smpc_area == SMPC_AREA_ASIA_NTSC)
   biospath_sname = "ss.bios_jp";
  else
   biospath_sname = "ss.bios_na_eu";
 }

 {
  const std::string biospath = MDFN_MakeFName(MDFNMKF_FIRMWARE, 0, MDFN_GetSettingS(biospath_sname));
  std::unique_ptr<FileStream> BIOSFilePtr;
  try
  {
   BIOSFilePtr = std::make_unique<FileStream>(biospath, FileStream::MODE_READ);
  }
  catch(MDFN_Error &)
  {
   // e.g. settings restored from another app/install: the saved
   // content:// URI is present but this package has no access grant
   throw MDFN_Error(0, _("BIOS file could not be opened. Please select it again in Options➔File Paths."));
  }
  FileStream &BIOSFile = *BIOSFilePtr;

  if(BIOSFile.size() != 524288)
   throw MDFN_Error(0, _("BIOS file is of an incorrect size. Please select it again in Options➔File Paths."));

  BIOSFile.read(BIOSROM, 512 * 1024);
  BIOS_SHA256 = sha256(BIOSROM, 512 * 1024);

  if(MDFN_GetSettingB("ss.bios_sanity"))
  {
   static const struct
   {
    const char* fn;
    sha256_digest hash;
    const uint32 areas;
    bool stv;
   } BIOSDB[] =
   {
    { "sega1003.bin",  "cc1e1b7f88f1c6e6fc35994bae2c2292e06fdae258c79eb26a1f1391e72914a8"_sha256, (1U << SMPC_AREA_JP) | (1U << SMPC_AREA_ASIA_NTSC),		false },
    { "sega_100.bin",  "ae4058627bb5db9be6d8d83c6be95a4aa981acc8a89042e517e73317886c8bc2"_sha256, (1U << SMPC_AREA_JP) | (1U << SMPC_AREA_ASIA_NTSC),		false },
    { "sega_101.bin",  "dcfef4b99605f872b6c3b6d05c045385cdea3d1b702906a0ed930df7bcb7deac"_sha256, (1U << SMPC_AREA_JP) | (1U << SMPC_AREA_ASIA_NTSC),		false },
    { "sega_100a.bin", "87293093fad802fcff31fcab427a16caff1acbc5184899b8383b360fd58efb73"_sha256, (~0U) & ~((1U << SMPC_AREA_JP) | (1U << SMPC_AREA_ASIA_NTSC)),false },
    { "mpr-17933.bin", "96e106f740ab448cf89f0dd49dfbac7fe5391cb6bd6e14ad5e3061c13330266f"_sha256, (~0U) & ~((1U << SMPC_AREA_JP) | (1U << SMPC_AREA_ASIA_NTSC)),false },
   };
   std::string fnbase, fnext;
   std::string fn;

   NVFS.get_file_path_components(biospath, nullptr, &fnbase, &fnext);
   fn = fnbase + fnext;

   // Discourage people from renaming files instead of changing settings.
   for(auto const& dbe : BIOSDB)
   {
    if(fn == dbe.fn && BIOS_SHA256 != dbe.hash)
     throw MDFN_Error(0, _("The BIOS ROM data loaded from \"%s\" does not match what is expected by its filename(possibly due to erroneous file renaming by the user)."), MDFN_strhumesc(biospath).c_str());
   }

   for(auto const& dbe : BIOSDB)
   {
    if(BIOS_SHA256 == dbe.hash && !(dbe.areas & (1U << smpc_area)))
     throw MDFN_Error(0, _("The BIOS loaded from \"%s\" is the wrong BIOS for the region being emulated(possibly due to changing setting \"%s\" to point to the wrong file)."), MDFN_strhumesc(biospath).c_str(), biospath_sname);
   }

   for(auto const& dbe : BIOSDB)
   {
    if(BIOS_SHA256 == dbe.hash && (cart_type == CART_STV) != dbe.stv)
    {
     if(dbe.stv)
      throw MDFN_Error(0, _("The BIOS loaded from \"%s\" is an ST-V BIOS, but a Saturn BIOS is required for this game."), MDFN_strhumesc(biospath).c_str());
     else
      throw MDFN_Error(0, _("The BIOS loaded from \"%s\" is a Saturn BIOS, but an ST-V BIOS is required for this game."), MDFN_strhumesc(biospath).c_str()); 
    }
   }
  }
  //
  //
  if(cart_type == CART_STV)
  {
   for(unsigned i = 0; i < 262144; i++)
    BIOSROM[i] = MDFN_de16lsb(&BIOSROM[i]);
  }
  else
  {
   for(unsigned i = 0; i < 262144; i++)
    BIOSROM[i] = MDFN_de16msb(&BIOSROM[i]);
  }
 }

 MDFNGameInfo->MasterClock = MDFN_MASTERCLOCK_FIXED(MasterClock);

 SCU_Init();
 SMPC_Init(smpc_area, MasterClock, cart_type == CART_STV);

 if(cart_type == CART_STV)
  STVIO_Init(sgi);

 VDP1::Init();
 VDP2::Init(PAL, vdp2_affinity);
 CDB_Init();
 SOUND_Init(cart_type == CART_STV);

 {
  const unsigned midi_io = MDFN_GetSettingUI("ss.midi");
  void (*ofnp)(uint8) = nullptr;

  if(midi_io == MIDI_IO_STDOUT)
   ofnp = OutputMIDI;

  SOUND_SetMIDIOutput(ofnp);
 }

 InitEvents();
 UpdateInputLastBigTS = 0;

 DBG_Init();
 //
 //
 //
 MDFN_printf("\n");
 {
  const bool correct_aspect = MDFN_GetSettingB("ss.correct_aspect");
  const bool h_overscan = MDFN_GetSettingB("ss.h_overscan");
  const bool h_blend = MDFN_GetSettingB("ss.h_blend");

  MDFN_printf(_("Displayed scanlines: [%u,%u]\n"), sls, sle);
  MDFN_printf(_("Correct Aspect Ratio: %s\n"), correct_aspect ? _("Enabled") : _("Disabled"));
  MDFN_printf(_("Show H Overscan: %s\n"), h_overscan ? _("Enabled") : _("Disabled"));
  MDFN_printf(_("H Blend: %s\n"), h_blend ? _("Enabled") : _("Disabled"));

  VDP2::SetGetVideoParams(MDFNGameInfo, correct_aspect, sls, sle, h_overscan, h_blend);
 }

 MDFN_printf("\n");

 if(cart_type == CART_STV)
 {
  for(unsigned sp = 0; sp < 2; sp++)
   SMPC_SetMultitap(sp, false);

  for(unsigned sp = 0; sp < 2; sp++)
   SMPC_SetInput(sp, "extern", (uint8*)STVIO_GetSMPCDevice(sp));
 }
 else
 {
  for(unsigned sp = 0; sp < 2; sp++)
  {
   char buf[64];
   bool sv;

   trio_snprintf(buf, sizeof(buf), "ss.input.sport%u.multitap", sp + 1);
   sv = MDFN_GetSettingB(buf);
   SMPC_SetMultitap(sp, sv);

   MDFN_printf(_("Multitap on Saturn Port %u: %s\n"), sp + 1, sv ? _("Enabled") : _("Disabled"));
  }
 }

 for(unsigned vp = 0; vp < 12; vp++)
 {
  char buf[64];
  uint32 sv;

  trio_snprintf(buf, sizeof(buf), "ss.input.port%u.gun_chairs", vp + 1);
  sv = MDFN_GetSettingUI(buf);
  SMPC_SetCrosshairsColor(vp, sv);  

  if(cart_type == CART_STV)
   STVIO_SetCrosshairsColor(vp, sv);
 }

 //
 //
 //

 BackupRAM_Dirty = false;
 BackupRAM_SaveDelay = 0;

 CART_GetClearNVDirty();
 CartNV_SaveDelay = 0;
 //
 if(MDFN_GetSettingB("ss.smpc.autortc"))
 {
  struct tm ht = Time::LocalTime();

  SMPC_SetRTC(&ht, MDFN_GetSettingUI("ss.smpc.autortc.lang"));
 }
 //
 SS_Reset(true);
}

static MDFN_COLD bool TestMagic(GameFile* gf)
{
 if(gf->ext == "ss")
  return true;

 {
  const std::string fname = gf->fbase + (gf->ext.size() ? "." : "") + gf->ext;

  if(DB_LookupSTV(fname, gf->stream))
   return true;
 }

 return false;
}

static MDFN_COLD void LoadDBGCD(const std::string& path)
{
 RMD_Drive dr;
 RMD_DriveDefaults drdef;

 dr.Name = std::string("Virtual CD Drive");
 dr.PossibleStates.push_back(RMD_State({"Tray Open", false, false, true}));
 dr.PossibleStates.push_back(RMD_State({"Tray Closed (Empty)", false, false, false}));
 dr.PossibleStates.push_back(RMD_State({"Tray Closed", true, true, false}));
 dr.CompatibleMedia.push_back(0);
 dr.MediaMtoPDelay = 2000;

 drdef.State = 2; // Tray Closed
 drdef.Media = 0;
 drdef.Orientation = 0;

 MDFNGameInfo->RMD->Drives.push_back(dr);
 MDFNGameInfo->RMD->DrivesDefaults.push_back(drdef);
 MDFNGameInfo->RMD->MediaTypes.push_back(RMD_MediaType({"CD"}));
 MDFNGameInfo->RMD->Media.push_back(RMD_Media({"Test CD", 0}));

 DBGCDInterfaces.clear();
 DBGCDInterfaces.push_back(CDInterface::Open(&NVFS, path, false, MDFN_GetSettingUI("affinity.cd")));
 cdifs = &DBGCDInterfaces;
}

static MDFN_COLD void Load(GameFile* gf)
{
 const std::string dbg_cdpath = MDFN_GetSettingS("ss.dbg_exe_cdpath");
 //
 const bool region_autodetect = MDFN_GetSettingB("ss.region_autodetect");
 const unsigned region_default = MDFN_GetSettingUI("ss.region_default");
 unsigned region = region_default;

 cdifs = NULL;

 try
 {
  const STVGameInfo* sgi = DB_LookupSTV(gf->fbase + (gf->ext.size() ? "." : "") + gf->ext, gf->stream);

  if(sgi)
  {
   if(region_autodetect)
    region = sgi->area;

   MDFNGameInfo->name = sgi->name;

   InitCommon(CPUCACHE_EMUMODE_FULL, HORRIBLEHACK_VDP1RWDRAWSLOWDOWN, CART_STV, region, nullptr, gf, sgi);

   if(sgi->rotate)
    MDFNGameInfo->rotated = MDFN_ROTATE90;

   MDFNGameInfo->GameType = GMT_ARCADE;

   if(sgi->control == STV_CONTROL_HAMMER)
   {
    MDFNGameInfo->DesiredInput.push_back("gun");
   }
   else
   {
    for(unsigned i = 0; i < 2; i++)
     MDFNGameInfo->DesiredInput.push_back("gamepad");
   }
  }
  else if(gf->ext == "ss")
  {
   std::unique_ptr<uint8[]> buf(new uint8[2048 * 16]);

   memset(buf.get(), 0, 2048 * 16);
   gf->stream->read(buf.get(), 2048 * 16, false);
   gf->stream->rewind();

   if(IsSaturnDisc(buf.get()))
   {
    if(region_autodetect)
    {
     const uint64 possible_regions = GetPossibleRegions(buf.get());

     GetRegion(&region, possible_regions);
    }
   }

   if(dbg_cdpath.size())
    LoadDBGCD(dbg_cdpath);
   //
   //
   InitCommon(CPUCACHE_EMUMODE_FULL, HORRIBLEHACK_VDP1RWDRAWSLOWDOWN, CART_BOOTROM, region, gf->stream, nullptr);
  }
  else
   throw MDFN_Error(0, _("File unrecognized by \"%s\" module."), MDFNGameInfo->shortname);
 }
 catch(...)
 {
  Cleanup();
  throw;
 }
}

static MDFN_COLD bool TestMagicCD(std::vector<CDInterface*> *CDInterfaces)
{
 std::unique_ptr<uint8[]> buf(new uint8[2048 * 16]);

 if((*CDInterfaces)[0]->ReadSectors(buf.get(), 0, 16) != 0x1)
  return false;

 return IsSaturnDisc(buf.get());
}

static MDFN_COLD void DiscSanityChecks(void)
{
 for(size_t i = 0; i < cdifs->size(); i++)
 {
  CDUtility::TOC toc;

  (*cdifs)[i]->ReadTOC(&toc);

  for(int32 track = 1; track <= 99; track++)
  {
   if(!toc.tracks[track].valid)
    continue;

   if(toc.tracks[track].control & CDUtility::SUBQ_CTRLF_DATA)
    continue;
   //
   //
   //
   const int32 start_lba = toc.tracks[track].lba;
   const int32 end_lba = start_lba + 32 - 1;
   bool any_subq_curpos = false;

   for(int32 lba = start_lba; lba <= end_lba; lba++)
   {
    uint8 pwbuf[96];
    uint8 qbuf[12];

    if(!(*cdifs)[i]->ReadRawSectorPWOnly(pwbuf, lba, false))
     throw MDFN_Error(0, _("Disc %zu of %zu: Error reading sector at lba=%d in DiscSanityChecks()."), i + 1, cdifs->size(), lba);

    CDUtility::subq_deinterleave(pwbuf, qbuf);
    if(CDUtility::subq_check_checksum(qbuf) && (qbuf[0] & 0xF) == CDUtility::ADR_CURPOS)
    {
     const uint8 qm = qbuf[7];
     const uint8 qs = qbuf[8];
     const uint8 qf = qbuf[9];
     uint8 lm, ls, lf;

     any_subq_curpos = true;

     CDUtility::LBA_to_AMSF(lba, &lm, &ls, &lf);
     lm = CDUtility::U8_to_BCD(lm);
     ls = CDUtility::U8_to_BCD(ls);
     lf = CDUtility::U8_to_BCD(lf);

     if(lm != qm || ls != qs || lf != qf)
     {
      throw MDFN_Error(0, _("Disc %zu of %zu: Time mismatch at lba=%d(%02x:%02x:%02x); Q subchannel: %02x:%02x:%02x"),
		i + 1, cdifs->size(),
		lba,
		lm, ls, lf,
		qm, qs, qf);
     }
    }
   }

   if(!any_subq_curpos)
   {
    throw MDFN_Error(0, _("Disc %zu of %zu: No valid Q subchannel ADR_CURPOS data present at lba %d-%d?!"), i + 1, cdifs->size(), start_lba, end_lba);
   }

   break;
  }
 }
}

static MDFN_COLD void LoadCD(std::vector<CDInterface*>* CDInterfaces)
{
 try
 {
  const int ss_cart_setting = MDFN_GetSettingI("ss.cart");
  const unsigned region_default = MDFN_GetSettingI("ss.region_default");
  unsigned region;
  int cart_type;
  unsigned cpucache_emumode;
  unsigned horrible_hacks;
  uint8 fd_id[16];
  char sgid[16 + 1] = { 0 };
  char sgname[0x70 + 1] = { 0 };
  char sgarea[0x10 + 1] = { 0 };
  cdifs = CDInterfaces;
  CalcGameID(MDFNGameInfo->MD5, fd_id, sgid, sgname, sgarea);
  Diag49SetItemNum(sgid); // diag49: dynarec cachefix keys off the product number

  MDFN_printf("SGID: %s\n", sgid);
  MDFN_printf("SGNAME: %s\n", sgname);
  MDFN_printf("SGAREA: %s\n", sgarea);

  region = region_default;
  cart_type = MDFN_GetSettingI("ss.cart.auto_default");
  cpucache_emumode = CPUCACHE_EMUMODE_DATA;

  DetectRegion(&region);
  DB_Lookup(nullptr, sgid, sgname, sgarea, fd_id, &region, &cart_type, &cpucache_emumode);
  horrible_hacks = DB_LookupHH(sgid, fd_id);
  //
  if(!MDFN_GetSettingB("ss.region_autodetect"))
   region = region_default;

  if(ss_cart_setting != CART__RESERVED)
   cart_type = ss_cart_setting;
  //
  if(MDFN_GetSettingB("ss.cd_sanity"))
   DiscSanityChecks();
  else
   MDFN_printf(_("WARNING: CD (image) sanity checks disabled."));

   // TODO: auth ID calc

  InitCommon(cpucache_emumode, horrible_hacks, cart_type, region, nullptr, nullptr);
 }
 catch(...)
 {
  Cleanup();
  throw;
 }
}

static MDFN_COLD void CloseGame(void)
{
#ifdef MDFN_ENABLE_DEV_BUILD
 try { VDP1::MakeDump("/tmp/vdp1_dump.h"); } catch(std::exception& e) { MDFND_OutputNotice(MDFN_NOTICE_ERROR, e.what()); }
 try { VDP2::MakeDump("/tmp/vdp2_dump.h"); } catch(std::exception& e) { MDFND_OutputNotice(MDFN_NOTICE_ERROR, e.what()); }
#endif
 //
 //

 Cleanup();

 Diag49SetItemNum(nullptr); // diag49: no stale cachefix itemnum for the next game
 DiagSH2DynarecInvalidateAll(); // PERFDIAG diag9
}

static MDFN_COLD void SaveBackupRAM(void)
{
 FileStream brs(MDFN_MakeFName(MDFNMKF_SAV, 0, "bkr"), FileStream::MODE_WRITE_INPLACE);

 brs.write(BackupRAM, sizeof(BackupRAM));

 brs.close();
}

static MDFN_COLD void LoadBackupRAM(void)
{
 FileStream brs(MDFN_MakeFName(MDFNMKF_SAV, 0, "bkr"), FileStream::MODE_READ);

 brs.read(BackupRAM, sizeof(BackupRAM));
}

void SaveBackupRAM(IG::FileIO& brs)
{
 brs.write(BackupRAM, sizeof(BackupRAM), 0);
}

void LoadBackupRAM(IG::FileIO& brs)
{
 brs.read(BackupRAM, sizeof(BackupRAM), 0);
 if(!std::ranges::equal(BackupRAM | std::views::take(sizeof(BRAM_Init_Data)), BRAM_Init_Data))
 {
  for(unsigned i = 0; i < 0x40; i++)
   BackupRAM[i] = BRAM_Init_Data[i & 0x0F];
 }
}

static MDFN_COLD void BackupBackupRAM(void)
{
 MDFN_BackupSavFile(10, "bkr");
}

static MDFN_COLD void BackupCartNV(void)
{
 const char* ext = nullptr;
 void* nv_ptr = nullptr;
 bool nv16 = false;
 uint64 nv_size = 0;

 CART_GetNVInfo(&ext, &nv_ptr, &nv16, &nv_size);

 if(ext)
  MDFN_BackupSavFile(10, ext);
}

static MDFN_COLD void LoadCartNV(void)
{
 const char* ext = nullptr;
 void* nv_ptr = nullptr;
 bool nv16 = false;
 uint64 nv_size = 0;

 CART_GetNVInfo(&ext, &nv_ptr, &nv16, &nv_size);

 if(ext)
 {
  //FileStream nvs(MDFN_MakeFName(MDFNMKF_SAV, 0, ext), FileStream::MODE_READ);
  GZFileStream nvs(MDFN_MakeFName(MDFNMKF_SAV, 0, ext), GZFileStream::MODE::READ);

  nvs.read(nv_ptr, nv_size);

  if(nv16)
  {  
   for(uint64 i = 0; i < nv_size; i += 2)
   {
    void* p = (uint8*)nv_ptr + i;

    MDFN_ennsb<uint16>(p, MDFN_de16msb(p));
   }
  }
 }
}

static MDFN_COLD void SaveCartNV(void)
{
 const char* ext = nullptr;
 void* nv_ptr = nullptr;
 bool nv16 = false;
 uint64 nv_size = 0;

 CART_GetNVInfo(&ext, &nv_ptr, &nv16, &nv_size);

 if(ext)
 {
  //FileStream nvs(MDFN_MakeFName(MDFNMKF_SAV, 0, ext), FileStream::MODE_WRITE_INPLACE);
  GZFileStream nvs(MDFN_MakeFName(MDFNMKF_SAV, 0, ext), GZFileStream::MODE::WRITE);

  if(nv16)
  {
   // Slow...
   for(uint64 i = 0; i < nv_size; i += 2)
    nvs.put_BE<uint16>(MDFN_densb<uint16>((uint8*)nv_ptr + i));
  }
  else
   nvs.write(nv_ptr, nv_size);

  nvs.close();
 }
}

static MDFN_COLD void SaveSTVEEPROM(void)
{
 FileStream sds(MDFN_MakeFName(MDFNMKF_SAV, 0, "seep"), FileStream::MODE_WRITE_INPLACE);

 STVIO_SaveNV(&sds);

 sds.close();
}

static MDFN_COLD void LoadSTVEEPROM(void)
{
 FileStream sds(MDFN_MakeFName(MDFNMKF_SAV, 0, "seep"), FileStream::MODE_READ);

 STVIO_LoadNV(&sds);
}

static MDFN_COLD void SaveRTC(void)
{
 FileStream sds(MDFN_MakeFName(MDFNMKF_SAV, 0, "smpc"), FileStream::MODE_WRITE_INPLACE);

 SMPC_SaveNV(&sds);

 sds.close();
}

static MDFN_COLD void LoadRTC(void)
{
 FileStream sds(MDFN_MakeFName(MDFNMKF_SAV, 0, "smpc"), FileStream::MODE_READ);

 SMPC_LoadNV(&sds);
}

struct EventsPacker
{
 static constexpr size_t eventcopy_first = SS_EVENT__SYNFIRST + 1;
 static constexpr size_t eventcopy_bound = SS_EVENT__SYNLAST;

 bool Restore(const unsigned state_version);
 void Save(void);

 int32 event_times[eventcopy_bound - eventcopy_first];
 uint8 event_order[eventcopy_bound - eventcopy_first];
};

INLINE void EventsPacker::Save(void)
{
 event_list_entry* evt = events[SS_EVENT__SYNFIRST].next;

 for(size_t i = eventcopy_first; i < eventcopy_bound; i++)
 {
  event_times[i - eventcopy_first] = events[i].event_time;
  event_order[i - eventcopy_first] = evt - events;
  assert(event_order[i - eventcopy_first] >= eventcopy_first && event_order[i - eventcopy_first] < eventcopy_bound);
  evt = evt->next;
 }
}

INLINE bool EventsPacker::Restore(const unsigned state_version)
{
 bool used[SS_EVENT__COUNT] = { 0 };
 event_list_entry* evt = &events[SS_EVENT__SYNFIRST];
 for(size_t i = eventcopy_first; i < eventcopy_bound; i++)
 {
  int32 et = event_times[i - eventcopy_first];
  uint8 eo = event_order[i - eventcopy_first];

  if(state_version < 0x00102600 && et >= 0x40000000)
  {
   et = SS_EVENT_DISABLED_TS;
  }

/*
  if(state_version < 0x00102800 && i == SS_EVENT_SCU_INT)
  {
   eo = i;
   et = SS_EVENT_DISABLED_TS;
  }
*/

  if(eo < eventcopy_first || eo >= eventcopy_bound)
   return false;

  if(used[eo])
   return false;

  used[eo] = true;

  if(et < events[SS_EVENT__SYNFIRST].event_time)
   return false;

  events[i].event_time = et;

  evt->next = &events[eo];
  evt->next->prev = evt;
  evt = evt->next;
 }
 evt->next = &events[SS_EVENT__SYNLAST];
 evt->next->prev = evt;

 for(size_t i = 0; i < SS_EVENT__COUNT; i++)
 {
  if(i == SS_EVENT__SYNLAST)
  {
   if(events[i].next != NULL)
    return false;
  }
  else
  {
   if(events[i].next->prev != &events[i])
    return false;

   if(events[i].next->event_time < events[i].event_time)
    return false;
  }

  if(i == SS_EVENT__SYNFIRST)
  {
   if(events[i].prev != NULL)
    return false;
  }
  else
  {
   if(events[i].prev->next != &events[i])
    return false;

   if(events[i].prev->event_time > events[i].event_time)
    return false;
  }
 }

 return true;
}

static MDFN_COLD void StateAction(StateMem* sm, const unsigned load, const bool data_only)
{
 if(!load)
  Diag19StateAction(false); // PERFDIAG diag19: coherent cache/pipeline in the state
 if(!data_only)
 {
  sha256_digest sr_dig = BIOS_SHA256;
  int cart_type = ActiveCartType;

  if(DBG_InSlaveStep())
   throw MDFN_Error(0, _("Slave step mode is incompatible with save states."));

  SFORMAT SRDStateRegs[] = 
  {
   SFPTR8(sr_dig.data(), sr_dig.size(), SFORMAT::FORM::CONFIG_VALIDATE),
   SFVAR(cart_type, SFORMAT::FORM::CONFIG_VALIDATE),
   SFEND
  };

  MDFNSS_StateAction(sm, load, data_only, SRDStateRegs, "BIOS_HASH");

  if(load)
  {
   if(sr_dig != BIOS_SHA256)
    throw MDFN_Error(0, _("BIOS hash mismatch(save state created under a different BIOS)!"));
/*
   if(load < 0x00102300)
   {
    SFORMAT DummyStateRegs[] = { SFEND };

    if(MDFNSS_StateAction(sm, load, data_only, DummyStateRegs, "CART_BACKUP", true))
     cart_type = CART_BACKUP_MEM;
   }
*/
   if(cart_type != ActiveCartType)
    throw MDFN_Error(0, _("Cart type mismatch(save state created with a different cart)!"));
  }
 }
 //
 //
 //
 bool RecordedNeedEmuICache = load ? false : NeedEmuICache;
 EventsPacker ep;
 ep.Save();

 /* static_assert(sizeof(ep.event_order) == 12 && (SS_EVENT_SCU_INT - (SS_EVENT__SYNFIRST + 1)) == 11, "baaah"); */

 SFORMAT StateRegs[] = 
 {
  // cur_clock_div
  SFVAR(UpdateInputLastBigTS),

  SFVAR(next_event_ts),
  SFVARN(ep.event_times, "event_times"),
  SFVARN(ep.event_order, "event_order"),
/*
  SFPTR32N(ep.event_times, 11, "event_times"),
  SFPTR8N(ep.event_order, 11, "event_order"),
  SFVARN(ep.event_times[11], "event_times[11]"),
  SFVARN(ep.event_order[11], "event_order[11]"),
*/

  SFVAR(SH7095_mem_timestamp),
  SFVAR(SH7095_BusLock),
  SFVAR(SH7095_DB),

  SFVAR(WorkRAML),
  SFVAR(WorkRAMH),
  SFVAR(BackupRAM, SFORMAT::FORM::NVMEM),

  SFVAR(RecordedNeedEmuICache),

  SFEND
 };

 CPU[0].StateAction(sm, load, data_only, "SH2-M");
 CPU[1].StateAction(sm, load, data_only, "SH2-S");
 SCU_StateAction(sm, load, data_only);

 if(ActiveCartType == CART_STV)
  STVIO_StateAction(sm, load, data_only);	// Must call before SMPC_StateAction()

 SMPC_StateAction(sm, load, data_only);

 CDB_StateAction(sm, load, data_only);
 VDP1::StateAction(sm, load, data_only);
 VDP2::StateAction(sm, load, data_only);

 SOUND_StateAction(sm, load, data_only);
 CART_StateAction(sm, load, data_only);


 if(load)
  memcpy(BackupRAM_StateHelper, BackupRAM, sizeof(BackupRAM));
 //
 //
 MDFNSS_StateAction(sm, load, data_only, StateRegs, "MAIN");

 if(load)
 {
  if(memcmp(BackupRAM_StateHelper, BackupRAM, sizeof(BackupRAM)))
   BackupRAM_Dirty = true;

  if(!ep.Restore(load))
  {
   printf("Bad state events data.\n");
   InitEvents();
  }

  CPU[0].PostStateLoad(load, RecordedNeedEmuICache, NeedEmuICache);
  CPU[1].PostStateLoad(load, RecordedNeedEmuICache, NeedEmuICache);

  Diag19StateAction(true); // PERFDIAG diag19: drop deferred bookkeeping
  DiagSH2DynarecInvalidateAll(); // PERFDIAG diag9
  Diag53ResetCumulative(); // diag53: state-load is the comparison origin
  Diag68SyncFromCpu(); // diag68: shadow inherits the restored cache
  Diag53StateMarkerPending = 1; // diag53
 }
}

static void TransformInput(void)
{
 if(ActiveCartType == CART_STV)
  STVIO_TransformInput();

 SMPC_TransformInput();
}

static MDFN_COLD void SetInput(unsigned port, const char* type, uint8* ptr)
{
 if(ActiveCartType == CART_STV)
 {
  STVIO_SetInput(port, type, ptr);

  if(port < 12)
   return;
 }

 SMPC_SetInput(port, type, ptr);
}

static MDFN_COLD void SetMedia(uint32 drive_idx, uint32 state_idx, uint32 media_idx, uint32 orientation_idx)
{
 const RMD_Layout* rmd = MDFNGameInfo->RMD;
 const RMD_Drive* rd = &rmd->Drives[drive_idx];
 const RMD_State* rs = &rd->PossibleStates[state_idx];

 //printf("%d %d %d\n", rs->MediaPresent, rs->MediaUsable, rs->MediaCanChange);

 if(rs->MediaPresent && rs->MediaUsable)
  CDB_SetDisc(false, (*cdifs)[media_idx]);
 else
  CDB_SetDisc(rs->MediaCanChange, NULL);
}

static void DoSimpleCommand(int cmd)
{
 switch(cmd)
 {
  case MDFN_MSC_RESET:
	// MDFN_MSC_RESET is not handled here for regular SS; special reset button handling in smpc.cpp.
	if(ActiveCartType != CART_STV)
	 break;
	// Fall-through for ST-V
  case MDFN_MSC_POWER:
	if(DBG_InSlaveStep())
	 MDFN_Notify(MDFN_NOTICE_ERROR, _("Slave step mode is incompatible with hard resets."));
	else
	 SS_Reset(true);
	break;

  case MDFN_MSC_INSERT_COIN:
	if(ActiveCartType == CART_STV)
	 STVIO_InsertCoin();
	break;
 }
}

static const FileExtensionSpecStruct KnownExtensions[] =
{
 { ".ss", 0, gettext_noop("Sega Saturn Bootable Cart ROM") },

 { ".13", -90, gettext_noop("ST-V ROM") },
 { ".ic13", -91, gettext_noop("ST-V ROM") },
 { ".ic13_2", -92, gettext_noop("ST-V ROM") },
 { "ic13.bin", -93, gettext_noop("ST-V ROM") },
 { ".ic35", -94, gettext_noop("ST-V ROM") },

 { ".7", -95, gettext_noop("ST-V ROM") },

 { "ic11", -96, gettext_noop("ST-V ROM") },

 { "th-ic7_2.stv", -97, gettext_noop("ST-V ROM") },
 { "350-mpa1.u19", -97, gettext_noop("ST-V ROM") },
 { "ic22", -98, gettext_noop("ST-V ROM") },
 { "ic22.bin", -99, gettext_noop("ST-V ROM") },

 { NULL, 0, NULL }
};

static const MDFNSetting_EnumList Region_List[] =
{
 { "jp", SMPC_AREA_JP, gettext_noop("Japan") },
 { "na", SMPC_AREA_NA, gettext_noop("North America") },
 { "eu", SMPC_AREA_EU_PAL, gettext_noop("Europe") },
 { "kr", SMPC_AREA_KR, gettext_noop("South Korea") },

 { "tw", SMPC_AREA_ASIA_NTSC, gettext_noop("Taiwan") },	// Taiwan, Philippines
 { "as", SMPC_AREA_ASIA_PAL, gettext_noop("China") },	// China, Middle East

 { "br", SMPC_AREA_CSA_NTSC, gettext_noop("Brazil") },
 { "la", SMPC_AREA_CSA_PAL, gettext_noop("Latin America") },

 { NULL, 0 },
};

static const MDFNSetting_EnumList RTCLang_List[] =
{
 { "english", SMPC_RTC_LANG_ENGLISH, gettext_noop("English") },
 { "german", SMPC_RTC_LANG_GERMAN, gettext_noop("Deutsch") },
 { "french", SMPC_RTC_LANG_FRENCH, gettext_noop("Français") },
 { "spanish", SMPC_RTC_LANG_SPANISH, gettext_noop("Español") },
 { "italian", SMPC_RTC_LANG_ITALIAN, gettext_noop("Italiano") },
 { "japanese", SMPC_RTC_LANG_JAPANESE, gettext_noop("日本語") },

 { "deutsch", SMPC_RTC_LANG_GERMAN, NULL },
 { "français", SMPC_RTC_LANG_FRENCH, NULL },
 { "español", SMPC_RTC_LANG_SPANISH, NULL },
 { "italiano", SMPC_RTC_LANG_ITALIAN, NULL },
 { "日本語", SMPC_RTC_LANG_JAPANESE, NULL},

 { NULL, 0 },
};

#define CART_LIST_BASE											\
 { "none", CART_NONE, gettext_noop("None") },								\
 { "backup", CART_BACKUP_MEM, gettext_noop("Backup Memory(512KiB)") },					\
 { "extram1", CART_EXTRAM_1M, gettext_noop("1MiB Extended RAM") },					\
 { "extram4", CART_EXTRAM_4M, gettext_noop("4MiB Extended RAM") },					\
 { "cs1ram16", CART_CS1RAM_16M, gettext_noop("16MiB RAM mapped in A-bus CS1") },			\
 { "ar4mp", CART_AR4MP, NULL }, /* Undocumented, unfinished. gettext_noop("Action Replay 4M Plus") },*/	\
 /* { "nlmodem", CART_NLMODEM, gettext_noop("NetLink Modem") }, */

static const MDFNSetting_EnumList Cart_List[] =
{
 { "auto", CART__RESERVED, gettext_noop("Automatic") },

 CART_LIST_BASE

 { NULL, 0 },
};

static const MDFNSetting_EnumList CartAD_List[] =
{
 CART_LIST_BASE

 { NULL, 0 },
};

static const MDFNSetting_EnumList MIDI_IO_List[] =
{
 { "none", MIDI_IO_NONE, gettext_noop("None/Disconnected") },

 { "stdout", MIDI_IO_STDOUT, gettext_noop("Standard Output"), gettext_noop("Intended for debug text; escape characters(0x1B) will be filtered from the output.") },

 // TODO: external program; will require more MidSync()'ing for proper timing.

 { NULL, 0 }
};

#ifdef MDFN_ENABLE_DEV_BUILD
static const MDFNSetting_EnumList DBGMask_List[] =
{
 { "0",		0								},
 { "none",	0,			gettext_noop("None")			},

 { "all",	~0,			gettext_noop("All")			},

 { "warning",	SS_DBG_WARNING,		gettext_noop("Warnings")		},

 { "m68k",	SS_DBG_M68K,		gettext_noop("M68K") 			},

 { "sh2",	SS_DBG_SH2,		gettext_noop("SH-2") 			},
 { "sh2_regw",	SS_DBG_SH2_REGW,	gettext_noop("SH-2 (peripherals) register writes") },
 { "sh2_cache",	SS_DBG_SH2_CACHE,	gettext_noop("SH-2 cache")		},
 { "sh2_cache_noisy",SS_DBG_SH2_CACHE_NOISY,	gettext_noop("SH-2 cache, with assoc purge/addr/data array logging")		},
 { "sh2_except",SS_DBG_SH2_EXCEPT,	gettext_noop("SH-2 exceptions and interrupts") },
 { "sh2_dmarace",SS_DBG_SH2_DMARACE,	gettext_noop("SH-2 DMA/CPU RW races")	},

 { "scu",	SS_DBG_SCU,		gettext_noop("SCU") 			},
 { "scu_regw",	SS_DBG_SCU_REGW,	gettext_noop("SCU register writes") 	},
 { "scu_int",	SS_DBG_SCU_INT,		gettext_noop("SCU interrupt") 		},
 { "scu_dsp",	SS_DBG_SCU_DSP,		gettext_noop("SCU DSP")			},

 { "smpc",	SS_DBG_SMPC,		gettext_noop("SMPC")			},
 { "smpc_regw",	SS_DBG_SMPC_REGW,	gettext_noop("SMPC register writes")	},

 { "cdb",	SS_DBG_CDB,		gettext_noop("CDB")			},
 { "cdb_regw",	SS_DBG_CDB_REGW,	gettext_noop("CDB register writes")	},

 { "vdp1",	SS_DBG_VDP1,		gettext_noop("VDP1") 			},
 { "vdp1_regw", SS_DBG_VDP1_REGW,	gettext_noop("VDP1 register writes")	},
 { "vdp1_vramw",SS_DBG_VDP1_VRAMW,	gettext_noop("VDP1 VRAM writes")	},
 { "vdp1_fbw",	SS_DBG_VDP1_FBW,	gettext_noop("VDP1 FB writes")		},
 { "vdp1_race", SS_DBG_VDP1_RACE,	gettext_noop("VDP1 draw/VRAM write races") },

 { "vdp2",	SS_DBG_VDP2,		gettext_noop("VDP2")			},
 { "vdp2_regw", SS_DBG_VDP2_REGW,	gettext_noop("VDP2 register writes")	},

 { "scsp",	SS_DBG_SCSP,		gettext_noop("SCSP")			},
 { "scsp_regw", SS_DBG_SCSP_REGW,	gettext_noop("SCSP register writes")	},
 { "scsp_mobuf",SS_DBG_SCSP_MOBUF,	gettext_noop("SCSP MOBUF writes")	},

 { "bios",	SS_DBG_BIOS,		gettext_noop("BIOS")			},

 { NULL, 0 },
};
#endif

static const MDFNSetting_EnumList CEM_List[] =
{
 { "data_cb",	CPUCACHE_EMUMODE_DATA_CB,	gettext_noop("Data only, with high-level bypass") },
 { "data",	CPUCACHE_EMUMODE_DATA, 		gettext_noop("Data only") },
 { "full",	CPUCACHE_EMUMODE_FULL,		gettext_noop("Full") },

 { "auto",	CPUCACHE_EMUMODE__COUNT,	gettext_noop("Auto") },

 { NULL, 0 },
};

static const MDFNSetting_EnumList HH_List[] =
{
 { "0",			0								},
 { "none",		0,				gettext_noop("None")		},

 { "nosh2dmaline106",	HORRIBLEHACK_NOSH2DMALINE106,	gettext_noop("nosh2dmaline106") },
 { "nosh2dmapenalty",	HORRIBLEHACK_NOSH2DMAPENALTY,	gettext_noop("nosh2dmapenalty")	},
 { "vdp1vram5000fix",	HORRIBLEHACK_VDP1VRAM5000FIX,	gettext_noop("vdp1vram5000fix")	},
 { "vdp1rwdrawslowdown",HORRIBLEHACK_VDP1RWDRAWSLOWDOWN,gettext_noop("vdp1rwdrawslowdown") },
 { "vdp1instant",	HORRIBLEHACK_VDP1INSTANT,	gettext_noop("vdp1instant") },
 /*{ "scuintdelay",	HORRIBLEHACK_SCUINTDELAY,	gettext_noop("scuintdelay") },*/

 { "auto",	-1,	gettext_noop("Auto") },

 { NULL, 0 },
};

static const MDFNSetting SSSettings[] =
{
 { "ss.bios_jp", MDFNSF_EMU_STATE | MDFNSF_CAT_PATH, gettext_noop("Path to the Japan ROM BIOS"), NULL, MDFNST_STRING, "sega_101.bin" },
 { "ss.bios_na_eu", MDFNSF_EMU_STATE | MDFNSF_CAT_PATH, gettext_noop("Path to the North America and Europe ROM BIOS"), NULL, MDFNST_STRING, "mpr-17933.bin" },

 { "ss.bios_stv_jp", MDFNSF_EMU_STATE | MDFNSF_CAT_PATH, gettext_noop("Path to the Japan ST-V ROM BIOS"), NULL, MDFNST_STRING, "epr-20091.ic8" },
 { "ss.bios_stv_na", MDFNSF_EMU_STATE | MDFNSF_CAT_PATH, gettext_noop("Path to the North America ST-V ROM BIOS"), NULL, MDFNST_STRING, "epr-17952a.ic8" },
 { "ss.bios_stv_eu", MDFNSF_EMU_STATE | MDFNSF_CAT_PATH, gettext_noop("Path to the Europe ST-V ROM BIOS"), NULL, MDFNST_STRING, "epr-17954a.ic8" },

 { "ss.scsp.resamp_quality", MDFNSF_NOFLAGS, gettext_noop("SCSP output resampler quality."),
	gettext_noop("0 is lowest quality and CPU usage, 10 is highest quality and CPU usage.  The resampler that this setting refers to is used for converting from 44.1KHz to the sampling rate of the host audio device Mednafen is using.  Changing Mednafen's output rate, via the \"\5sound.rate\" setting, to \"44100\" may bypass the resampler, which can decrease CPU usage by Mednafen, and can increase or decrease audio quality, depending on various operating system and hardware factors."), MDFNST_UINT, "4", "0", "10" },

 { "ss.region_autodetect", MDFNSF_EMU_STATE | MDFNSF_UNTRUSTED_SAFE, gettext_noop("Attempt to auto-detect region of game."), NULL, MDFNST_BOOL, "1" },
 { "ss.region_default", MDFNSF_EMU_STATE | MDFNSF_UNTRUSTED_SAFE, gettext_noop("Default region to use."), gettext_noop("Used if region autodetection fails or is disabled."), MDFNST_ENUM, "jp", NULL, NULL, NULL, NULL, Region_List },

 { "ss.input.mouse_sensitivity", MDFNSF_NOFLAGS, gettext_noop("Emulated mouse sensitivity."), NULL, MDFNST_FLOAT, "0.50", NULL, NULL },
 { "ss.input.sport1.multitap", MDFNSF_EMU_STATE | MDFNSF_UNTRUSTED_SAFE, gettext_noop("Enable multitap on Saturn port 1."), NULL, MDFNST_BOOL, "0", NULL, NULL },
 { "ss.input.sport2.multitap", MDFNSF_EMU_STATE | MDFNSF_UNTRUSTED_SAFE, gettext_noop("Enable multitap on Saturn port 2."), NULL, MDFNST_BOOL, "0", NULL, NULL },

 { "ss.input.port1.gun_chairs",  MDFNSF_NOFLAGS, gettext_noop("Crosshairs color for lightgun on virtual port 1."),  gettext_noop("A value of 0x1000000 disables crosshair drawing."), MDFNST_UINT, "0xFF0000", "0x000000", "0x1000000" },
 { "ss.input.port2.gun_chairs",  MDFNSF_NOFLAGS, gettext_noop("Crosshairs color for lightgun on virtual port 2."),  gettext_noop("A value of 0x1000000 disables crosshair drawing."), MDFNST_UINT, "0x00FF00", "0x000000", "0x1000000" },
 { "ss.input.port3.gun_chairs",  MDFNSF_NOFLAGS, gettext_noop("Crosshairs color for lightgun on virtual port 3."),  gettext_noop("A value of 0x1000000 disables crosshair drawing."), MDFNST_UINT, "0xFF00FF", "0x000000", "0x1000000" },
 { "ss.input.port4.gun_chairs",  MDFNSF_NOFLAGS, gettext_noop("Crosshairs color for lightgun on virtual port 4."),  gettext_noop("A value of 0x1000000 disables crosshair drawing."), MDFNST_UINT, "0xFF8000", "0x000000", "0x1000000" },
 { "ss.input.port5.gun_chairs",  MDFNSF_NOFLAGS, gettext_noop("Crosshairs color for lightgun on virtual port 5."),  gettext_noop("A value of 0x1000000 disables crosshair drawing."), MDFNST_UINT, "0xFFFF00", "0x000000", "0x1000000" },
 { "ss.input.port6.gun_chairs",  MDFNSF_NOFLAGS, gettext_noop("Crosshairs color for lightgun on virtual port 6."),  gettext_noop("A value of 0x1000000 disables crosshair drawing."), MDFNST_UINT, "0x00FFFF", "0x000000", "0x1000000" },
 { "ss.input.port7.gun_chairs",  MDFNSF_NOFLAGS, gettext_noop("Crosshairs color for lightgun on virtual port 7."),  gettext_noop("A value of 0x1000000 disables crosshair drawing."), MDFNST_UINT, "0x0080FF", "0x000000", "0x1000000" },
 { "ss.input.port8.gun_chairs",  MDFNSF_NOFLAGS, gettext_noop("Crosshairs color for lightgun on virtual port 8."),  gettext_noop("A value of 0x1000000 disables crosshair drawing."), MDFNST_UINT, "0x8000FF", "0x000000", "0x1000000" },
 { "ss.input.port9.gun_chairs",  MDFNSF_NOFLAGS, gettext_noop("Crosshairs color for lightgun on virtual port 9."),  gettext_noop("A value of 0x1000000 disables crosshair drawing."), MDFNST_UINT, "0xFF80FF", "0x000000", "0x1000000" },
 { "ss.input.port10.gun_chairs", MDFNSF_NOFLAGS, gettext_noop("Crosshairs color for lightgun on virtual port 10."), gettext_noop("A value of 0x1000000 disables crosshair drawing."), MDFNST_UINT, "0x00FF80", "0x000000", "0x1000000" },
 { "ss.input.port11.gun_chairs", MDFNSF_NOFLAGS, gettext_noop("Crosshairs color for lightgun on virtual port 11."), gettext_noop("A value of 0x1000000 disables crosshair drawing."), MDFNST_UINT, "0x8080FF", "0x000000", "0x1000000" },
 { "ss.input.port12.gun_chairs", MDFNSF_NOFLAGS, gettext_noop("Crosshairs color for lightgun on virtual port 12."), gettext_noop("A value of 0x1000000 disables crosshair drawing."), MDFNST_UINT, "0xFF8080", "0x000000", "0x1000000" },

 { "ss.smpc.autortc", MDFNSF_NOFLAGS, gettext_noop("Automatically set RTC on game load."), gettext_noop("Automatically set the SMPC's emulated Real-Time Clock to the host system's current time and date upon game load."), MDFNST_BOOL, "1" },
 { "ss.smpc.autortc.lang", MDFNSF_NOFLAGS, gettext_noop("BIOS language."), gettext_noop("Also affects language used in some games(e.g. the European release of \"Panzer Dragoon\")."), MDFNST_ENUM, "english", NULL, NULL, NULL, NULL, RTCLang_List },

 { "ss.cart", MDFNSF_EMU_STATE | MDFNSF_UNTRUSTED_SAFE, gettext_noop("Expansion cart."), NULL, MDFNST_ENUM, "auto", NULL, NULL, NULL, NULL, Cart_List },
 { "ss.cart.auto_default", MDFNSF_EMU_STATE | MDFNSF_UNTRUSTED_SAFE, gettext_noop("Default expansion cart when autodetection fails."), gettext_noop("Expansion cart to emulate when \"\5ss.cart\" is set to \"auto\", but the game wasn't found in the internal database for carts."), MDFNST_ENUM, "backup", NULL, NULL, NULL, NULL, CartAD_List },

 { "ss.cart.kof95_path", MDFNSF_EMU_STATE | MDFNSF_CAT_PATH, gettext_noop("Path to KoF 95 ROM image."), NULL, MDFNST_STRING, "mpr-18811-mx.ic1" },
 { "ss.cart.ultraman_path", MDFNSF_EMU_STATE | MDFNSF_CAT_PATH, gettext_noop("Path to Ultraman ROM image."), NULL, MDFNST_STRING, "mpr-19367-mx.ic1" },
 { "ss.cart.satar4mp_path", MDFNSF_EMU_STATE | MDFNSF_CAT_PATH | MDFNSF_SUPPRESS_DOC | MDFNSF_NONPERSISTENT, gettext_noop("Path to Action Replay 4M Plus firmware image."), NULL, MDFNST_STRING, "satar4mp.bin" },
// { "ss.cart.modem_port", MDFNSF_NOFLAGS, gettext_noop("TCP/IP port to use for modem emulation."), gettext_noop("A value of \"0\" disables network access."), MDFNST_UINT, "4920", "0", "65535" },

 { "ss.midi", MDFNSF_EMU_STATE, gettext_noop("MIDI I/O connection."), NULL, MDFNST_ENUM, "none", NULL, NULL, NULL, NULL, MIDI_IO_List },
 
 { "ss.bios_sanity", MDFNSF_NOFLAGS, gettext_noop("Enable BIOS ROM image sanity checks."), NULL, MDFNST_BOOL, "1" },

 { "ss.cd_sanity", MDFNSF_NOFLAGS, gettext_noop("Enable CD (image) sanity checks."), NULL, MDFNST_BOOL, "1" },

 { "ss.slstart", MDFNSF_NOFLAGS, gettext_noop("First displayed scanline in NTSC mode."), NULL, MDFNST_INT, "0", "0", "239" },
 { "ss.slend", MDFNSF_NOFLAGS, gettext_noop("Last displayed scanline in NTSC mode."), NULL, MDFNST_INT, "239", "0", "239" },

 { "ss.h_overscan", MDFNSF_NOFLAGS, gettext_noop("Show horizontal overscan area."), NULL, MDFNST_BOOL, "1" },

 { "ss.h_blend", MDFNSF_NOFLAGS, gettext_noop("Enable horizontal blend(blur) filter."), gettext_noop("Intended for use in combination with the \"goat\" OpenGL shader, or with bilinear interpolation or linear interpolation on the X axis enabled.  Has a more noticeable effect with the Saturn's higher horizontal resolution modes(640/704)."), MDFNST_BOOL, "0" },

 { "ss.correct_aspect", MDFNSF_NOFLAGS, gettext_noop("Correct aspect ratio."), gettext_noop("Disabling aspect ratio correction with this setting should be considered a hack.\n\nIf disabling it to allow for sharper pixels by also separately disabling interpolation(though using Mednafen's \"autoipsharper\" OpenGL shader is usually a better option), remember to use scale factors that are multiples of 2, or else games that use high-resolution and interlaced modes will have distorted pixels.\n\nDisabling aspect ratio correction with this setting will allow for the QuickTime movie recording feature to produce much smaller files using much less CPU time."), MDFNST_BOOL, "1" },

 { "ss.slstartp", MDFNSF_NOFLAGS, gettext_noop("First displayed scanline in PAL mode."), NULL, MDFNST_INT, "0", "-16", "271" },
 { "ss.slendp", MDFNSF_NOFLAGS, gettext_noop("Last displayed scanline in PAL mode."), NULL, MDFNST_INT, "255", "-16", "271" },

 { "ss.affinity.vdp2", MDFNSF_NOFLAGS, gettext_noop("VDP2 rendering thread CPU affinity mask."), gettext_noop("Set to 0 to disable changing affinity."), MDFNST_UINT, "0", "0x0000000000000000", "0xFFFFFFFFFFFFFFFF" },

#ifdef MDFN_ENABLE_DEV_BUILD
 { "ss.dbg_mask", MDFNSF_SUPPRESS_DOC, gettext_noop("Debug printf mask."), NULL, MDFNST_MULTI_ENUM, "none", NULL, NULL, NULL, NULL, DBGMask_List },
#endif

 { "ss.dbg_exe_cdpath", MDFNSF_SUPPRESS_DOC | MDFNSF_CAT_PATH, gettext_noop("CD image to use with bootable cart ROM image loading."), NULL, MDFNST_STRING, "" },

 { "ss.dbg_cem", MDFNSF_SUPPRESS_DOC | MDFNSF_NONPERSISTENT, gettext_noop("Cache emulation mode debug override."), NULL, MDFNST_ENUM, "auto", NULL, NULL, NULL, NULL, CEM_List },
 { "ss.dbg_hh", MDFNSF_SUPPRESS_DOC | MDFNSF_NONPERSISTENT, gettext_noop("Horrible hacks debug override."), NULL, MDFNST_MULTI_ENUM, "auto", NULL, NULL, NULL, NULL, HH_List },

 { NULL },
};

static const CheatInfoStruct CheatInfo =
{
 NULL,
 NULL,

 CheatMemRead,
 CheatMemWrite,

 CheatFormatInfo_Empty,

 true
};

}

using namespace MDFN_IEN_SS;

MDFN_HIDE extern const MDFNGI EmulatedSS =
{
 "ss",
 "Sega Saturn",
 KnownExtensions,
 MODPRIO_INTERNAL_HIGH,
 #ifdef WANT_DEBUGGER
 &DBGInfo,
 #else
 NULL,
 #endif
 SMPC_PortInfo,
 DB_GetInternalDB,
 Load,
 TestMagic,
 LoadCD,
 TestMagicCD,
 CloseGame,

 VDP2::SetLayerEnableMask,
 "NBG0\0NBG1\0NBG2\0NBG3\0RBG0\0RBG1\0Sprite\0",

 NULL,
 NULL,

 NULL,
 0,

 CheatInfo,

 false,
 StateAction,
 Emulate,
 TransformInput,
 SetInput,
 SetMedia,
 DoSimpleCommand,
 NULL,
 SSSettings,
 0,
 0,

 EVFSUPPORT_NONE,

 true, // Multires possible?

 //
 // Note: Following video settings will be overwritten during game load.
 //
 320,	// lcm_width
 240,	// lcm_height
 NULL,  // Dummy

 302,   // Nominal width
 240,   // Nominal height

 0,   // Framebuffer width
 0,   // Framebuffer height
 //
 //
 //

 2,     // Number of output sound channels
};

