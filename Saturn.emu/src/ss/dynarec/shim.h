/* PERFDIAG diag9 (diagnostic-only): shim replacing the Yabause headers
   (memory.h / sh2core.h / yabause.h / error.h / yabprof.h / scu.h / cs2.h)
   for the SH2 dynarec spike. The dynarec itself is from Yabanjin
   (a Yabause fork), GPL-2.0-or-later; see the headers of the copied
   files in this directory. Only the types, macros and declarations the
   dynarec actually uses are provided here; the definitions live in the
   glue code in ../ss.cpp. */
#ifndef SS_DYNAREC_SHIM_H
#define SS_DYNAREC_SHIM_H

#include <stdint.h>

typedef uint8_t u8;
typedef int8_t s8;
typedef uint16_t u16;
typedef int16_t s16;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
typedef int64_t s64;
typedef uintptr_t pointer;

#define INLINE inline
#define FASTCALL
#define ALIGNED(x) __attribute__((aligned(x)))
#define LIKELY(x) (__builtin_expect(!!(x), 1))
#define UNLIKELY(x) (__builtin_expect(!!(x), 0))

#define MAX_INTERRUPTS 50

typedef struct
{
   u8 vector;
   u8 level;
} interrupt_struct;

enum SHMODELTYPE
{
   SHMT_SH1,
   SHMT_SH2
};

typedef struct
{
   u32 R[16];
   union {
      struct {
         u32 T:1;
         u32 S:1;
         u32 reserved0:2;
         u32 I:4;
         u32 Q:1;
         u32 M:1;
         u32 reserved1:22;
      } part;
      u32 all;
   } SR;
   u32 GBR;
   u32 VBR;
   u32 MACH;
   u32 MACL;
   u32 PR;
   u32 PC;
} sh2regs_struct;

/* Minimal stand-in for Yabause's SH2_struct: only the fields the dynarec
   touches. The real CPU state stays in Mednafen's SH7095 objects; the
   glue syncs registers in/out around each slice and keeps the interrupt
   queue empty (Mednafen's interpreter pseudo-op takes interrupts). */
typedef struct SH2_struct SH2_struct;
struct SH2_struct
{
   interrupt_struct interrupts[MAX_INTERRUPTS];
   u32 NumberOfInterrupts;
   u8 DataArray[0x1000];
   u8 isIdle;
   u8 isSleeping;
};

typedef struct SH2Interface_struct SH2Interface_struct;
struct SH2Interface_struct
{
   int (*Init)(enum SHMODELTYPE model, SH2_struct *msh, SH2_struct *ssh);
   void (*DeInit)(void);
   void (*Reset)(SH2_struct *context);
   void FASTCALL (*Exec)(SH2_struct *context, u32 cycles);
   void (*GetRegisters)(SH2_struct *context, sh2regs_struct *regs);
   u32 (*GetVBR)(SH2_struct *context);
   u32 (*GetPC)(SH2_struct *context);
   void (*SetRegisters)(SH2_struct *context, const sh2regs_struct *regs);
   void (*SetGPR)(SH2_struct *context, int num, u32 value);
   void (*SetSR)(SH2_struct *context, u32 value);
   void (*SetGBR)(SH2_struct *context, u32 value);
   void (*SetVBR)(SH2_struct *context, u32 value);
   void (*SetMACH)(SH2_struct *context, u32 value);
   void (*SetMACL)(SH2_struct *context, u32 value);
   void (*SetPR)(SH2_struct *context, u32 value);
   void (*SetPC)(SH2_struct *context, u32 value);
   void (*WriteNotify)(u32 start, u32 length);
};

extern SH2_struct *MSH2;
extern SH2_struct *SSH2;
extern SH2_struct *CurrentSH2;

/* Bus access for everything not direct-mapped (on-chip included).
   Implemented by the glue in ../ss.cpp on top of Mednafen's bus. */
u8 FASTCALL MappedMemoryReadByteNocache(SH2_struct *sh, u32 addr);
u16 FASTCALL MappedMemoryReadWordNocache(SH2_struct *sh, u32 addr);
u32 FASTCALL MappedMemoryReadLongNocache(SH2_struct *sh, u32 addr);
void FASTCALL MappedMemoryWriteByteNocache(SH2_struct *sh, u32 addr, u8 val);
void FASTCALL MappedMemoryWriteWordNocache(SH2_struct *sh, u32 addr, u16 val);
void FASTCALL MappedMemoryWriteLongNocache(SH2_struct *sh, u32 addr, u32 val);

