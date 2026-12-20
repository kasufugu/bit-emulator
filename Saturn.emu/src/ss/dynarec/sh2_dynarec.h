/* PERFDIAG diag9 (diagnostic-only): copied from Yabanjin (a Yabause fork),
   yabause/src/sh2_dynarec/, for the BitSaturn SH2 dynarec spike.
   GPL-2.0-or-later; original license header below is retained. */
#ifndef SH2_DYNAREC_H
#define SH2_DYNAREC_H

#define SH2CORE_DYNAREC 2

void sh2_dynarec_init(void);
int verify_dirty(pointer addr);
void invalidate_all_pages(void);

void YabauseDynarecOneFrameExecC(int, int);
void DynarecMapDataArrays(void);

/* Writes to VDP1 RAM (r=0) or VDP2 VRAM (r=1) when code has been compiled
   from there (see sh2_dynarec.c) */
extern int vram_shadow_any;
void SH2DynarecVramWrite(int r, u32 addr, u32 size);
#define SH2_DYNAREC_VRAM_WRITE(r, addr, size) \
   do { if (UNLIKELY(vram_shadow_any)) SH2DynarecVramWrite(r, addr, size); } while (0)

/* An SH-2's time account between slices. While compiled code runs the CPU's cycle counter is a host
   register, so what the stubs and the C handlers they call find goes here, and the end of the
   CPU's slice settles it (DynarecFRTExec). Compiled code reads and writes kick and left at
   DRC_TIME_KICK and DRC_TIME_LEFT. */
struct DynarecTime
{
   u32 kick;       /* a word write woke the other CPU: the stub ends the slice (DynarecWriteWord) */
   s32 left;       /* the cycles a slice ended that way left over, given back at the switch */
   u32 owed;       /* cycles owed: bus waits of reads (scsp.c Sh2ScspBusWait) */
   u32 kick_off;   /* its wake-ups no longer end its slices (YAB_KICKDEBT) */
};
extern struct DynarecTime yab_time[2];
#define DRC_TIME_KICK 0
#define DRC_TIME_LEFT 4

void DynarecCarryGet(int n, u32 v[4]);
void DynarecCarrySet(int n, const u32 v[4]);
#endif