/* Direct-mapped RAM, T2 halfword-swap format (Mednafen's uint16 arrays
   have the same layout). Set by the glue before sh2_dynarec_init(). */
extern u8 *BiosRom;
extern u8 *LowWram;
extern u8 *HighWram;
extern u8 *Vdp1Ram;
extern u8 *Vdp2Ram;

/* PERFDIAG diag9: Mednafen stores VDP1/VDP2 VRAM as uint16 (T2), not as
   big-endian bytes like Yabause, so the VRAM code shadow is filled
   through this glue helper instead of Vdp1Ram/Vdp2Ram directly.
   Returns the guest byte at offset off of region r (0=VDP1, 1=VDP2). */
u8 DynarecGlueVramByte(int r, u32 off);

/* PERFDIAG diag9: set by sh2_dynarec_init() when the code buffer could
   not be made executable; the glue then keeps the dynarec disabled. */
extern int sh2_dynarec_init_failed;

void ScuMasterTookInterrupt(u8 vector, u8 level);
void SH2TimersExec(SH2_struct *sh, u32 cycles);
void BiosHandleFunc(SH2_struct *sh);
void YabReleasePages(void *ptr, pointer size);

#define YAB_ERR_OTHER 1
void YabSetError(int type, const char *string);

/* Profiler: no-ops in the spike. */
#define YAB_PROF_BEGIN(x) ((void)0)
#define YAB_PROF_END(x) ((void)0)
#define YAB_PROF_COUNT(x) ((void)0)
enum { PROF_SH2_COMPILE, PROF_SH2_GETADDR, PROF_SH2_INVAL };

/* Minimal yabsys: only the fields the dynarec reads. The frame-loop
   timing fields are unused because YabauseDynarecOneFrameExecC is not
   compiled in (see sh2_dynarec.c); they stay so the tail pointers at
   the end of sh2_dynarec.c still link. */
typedef struct
{
   u32 DecilineStop;
   u32 DecilineUsec;
   u32 SH2CycleFrac;
   u32 UsecFrac;
   int LineCount;
   int MaxLineCount;
   int VBlankLineCount;
   int IsSSH2Running;
   int emulatebios;      /* PERFDIAG diag9: always 0 (real BIOS runs) */
   int sh2_cache_enabled; /* PERFDIAG diag9: 1, so the data array is not
                             direct-mapped (Mednafen cache layout differs) */
} yabsys_struct;
extern yabsys_struct yabsys;

#define YABSYS_TIMING_BITS 16
#define YABSYS_TIMING_MASK ((1 << YABSYS_TIMING_BITS) - 1)

/* PERFDIAG diag9: T2 (halfword-swap) accessors from Yabause's memory.h,
   little-endian form only (arm64). Mednafen's uint16 RAM arrays use the
   same layout. */
static INLINE u8 T2ReadByte(u8 *mem, u32 addr) { return mem[addr ^ 1]; }
static INLINE u16 T2ReadWord(u8 *mem, u32 addr)
{
   u16 v;
   __builtin_memcpy(&v, mem + addr, sizeof(v));
   return v;
}
static INLINE u32 T2ReadLong(u8 *mem, u32 addr)
{
   u32 v;
   __builtin_memcpy(&v, mem + addr, sizeof(v));
   return (v >> 16) | (v << 16); /* WSWAP32 */
}
static INLINE void T2WriteByte(u8 *mem, u32 addr, u8 val) { mem[addr ^ 1] = val; }
static INLINE void T2WriteWord(u8 *mem, u32 addr, u16 val)
{
   __builtin_memcpy(mem + addr, &val, sizeof(val));
}
static INLINE void T2WriteLong(u8 *mem, u32 addr, u32 val)
{
   u32 v = (val >> 16) | (val << 16); /* WSWAP32 */
   __builtin_memcpy(mem + addr, &v, sizeof(v));
}

/* diag49: game-specific cachefix wired up; the glue points cdip at the
   loaded disc's product number (itemnum, exact match only). */
typedef struct
{
   const char *itemnum;
} cdip_struct;
extern cdip_struct *cdip;

#endif
