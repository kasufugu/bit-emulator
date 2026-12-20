/* PERFDIAG diag9 (diagnostic-only): copied from Yabanjin (a Yabause fork),
   yabause/src/sh2_dynarec/, for the BitSaturn SH2 dynarec spike.
   GPL-2.0-or-later; original license header below is retained. */
/* Changed for Yabanjin in 2026; the git history records each change and its date. */
/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Yabause - sh2_dynarec.c                                               *
 *   Copyright (C) 2009-2011 Ari64                                         *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.          *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h> //include for uint64_t
#include <assert.h>
#include <string.h> //include for memset
#include <setjmp.h>

#include <sys/mman.h>

/* PERFDIAG diag9: Yabause headers replaced by the local shim. */
#include "shim.h"
#include "sh2_dynarec.h"

/* Where a CPU may pause. Games built on SGL drive the slave through a command list and wake it
   with the FRT input capture; two races in that protocol depend on where a slice ends:
   - Fighters Megamix: the slave was paused between reading a list slot and storing its read
     position (a JSR/RTS pair) while the master rebuilt the list -> calls/returns end a slice only
     when the CPU is more than YAB_CALLCAP cycles over budget, so slices end at loop branches.
   - Dead or Alive: two wake-ups in one master slice merged and the slave missed a command ->
     a CPU that wakes the other ends its slice (see DynarecWriteWord).
   Hardware runs both CPUs side by side; these rules bring the order of events closer to it. */
#define YAB_CALLCAP 256
/* PERFDIAG diag20: the master leads in host order (RunLoop runs it first),
   so its slice must end at the budget even at calls/returns: with the
   256-cycle callcap a nominal 32-cycle master slice could run ~288 cycles
   ahead of the slave, re-opening the VF2 face-band race diag18/19 meant
   to close (and only once the relevant blocks were compiled/linked,
   matching "fixed first time, back afterwards"). Master blocks are
   compiled separately (slave bit in the block key), so the cap can be
   per-CPU: master 0 (calls end the slice like branches), slave keeps
   256 (it only catches up to the master; Fighters Megamix note above).
   Kick yield still sets cc=KICK_CC=256, which ends either CPU's slice. */
static int diag20_callcap(void); /* PERFDIAG diag20: defined after `slave` */
int diag36_strict_ram_sync = 1; /* PERFDIAG diag36: cap block length + slave callcap 0 (direct-RAM future-read probe) */
int diag74_strict_cap = 128; /* diag75: Strict RAM Sync block cap in instructions (menu 4/8/16/32/64/128/256/512/Off, default 128, 0 = no cap) */
int diag36_semantics_guard = 0; /* PERFDIAG diag37: semantics probe ruled out in diag36 (Strict RAM Sync was the TO window cause); default off, toggle kept */
#define YAB_KICKDEBT 4096

// The SH2 whose code is currently executing; maintained by the frame loop in
// linkage_*.s whenever it switches between the master and slave.
SH2_struct *CurrentSH2 = NULL;

// The generated code and linkage call these with the calling convention the
// recompiler was written for (no SH2 context argument); they forward to the
// core's per-CPU memory and on-chip timer functions. FASTCALL passes the
// arguments in registers on 32-bit x86, where the generated code calls them
// with the address in eax and the value in edx.

u32 FASTCALL DynarecReadByte(u32 addr) { return MappedMemoryReadByteNocache(CurrentSH2, addr); }
u32 FASTCALL DynarecReadWord(u32 addr) { return MappedMemoryReadWordNocache(CurrentSH2, addr); }
u32 FASTCALL DynarecReadLong(u32 addr) { return MappedMemoryReadLongNocache(CurrentSH2, addr); }
int drc_ioyield_count; /* PERFDIAG diag13: VDP register writes that ended a slice */
/* PERFDIAG diag29: end the running CPU's slice at the next stub cycle
   check because an interrupt asserted during it (glue calls this after a
   bus access that raised EPending). Same kick mechanism as IO yield. */
extern struct DynarecTime yab_time[2];
void diag29_int_yield(int slave) { yab_time[slave].kick = 1; }
/* PERFDIAG diag31: set by generated code (emit_kick_yield) when a kick
   yield rewrites cc to the synthetic KICK_CC; the bus glue then keeps
   the diag14 timestamp clamp for the rest of the slice instead of
   treating cc as genuine guest time. Cleared by the glue at slice
   start. */
int diag31_kick_taint[2];
int diag19_dynarec_gen; /* PERFDIAG diag19: bumped on any block invalidation/compile; glue resume-IP guard */
/* PERFDIAG diag26: extra nominal cycles charged per LOAD/STORE/RMW/PCREL
   instruction at compile time. The dynarec's nominal cycle counts assume
   cache-hit timing (1 cycle for a load/store) and direct-mapped WorkRAM
   accesses bypass the bus entirely, so no wait states are ever charged
   for them. Mednafen's interpreter in DATA cache mode charges cache-miss
   line fills (~30 cycles: 4 long reads at +7 SDRAM wait each), cache-
   through reads (+7), write-through serialization (write_finish), and
   MA_until load-use waits, so a memory-heavy scene executes far fewer
   instructions per guest frame on the interpreter than the dynarec's
   nominal accounting allows. diag24/25 restored bus ordering and bus
   wait accounting (VF2 face bands fixed, TO display partly fixed), but
   TO's fast-forward scene remained: the remaining difference is this
   nominal undercount, which lets CPU-timed logic (poll counters, delay
   loops, per-iteration animation steps) advance too many iterations per
   VBlank. Charging a flat extra per memory instruction approximates the
   average miss/wait cost the interpreter pays. Default +2 (menu toggle,
   +4 probe, both off = diag25 behaviour); changing it invalidates all
   compiled blocks via the glue. */
int diag50_no_const_prop = 0; /* diag56: default OFF again (diag50 device verdict: constant-pool folding was not the movie cause); toggle kept */
int diag26_memwait = 4; /* diag49: +4 default restored (diag48 device verdict: below +4 TO runs in unintended fast-forward) */ /* PERFDIAG diag26 */
/* diag64: timing-only SH2 data cache (tag model in the ss.cpp bus glue;
   data still reads/writes physical RAM, so visibility is unchanged).
   While ON, every BIOS/Low/High WorkRAM page (cached + cache-through
   mirrors) carries both memory_map trap bits (bit63 = load stub,
   bit62 = store stub), so generated code reaches the glue on every
   data access and the glue charges interpreter-equivalent timing
   (hit / miss line fill / cache-through / write-through serialization)
   into SH7095_mem_timestamp. Constant-address direct accesses are
   disabled at compile time (can_direct_*), the store same-value fast
   path is disabled (assem_arm64.c), and toggling hard-flushes blocks
   (diag27 path in the glue). Default OFF = diag63 behaviour. */
int diag64_tcache = 0; /* diag64 */
/* PERFDIAG diag13: end the slice after a VDP1/VDP2 register write.
   Bus accesses inside a slice are timestamped at the slice start (the
   glue has no exact guest time), so a register write the guest issues
   late in a slice is applied up to a slice early and subsequent writes
   cluster at the same timestamp: VDP1 draw-start/framebuffer-swap and
   VDP2 raster register changes land at the wrong scanline position,
   which shows as horizontal lines / garbled scenes in interlaced
   titles (VF2 character face after select, same in Bob and Weave).
   Yielding after the write lets events, interrupts and the other CPU
   run before the guest continues, bounding the error to one write.
   VRAM bulk writes do not yield. kick_off does not suppress this:
   the debt guard is for FRT wake-up loops, not raster timing. */
static void diag13_io_yield(struct DynarecTime *t, u32 addr)
{
  const u32 a = addr & 0x1FFFFFFF; /* strip cache-through bit */
  /* PERFDIAG diag15: also yield on SCU/SMPC/CD-block register writes and
     on-chip DMA/BSC register writes. VF2 select-screen face bands (eyes/
     mouth, dynarec-only, same in Bob/Weave) point at a DMA transfer
     racing the other CPU: the master triggers SCU DMA copying a buffer
     the slave is still filling in guest time, but in host order the
     slave has not run yet, so DMA chunks read stale/partial data.
     Ending the writer's slice on the trigger write lets the slave catch
     up before further DMA chunks execute. */
  if ((a >= 0x05D00000 && a < 0x05D80000) ||   /* VDP1 registers */
      (a >= 0x05F80000 && a < 0x05FC0000) ||   /* VDP2 registers */
      (a >= 0x05FE0000 && a < 0x05FF0000) ||   /* SCU registers (DMA trigger) */
      (a >= 0x05890000 && a < 0x058A0000) ||   /* CD block registers */
      (a >= 0x00100000 && a < 0x00180000) ||   /* SMPC registers */
      (addr & 0xFFFFFE00) == 0xFFFFFE00 ||     /* on-chip DMA registers */
      addr >= 0xFFFFFF00 ||                    /* on-chip BSC/FRT/etc. */
      (a >= 0x05B00000 && a < 0x05C00000)) {   /* SCSP registers: key-on etc.
        Same slice-start timestamp clustering applies to sound: a key-on
        issued late in a slice is applied early, before the guest has
        finished the surrounding setup in guest time (boot-screen audio
        pop at the same spot every time). Yielding bounds that too. */
    t->kick = 1;
    drc_ioyield_count++;
  }
}
/* PERFDIAG diag11: kick yield on byte/long FRT-trigger writes too, not
   just word writes (see DynarecWriteWord below). */
void FASTCALL DynarecWriteByte(u32 addr, u32 val)
{
  struct DynarecTime *const t = &yab_time[CurrentSH2 != MSH2];
  if (((addr >> 24) & 0xF) == 1 && !t->kick_off) t->kick = 1;
  diag13_io_yield(t, addr); /* PERFDIAG diag13 */
  MappedMemoryWriteByteNocache(CurrentSH2, addr, (u8)val);
}
struct DynarecTime yab_time[2];
extern int master_cc, slave_cc;
/* A CPU wakes the other one by a word write to its FRT input capture (0x21000000 = slave,
   0x21800000 = master; SGL's slave commands). On hardware the woken CPU reacts within a few
   cycles; here it runs only when the writer's slice ends, so two wake-ups in one slice merge into
   one and the woken CPU can miss a command (Dead or Alive: the slave missed "rewind the
   list", skipped the frame's job, and the master waited forever). So the writer's slice ends at
   the next cycle check: the word-write stubs see the CPU's kick, set the cycle counter so the next
   check ends the slice, and keep the cycles left over in its left, which the switch adds back to
   its counter (no time lost).
   A CPU that wakes the other at every turn of a loop would run one turn a slice, each ending at
   the same instruction: in libyaul's cpu-dual the one after a TAS.B, with the lock the other CPU
   waits for held, for good. So one with more than YAB_KICKDEBT cycles left over runs its next slice
   to the end, its wake-ups no longer ending it (kick_off). Of the bench's 98 games one goes
   past it, Dungeons & Dragons Collection in one burst; the others leave 3,300 at most. */
void FASTCALL DynarecWriteWord(u32 addr, u32 val)
{
  struct DynarecTime *const t = &yab_time[CurrentSH2 != MSH2];
  if (((addr >> 24) & 0xF) == 1 && !t->kick_off) t->kick = 1;
  diag13_io_yield(t, addr); /* PERFDIAG diag13 */
  MappedMemoryWriteWordNocache(CurrentSH2, addr, (u16)val);
}
/* Runs at every CPU switch, for the CPU whose slice ended: its time account settled (a kick's
   leftover given back, the cycles owed charged), then the slice's cycles to its FRT and WDT
   (SH2TimersExec). */
void DynarecFRTExec(u32 cycles)
{
  const int n = CurrentSH2 != MSH2;
  struct DynarecTime *const t = &yab_time[n];
  if (__builtin_expect(t->kick | t->left | t->owed | t->kick_off, 0)) {
    int *const cc = n ? &slave_cc : &master_cc;
    t->kick = 0;
    *cc += t->left;
    t->kick_off = t->left && *cc < -YAB_KICKDEBT;
    t->left = 0;
    *cc += t->owed;
    t->owed = 0;
  }
  SH2TimersExec(CurrentSH2, cycles);
}
/* The time a CPU carries from one slice to the next: its counter's overshoot and its time account.
   A state holds them, so one loaded on a fresh core runs on as the core that saved it did. */
void DynarecCarryGet(int n, u32 v[4])
{
  v[0] = (u32)(n ? slave_cc : master_cc);
  v[1] = yab_time[n].owed;
  v[2] = (u32)yab_time[n].left;
  v[3] = yab_time[n].kick_off;
}
void DynarecCarrySet(int n, const u32 v[4])
{
  if (n) slave_cc = (int)v[0]; else master_cc = (int)v[0];
  yab_time[n].kick = 0;
  yab_time[n].owed = v[1];
  yab_time[n].left = (s32)v[2];
  yab_time[n].kick_off = v[3];
}
void FASTCALL DynarecWriteLong(u32 addr, u32 val) /* PERFDIAG diag11: kick yield, see DynarecWriteWord */
{
  struct DynarecTime *const t = &yab_time[CurrentSH2 != MSH2];
  if (((addr >> 24) & 0xF) == 1 && !t->kick_off) t->kick = 1;
  diag13_io_yield(t, addr); /* PERFDIAG diag13 */
  MappedMemoryWriteLongNocache(CurrentSH2, addr, val);
}

// The on-chip cache's data array (0xC0000000-0xC0000FFF), used as fast RAM by
// games (SGL keeps work variables there; NiGHTS reads and writes it ~20000
// times a frame). With cache emulation off it is plain storage in the same
// format as work RAM, so the running CPU's array is mapped into memory_map
// for direct access: linkage_arm.s stores dataarray_map[0] (master) or [1]
// (slave) into memory_map[0xC0000] whenever it switches CPUs. Code is never
// compiled from there (see sh2_recompile_block), so writes need no
// invalidation. -1 (unmapped) with cache emulation on. The entries are as wide
// as memory_map's, a host pointer (linkage_arm64.s loads 64 bits).
pointer dataarray_map[2] = { (pointer)-1, (pointer)-1 };
extern u32 invalidate_frame;
void DynarecMapDataArrays(void)
{
  invalidate_frame++; // once a frame, for invalidate_addr's counts
  if(!yabsys.sh2_cache_enabled && MSH2 && SSH2) {
    dataarray_map[0]=((pointer)MSH2->DataArray-0xC0000000)>>2;
    dataarray_map[1]=((pointer)SSH2->DataArray-0xC0000000)>>2;
  } else {
    dataarray_map[0]=dataarray_map[1]=-1;
  }
}

// div1 in linkage_arm64.s (the code compiled for DIV1 calls it with Rn, Rm and SR;
// linkage_arm.s does the same in assembly)
// DIV1 Rm,Rn (as sh2int.c): returns Rn in the low and SR in the high word
u64 DynarecDiv1(u32 rn,u32 rm,u32 sr)
{
  u32 old_q=(sr>>8)&1,m=(sr>>9)&1,q,tmp0,tmp1;
  q=rn>>31;
  rn=(rn<<1)|(sr&1);
  tmp0=rn;
  if(old_q==m) {
    rn-=rm;
    tmp1=rn>tmp0;
  } else {
    rn+=rm;
    tmp1=rn<tmp0;
  }
  q^=tmp1^m;
  sr=(sr&~0x101)|(q<<8)|(q==m);
  return ((u64)sr<<32)|rn;
}

/* The sound CPU runs after every deciline (the frame loop), as in the interpreter's frame loop
   (yabause.c), not once per line: a line is ~1800 SH-2 cycles, so a CPU polling sound RAM for the
   68K's answer saw it and replied before the 68K's next instruction (Vampire Savior: the master
   wrote its next command between the 68K's ack and the store after it; the 68K then never built its
   sound area map). The first nine decilines' chunks are only owed (the frame loop counts them in
   m68k_owed_decilines, scsp.c) and run when the SH-2 side next touches the sound chip or at the
   line's end (M68KExecLastDeciline): ten queue entries a line for the sound thread cost
   ~1.5 ms a frame on the Miyoo, and a C call each deciline showed in the emulation thread's
   profile. */

#ifdef __i386__
#include "assem_x86.h"
#endif
#ifdef __x86_64__
#include "assem_x64.h"
#endif
#ifdef __arm__
#include "assem_arm.h"
#endif
#ifdef __aarch64__
#include "assem_arm64.h"
#endif

// MAC.L/MAC.W operands: straight from the page when memory_map maps it, as
// generated loads do (longs are stored as two host-order halfwords)
static u32 mac_read_long(u32 a)
{
#ifdef POINTERS_64BIT
  u64 e=memory_map[a>>12];
  if(!(e>>63))
#else
  u32 e=memory_map[a>>12];
  if(!(e&0x80000000))
#endif
  {
    u32 v=*(u32 *)(pointer)(a+((pointer)e<<2));
    return (v>>16)|(v<<16);
  }
  return DynarecReadLong(a);
}
static u32 mac_read_word(u32 a)
{
#ifdef POINTERS_64BIT
  u64 e=memory_map[a>>12];
  if(!(e>>63))
#else
  u32 e=memory_map[a>>12];
  if(!(e&0x80000000))
#endif
    return *(u16 *)(pointer)(a+((pointer)e<<2));
  return DynarecReadWord(a);
}

// macl and macw in linkage_arm64.s, linkage_x64.s and linkage_x86.s (linkage_arm.s does them in
// assembly):
// MAC.L/MAC.W @Rm+,@Rn+ with addr[0]=Rm and addr[1]=Rn (both incremented).
// Return MACL in the low and MACH in the high word. Saturation (S) as the
// SH-1/SH-2 programming manual describes it and Mednafen does: MAC.L limits
// the 64-bit sum to 48 bits, towards the sign of the product; MAC.W adds to
// MACL alone, limits to 32 bits and sets bit 0 of MACH on overflow.
u64 DynarecMacL(u32 macl,u32 mach,u32 sr,u32 *addr)
{
  s32 n=mac_read_long(addr[1]);
  s32 m=mac_read_long(addr[0]);
  u64 sum=(((u64)mach<<32)|macl)+(u64)((s64)n*m);
  addr[0]+=4;
  addr[1]+=4;
  if((sr&2)&&sum>0x00007FFFFFFFFFFFULL&&sum<0xFFFF800000000000ULL)
    sum=((n^m)<0)?0xFFFF800000000000ULL:0x00007FFFFFFFFFFFULL;
  return sum;
}

u64 DynarecMacW(u32 macl,u32 mach,u32 sr,u32 *addr)
{
  s32 n=(s16)mac_read_word(addr[1]);
  s32 m=(s16)mac_read_word(addr[0]);
  addr[0]+=2;
  addr[1]+=2;
  if(sr&2) {
    s32 b=n*m;
    s64 sum=(s64)(s32)macl+b;
    if(sum!=(s32)sum) {
      mach|=1;
      sum=b<0?(s32)0x80000000:0x7FFFFFFF;
    }
    return ((u64)mach<<32)|(u32)sum;
  }
  return (((u64)mach<<32)|macl)+(u64)((s64)n*m);
}

#define MAXBLOCK 4096
#define MAX_OUTPUT_BLOCK_SIZE 262144
#define CLOCK_DIVIDER 1
#define SH2_REGS 23

struct regstat
{
  signed char regmap_entry[HOST_REGS];
  signed char regmap[HOST_REGS];
  u32 wasdirty;
  u32 dirty;
  u64 u;
  u32 wasdoingcp;
  u32 isdoingcp;
  u32 cpmap[HOST_REGS];
  u32 isconst;
  u32 constmap[SH2_REGS];
};

struct ll_entry
{
  u32 vaddr;
  u32 reg32;
  void *addr;
  struct ll_entry *next;
  pointer bstart,bend; // a jump_dirty entry: the source range its stub checks (get_bounds)
};

  u32 start;
  u16 *source;
  void *alignedsource;
  u32 pagelimit;
  char insn[MAXBLOCK][10];
  unsigned char itype[MAXBLOCK];
  unsigned char opcode[MAXBLOCK];
  unsigned char opcode2[MAXBLOCK];
  unsigned char opcode3[MAXBLOCK];
  unsigned char addrmode[MAXBLOCK];
  unsigned char bt[MAXBLOCK];
  signed char rs1[MAXBLOCK];
  signed char rs2[MAXBLOCK];
  signed char rs3[MAXBLOCK];
  signed char rt1[MAXBLOCK];
  signed char rt2[MAXBLOCK];
  unsigned char us1[MAXBLOCK];
  unsigned char us2[MAXBLOCK];
  unsigned char dep1[MAXBLOCK];
  unsigned char dep2[MAXBLOCK];
  signed char lt1[MAXBLOCK];
  int imm[MAXBLOCK];
  u32 ba[MAXBLOCK];
  char is_ds[MAXBLOCK];
  char ooo[MAXBLOCK];
  u64 unneeded_reg[MAXBLOCK];
  u64 branch_unneeded_reg[MAXBLOCK];
  signed char regmap_pre[MAXBLOCK][HOST_REGS];
  u32 cpmap[MAXBLOCK][HOST_REGS];
  struct regstat regs[MAXBLOCK];
  struct regstat branch_regs[MAXBLOCK];
  signed char minimum_free_regs[MAXBLOCK];
  u32 needed_reg[MAXBLOCK];
  u32 wont_dirty[MAXBLOCK];
  u32 will_dirty[MAXBLOCK];
  int cycles[MAXBLOCK];
  int ccadj[MAXBLOCK];
  int slen;
  pointer instr_addr[MAXBLOCK];
  pointer link_addr[MAXBLOCK][3];
  int linkcount;
  pointer stubs[MAXBLOCK*3][8];
  int stubcount;
  pointer ccstub_return[MAXBLOCK];
  pointer literals[1024][2];
  int literalcount;
  int is_delayslot;
  u8 *out;
  struct ll_entry *jump_in[2048];
  struct ll_entry *jump_out[2048];
  struct ll_entry *jump_dirty[2048];
  ALIGNED(16) pointer hash_table[65536][4];
  ALIGNED(16) char shadow[2097152];
  char *copy;
  int expirep;
  unsigned int stop_after_jal;
  char cached_code[0x20000];
  char cached_code_words[2048*128];
  u32 recent_writes[8];
  u32 recent_write_index=0;
  unsigned int slave;
static int diag20_callcap(void) { return (slave && !diag36_strict_ram_sync) ? YAB_CALLCAP : 0; } /* PERFDIAG diag36: strict sync also ends slave slices at calls */ /* PERFDIAG diag20 */
  u32 invalidate_count;
  extern int master_reg[22];
  extern int master_cc;
  extern int master_pc; // Virtual PC
  extern void * master_ip; // Translated PC
  extern int slave_reg[22];
  extern int slave_cc;
  extern int slave_pc; // Virtual PC
  extern void * slave_ip; // Translated PC
  extern u8 restore_candidate[512];

  /* registers that may be allocated */
  /* 0-15 gpr */
#define SR   16 // Status register, including T bit
#define GBR  17 // Global base register
#define VBR  18 // Vector base register
#define MACH 19 // MACH
#define MACL 20 // MACL
#define PR   21 // Return address
#define TBIT 22 // T bit, seperate from SR

#define CCREG 23 // Cycle count
#define MMREG 24 // Pointer to memory_map
#define TEMPREG 25
#define PTEMP 25 // Prefetch temporary register
#define MOREG 26 // offset from memory_map
#define RHASH 27 // Return address hash
#define RHTBL 28 // Return address hash table address
#define RTEMP 29 // BRAF/BSRF address register
#define MAXREG 29
#define AGEN1 30 // Address generation temporary register
#define AGEN2 31 // Address generation temporary register
#define MGEN1 32 // Maptable address generation temporary register
#define MGEN2 33 // Maptable address generation temporary register

// SR's defined bits (M, Q, I3-I0, S, T): what LDC and RTE write to it, as the interpreter does.
// Unmasked, Virtua Fighter 2's slave set its interrupt mask with LDC from -16 and carried
// 0xFFFFFFF0, M and Q set, into the SR its MAC.L calls read.
#define SR_MASK 0x3F3

  /* instruction types */
#define NOP 0     // No operation
#define LOAD 1    // Load
#define STORE 2   // Store
#define RMW 3     // Read-Modify-Write
#define PCREL 4   // PC-relative Load
#define MOV 5     // Move 
#define ALU 6     // Arithmetic/logic
#define MULTDIV 7 // Multiply/divide
#define SHIFTIMM 8// Shift by immediate
#define IMM8 9    // 8-bit immediate
#define EXT 10    // Sign/Zero Extension
#define FLAGS 11  // SETT/CLRT/MOVT
#define UJUMP 12  // Unconditional jump
#define RJUMP 13  // Unconditional jump to register
#define CJUMP 14  // Conditional branch (BT/BF)
#define SJUMP 15  // Conditional branch with delay slot
#define COMPLEX 16// Complex instructions (function call)
#define SYSTEM 17 // Halt/Trap/Exception
#define SYSCALL 18// SYSCALL (TRAPA)
#define NI 19     // Not implemented
#define DATA 20   // Constant pool data not decoded as instructions
#define BIOS 21   // Emulate BIOS function

  /* addressing modes */
#define REGIND 1  // @Rn
#define POSTINC 2 // @Rn+
#define PREDEC 3  // @-Rm
#define DUALIND 4 // @(R0,Rn)
#define GBRIND 5  // @(R0,GBR)
#define GBRDISP 6 // @(disp,GBR)
#define REGDISP 7 // @(disp,Rn)

  /* stubs */
#define CC_STUB 1
#define LOADB_STUB 3
#define LOADW_STUB 4
#define LOADL_STUB 5
#define LOADS_STUB 6
#define STOREB_STUB 7
#define STOREW_STUB 8
#define STOREL_STUB 9
#define RMWT_STUB 10
#define RMWA_STUB 11
#define RMWX_STUB 12
#define RMWO_STUB 13

  /* branch codes */
#define TAKEN 1
#define NOTTAKEN 2
#define NODS 3

// asm linkage
int sh2_recompile_block(int addr);
void drc_fatal(const char *why) __attribute__((noreturn));
void *get_addr_ht(u32 vaddr);
void get_bounds(pointer addr,pointer *start,pointer *end);
static INLINE void dirty_bounds(const struct ll_entry *e,pointer *start,pointer *end);
void invalidate_addr(u32 addr);
void remove_hash(int vaddr);
void dyna_linker();
void verify_code();
/* Called from the generated code, their arguments in ARG1_REG..ARG3_REG (FASTCALL: in registers on
   32-bit x86 too) */
u32 FASTCALL DynarecMasterRteInterrupts(u32 pc);
u32 FASTCALL DynarecSlaveRteInterrupts(u32 pc);
void DynarecMasterRtePop(void);
void DynarecSlaveRtePop(void);
int FASTCALL idle_call_is_empty(u32 desc,u32 addr);
int FASTCALL idle_counter_skip(int cc,u32 desc,u32 iter);

/* Stress modes for testing the recompiler, read from the environment when it
   starts; all off, the code compiled is the usual code.
   YAB_DRC_JUNK: junk in host registers where they are undefined (the sum of
     1 after a call into C or the linkage's helpers, 2 after a slice's end,
     4 at a block's entry from outside).
   YAB_DRC_STUBS=1: every cycle check takes its stub (registers written back
     and loaded again), which comes straight back when the slice has not
     ended. The timing is unchanged. */
static int drc_junk,drc_stubs;
/* The C loop's turn: each SH-2 runs this many tenths of a line before the other (YAB_SLICE_TENTHS
   for tests). Five measured 2.5-5.5 % faster than one on the ARC-S, its pictures and sound as close
   to Mednafen's and Ymir's over the 98 test games */
static int drc_slice_tenths;
/* Where generated code ends a slice, back to the frame loop in C (YabauseDynarecOneFrameExecC) */
void slice_exit_master();
void slice_exit_slave();
#define SLICE_EXIT_SLAVE ((pointer)slice_exit_slave)
#define SLICE_EXIT_MASTER ((pointer)slice_exit_master)
void div1();
void macl();
void macw();
void master_handle_bios();
void add_to_linker(pointer addr,int target,int ext);
void slave_handle_bios();

// Needed by assembler
void wb_register(signed char r,signed char regmap[],u32 dirty);
void wb_dirtys(signed char i_regmap[],u32 i_dirty);
void wb_needed_dirtys(signed char i_regmap[],u32 i_dirty,int addr);
void load_regs(signed char entry[],signed char regmap[],int rs1,int rs2,int rs3);
void load_all_regs(signed char i_regmap[]);
void load_needed_regs(signed char i_regmap[],signed char next_regmap[]);
void load_regs_entry(int t);
void load_all_consts(signed char regmap[],u32 dirty,int i);


void nullf(const char *format, ...) {}
#define assem_debug nullf
#define inv_debug nullf

// The hash_table bin of a block's key (the SH-2 address; the slave's key is
// address + 1). linkage_arm.s computes the same function in jump_vaddr,
// jump_vaddr_slave and dyna_linker: keep them in step.
static INLINE u32 ht_index(u32 vaddr) { return ((vaddr >> 16) ^ vaddr) & 0xFFFF; }

static int page_write_hot(u32 page);

// Get address from virtual address
// This is called from the recompiled BRAF/BSRF instructions
void *get_addr(u32 vaddr)
{
  YAB_PROF_COUNT(PROF_SH2_GETADDR);
  struct ll_entry *head;
  struct ll_entry **link;
  u32 page=(vaddr&0xDFFFFFFF)>>12;
  if(page>1024) page=1024+(page&1023);
  head=jump_in[page];
  while(head!=NULL) {
    if(head->vaddr==vaddr) {
      pointer *ht_bin=hash_table[ht_index(vaddr)];
      ht_bin[3]=ht_bin[1];
      ht_bin[2]=ht_bin[0];
      ht_bin[1]=(pointer)head->addr;
      ht_bin[0]=vaddr;
      return head->addr;
    }
    head=head->next;
  }
  link=&jump_dirty[page];
  while((head=*link)!=NULL) {
    if(head->vaddr==vaddr) {
      // Don't restore blocks which are about to expire from the cache
      if((((u32)(pointer)head->addr-(u32)(pointer)out)<<(32-TARGET_SIZE_2))>0x60000000+(MAX_OUTPUT_BLOCK_SIZE<<(32-TARGET_SIZE_2)))
      if(verify_dirty((pointer)head->addr)) {
        pointer start,end;
        pointer *ht_bin;
        // The entry found moves to the head of its list: code a game keeps
        // rewriting between a few forms (Burning Rangers' vertex routines,
        // eleven of each among 600 entries) is found again at once
        *link=head->next;
        head->next=jump_dirty[page];
        jump_dirty[page]=head;
        // A page whose writes took its protection away stays without it for
        // a while: its blocks go on comparing their source on entry
        if(page_write_hot(page)) {
          ht_bin=hash_table[ht_index(vaddr)];
          if(ht_bin[0]==vaddr) {
            ht_bin[1]=(pointer)head->addr;
          }
          else
          {
            ht_bin[3]=ht_bin[1];
            ht_bin[2]=ht_bin[0];
            ht_bin[1]=(pointer)head->addr;
            ht_bin[0]=vaddr;
          }
          return head->addr;
        }
        cached_code[vaddr>>15]|=1<<((vaddr>>12)&7);
        cached_code[(vaddr^0x20000000)>>15]|=1<<((vaddr>>12)&7);
        #ifdef POINTERS_64BIT
        memory_map[vaddr>>12]|=0x4000000000000000LL;
        memory_map[(vaddr^0x20000000)>>12]|=0x4000000000000000LL;
        #else
        memory_map[vaddr>>12]|=0x40000000;
        memory_map[(vaddr^0x20000000)>>12]|=0x40000000;
        #endif
        restore_candidate[page>>3]|=1<<(page&7);
        dirty_bounds(head,&start,&end);
        if(start-(pointer)HighWram<0x100000) {
          u32 vstart=start-(pointer)HighWram+0x6000000;
          u32 vend=end-(pointer)HighWram+0x6000000;
          int i;
          for(i=-(int)(vstart&3);i<(int)(vend-vstart);i+=4) { // every word the range touches
            cached_code_words[((vstart<4194304?vstart:((vstart|0x400000)&0x7fffff))+i)>>5]|=1<<(((vstart+i)>>2)&7);
          }
        }
        if(start-(pointer)LowWram<0x100000) {
          u32 vstart=start-(pointer)LowWram+0x200000;
          u32 vend=end-(pointer)LowWram+0x200000;
          int i;
          for(i=-(int)(vstart&3);i<(int)(vend-vstart);i+=4) { // every word the range touches
            cached_code_words[((vstart<4194304?vstart:((vstart|0x400000)&0x7fffff))+i)>>5]|=1<<(((vstart+i)>>2)&7);
          }
        }
        ht_bin=hash_table[ht_index(vaddr)];
        if(ht_bin[0]==vaddr) {
          ht_bin[1]=(pointer)head->addr; // Replace existing entry
        }
        else
        {
          ht_bin[3]=ht_bin[1];
          ht_bin[2]=ht_bin[0];
          ht_bin[1]=(pointer)head->addr;
          ht_bin[0]=vaddr;
        }
        return head->addr;
      }
    }
    link=&head->next;
  }
  sh2_recompile_block(vaddr);
  return get_addr(vaddr);
}
// Look up address in hash table first
void *get_addr_ht(u32 vaddr)
{
  pointer *ht_bin=hash_table[ht_index(vaddr)];
  if(ht_bin[0]==vaddr) return (void *)ht_bin[1];
  if(ht_bin[2]==vaddr) return (void *)ht_bin[3];
  return get_addr(vaddr);
}

void clear_all_regs(signed char regmap[])
{
  int hr;
  for (hr=0;hr<HOST_REGS;hr++) regmap[hr]=-1;
}

signed char get_reg(signed char regmap[],int r)
{
  int hr;
  for (hr=0;hr<HOST_REGS;hr++) if(hr!=EXCLUDE_REG&&regmap[hr]==r) return hr;
  return -1;
}

// Get a second temporary register (hopefully different from the first)
signed char get_alt_reg(signed char regmap[],int r)
{
  int hr;
  for (hr=HOST_REGS-1;hr>=0;hr--) if(hr!=EXCLUDE_REG&&regmap[hr]==r) return hr;
  return -1;
}

// Find a register that is available for two consecutive cycles
signed char get_reg2(signed char regmap1[],signed char regmap2[],int r)
{
  int hr;
  for (hr=0;hr<HOST_REGS;hr++) if(hr!=EXCLUDE_REG&&regmap1[hr]==r&&regmap2[hr]==r) return hr;
  return -1;
}

int count_free_regs(signed char regmap[])
{
  int count=0;
  int hr;
  for(hr=0;hr<HOST_REGS;hr++)
  {
    if(hr!=EXCLUDE_REG) {
      if(regmap[hr]<0) count++;
    }
  }
  return count;
}

void dirty_reg(struct regstat *cur,signed char reg)
{
  int hr;
  if(reg<0) return;
  for (hr=0;hr<HOST_REGS;hr++) {
    if((cur->regmap[hr]&63)==reg) {
      cur->dirty|=1<<hr;
    }
  }
}

// A register's bit in a mask of registers (regstat's u): none for no
// register (-1)
static INLINE u64 regbit(int r) { return r>=0?1ULL<<r:0; }

// Whether host register hr holds a constant in the mask doingcp (regstat's
// wasdoingcp, isdoingcp): no host register (-1) holds none
static INLINE int doingcp(u32 mask,int hr) { return hr>=0&&((mask>>hr)&1); }

void set_const(struct regstat *cur,signed char reg,u64 value)
{
  int hr;
  if(reg<0) return;
  for (hr=0;hr<HOST_REGS;hr++) {
    if(cur->regmap[hr]==reg) {
      cur->isdoingcp|=1<<hr;
      cur->cpmap[hr]=value;
    }
    else if((cur->regmap[hr]^64)==reg) {
      cur->isdoingcp|=1<<hr;
      cur->cpmap[hr]=value>>32;
    }
  }
}

void clear_const(struct regstat *cur,signed char reg)
{
  int hr;
  if(reg<0) return;
  for (hr=0;hr<HOST_REGS;hr++) {
    if((cur->regmap[hr]&63)==reg) {
      cur->isdoingcp&=~(1<<hr);
    }
  }
}

int is_const(struct regstat *cur,signed char reg)
{
  int hr;
  if(reg<0) return 0;
  for (hr=0;hr<HOST_REGS;hr++) {
    if((cur->regmap[hr]&63)==reg) {
      return (cur->isdoingcp>>hr)&1;
    }
  }
  return 0;
}
u64 get_const(struct regstat *cur,signed char reg)
{
  int hr;
  if(reg<0) return 0;
  for (hr=0;hr<HOST_REGS;hr++) {
    if(cur->regmap[hr]==reg) {
      return cur->cpmap[hr];
    }
  }
  drc_fatal("unknown constant");
}

void sh2_set_const(u32 *isconst,u32 *constmap,signed char reg,u64 value)
{
  *isconst|=1<<reg;
  constmap[reg]=value;
}

void sh2_clear_const(u32 *isconst,u32 *constmap,signed char reg)
{
  if(reg<0) return;
  *isconst&=~(1<<reg);
}

// Least soon needed registers
// Look at the next ten instructions and see which registers
// will be used.  Try not to reallocate these.
void lsn(unsigned char hsn[], int i, int *preferred_reg)
{
  int j;
  int b=-1;
  for(j=0;j<9;j++)
  {
    if(i+j>=slen) {
      j=slen-i-1;
      break;
    }
    if(itype[i+j]==UJUMP||itype[i+j]==RJUMP)
    {
      // Don't go past an unconditonal jump
      j++;
      break;
    }
  }
  for(;j>=0;j--)
  {
    if(rs1[i+j]>=0) hsn[rs1[i+j]]=j;
    if(rs2[i+j]>=0) hsn[rs2[i+j]]=j;
    if(rs3[i+j]>=0) hsn[rs3[i+j]]=j;
    if(rt1[i+j]>=0) hsn[rt1[i+j]]=j;
    if(rt2[i+j]>=0) hsn[rt2[i+j]]=j;
    if(rs1[i+j]==TBIT) hsn[SR]=j;
    if(rs2[i+j]==TBIT) hsn[SR]=j;
    if(rs3[i+j]==TBIT) hsn[SR]=j;
    if(rt1[i+j]==TBIT) hsn[SR]=j;
    if(rt2[i+j]==TBIT) hsn[SR]=j;
    if(i+j>=0&&(itype[i+j]==UJUMP||itype[i+j]==CJUMP||itype[i+j]==SJUMP))
    {
      hsn[CCREG]=j;
      b=j;
    }
  }
  if(b>=0)
  {
    if(ba[i+b]>=start && ba[i+b]<(start+slen*4))
    {
      // Follow first branch
      int t=(ba[i+b]-start)>>2;
      j=7-b;if(t+j>=slen) j=slen-t-1;
      for(;j>=0;j--)
      {
        if(rs1[t+j]>=0) if(hsn[rs1[t+j]]>j+b+2) hsn[rs1[t+j]]=j+b+2;
        if(rs2[t+j]>=0) if(hsn[rs2[t+j]]>j+b+2) hsn[rs2[t+j]]=j+b+2;
        if(rs3[t+j]>=0) if(hsn[rs2[t+j]]>j+b+2) hsn[rs2[t+j]]=j+b+2;
      }
    }
    // TODO: preferred register based on backward branch
  }
  // Delay slot should preferably not overwrite branch conditions or cycle count
  if(i>0&&(itype[i-1]==RJUMP||itype[i-1]==UJUMP||itype[i-1]==SJUMP)) {
    if(rs1[i-1]>=0) if(hsn[rs1[i-1]]>1) hsn[rs1[i-1]]=1;
    if(rs2[i-1]>=0) if(hsn[rs2[i-1]]>1) hsn[rs2[i-1]]=1;
    if(rs3[i-1]>=0) if(hsn[rs3[i-1]]>1) hsn[rs3[i-1]]=1;
    if(itype[i-1]==SJUMP) if(hsn[SR]>1) hsn[SR]=1;
    hsn[CCREG]=1;
    // ...or hash tables
    hsn[RHASH]=1;
    hsn[RHTBL]=1;
    // .. or branch target
    hsn[RTEMP]=1;
  }
  // If reading/writing T bit, need SR
  if(rs1[i]==TBIT||rs2[i]==TBIT||rt1[i]==TBIT||rt2[i]==TBIT) {
    hsn[SR]=0;
  }
  // Don't remove the memory_map registers either
  if(itype[i]==LOAD || itype[i]==STORE || itype[i]==RMW || itype[i]==PCREL) {
    hsn[MOREG]=0;
  }
  if(itype[i]==UJUMP || itype[i]==RJUMP || itype[i]==SJUMP)
  {  
    if(itype[i+1]==LOAD || itype[i+1]==STORE || itype[i+1]==RMW || itype[i+1]==PCREL) {
      hsn[MOREG]=0;
    }
  }
  if(itype[i]==SYSTEM && opcode[i]==12) { // TRAPA
    hsn[MOREG]=0;
    // The cycle count is none of TRAPA's rs1-rs3: with every host register
    // taken, R15 was given the count's, and the count system_assemble reads
    // back there replaced the stack pointer
    hsn[CCREG]=0;
  }
  // Don't remove the miniht registers
  if(itype[i]==UJUMP||itype[i]==RJUMP)
  {
    hsn[RHASH]=0;
    hsn[RHTBL]=0;
    // or branch target
    hsn[RTEMP]=0;
  }
}

// We only want to allocate registers if we're going to use them again soon
int needed_again(int r, int i)
{
  int j;
  int rn=10;
  
  if(i>0&&(itype[i-1]==UJUMP||itype[i-1]==RJUMP))
  {
    if(ba[i-1]<start || ba[i-1]>start+slen*4-4)
      return 0; // Don't need any registers if exiting the block
  }
  for(j=0;j<9;j++)
  {
    if(i+j>=slen) {
      j=slen-i-1;
      break;
    }
    if(itype[i+j]==UJUMP||itype[i+j]==RJUMP)
    {
      // Don't go past an unconditonal jump
      j++;
      break;
    }
    if(itype[i+j]==SYSCALL||itype[i+j]==SYSTEM) 
    {
      break;
    }
  }
  for(;j>=1;j--)
  {
    if(rs1[i+j]==r) rn=j;
    if(rs2[i+j]==r) rn=j;
    if((unneeded_reg[i+j]>>r)&1) rn=10;
    if(i+j>=0&&(itype[i+j]==UJUMP||itype[i+j]==CJUMP||itype[i+j]==SJUMP))
    {
    }
  }
  if(rn<10) return 1;
  return 0;
}

// Try to match register allocations at the end of a loop with those
// at the beginning
int loop_reg(int i, int r, int hr)
{
  int j,k;
  for(j=0;j<9;j++)
  {
    if(i+j>=slen) {
      j=slen-i-1;
      break;
    }
    if(itype[i+j]==UJUMP||itype[i+j]==RJUMP)
    {
      // Don't go past an unconditonal jump
      j++;
      break;
    }
  }
  k=0;
  if(i>0){
    if(itype[i-1]==UJUMP||itype[i-1]==CJUMP||itype[i-1]==SJUMP)
      k--;
  }
  for(;k<j;k++)
  {
    if(r<64&&((unneeded_reg[i+k]>>r)&1)) return hr;
    if(i+k>=0&&(itype[i+k]==UJUMP||itype[i+k]==CJUMP||itype[i+k]==SJUMP))
    {
      if(ba[i+k]>=start && ba[i+k]<(start+i*2))
      {
        int t=(ba[i+k]-start)>>1;
        int reg=get_reg(regs[t].regmap_entry,r);
        if(reg>=0) return reg;
      }
    }
  }
  return hr;
}

// Allocate every register, preserving source/target regs
void alloc_all(struct regstat *cur,int i)
{
  int hr;
  
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG) {
      if(((cur->regmap[hr]&63)!=rs1[i])&&((cur->regmap[hr]&63)!=rs2[i])&&((cur->regmap[hr]&63)!=rs3[i])&&
         ((cur->regmap[hr]&63)!=rt1[i])&&((cur->regmap[hr]&63)!=rt2[i]))
      {
        cur->regmap[hr]=-1;
        cur->dirty&=~(1<<hr);
      }
    }
  }
}

int can_direct_read(int address)
{
  if(diag64_tcache) return 0; /* diag64: constant-address loads must trap to the glue for timing */
  if((address&0xDFF00000)==0x200000) return 1;
  if((address&0xDE000000)==0x6000000) return 1;
  if((address&0xDFF00000)==0) return 1;
  return 0;
}

int can_direct_write(int address)
{
  if(diag64_tcache) return 0; /* diag64: constant-address stores must trap to the glue for timing */
  if((address&0xDFF00000)==0x200000) return 1;
  if((address&0xDE000000)==0x6000000) return 1;
  return 0;
}

// Host address of guest memory, compiled in as a constant: a 64-bit
// immediate on the 64-bit backends (emit_movimm_ptr)
#if !defined(DRC_64)
#define emit_movimm_ptr(imm,rt) emit_movimm(imm,rt)
#endif
static pointer map_address(u32 address)
{
  if((address&0xDFF00000)==0x200000) return (pointer)LowWram+(address&0xFFFFF);
  if((address&0xDE000000)==0x6000000) return (pointer)HighWram+(address&0xFFFFF);
  assert((address&0xDFF00000)==0);
  return (pointer)BiosRom+(address&0x7FFFF); /* PERFDIAG diag9: was 0x8FFFF; Mednafen BIOSROM is exactly 512 KB */
}

#ifdef __i386__
#include "assem_x86.c"
#endif
// Cache effects some games rely on, which the recompiler cannot get from
// main memory (it maps work RAM directly). Enabled per game by product code.
//  - Astal: the slave calls SBL's SCU-mask routine, which stores its mask in
//    the master's variable (0x06000348). The master keeps that line in its
//    data cache and never sees the slave's value; here the store is dropped.
//    Without it the master unmasks every interrupt and the game stops.
//  - Dark Savior: the master loads its main program over the page where the
//    slave spins in the loader's command loop. The slave keeps running that
//    loop from its instruction cache; here the page's old bytes are kept as
//    the slave's shadow, and its blocks there are compiled from it, until the
//    slave purges its cache or stays out of the page for 300 frames.
#include "shim.h" /* PERFDIAG diag9: was ../cs2.h; diag49: cdip wired to the disc product number, cachefix on */
#define CACHEFIX_MASKVAR      1
#define CACHEFIX_SLAVE_ICACHE 2
void invalidate_blocks(u32 firstblock,u32 lastblock);
static int cachefix_flags=-1;
static u8 icache_shadow[4096];
static int icache_shadow_page=-1;
static int icache_shadow_away;
static u8 icache_snap[4096];      // the slave's page, copied at the last VBlank-OUT
static int icache_snap_page=-1;
/* diag49: DynarecCacheWrite only runs on the store-stub path, which a
   store takes only when its page's memory_map entry has the protection
   bit (compiled code in the page). If nothing was compiled from the
   mask variable's page, the slave's store is an inline direct store and
   MASKVAR never fires. Force the bit on that page (and its cache-through
   mirror) so every store there traps to the stub; invalidate_blocks
   clears it again, so DynarecCacheTick re-asserts it once a frame. */
static void diag49_protect_mask_page(void)
{
  memory_map[0x06000348>>12] |= 0x4000000000000000LL;
  memory_map[(0x06000348>>12)^0x20000] |= 0x4000000000000000LL;
}
/* diag57: same trick for the Astal movie wait-loop flag page (address
   resolved at runtime from the literal pool by the glue): force the
   protection bit so dynarec stores there trap to the stub/bus path
   where the glue's write watch sits. Re-asserted per frame in
   DynarecCacheTick because invalidate_blocks clears it. Diagnostic
   only: stores to that page take the slow path while watching. */
static u32 diag57_watch_addr;
static void diag57_protect_watch_page(void)
{
  if(!diag57_watch_addr) return;
  memory_map[diag57_watch_addr>>12] |= 0x4000000000000000LL;
  memory_map[(diag57_watch_addr>>12)^0x20000] |= 0x4000000000000000LL;
}
void diag57_set_watch(u32 addr)
{
  diag57_watch_addr=addr&0x0FFFFFFF;
  diag57_protect_watch_page();
}
/* diag64: set/clear the trap bits on every direct-mapped RAM page.
   ON: bit63 (load stub) + bit62 (store stub) everywhere. OFF: clear
   bit63, and clear bit62 except where it means code-page protection
   (cached_code) or the always-protected BIOS, restoring diag63 map
   state; the mask/flag pages are re-asserted by DynarecCacheTick. */
void diag64_tcache_apply_map(void)
{
  static const struct { int first, last; } ranges[] = {
    {0x00000, 0x00100},   /* BIOS */
    {0x00200, 0x00300},   /* Low WorkRAM */
    {0x06000, 0x08000},   /* High WorkRAM */
    {0x20200, 0x20300},   /* Low cache-through mirror */
    {0x26000, 0x28000},   /* High cache-through mirror */
  };
  unsigned r; int n;
  for(r=0;r<sizeof(ranges)/sizeof(ranges[0]);r++)
    for(n=ranges[r].first;n<ranges[r].last;n++) {
      if(diag64_tcache)
        memory_map[n]|=0xC000000000000000LL;
      else {
        memory_map[n]&=~0x8000000000000000LL;
        if(n>=0x100 && !((cached_code[n>>3]>>(n&7))&1))
          memory_map[n]&=~0x4000000000000000LL;
      }
    }
}
static int cachefix_get(void)
{
  static const struct { const char *id; int flags; } db[]={
    { "MK-81019", CACHEFIX_MASKVAR },      // Astal (USA)
    { "GS-9019",  CACHEFIX_MASKVAR },      // Astal (Japan)
    { "MK-81304", CACHEFIX_SLAVE_ICACHE }, // Dark Savior (USA, Europe)
    { "T-22101G", CACHEFIX_SLAVE_ICACHE }, // Dark Savior (Japan)
    { "GS-9184",  CACHEFIX_SLAVE_ICACHE }, // Dragon Force II (Japan)
  };
  unsigned k;
  // Worked out once after each reset (SH2DynarecReset clears it); the disc's
  // header is read at reset, before the CPUs run.
  if(cachefix_flags>=0) return cachefix_flags;
  if(cdip==NULL) return 0;
  cachefix_flags=0;
  for(k=0;k<sizeof(db)/sizeof(db[0]);k++)
    if(!strcmp(cdip->itemnum,db[k].id)) cachefix_flags=db[k].flags;
  if(cachefix_flags&CACHEFIX_MASKVAR) diag49_protect_mask_page(); /* diag49 */
  return cachefix_flags;
}
/* diag49: perf-log visibility + per-disc reset. SH2DynarecReset is never
   called by the glue, so without this the flags computed for one disc
   would stick for the next game loaded in the same process. */
int diag49_cachefix_drops; /* slave mask-variable stores dropped (MASKVAR) */
int diag49_cachefix_flags(void) { return cachefix_get(); }
void diag49_cachefix_reset(void)
{
  cachefix_flags=-1;
  icache_shadow_page=-1;
  icache_snap_page=-1;
  diag49_cachefix_drops=0;
}
static void icache_release(void)
{
  int p=icache_shadow_page;
  icache_shadow_page=-1;
  invalidate_blocks((u32)p,(u32)p);
}
// DMA (SCU or SH-2) wrote [start, start+length) and is about to invalidate
// it; its bytes are already in memory, so the shadow comes from the page as
// it was at the last VBlank-OUT.
void DynarecCacheDma(u32 start,u32 length)
{
  u32 a=start&0x0FFFFFFF,e=(start+length-1)&0x0FFFFFFF;
  if(!(cachefix_get()&CACHEFIX_SLAVE_ICACHE)||icache_shadow_page>=0||icache_snap_page<0) return;
  if(!yabsys.IsSSH2Running||((((u32)slave_pc)&0x0FFFFFFF)>>12)!=(u32)icache_snap_page) return;
  if((u32)icache_snap_page<(a>>12)||(u32)icache_snap_page>(e>>12)) return;
  memcpy(icache_shadow,icache_snap,4096);
  icache_shadow_page=icache_snap_page;
  icache_shadow_away=0;
}
// A store the generated code sends to C (its page holds compiled code):
// returns 0 if it must not reach memory.
int DynarecCacheWrite(u32 addr)
{
  int f=cachefix_get();
  u32 a=addr&0x0FFFFFFF;
  if(!f) return 1;
  if((f&CACHEFIX_MASKVAR)&&CurrentSH2==SSH2&&(a&~3)==0x06000348) { diag49_cachefix_drops++; diag49_protect_mask_page(); return 0; } /* diag49: count for perf log, keep the page trapped */
  if((f&CACHEFIX_SLAVE_ICACHE)&&CurrentSH2==MSH2&&icache_shadow_page<0&&yabsys.IsSSH2Running&&
     (a>>12)>=0x6000&&(a>>12)<0x8000&&((((u32)slave_pc)&0x0FFFFFFF)>>12)==(a>>12)) {
    memcpy(icache_shadow,(u8 *)HighWram+(a&0xFF000),4096);
    icache_shadow_page=(int)(a>>12);
    icache_shadow_away=0;
  }
  return 1;
}
// The slave purged its cache (CCR bit 4).
void DynarecCachePurge(SH2_struct *sh)
{
  if(sh==SSH2&&icache_shadow_page>=0) icache_release();
}
// Once a frame (VBlank-OUT).
void DynarecCacheTick(void)
{
  if(cachefix_get()&CACHEFIX_MASKVAR) diag49_protect_mask_page(); /* diag49: invalidate_blocks clears the bit */
  diag57_protect_watch_page(); /* diag57 */
  if(diag64_tcache) diag64_tcache_apply_map(); /* diag64: re-assert trap bits invalidate_blocks cleared */
  if(icache_shadow_page<0) {
    u32 pc=((u32)slave_pc)&0x0FFFFFFF;
    icache_snap_page=-1;
    if((cachefix_get()&CACHEFIX_SLAVE_ICACHE)&&yabsys.IsSSH2Running&&(pc>>12)>=0x6000&&(pc>>12)<0x8000) {
      memcpy(icache_snap,(u8 *)HighWram+(pc&0xFF000),4096);
      icache_snap_page=(int)(pc>>12);
    }
    return;
  }
  if(((((u32)slave_pc)&0x0FFFFFFF)>>12)==(u32)icache_shadow_page) icache_shadow_away=0;
  else if(++icache_shadow_away>=300) icache_release();
}

#ifdef __x86_64__
#include "assem_x64.c"
#endif
#ifdef __arm__
#include "assem_arm.c"
#endif
#ifdef __aarch64__
#include "assem_arm64.c"
#endif

// Add virtual address mapping to linked list
void ll_add(struct ll_entry **head,int vaddr,void *addr)
{
  struct ll_entry *new_entry;
  new_entry=malloc(sizeof(struct ll_entry));
  assert(new_entry!=NULL);
  new_entry->vaddr=vaddr;
  new_entry->reg32=0;
  new_entry->addr=addr;
  new_entry->next=*head;
  new_entry->bstart=new_entry->bend=0;
  *head=new_entry;
}

// A jump_dirty entry with the source range its dirty stub will check: the
// walks over jump_dirty read it here instead of decoding the stub
// (get_bounds), which Burning Rangers' writes into its code pages made
// tens of thousands of times a frame
static void ll_add_dirty(struct ll_entry **head,int vaddr,void *addr,pointer bstart,pointer bend)
{
  ll_add(head,vaddr,addr);
  (*head)->bstart=bstart;
  (*head)->bend=bend;
}

// The source range of a jump_dirty entry, as get_bounds decodes it from
// the entry's stub
static INLINE void dirty_bounds(const struct ll_entry *e,pointer *start,pointer *end)
{
  *start=e->bstart;
  *end=e->bend;
#ifndef NDEBUG
  {
    pointer s,t;
    get_bounds((pointer)e->addr,&s,&t);
    assert(s==*start&&t==*end);
  }
#endif
}

// ll_add_nodup for a clean entry point, with the source range of its block
static void ll_add_nodup_bounds(struct ll_entry **head,int vaddr,void *addr,pointer bstart,pointer bend)
{
  struct ll_entry *ptr;
  for(ptr=*head;ptr!=NULL;ptr=ptr->next)
    if(ptr->vaddr==vaddr) return;
  ll_add(head,vaddr,addr);
  (*head)->bstart=bstart;
  (*head)->bend=bend;
}

// Check if an address is already compiled
// but don't return addresses which are about to expire from the cache
void *check_addr(u32 vaddr)
{
  struct ll_entry *head;
  u32 page;
  pointer *ht_bin=hash_table[ht_index(vaddr)];
  // Not a block the expiry is about to free (within three eighths of the
  // buffer ahead of the code being written): the distance is taken in 32
  // bits, as in the other lookups, where the shift drops everything above
  // the buffer's size. No branch is linked to a block whose incoming links
  // are already cut.
  if(ht_bin[0]==vaddr) {
    if((((u32)ht_bin[1]-MAX_OUTPUT_BLOCK_SIZE-(u32)(pointer)out)<<(32-TARGET_SIZE_2))>0x60000000+(MAX_OUTPUT_BLOCK_SIZE<<(32-TARGET_SIZE_2)))
      if(isclean(ht_bin[1])) return (void *)ht_bin[1];
  }
  if(ht_bin[2]==vaddr) {
    if((((u32)ht_bin[3]-MAX_OUTPUT_BLOCK_SIZE-(u32)(pointer)out)<<(32-TARGET_SIZE_2))>0x60000000+(MAX_OUTPUT_BLOCK_SIZE<<(32-TARGET_SIZE_2)))
      if(isclean(ht_bin[3])) return (void *)ht_bin[3];
  }
  page=(vaddr&0xDFFFFFFF)>>12;
  if(page>1024) page=1024+(page&1023);
  head=jump_in[page];
  while(head!=NULL) {
    if(head->vaddr==vaddr) {
      if((((u32)(pointer)head->addr-(u32)(pointer)out)<<(32-TARGET_SIZE_2))>0x60000000+(MAX_OUTPUT_BLOCK_SIZE<<(32-TARGET_SIZE_2))) {
        // Update existing entry with current address
        if(ht_bin[0]==vaddr) {
          ht_bin[1]=(pointer)head->addr;
          return head->addr;
        }
        if(ht_bin[2]==vaddr) {
          ht_bin[3]=(pointer)head->addr;
          return head->addr;
        }
        // Insert into hash table with low priority.
        // Don't evict existing entries, as they are probably
        // addresses that are being accessed frequently.
        if(ht_bin[0]==-1) {
          ht_bin[1]=(pointer)head->addr;
          ht_bin[0]=vaddr;
        }else if(ht_bin[2]==-1) {
          ht_bin[3]=(pointer)head->addr;
          ht_bin[2]=vaddr;
        }
        return head->addr;
      }
    }
    head=head->next;
  }
  return 0;
}

void remove_hash(int vaddr)
{
  pointer *ht_bin=hash_table[ht_index(vaddr)];
  if(ht_bin[2]==vaddr) {
    ht_bin[2]=ht_bin[3]=-1;
  }
  if(ht_bin[0]==vaddr) {
    ht_bin[0]=ht_bin[2];
    ht_bin[1]=ht_bin[3];
    ht_bin[2]=ht_bin[3]=-1;
  }
}

// Whether a code address lies in the same eighth of the translation cache
// as base, counted from the cache's start. Shifted absolute addresses only
// agree with the cache's eighths when it starts on a 2 MB boundary; the
// static buffer doesn't, so the expiry missed the records in the eighths'
// tails (the last one's never), and blocks overwritten after a wrap were
// still entered or verified (crashes in recompiled code and in memcmp).
static INLINE int same_region(pointer p,pointer base,int shift)
{
  return ((p-(pointer)BASE_ADDR)>>shift)==((base-(pointer)BASE_ADDR)>>shift);
}

void ll_remove_matching_addrs(struct ll_entry **head,pointer addr,int shift)
{
  struct ll_entry *next;
  while(*head) {
    if(same_region((pointer)(*head)->addr,addr,shift) ||
       same_region((pointer)(*head)->addr-MAX_OUTPUT_BLOCK_SIZE,addr,shift))
    {
      inv_debug("EXP: Remove pointer to %x (%x)\n",(int)(pointer)(*head)->addr,(*head)->vaddr);
      remove_hash((*head)->vaddr);
      next=(*head)->next;
      free(*head);
      *head=next;
    }
    else
    {
      head=&((*head)->next);
    }
  }
}

// Remove all entries from linked list
void ll_clear(struct ll_entry **head)
{
  struct ll_entry *cur;
  struct ll_entry *next;
  if((cur=*head)) {
    *head=0;
    while(cur) {
      next=cur->next;
      free(cur);
      cur=next;
    }
  }
}

// Dereference the pointers and remove if it matches
void ll_kill_pointers(struct ll_entry *head,pointer addr,int shift)
{
  while(head) {
    pointer ptr=get_pointer(head->addr);
    inv_debug("EXP: Lookup pointer to %x at %x (%x)\n",(int)ptr,(int)(pointer)head->addr,head->vaddr);
    if(same_region(ptr,addr,shift) ||
       same_region(ptr-MAX_OUTPUT_BLOCK_SIZE,addr,shift))
    {
      inv_debug("EXP: Kill pointer at %x (%x)\n",(int)(pointer)head->addr,head->vaddr);
      #if defined(__arm__) || defined(__aarch64__)
      pointer host_addr=(pointer)kill_pointer(head->addr);
        needs_clear_cache[(host_addr-(pointer)BASE_ADDR)>>17]|=1<<(((host_addr-(pointer)BASE_ADDR)>>12)&31);
      #else
      kill_pointer(head->addr);
      #endif
    }
    head=head->next;
  }
}

// This is called when we write to a compiled block
void invalidate_page(u32 page)
{
  struct ll_entry *head;
  struct ll_entry *next;
  head=jump_in[page];
  jump_in[page]=0;
  while(head!=NULL) {
    inv_debug("INVALIDATE: %x\n",head->vaddr);
    remove_hash(head->vaddr);
    next=head->next;
    free(head);
    head=next;
  }
  head=jump_out[page];
  jump_out[page]=0;
  while(head!=NULL) {
    inv_debug("INVALIDATE: kill pointer to %x (%x)\n",head->vaddr,(int)(pointer)head->addr);
    #if defined(__arm__) || defined(__aarch64__)
    pointer host_addr=(pointer)kill_pointer(head->addr);
      needs_clear_cache[(host_addr-(pointer)BASE_ADDR)>>17]|=1<<(((host_addr-(pointer)BASE_ADDR)>>12)&31);
    #else
    kill_pointer(head->addr);
    #endif
    next=head->next;
    free(head);
    head=next;
  }
}

void invalidate_blocks(u32 firstblock,u32 lastblock)
{
  diag19_dynarec_gen++; /* PERFDIAG diag19 */
  YAB_PROF_COUNT(PROF_SH2_INVAL);
  u32 page;
  int block;
  u32 first,last;
  u32 tfirst,tlast;
  first=firstblock<1024?firstblock:1024+(firstblock&1023);
  last=lastblock<1024?lastblock:1024+(lastblock&1023);
  tfirst=first;tlast=last;
  // Invalidate every page a block reaching the written pages spans: blocks
  // that start in them and run on, and blocks that start up to two pages
  // before (a block is at most MAXBLOCK instructions, 8 KB, constant pool
  // included) and run into them. Grandia's movie decoder keeps its bit
  // position in words of a constant pool past a page boundary (0x06038138),
  // which a block starting in the page before loads as constants.
  for(block=firstblock>=2?firstblock-2:0;block<=lastblock;block++) {
    struct ll_entry *head;
    page=block&0xDFFFF;
    if(page>1024) page=1024+(page&1023);
    inv_debug("INVALIDATE: %x..%x (%d)\n",firstblock<<12,lastblock<<12,page);
    head=jump_dirty[page];
    while(head!=NULL) {
      pointer start,end;
      if((head->vaddr>>12)==block) { // Ignore vaddr hash collision
        dirty_bounds(head,&start,&end);
        if(start>=(pointer)LowWram&&end<(pointer)LowWram+1048576) {
          u32 s=512+(((start-(pointer)LowWram)>>12)&255), e=512+(((end-1-(pointer)LowWram)>>12)&255);
          if(s<=tlast&&e>=tfirst) {
            if(s<first) first=s;
            if(e>last) last=e;
          }
        }
        // FIXME: Aliasing/mirroring is wrong here
        if(start>=(pointer)HighWram&&end<(pointer)HighWram+1048576) {
          u32 s=1024+(((start-(pointer)HighWram)>>12)&255), e=1024+(((end-1-(pointer)HighWram)>>12)&255);
          if(s<=tlast&&e>=tfirst) {
            if(s<first) first=s;
            if(e>last) last=e;
          }
        }
      }
      head=head->next;
    }
  }
  while(first<=last) {
    invalidate_page(first);
    first++;
  }
  #if defined(__arm__) || defined(__aarch64__)
    do_clear_cache();
  #endif
  
  for(block=firstblock;block<=lastblock;block++) {
    // Don't trap writes
    cached_code[block>>3]&=~(1<<(block&7));
    cached_code[(block^0x20000)>>3]&=~(1<<(block&7));
    
    #ifdef POINTERS_64BIT
    if((block>=0x0200&&block<0x0300)||(block>=0x20200&&block<0x20300)) {
      memory_map[block]=((u64)LowWram-((block<<12)&0xFFF00000))>>2;
      memory_map[block^0x20000]=((u64)LowWram-(((block^0x20000)<<12)&0xFFF00000))>>2;
    }
    if((block>=0x6000&&block<0x8000)||(block>=0x26000&&block<0x28000)) {
      memory_map[block]=((u64)HighWram-((block<<12)&0xFFF00000))>>2;
      memory_map[block^0x20000]=((u64)HighWram-(((block^0x20000)<<12)&0xFFF00000))>>2;
    }
    if(diag64_tcache) { /* diag64: the map reset above dropped the trap bits */
      memory_map[block]|=0xC000000000000000LL;
      memory_map[block^0x20000]|=0xC000000000000000LL;
    }
    #else
    if((block>=0x0200&&block<0x0300)||(block>=0x20200&&block<0x20300)) {
      memory_map[block]=((pointer)LowWram-((block<<12)&0xFFF00000))>>2;
      memory_map[block^0x20000]=((pointer)LowWram-(((block^0x20000)<<12)&0xFFF00000))>>2;
    }
    if((block>=0x6000&&block<0x8000)||(block>=0x26000&&block<0x28000)) {
      memory_map[block]=((pointer)HighWram-((block<<12)&0xFFF00000))>>2;
      memory_map[block^0x20000]=((pointer)HighWram-(((block^0x20000)<<12)&0xFFF00000))>>2;
    }
    #endif
    page=block&0xDFFFF;
    if(page>1024) page=1024+(page&1023);
    memset(cached_code_words+(page<<7),0,128);
  }
  #ifdef USE_MINI_HT
  memset(mini_ht_master,-1,sizeof(mini_ht_master));
  memset(mini_ht_slave,-1,sizeof(mini_ht_slave));
  #endif
}
// A store changed a word of compiled code (Burning Rangers rewrites single
// instructions of its 3D routines, neg and nop, bt and bf, about 30 times a
// frame): only the blocks whose source holds the word are taken out, their
// clean entry points, hash entries and the links into them. The page stays
// protected and its other blocks clean; invalidating it whole left every
// block of the page entered through its source check until it was cleaned
// again. Returns 0 (nothing done) when an entry point lacks its range.
static int invalidate_word(u32 addr)
{
  u32 a=addr&0xDFFFFFFF, wp=a>>12, b, removed[64];
  pointer host;
  int nremoved=0, k;
  if(a>=0x6000000&&a<0x8000000) host=(pointer)HighWram+(a&0xFFFFF);
  else if(a>=0x200000&&a<0x300000) host=(pointer)LowWram+(a&0xFFFFF);
  else return 0;
  // a block starts at most two pages before the word (MAXBLOCK, invalidate_blocks)
  for(b=wp>=2?wp-2:0;b<=wp;b++) {
    struct ll_entry *e;
    u32 pg=b&0xDFFFF;
    if(pg>1024) pg=1024+(pg&1023);
    for(e=jump_in[pg];e!=NULL;e=e->next)
      if(!e->bend) return 0;
  }
  for(b=wp>=2?wp-2:0;b<=wp;b++) {
    struct ll_entry **pp;
    u32 pg=b&0xDFFFF;
    if(pg>1024) pg=1024+(pg&1023);
    pp=&jump_in[pg];
    while(*pp) {
      struct ll_entry *e=*pp;
      if(host>=e->bstart&&host<e->bend) {
        if(nremoved==64) return -1; // too many to track: the caller takes the pages whole
        removed[nremoved++]=e->vaddr;
        remove_hash(e->vaddr);
        *pp=e->next;
        free(e);
      }
      else pp=&e->next;
    }
  }
  // the links made into the entry points taken out
  for(k=0;k<nremoved;k++) {
    struct ll_entry **pp;
    u32 pg=(removed[k]&0xDFFFFFFF)>>12;
    if(pg>1024) pg=1024+(pg&1023);
    pp=&jump_out[pg];
    while(*pp) {
      struct ll_entry *e=*pp;
      if(e->vaddr==removed[k]) {
        #if defined(__arm__) || defined(__aarch64__)
        pointer host_addr=(pointer)kill_pointer(e->addr);
          needs_clear_cache[(host_addr-(pointer)BASE_ADDR)>>17]|=1<<(((host_addr-(pointer)BASE_ADDR)>>12)&31);
        #else
        kill_pointer(e->addr);
        #endif
        *pp=e->next;
        free(e);
      }
      else pp=&e->next;
    }
  }
  if(!nremoved) {
    // No clean block holds the word (its blocks are dirty, entered through
    // their source check): it is unmarked, and its next writes count as data.
    // A block restored later (get_addr, clean_blocks) marks its words again.
    // Without this, a game writing a variable in a block's constant pool
    // (X-Men vs. SF) searched these lists on every write.
    u32 index=a;
    if(index>4194304) index=(a|0x400000)&0x7fffff;
    cached_code_words[index>>5]&=~(1<<((index>>2)&7));
    return 1;
  }
  #if defined(__arm__) || defined(__aarch64__)
    do_clear_cache();
  #endif
  #ifdef USE_MINI_HT
  memset(mini_ht_master,-1,sizeof(mini_ht_master));
  memset(mini_ht_slave,-1,sizeof(mini_ht_slave));
  #endif
  return 1;
}

u32 invalidate_frame;

// Code words a frame a page may take out block by block (Burning Rangers'
// rewrites: up to about 36), past which the page is taken whole
#define INVALIDATE_WORD_LIMIT 64
static u32 invalidate_word_frame[2048], invalidate_word_count[2048];
static int invalidate_word_quota(u32 index)
{
  u32 page=(index>>12)&2047;
  if(invalidate_word_frame[page]!=invalidate_frame) {
    invalidate_word_frame[page]=invalidate_frame;
    invalidate_word_count[page]=0;
  }
  return invalidate_word_count[page]++<INVALIDATE_WORD_LIMIT;
}

// A page taken whole for its writes (the code words' quota) is left
// unprotected for this many frames: get_addr protecting it
// again at the next block restored brought the limit's invalidation back at
// the page's next store, some sixty times a frame in Burning Rangers' 3D
// routines, each one a walk of three pages' dirty entries
#define WRITE_HOT_FRAMES 60
static u32 write_hot_until[2048];
static int page_write_hot(u32 page)
{
  return (s32)(write_hot_until[page&2047]-invalidate_frame)>0;
}

// A store that changes work RAM in a page holding compiled code. The store
// stubs come here for a word of code only: store_code_test (linkage_arm64.s,
// linkage_x64.s) lets a data word through with the same test. The other
// callers (a constant address, the read-modify-writes) bring data words too.
void invalidate_addr(u32 addr)
{
  u32 index=addr&0xDFFFFFFF;
  if(index>4194304) index=(addr|0x400000)&0x7fffff;
  // A data word beside code changes no block, however often it is written:
  // the page keeps its protection and its blocks stay clean. Marvel Super
  // Heroes vs. Street Fighter writes such words 1,600 times a frame and
  // Grandia 7,700; a count of them that took the page's protection away left
  // 9,100 and 6,900 source compares a frame at the entries of its blocks.
  if(!((cached_code_words[index>>5]>>((index>>2)&7))&1)) return;
  diag19_dynarec_gen++; /* PERFDIAG diag19: a code word changed */
  // A changed code word takes out only the blocks holding it (it stays marked:
  // other blocks may hold it too), up to INVALIDATE_WORD_LIMIT times a frame in
  // a page; a page past that, or one with an entry lacking its range, is taken
  // whole
  if(!invalidate_word_quota(index)||invalidate_word(addr)<=0) {
    write_hot_until[(index>>12)&2047]=invalidate_frame+WRITE_HOT_FRAMES;
    invalidate_blocks(addr>>12,addr>>12);
    assert(!((cached_code_words[index>>5]>>((index>>2)&7))&1));
  }
  
  // Keep track of recent writes that invalidated the cache, so we don't
  // attempt constant propagation in areas that are frequently written
  recent_writes[recent_write_index]=addr;
  recent_write_index=(recent_write_index+1)&7;
}
// This is called when loading a save state.
// Anything could have changed, so invalidate everything.
static void vram_shadow_refresh(void);

void invalidate_all_pages()
{
  diag19_dynarec_gen++; /* PERFDIAG diag19 */
  u32 page;
  vram_shadow_refresh(); // after a state load: VDP RAM changed under the shadow
  for(page=0;page<2048;page++)
    invalidate_page(page);
  for(page=0;page<256;page++) {
    if(cached_code[page]) {
      restore_candidate[page]|=cached_code[page]; // LowWram/bios
    }
    if(cached_code[3072+page]) {
      restore_candidate[page+256]|=cached_code[3072+page]; // HighWram
    }
  }
  memset(cached_code_words,0,262144);
  #if defined(__arm__) || defined(__aarch64__)
  __clear_cache((void *)BASE_ADDR,(void *)BASE_ADDR+(1<<TARGET_SIZE_2));
  #endif
  #ifdef USE_MINI_HT
  memset(mini_ht_master,-1,sizeof(mini_ht_master));
  memset(mini_ht_slave,-1,sizeof(mini_ht_slave));
  #endif
}

/* PERFDIAG diag27: hard flush with NO block restoration. invalidate_all_pages
   only drops the clean lists; every compiled block also sits in jump_dirty,
   and get_addr/clean_blocks restore a dirty block verbatim whenever its
   source is unmodified. That is correct for reset/state-load, but it made
   the diag26 MemWait toggle a near no-op: blocks compiled with the old
   baked-in cycle charge were restored as-is, so turning MemWait off kept
   running mostly +2 blocks (device: no fast-forward even with MemWait off)
   and the mixed old/new charge state shifted relative master/slave timing
   inconsistently (TO display bug returned). A charge change must force
   recompilation of everything: drop the dirty lists and restore candidates
   too, and reset the hash tables. */
int diag27_flush_count; /* PERFDIAG diag27 (perf log) */
void diag27_flush_blocks(void)
{
  int n;
  diag27_flush_count++;
  invalidate_all_pages();
  for(n=0;n<2048;n++)
    ll_clear(jump_dirty+n);
  memset(restore_candidate,0,sizeof(restore_candidate));
  for(n=0;n<65536;n++)
    hash_table[n][0]=hash_table[n][2]=-1;
  #ifdef USE_MINI_HT
  memset(mini_ht_master,-1,sizeof(mini_ht_master));
  memset(mini_ht_slave,-1,sizeof(mini_ht_slave));
  #endif
  diag19_dynarec_gen++;
}

// Add an entry to jump_out after making a link
void add_link(u32 vaddr,void *src)
{
  u32 page=(vaddr&0xDFFFFFFF)>>12;
  if(page>1024) page=1024+(page&1023);
  inv_debug("add_link: %x -> %x (%d)\n",(int)(pointer)src,vaddr,page);
  ll_add(jump_out+page,vaddr,src);
}

// If a code block was found to be unmodified (bit was set in
// restore_candidate) and it remains unmodified (bit is set
// in cached_code) then move the entries for that 4K page from
// the dirty list to the clean list.
void clean_blocks(u32 page)
{
  diag19_dynarec_gen++; /* PERFDIAG diag19: frame-tick cleanup may free blocks */
  struct ll_entry *head;
  inv_debug("INV: clean_blocks page=%d\n",page);
  head=jump_dirty[page];
  while(head!=NULL) {
    if((cached_code[head->vaddr>>15]>>((head->vaddr>>12)&7))&1) {;
      // Don't restore blocks which are about to expire from the cache
      if((((u32)(pointer)head->addr-(u32)(pointer)out)<<(32-TARGET_SIZE_2))>0x60000000+(MAX_OUTPUT_BLOCK_SIZE<<(32-TARGET_SIZE_2))) {
        pointer start,end;
        u32 vstart=0,vend;
        if(verify_dirty((pointer)head->addr)) {
          u32 i;
          u32 inv=0;
          dirty_bounds(head,&start,&end);
          if(start-(pointer)HighWram<0x100000) {
            vstart=start-(pointer)HighWram+0x6000000;
            vend=end-(pointer)HighWram+0x6000000;
            for(i=(start-(pointer)HighWram+0x6000000)>>12;i<=(end-1-(pointer)HighWram+0x6000000)>>12;i++) {
              // Check that all the pages are write-protected
              if(!((cached_code[i>>3]>>(i&7))&1)) inv=1;
            }
          }
          if(start-(pointer)LowWram<0x100000) {
            vstart=start-(pointer)LowWram+0x200000;
            vend=end-(pointer)LowWram+0x200000;
            for(i=(start-(pointer)LowWram+0x200000)>>12;i<=(end-1-(pointer)LowWram+0x200000)>>12;i++) {
              // Check that all the pages are write-protected
              if(!((cached_code[i>>3]>>(i&7))&1)) inv=1;
            }
          }
          // Don't restore stuff that recently got hit, it will probably get hit again
          if(vstart) for(i=0;i<8;i++) {
            if(recent_writes[i]>=vstart&&recent_writes[i]<vend) {
              inv=1;
            }
          }
          if(!inv) {
            void * clean_addr=(void *)get_clean_addr((pointer)head->addr);
            if((((u32)(pointer)clean_addr-(u32)(pointer)out)<<(32-TARGET_SIZE_2))>0x60000000+(MAX_OUTPUT_BLOCK_SIZE<<(32-TARGET_SIZE_2))) {
              pointer *ht_bin;
              inv_debug("INV: Restored %x (%x/%x)\n",head->vaddr, (int)(pointer)head->addr, (int)(pointer)clean_addr);
              ll_add_nodup_bounds(jump_in+page,head->vaddr,clean_addr,start,end);
              ht_bin=hash_table[ht_index(head->vaddr)];
              if(ht_bin[0]==head->vaddr) {
                ht_bin[1]=(pointer)clean_addr; // Replace existing entry
              }
              if(ht_bin[2]==head->vaddr) {
                ht_bin[3]=(pointer)clean_addr; // Replace existing entry
              }
            }
            if(vstart) {
              for(i=-(int)(vstart&3);i<(int)(vend-vstart);i+=4) { // every word the range touches
                cached_code_words[((vstart<4194304?vstart:((vstart|0x400000)&0x7fffff))+i)>>5]|=1<<(((vstart+i)>>2)&7);
              }
            }
          }
        }
      }
    }
    head=head->next;
  }
}

// The address a PC-relative instruction (MOV.W/MOV.L @(disp,PC), MOVA) at
// index i computes from, as if it sat there: its own, except in the delay
// slot of BRA/BSR, where PC reads as the branch target+2 (SH-2 manual,
// Beetle; Mortal Kombat Trilogy's sprite colour modes, U44), as if the slot
// sat at target-2. The interpreter does the same (sh2int.c SH2delay).
// A PC-relative instruction (MOV.W and MOV.L @(disp,PC), MOVA) in the delay
// slot of a taken branch addresses from the branch's target: PC reads as
// target+2, as if the slot sat two bytes before the target. pcrel_pc() is
// the address the instruction counts from.
//  - BRA, BSR and a register jump whose register is a known constant: the
//    target is known here.
//  - BT/S and BF/S: the target when taken, the slot's own address when not.
//    The slot is assembled once for each (slot_taken says which).
//  - a register jump to an address known only when it runs: pcrel_fixed()
//    is 0, and pcrel_assemble works the address out from the target that
//    rjump_assemble leaves in master_pc.
static int slot_taken; // assembling the taken path's copy of a BT/S or BF/S delay slot
static int pcrel_fixed(int i)
{
  if(i>0&&itype[i-1]==SJUMP) return 0;
  if(i>0&&itype[i-1]==RJUMP&&ba[i-1]==(u32)-1) return 0;
  return 1;
}
static u32 pcrel_pc(int i)
{
  if(i>0&&itype[i-1]==UJUMP) return ba[i-1]-2;
  if(i>0&&itype[i-1]==RJUMP&&ba[i-1]!=(u32)-1) return ba[i-1]-2;
  if(i>0&&itype[i-1]==SJUMP&&slot_taken) return ba[i-1]-2;
  return start+i*2;
}

void do_consts(int i,u32 *isconst,u32 *constmap)
{
  switch(itype[i]) {
    case LOAD:
      sh2_clear_const(isconst,constmap,rt1[i]);
      if(addrmode[i]==POSTINC) {
        int size=(opcode[i]==4)?2:(opcode2[i]&3);
        constmap[rt2[i]]+=1<<size;
      }
      break;
    case STORE:
      if(addrmode[i]==PREDEC) {
        int size=(opcode[i]==4)?2:(opcode2[i]&3);
        constmap[rt1[i]]-=1<<size;
      }
      break;
    case RMW:
      break;
    case PCREL:
      if(!pcrel_fixed(i)) sh2_clear_const(isconst,constmap,rt1[i]);
      else
      if(opcode[i]==12) sh2_set_const(isconst,constmap,rt1[i],((pcrel_pc(i)+4)&~3)+imm[i]); // MOVA
      else { // PC-relative load (constant pool)
        u32 addr=((pcrel_pc(i)+4)&~3)+imm[i];
        if(diag50_no_const_prop) sh2_clear_const(isconst,constmap,rt1[i]); // diag50: read the pool word at run time (pcrel_assemble direct load), never fold it
        else if((u32)((addr-start)>>1)<slen) {
          int value;
          if(opcode[i]==9) value=(s16)source[((pcrel_pc(i)+4)+imm[i]-start)>>1]; // MOV.W
          else value=((u32)source[(addr-start)>>1]<<16)+source[(addr+2-start)>>1]; // MOV.L
          sh2_set_const(isconst,constmap,rt1[i],value);
        }
        else sh2_clear_const(isconst,constmap,rt1[i]);
      }
      break;
    case MOV:
      if(((*isconst)>>rs1[i])&1) {
        int v=constmap[rs1[i]];
        sh2_set_const(isconst,constmap,rt1[i],v);
      }
      else sh2_clear_const(isconst,constmap,rt1[i]);
      break;
    case IMM8:
      if(opcode[i]==0x7) { // ADD
        if(((*isconst)>>rs1[i])&1) {
          int v=constmap[rs1[i]];
          sh2_set_const(isconst,constmap,rt1[i],(int)((u32)v+imm[i]));   /* wraps as the SH-2's ADD */
        }
        else sh2_clear_const(isconst,constmap,rt1[i]);
      }
      else if(opcode[i]==0x8) { // CMP/EQ
      }
      else if(opcode[i]==12) {
        if(opcode2[i]==8) { // TST
        }else
        // AND/XOR/OR
        if(((*isconst)>>rs1[i])&1) {
          int v=constmap[rs1[i]];
          if(opcode2[i]==0x09) sh2_set_const(isconst,constmap,rt1[i],v&imm[i]);
          if(opcode2[i]==0x0a) sh2_set_const(isconst,constmap,rt1[i],v^imm[i]);
          if(opcode2[i]==0x0b) sh2_set_const(isconst,constmap,rt1[i],v|imm[i]);
        }
        else sh2_clear_const(isconst,constmap,rt1[i]);
      }
      else { // opcode[i]==0xE
        assert(opcode[i]==0xE);
        sh2_set_const(isconst,constmap,rt1[i],imm[i]); // MOV
      }
      break;
    case FLAGS:
      if(opcode2[i]==9) { // MOVT
        sh2_clear_const(isconst,constmap,rt1[i]);
      }
      break;
    case ALU:
      sh2_clear_const(isconst,constmap,rt1[i]);
      break;
    case EXT:
      sh2_clear_const(isconst,constmap,rt1[i]);
      break;
    case MULTDIV:
      if(opcode[i]==0) {
        if(opcode2[i]==7) // MUL.L
        {
          sh2_clear_const(isconst,constmap,MACL);
        }
        if(opcode2[i]==8) // CLRMAC
        {
          sh2_clear_const(isconst,constmap,MACH);
          sh2_clear_const(isconst,constmap,MACL);
        }
        if(opcode2[i]==9) // DIV0U
        {
        }
      }
      if(opcode[i]==2) {
        if(opcode2[i]==7) // DIV0S
        {
        }
        if(opcode2[i]==14||opcode2[i]==15) // MULU.W / MULS.W
        {
          sh2_clear_const(isconst,constmap,MACL);
        }
      }
      if(opcode[i]==3) {
        // DMULU.L / DMULS.L
        sh2_clear_const(isconst,constmap,MACH);
        sh2_clear_const(isconst,constmap,MACL);
      }
      break;
    case SHIFTIMM:
      sh2_clear_const(isconst,constmap,rt1[i]);
      break;
    case UJUMP:
    case RJUMP:
    case SJUMP:
    case CJUMP:
      break;
    case SYSTEM:
      *isconst=0;
      break;
    case COMPLEX:
      *isconst=0;
      break;
  }
}

void mov_alloc(struct regstat *current,int i)
{
  // Note: Don't need to actually alloc the source registers
  // TODO: Constant propagation
  alloc_reg(current,i,rt1[i]);
  clear_const(current,rs1[i]);
  clear_const(current,rt1[i]);
  dirty_reg(current,rt1[i]);
}

void shiftimm_alloc(struct regstat *current,int i)
{
  clear_const(current,rs1[i]);
  clear_const(current,rt1[i]);
  alloc_reg(current,i,rs1[i]);
  alloc_reg(current,i,rt1[i]);
  dirty_reg(current,rt1[i]);
  if(opcode[i]==4) {
    if(opcode2[i]<6) { // SHLL/SHAL/SHLR/SHAR/ROTL/ROTCL/ROTR/ROTCR
      if(opcode2[i]<4||opcode3[i]<2) {
        // SHL/SHA/ROT don't need T bit as a source, only a destination
        if(!(current->u&(1LL<<TBIT))) {
          alloc_reg(current,i,SR);
          dirty_reg(current,SR);
        }
      }
      else {
        alloc_reg(current,i,SR); // ROTCL/ROTCR always need T bit
        dirty_reg(current,SR);
      }
    }
  }
  if(opcode[i]==2&&opcode2[i]==13) { // XTRCT
    clear_const(current,rs2[i]);
    alloc_reg(current,i,rs2[i]);
  }
}

void alu_alloc(struct regstat *current,int i)
{
  if(opcode[i]==2) {
    alloc_reg(current,i,rs1[i]);
    alloc_reg(current,i,rs2[i]);
    clear_const(current,rs2[i]);
    if(opcode2[i]>8&&opcode2[i]<=11) { // AND/XOR/OR
      alloc_reg(current,i,rt1[i]);
    }
    else  // TST or CMP/STR
    {
      alloc_reg(current,i,SR); // Liveness analysis on TBIT?
      dirty_reg(current,SR);
      if(opcode2[i]==8) { // TST
        alloc_reg_temp(current,i,-1);
        minimum_free_regs[i]=1;
      }
      if(opcode2[i]==12) { // CMP/STR
        alloc_reg_temp(current,i,-1);
        minimum_free_regs[i]=1;
      }
    }
  }
  if(opcode[i]==3) {
    alloc_reg(current,i,rs1[i]);
    alloc_reg(current,i,rs2[i]);
    clear_const(current,rs2[i]);
    if(opcode2[i]<8) { // CMP intructions
      alloc_reg(current,i,SR); // Liveness analysis on TBIT?
      dirty_reg(current,SR);
      alloc_reg_temp(current,i,-1);
      minimum_free_regs[i]=1;
    }else{ // ADD/SUB
      alloc_reg(current,i,rt1[i]);
      if(opcode2[i]&3) {
        alloc_reg(current,i,SR);
        dirty_reg(current,SR);
        if((opcode2[i]&3)==3) {
          // Need a temporary register for ADDV/SUBV on x86
          alloc_reg_temp(current,i,-1);
          minimum_free_regs[i]=1;
        }
      }
    }
  }
  if(opcode[i]==4) { // DT/CMPPZ/CMPPL
    // Single operand forms
    alloc_reg(current,i,rs1[i]);
    if(opcode2[i]==0) dirty_reg(current,rt1[i]); // DT
    alloc_reg(current,i,SR); // Liveness analysis on TBIT?
    dirty_reg(current,SR);
    if(opcode2[i]>0) {
      alloc_reg_temp(current,i,-1);
      minimum_free_regs[i]=1;
    }
  }
  if(opcode[i]==6) { // NOT/NEG/NEGC
    if(needed_again(rs1[i],i)) alloc_reg(current,i,rs1[i]);
    alloc_reg(current,i,rt1[i]);
    if(opcode2[i]==8||opcode2[i]==9) { // SWAP needs temp (?)
      alloc_reg_temp(current,i,-1);
      minimum_free_regs[i]=1;
    }
    if(opcode2[i]==10) {
      // NEGC sets T bit
      alloc_reg(current,i,SR); // Liveness analysis on TBIT?
      dirty_reg(current,SR);
    }
  }
  clear_const(current,rs1[i]);
  clear_const(current,rt1[i]);
  dirty_reg(current,rt1[i]);
}

void imm8_alloc(struct regstat *current,int i)
{
  alloc_reg(current,i,rs1[i]);
  if(rt1[i]>=0&&rt1[i]!=TBIT) alloc_reg(current,i,rt1[i]);
  if(opcode[i]==0x7) { // ADD
    if(is_const(current,rs1[i])) {
      int v=get_const(current,rs1[i]);
      set_const(current,rt1[i],v+imm[i]);
    }
    else clear_const(current,rt1[i]);
  }
  else if(opcode[i]==0x8) { // CMP/EQ
    alloc_reg(current,i,SR); // Liveness analysis on TBIT?
    dirty_reg(current,SR);
    alloc_reg_temp(current,i,-1);
    minimum_free_regs[i]=1;
  }
  else if(opcode[i]==12) {
    if(opcode2[i]==8) { // TST
      alloc_reg(current,i,SR); // Liveness analysis on TBIT?
      dirty_reg(current,SR);
      alloc_reg_temp(current,i,-1);
      minimum_free_regs[i]=1;
    }else
    // AND/XOR/OR
    if(is_const(current,rs1[i])) {
      int v=get_const(current,rs1[i]);
      if(opcode2[i]==0x09) set_const(current,rt1[i],v&imm[i]);
      if(opcode2[i]==0x0a) set_const(current,rt1[i],v^imm[i]);
      if(opcode2[i]==0x0b) set_const(current,rt1[i],v|imm[i]);
    }
    else clear_const(current,rt1[i]);
  }
  else { // opcode[i]==0xE
    assert(opcode[i]==0xE);
    set_const(current,rt1[i],imm[i]); // MOV
  }
  if(rt1[i]>=0&&rt1[i]!=TBIT) dirty_reg(current,rt1[i]);
}

void ext_alloc(struct regstat *current,int i)
{
  // Note: Don't need to actually alloc the source registers
  // FIXME: Constant propagation
  alloc_reg(current,i,rt1[i]);
  clear_const(current,rs1[i]);
  clear_const(current,rt1[i]);
  dirty_reg(current,rt1[i]);
}

void flags_alloc(struct regstat *current,int i)
{
  if(opcode2[i]==8) { // CLRT/SETT
    alloc_reg(current,i,SR);
    dirty_reg(current,SR);
  }else
  if(opcode2[i]==9) { // MOVT
    alloc_reg(current,i,SR);
    alloc_reg(current,i,rt1[i]);
    clear_const(current,rt1[i]);
    dirty_reg(current,rt1[i]);
  }
}

void load_alloc(struct regstat *current,int i)
{
  int hr;
  clear_const(current,rt1[i]);
  if(needed_again(rs1[i],i)) alloc_reg(current,i,rs1[i]);
  alloc_reg(current,i,rt1[i]==TBIT?SR:rt1[i]);
  if(addrmode[i]==DUALIND||addrmode[i]==GBRIND) {
    alloc_reg(current,i,rs1[i]);
    alloc_reg(current,i,rs2[i]);
    if(!is_const(current,rs1[i])||!is_const(current,rs2[i])) {
      // Both must be constants to propagate the sum
      clear_const(current,rs1[i]);
      clear_const(current,rs2[i]);
    }
  }
  else
  if(addrmode[i]==POSTINC) {
    if(is_const(current,rt2[i])) {
      int v=get_const(current,rt2[i]);
      set_const(current,rt2[i],v+(1<<((opcode[i]==4)?2:(opcode2[i]&3))));
      // Note: constant is preincremented, address_generation corrects the offset
    }
    else {
      alloc_reg(current,i,rt2[i]);
      dirty_reg(current,rt2[i]);
    }
  }

  // Need a register to load from memory_map
  alloc_reg(current,i,MOREG);
  if(rt1[i]==TBIT||get_reg(current->regmap,rt1[i])<0
  #ifndef HOST_TEMPREG
     // A destination that is not needed loses its register in a later pass, and the free
     // registers then go to preloads: 32-bit x86, with no spare register, keeps two free
     ||((current->u>>rt1[i])&1)
  #endif
    ) {
    // dummy load, but we still need a register to calculate the address
    alloc_reg_temp(current,i,-1);
    minimum_free_regs[i]=1;
  }
  if(rt1[i]==TBIT) dirty_reg(current,SR);
  else dirty_reg(current,rt1[i]);
  
  // Make MOREG a temporary, give pass 5 another register to work with
  hr=get_reg(current->regmap,MOREG);
  assert(hr>=0);
  assert(current->regmap[hr]==MOREG);
  current->regmap[hr]=-1;
  minimum_free_regs[i]++;
}

void store_alloc(struct regstat *current,int i)
{
  int hr;
  if(addrmode[i]==DUALIND) {
    alloc_reg(current,i,rs2[i]);
    alloc_reg(current,i,0); // rs3[i]
    if(!is_const(current,rs2[i])||!is_const(current,rs3[i])) {
      // Both must be constants to propagate the sum
      clear_const(current,rs2[i]);
      clear_const(current,rs3[i]);
    }
  }
  if(addrmode[i]==PREDEC) {
    if(is_const(current,rt1[i])) {
      int v=get_const(current,rt1[i]);
      set_const(current,rt1[i],v-(1<<((opcode[i]==4)?2:(opcode2[i]&3))));
    }
    else {
      alloc_reg(current,i,rt1[i]);
      dirty_reg(current,rt1[i]);
    }
  }
  if(needed_again(rs2[i],i)) alloc_reg(current,i,rs2[i]);
  clear_const(current,rs1[i]);
  alloc_reg(current,i,rs1[i]);
  // Need a register to load from memory_map
  alloc_reg(current,i,MOREG);
  
  // We need a temporary register for address generation
  alloc_reg_temp(current,i,-1);
  minimum_free_regs[i]=1;

  // Make MOREG a temporary, give pass 5 another register to work with
  hr=get_reg(current->regmap,MOREG);
  assert(hr>=0);
  assert(current->regmap[hr]==MOREG);
  current->regmap[hr]=-1;
  minimum_free_regs[i]++;
}

void rmw_alloc(struct regstat *current,int i)
{
  if(addrmode[i]==GBRIND) {
    alloc_reg(current,i,GBR);
    alloc_reg(current,i,0);
    if(!is_const(current,rs2[i])||!is_const(current,rs3[i])) {
      // Both must be constants to propagate the sum
      clear_const(current,rs2[i]);
      clear_const(current,rs3[i]);
    }
  }
  if(addrmode[i]==REGIND&&needed_again(rs1[i],i)) alloc_reg(current,i,rs1[i]);
  if(rt1[i]==TBIT) {
    alloc_reg(current,i,SR);
    dirty_reg(current,SR);
  }

  // Need a register to load from memory_map
  alloc_reg(current,i,MOREG);
  
  // We need a temporary register for address generation
  alloc_reg_temp(current,i,-1);
  minimum_free_regs[i]=1;
}

void pcrel_alloc(struct regstat *current,int i)
{
  u32 addr;
  alloc_reg(current,i,rt1[i]);
  addr=((pcrel_pc(i)+4)&~3)+imm[i];
  if(!pcrel_fixed(i)) {
    // The address depends on the branch before: worked out by pcrel_assemble
    clear_const(current,rt1[i]);
  }else
  if(opcode[i]==12) { // MOVA, address generation only
    set_const(current,rt1[i],addr);
  }else if((unsigned)((addr-start)>>1)<slen) {
    if(opcode[i]==9) { // MOV.W
      addr=(pcrel_pc(i)+4)+imm[i];
      set_const(current,rt1[i],(s16)source[(addr-start)>>1]);
    }
    else // MOV.L
      set_const(current,rt1[i],((u32)source[(addr-start)>>1]<<16)+source[(addr+2-start)>>1]);
  }
  else {
    // Do actual load
    clear_const(current,rt1[i]);
  }
  dirty_reg(current,rt1[i]);
}

#ifndef multdiv_alloc
void multdiv_alloc(struct regstat *current,int i)
{
  if(opcode[i]==0) {
    if(opcode2[i]==7) // MUL.L
    {
      clear_const(current,rs1[i]);
      clear_const(current,rs2[i]);
      clear_const(current,MACL);
      alloc_reg(current,i,rs1[i]);
      alloc_reg(current,i,rs2[i]);
      alloc_reg(current,i,MACL);
      dirty_reg(current,MACL);
    }
    if(opcode2[i]==8) // CLRMAC
    {
      clear_const(current,MACH);
      clear_const(current,MACL);
      alloc_reg(current,i,MACH);
      alloc_reg(current,i,MACL);
      dirty_reg(current,MACH);
      dirty_reg(current,MACL);
    }
    if(opcode2[i]==9) // DIV0U
    {
      alloc_reg(current,i,SR);
      dirty_reg(current,SR);
    }
  }
  if(opcode[i]==2) {
    if(opcode2[i]==7) // DIV0S
    {
      clear_const(current,rs1[i]); // Is this necessary?
      clear_const(current,rs2[i]); // Is this necessary?
      alloc_reg(current,i,rs1[i]);
      alloc_reg(current,i,rs2[i]);
      alloc_reg(current,i,SR);
      dirty_reg(current,SR);
      #if defined(__i386__)
      alloc_reg_temp(current,i,-1);
      minimum_free_regs[i]=1;
      #endif
    }
    if(opcode2[i]==14||opcode2[i]==15) // MULU.W / MULS.W
    {
      clear_const(current,rs1[i]);
      clear_const(current,rs2[i]);
      clear_const(current,MACL);
      alloc_reg(current,i,rs1[i]);
      alloc_reg(current,i,rs2[i]);
      alloc_reg(current,i,MACL);
      dirty_reg(current,MACL);
      alloc_reg_temp(current,i,-1);
      minimum_free_regs[i]=1;
    }
  }
  if(opcode[i]==3) {
    // DMULU.L / DMULS.L. MACH and MACL go in any registers, on 32-bit x86 too (emit_dmul_anyreg):
    // pinning them to EDX and EAX would drop whatever those held, such as the SR a BT/S after a
    // DMUL in its delay slot tests
    if(!(current->u&(1LL<<MACH))) {
      alloc_reg(current,i,MACH); // Don't need to alloc MACH if it's unneeded
      current->u&=~(1LL<<MACL); // But if it is, then assume MACL is needed since it will be overwritten
    }
    alloc_reg(current,i,MACL);
    clear_const(current,rs1[i]);
    clear_const(current,rs2[i]);
    clear_const(current,MACH);
    clear_const(current,MACL);
    alloc_reg(current,i,rs1[i]);
    alloc_reg(current,i,rs2[i]);
    dirty_reg(current,MACH);
    dirty_reg(current,MACL);
  }
}
#endif

void complex_alloc(struct regstat *current,int i)
{
  if(opcode[i]==3&&opcode2[i]==4) { // DIV1
    #if defined(__i386__)
    alloc_x86_reg(current,i,rs1[i],ECX);
    alloc_x86_reg(current,i,rs2[i],EAX);
    alloc_x86_reg(current,i,SR,EDX);
    alloc_all(current,i);
    #else
    #if defined(__arm__) || defined(DRC_64)
    alloc_arm_reg(current,i,rs1[i],1);
    alloc_arm_reg(current,i,rs2[i],0);
    alloc_arm_reg(current,i,SR,2);
    alloc_all(current,i);
    #else
    // FIXME
    assert(0);
    #endif
    #endif
    dirty_reg(current,rs2[i]);
    dirty_reg(current,SR);
  }
  if(opcode[i]==0&&opcode2[i]==15) { // MAC.L
    #if defined(__i386__)
    alloc_x86_reg(current,i,rs1[i],EBP);
    alloc_x86_reg(current,i,rs2[i],EDI);
    alloc_x86_reg(current,i,SR,EBX);
    alloc_all(current,i);
    alloc_x86_reg(current,i,MACL,EAX);
    alloc_x86_reg(current,i,MACH,EDX);
    #else
    #if defined(__arm__) || defined(DRC_64)
    alloc_arm_reg(current,i,rs1[i],5);
    alloc_arm_reg(current,i,rs2[i],6);
    alloc_arm_reg(current,i,SR,4);
    alloc_all(current,i);
    alloc_arm_reg(current,i,MACL,0);
    alloc_arm_reg(current,i,MACH,1);
    #else
    // FIXME
    assert(0);
    #endif
    #endif
    dirty_reg(current,rs1[i]);
    dirty_reg(current,rs2[i]);
    dirty_reg(current,MACH);
    dirty_reg(current,MACL);
    clear_const(current,MACH);
    clear_const(current,MACL);
  }
  if(opcode[i]==4&&opcode2[i]==15) { // MAC.W
    #if defined(__i386__)
    alloc_x86_reg(current,i,rs1[i],EBP);
    alloc_x86_reg(current,i,rs2[i],EDI);
    alloc_x86_reg(current,i,SR,EBX);
    alloc_all(current,i);
    alloc_x86_reg(current,i,MACL,EAX);
    alloc_x86_reg(current,i,MACH,EDX);
    #else
    #if defined(__arm__) || defined(DRC_64)
    alloc_arm_reg(current,i,rs1[i],5);
    alloc_arm_reg(current,i,rs2[i],6);
    alloc_arm_reg(current,i,SR,4);
    alloc_all(current,i);
    alloc_arm_reg(current,i,MACL,0);
    alloc_arm_reg(current,i,MACH,1);
    #else
    // FIXME
    assert(0);
    #endif
    #endif
    dirty_reg(current,rs1[i]);
    dirty_reg(current,rs2[i]);
    dirty_reg(current,MACH);
    dirty_reg(current,MACL);
    clear_const(current,MACH);
    clear_const(current,MACL);
  }
  clear_const(current,rs1[i]);
  clear_const(current,rs2[i]);
  minimum_free_regs[i]=HOST_REGS;
}

void system_alloc(struct regstat *current,int i)
{
  alloc_cc(current,i);
  dirty_reg(current,CCREG);
  if(opcode[i]==12) { // TRAPA
    alloc_reg(current,i,15); // Stack reg
    dirty_reg(current,15);
    alloc_reg(current,i,SR); // Status/flags
    alloc_reg(current,i,VBR);
    // the stack pushes need the memory map, whatever follows the trap
    current->u&=~(1LL<<MOREG);
    alloc_reg(current,i,MOREG); // memory_map offset
    alloc_reg_temp(current,i,-1);
    minimum_free_regs[i]=1;
  }
  current->isdoingcp=0;
}

void delayslot_alloc(struct regstat *current,int i)
{
  switch(itype[i]) {
    case UJUMP:
    case CJUMP:
    case SJUMP:
    case RJUMP:
    case SYSCALL:
      assem_debug("jump in the delay slot.  this shouldn't happen.\n");//exit(1);
      printf("Disabled speculative precompilation\n");
      stop_after_jal=1;
      break;
    case IMM8:
      imm8_alloc(current,i);
      break;
    case LOAD:
      load_alloc(current,i);
      break;
    case STORE:
      store_alloc(current,i);
      break;
    case RMW:
      rmw_alloc(current,i);
      break;
    case PCREL:
      pcrel_alloc(current,i);
      break;
    case ALU:
      alu_alloc(current,i);
      break;
    case MULTDIV:
      multdiv_alloc(current,i);
      break;
    case SHIFTIMM:
      shiftimm_alloc(current,i);
      break;
    case MOV:
      mov_alloc(current,i);
      break;
    case EXT:
      ext_alloc(current,i);
      break;
    case FLAGS:
      flags_alloc(current,i);
      break;
    case COMPLEX:
      complex_alloc(current,i);
      break;
  }
}

void add_stub(int type,pointer addr,pointer retaddr,int a,int b,pointer c,int d,int e)
{
  stubs[stubcount][0]=type;
  stubs[stubcount][1]=addr;
  stubs[stubcount][2]=retaddr;
  stubs[stubcount][3]=a;
  stubs[stubcount][4]=b;
  stubs[stubcount][5]=c;
  stubs[stubcount][6]=d;
  stubs[stubcount][7]=e;
  stubcount++;
}

// Write out a single register
void wb_register(signed char r,signed char regmap[],u32 dirty)
{
  int hr;
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG) {
      if((regmap[hr]&63)==r) {
        if((dirty>>hr)&1) {
          emit_storereg(r,hr);
        }
      }
    }
  }
}

void alu_assemble(int i,struct regstat *i_regs)
{
  if(opcode[i]==2) {
    if(opcode2[i]>=9&&opcode2[i]<=11) { // AND/XOR/OR
      signed char s,t;
      s=get_reg(i_regs->regmap,rs1[i]);
      t=get_reg(i_regs->regmap,rt1[i]);
      if(t>=0) {
        if(opcode2[i]==9) emit_and(s,t,t);
        if(opcode2[i]==10) emit_xor(rs1[i]>=0?s:t,t,t);
        if(opcode2[i]==11) emit_or(s,t,t);
      }
    }
    else
    {
      signed char s1,s2,sr,temp;
      s1=get_reg(i_regs->regmap,rs1[i]);
      s2=get_reg(i_regs->regmap,rs2[i]);
      sr=get_reg(i_regs->regmap,SR);
      temp=get_reg(i_regs->regmap,-1);
      assert(s1>=0);
      assert(s2>=0);
      assert(sr>=0);
      assert(temp>=0); // Not needed for TST on ARM?
      if(opcode2[i]==8) { // TST
        emit_sh2tst(s1,s2,sr,temp);
      }
      else if(opcode2[i]==12) { // CMP/STR
        emit_cmpstr(s1,s2,sr,temp);
      }
    }
  }
  if(opcode[i]==3) { // ADD/SUB
    if(opcode2[i]<8) { // CMP
      signed char s1,s2,sr,temp;
      s1=get_reg(i_regs->regmap,rs1[i]);
      s2=get_reg(i_regs->regmap,rs2[i]);
      sr=get_reg(i_regs->regmap,SR);
      temp=get_reg(i_regs->regmap,-1);
      assert(s1>=0);
      assert(s2>=0);
      assert(temp>=0);
      if(opcode2[i]==0) emit_cmpeq(s1,s2,sr,temp);
      if(opcode2[i]==2) emit_cmphs(s1,s2,sr,temp);
      if(opcode2[i]==3) emit_cmpge(s1,s2,sr,temp);
      if(opcode2[i]==6) emit_cmphi(s1,s2,sr,temp);
      if(opcode2[i]==7) emit_cmpgt(s1,s2,sr,temp);
    }
    else
    {
      signed char s,t,sr;
      t=get_reg(i_regs->regmap,rt1[i]);
      #ifdef HOST_TEMPREG
      if(t<0&&(opcode2[i]&3)) {
        // Rn is not needed, T is: ADDC/ADDV/SUBC/SUBV on a copy
        sr=get_reg(i_regs->regmap,SR);
        if(sr>=0&&!(i_regs->u&(1LL<<TBIT))) {
          emit_loadreg(rs2[i],HOST_TEMPREG);
          t=HOST_TEMPREG;
        }
      }
      #else
      if(t<0&&(opcode2[i]&3)) {
        // The same without a spare register (32-bit x86): a register holding neither Rm nor SR
        // takes the copy, its own value kept on the stack meanwhile
        sr=get_reg(i_regs->regmap,SR);
        s=get_reg(i_regs->regmap,rs1[i]);
        if(sr>=0&&s>=0&&!(i_regs->u&(1LL<<TBIT))) {
          int r=0;
          while(r==s||r==sr) r++;
          emit_pushreg(r);
          emit_loadreg(rs2[i],r);
          if(opcode2[i]==10) emit_subc(s,r,sr);
          if(opcode2[i]==11) emit_subv(s,r,sr);
          if(opcode2[i]==14) emit_addc(s,r,sr);
          if(opcode2[i]==15) emit_addv(s,r,sr);
          emit_popreg(r);
        }
      }
      #endif
      if(t>=0) {
        s=get_reg(i_regs->regmap,rs1[i]);
        sr=get_reg(i_regs->regmap,SR);
        assert(s>=0);
        if(opcode2[i]==8) emit_sub(t,s,t);
        if(opcode2[i]==10) emit_subc(s,t,sr);
        if(opcode2[i]==11) emit_subv(s,t,sr);
        if(opcode2[i]==12) emit_add(s,t,t);
        if(opcode2[i]==14) emit_addc(s,t,sr);
        if(opcode2[i]==15) emit_addv(s,t,sr);
      }
    }
  }
  if(opcode[i]==4) { // DT/CMPPZ/CMPPL
    signed char s,t,sr,temp;
    s=get_reg(i_regs->regmap,rs1[i]);
    sr=get_reg(i_regs->regmap,SR);
    assert(s>=0);
    assert(sr>=0);
    if(opcode2[i]==0) {
      t=get_reg(i_regs->regmap,rt1[i]);
      assert(t>=0); // FIXME - Liveness analysis
      assert(s==t);
      (void)t; /* read by the asserts only */
      emit_dt(s,sr);
    }
    else if(opcode2[i]==1) emit_cmppz(s,sr);
    else if(opcode2[i]==5) 
    {
      temp=get_reg(i_regs->regmap,-1);
      emit_cmppl(s,sr,temp);
    }
  }
  if(opcode[i]==6) { // NOT/SWAP/NEG
    int s=get_reg(i_regs->regmap,rs1[i]);
    int t=get_reg(i_regs->regmap,rt1[i]);
    if(s<0&&t>=0) { // (no result register: the result is not needed)
      // FIXME: Preload?
      emit_loadreg(rs1[i],t);
      s=t;
    }
    if(t>=0) {
      if(opcode2[i]==7) emit_not(s,t);
      if(opcode2[i]==8) emit_swapb(s,t);
      if(opcode2[i]==9) emit_rorimm(s,16,t);
      if(opcode2[i]==11) emit_neg(s,t);
    }
    if(opcode2[i]==10) { // NEGC
      int sr=get_reg(i_regs->regmap,SR);
      if(i_regs->u&(1LL<<rt1[i])) t=-1;
      assert(sr>=0);
      #ifdef HOST_TEMPREG
      if(s<0) {
        emit_loadreg(rs1[i],HOST_TEMPREG);
        s=HOST_TEMPREG;
      }
      emit_negc(s,t,sr);
      #else
      // No spare register (32-bit x86): without its own register Rm goes into Rn's, which NEGC
      // writes, or, when the result is not needed, into a register that holds no SR, its own value
      // kept on the stack meanwhile
      if(s<0&&t>=0) {
        emit_loadreg(rs1[i],t);
        s=t;
      }
      if(s>=0) emit_negc(s,t,sr);
      else {
        int r=0;
        while(r==sr) r++;
        emit_pushreg(r);
        emit_loadreg(rs1[i],r);
        emit_negc(r,-1,sr);
        emit_popreg(r);
      }
      #endif
    }
  }
}

void imm8_assemble(int i,struct regstat *i_regs)
{
  if(opcode[i]==0x7) { // ADD
    signed char s,t;
    t=get_reg(i_regs->regmap,rt1[i]);
    s=get_reg(i_regs->regmap,rs1[i]);
    assert(s>=0);
    if(t>=0) {
      if(!((i_regs->isdoingcp>>t)&1)) {
        if(s<0) {
          if(i_regs->regmap_entry[t]!=rs1[i]) emit_loadreg(rs1[i],t);
          emit_addimm(t,imm[i],t);
        }else{
          if(!((i_regs->wasdoingcp>>s)&1))
            emit_addimm(s,imm[i],t);
          else
            emit_movimm(cpmap[i][s]+imm[i],t);
        }
      }
    }
  }
  else if(opcode[i]==0x8) { // CMP/EQ
    signed char s,sr,temp;
    s=get_reg(i_regs->regmap,rs1[i]);
    sr=get_reg(i_regs->regmap,SR);
    temp=get_reg(i_regs->regmap,-1);
    assert(s>=0);
    assert(sr>=0); // Liveness analysis?
    assert(temp>=0);
    if((i_regs->wasdoingcp>>s)&1) { // constant not loaded into s yet
      emit_movimm(cpmap[i][s],temp);
      s=temp;
    }
    emit_cmpeqimm(s,imm[i],sr,temp);
  }
  else if(opcode[i]==12) {
    if(opcode2[i]==8) { // TST
      signed char s,sr,temp;
      s=get_reg(i_regs->regmap,rs1[i]);
      sr=get_reg(i_regs->regmap,SR);
      temp=get_reg(i_regs->regmap,-1);
      assert(s>=0);
      assert(sr>=0); // Liveness analysis?
      assert(temp>=0);
      if((i_regs->wasdoingcp>>s)&1) { // constant not loaded into s yet
        emit_movimm(cpmap[i][s],temp);
        s=temp;
      }
      emit_sh2tstimm(s,imm[i],sr,temp);
    }else{
      signed char s,t;
      t=get_reg(i_regs->regmap,rt1[i]);
      s=get_reg(i_regs->regmap,rs1[i]);
      if(t>=0 && !((i_regs->isdoingcp>>t)&1)) {
        if(opcode2[i]==9) //AND
        {
          if(s<0) {
            if(i_regs->regmap_entry[t]!=rs1[i]) emit_loadreg(rs1[i],t);
            emit_andimm(t,imm[i],t);
          }else{
            if(!((i_regs->wasdoingcp>>s)&1))
              emit_andimm(s,imm[i],t);
            else
              emit_movimm(cpmap[i][s]&imm[i],t);
          }
        }
        else
        if(opcode2[i]==10) //XOR
        {
          if(s<0) {
            if(i_regs->regmap_entry[t]!=rs1[i]) emit_loadreg(rs1[i],t);
            emit_xorimm(t,imm[i],t);
          }else{
            if(!((i_regs->wasdoingcp>>s)&1))
              emit_xorimm(s,imm[i],t);
            else
              emit_movimm(cpmap[i][s]^imm[i],t);
          }
        }
        else
        if(opcode2[i]==11) //OR
        {
          if(s<0) {
            if(i_regs->regmap_entry[t]!=rs1[i]) emit_loadreg(rs1[i],t);
            emit_orimm(t,imm[i],t);
          }else{
            if(!((i_regs->wasdoingcp>>s)&1))
              emit_orimm(s,imm[i],t);
            else
              emit_movimm(cpmap[i][s]|imm[i],t);
          }
        }
      }
    }
  }
  else { // opcode[i]==0xE
    signed char t;
    assert(opcode[i]==0xE);
    t=get_reg(i_regs->regmap,rt1[i]);
    if(t>=0) {
      // MOV #imm,Rn: the sign-extended immediate itself (constant propagation
      // usually covers this; a branch into a delay slot does not)
      if(!((i_regs->isdoingcp>>t)&1))
        emit_movimm(imm[i],t);
    }
  }
}

void shiftimm_assemble(int i,struct regstat *i_regs)
{
  if(opcode[i]==4) // SHL/SHR
  {
    if(opcode2[i]<8) {
      signed char s,t,sr;
      s=get_reg(i_regs->regmap,rs1[i]);
      t=get_reg(i_regs->regmap,rt1[i]);
      sr=get_reg(i_regs->regmap,SR);
      assert(s==t);
      (void)t; /* read by the assert only */
      if(opcode2[i]==0) // SHLL/SHAL
      {
        if(i_regs->u&(1LL<<TBIT)) emit_shlimm(s,1,s);
        else emit_shlsr(s,sr); // Is there any difference between SHLL and SHAL?
      }
      else if(opcode2[i]==1) // SHLR/SHAR
      {
        if(i_regs->u&(1LL<<TBIT)) {
          // Skip T bit if unneeded
          if(opcode3[i]==0) emit_shrimm(s,1,s);
          if(opcode3[i]==2) emit_sarimm(s,1,s);
        }else{
          // Set T bit
          if(opcode3[i]==0) emit_shrsr(s,sr);
          if(opcode3[i]==2) emit_sarsr(s,sr);
        }
      }
      else if(opcode2[i]==4) {// ROTL/ROTCL
        if(opcode3[i]==0) {
          if(i_regs->u&(1LL<<TBIT)) {
            emit_rotl(s); // Skip T bit if unneeded
          }else{
            emit_rotlsr(s,sr);
          }
        }
        if(opcode3[i]==2) emit_rotclsr(s,sr);
      }
      else {
        assert(opcode2[i]==5); // ROTR/ROTCR
        if(opcode3[i]==0) {
          if(i_regs->u&(1LL<<TBIT)) {
            emit_rotr(s); // Skip T bit if unneeded
          }else{
            emit_rotrsr(s,sr);
          }
        }
        if(opcode3[i]==2) emit_rotcrsr(s,sr);
      }
    }else{
      signed char s,t;
      s=get_reg(i_regs->regmap,rs1[i]);
      t=get_reg(i_regs->regmap,rt1[i]);
      if(t>=0){
        if(opcode2[i]==8) // SHLL
        {
          if(opcode3[i]==0) emit_shlimm(s,2,t);
          if(opcode3[i]==1) emit_shlimm(s,8,t);
          if(opcode3[i]==2) emit_shlimm(s,16,t);
        }
        if(opcode2[i]==9) // SHLR
        {
          if(opcode3[i]==0) emit_shrimm(s,2,t);
          if(opcode3[i]==1) emit_shrimm(s,8,t);
          if(opcode3[i]==2) emit_shrimm(s,16,t);
        }
      }
    }
  }
  else if(opcode[i]==2) // XTRCT
  {
    signed char s,t;
    s=get_reg(i_regs->regmap,rs1[i]);
    t=get_reg(i_regs->regmap,rt1[i]);
    assert(rs2[i]==rt1[i]);
    emit_shrdimm(t,s,16,t);
  }
}

void load_assemble(int i,struct regstat *i_regs)
{
  int dummy;
  int s,o,t,addr,map=-1,cache=-1;
  int offset;
  pointer jaddr=0;
  int memtarget=0,c=0;
  int dualindex=(addrmode[i]==DUALIND||addrmode[i]==GBRIND);
  int size=(opcode[i]==4)?2:(opcode2[i]&3);
  unsigned int hr;
  u32 reglist=0;
  pointer constaddr=0;
  t=get_reg(i_regs->regmap,rt1[i]==TBIT?-1:rt1[i]);
  s=get_reg(i_regs->regmap,rs1[i]);
  o=get_reg(i_regs->regmap,rs2[i]);
  offset=imm[i];
  for(hr=0;hr<HOST_REGS;hr++) {
    if(i_regs->regmap[hr]>=0) reglist|=1<<hr;
  }
  if(s>=0) {
    if(dualindex)
      c=(i_regs->wasdoingcp>>s)&(i_regs->wasdoingcp>>o)&1;
    else
      c=(i_regs->wasdoingcp>>s)&1;
    if(c) {
      if(dualindex)
        constaddr=cpmap[i][s]+cpmap[i][o];
      else
        constaddr=cpmap[i][s]+offset;
      if(addrmode[i]==POSTINC&&rt1[i]!=rt2[i]) constaddr-=1<<size; // as address_generation
      memtarget=can_direct_read(constaddr);
    }
  }
  if(t<0) t=get_reg(i_regs->regmap,-1);
  if(!c) {
    if(dualindex) {
      c=(i_regs->isconst>>rs1[i])&(i_regs->isconst>>rs2[i])&1;
    } else {
      c=(i_regs->isconst>>rs1[i])&1;
    }
    if(c) {
      if(dualindex)
        constaddr=i_regs->constmap[rs1[i]]+i_regs->constmap[rs2[i]];
      else
        constaddr=i_regs->constmap[rs1[i]]+offset;
      if(addrmode[i]==POSTINC) constaddr-=1<<size;
      memtarget=can_direct_read(constaddr);
      #ifndef HOST_IMM_ADDR32
      // In this case, the constant is not already loaded into a register
      if(can_direct_read(constaddr))
        emit_movimm_ptr(map_address(constaddr^(!size)),t);
      #endif
    }
  }
  if(offset||dualindex||s<0||c) addr=t;
  else addr=s;
  assert(t>=0); // Even if the load is a NOP, we must check for I/O
  reglist&=~(1<<t);
  if(!c)
  {
    int x=0;
    if (!c&&size==0) x=1; // MOV.B
    cache=get_reg(i_regs->regmap,MMREG);
    map=get_reg(i_regs->regmap,MOREG);
    if(map<0) map=get_alt_reg(i_regs->regmap,-1);
    assert(map>=0);
    assert(map!=s);
    assert(map!=t);
    reglist&=~(1<<map);
    map=do_map_r(addr,t,map,cache,x,-1,-1,c,constaddr);
    if (!c&&size==0) addr=t; // MOV.B
    do_map_r_branch(map,c,constaddr,&jaddr);
  }
  else
  {
    if(can_direct_read(constaddr)) constaddr=map_address(constaddr);
  }
  dummy=(t!=get_reg(i_regs->regmap,rt1[i])); // ignore loads to unneeded reg
  if(opcode[i]==12&&opcode2[i]==12) // TST.B
    dummy=i_regs->u&(1LL<<TBIT);
  if (size==0) { // MOV.B
    if(!c||memtarget) {
      if(!dummy) {
        #ifdef HOST_IMM_ADDR32
        if(c)
          emit_movsbl(constaddr^1,t);
        else
        #endif
        {
          int x=0;
          emit_movsbl_indexed_map(x,t,map,t);
        }
      }
      if(jaddr)
        add_stub(LOADB_STUB,jaddr,(pointer)out,i,addr,(pointer)i_regs,ccadj[i],reglist);
    }
    else
      inline_readstub(LOADB_STUB,i,constaddr,i_regs->regmap,rt1[i],ccadj[i],reglist);
    if(rt1[i]==TBIT&&!dummy) { // TST.B
      signed char sr;
      sr=get_reg(i_regs->regmap,SR);
      assert(sr>=0); // Liveness analysis?
      emit_sh2tstimm(t,imm[i],sr,t);
    }
  }
  if (size==1) { // MOV.W
    if(!c||memtarget) {
      if(!dummy) {
        #ifdef HOST_IMM_ADDR32
        if(c)
          emit_movswl(constaddr,t);
        else
        #endif
        {
          emit_movswl_indexed_map(0,addr,map,t);
        }
      }
      if(jaddr)
        add_stub(LOADW_STUB,jaddr,(pointer)out,i,addr,(pointer)i_regs,ccadj[i],reglist);
    }
    else
      inline_readstub(LOADW_STUB,i,constaddr,i_regs->regmap,rt1[i],ccadj[i],reglist);
  }
  if (size==2) { // MOV.L
    if(!c||memtarget) {
      if(!dummy) {
        #ifdef HOST_IMM_ADDR32
        if(c)
          emit_readword(constaddr,t);
        else
        #endif
        emit_readword_indexed_map(0,addr,map,t);
        emit_rorimm(t,16,t);
      }
      if(jaddr)
        add_stub(LOADL_STUB,jaddr,(pointer)out,i,addr,(pointer)i_regs,ccadj[i],reglist);
    }
    else
      inline_readstub(LOADL_STUB,i,constaddr,i_regs->regmap,rt1[i],ccadj[i],reglist);
    if(rt1[i]==SR&&!dummy) emit_andimm(t,SR_MASK,t); // LDC.L @Rm+,SR, after the stub's return too
  }
  if(addrmode[i]==POSTINC) {
    if(!((i_regs->wasdoingcp>>s)&1)) {
      if(!(i_regs->u&(1LL<<rt2[i]))&&rt1[i]!=rt2[i]) 
        emit_addimm(s,1<<size,s);
    }
  }
}

void store_assemble(int i,struct regstat *i_regs)
{
  int s,t,o,map=-1,cache=-1;
  int addr,temp;
  int offset;
  pointer jaddr=0;
  int type;
  int memtarget=0,c=0,constaddr=0;
  int dualindex=(addrmode[i]==DUALIND);
  int size=(opcode[i]==4)?2:(opcode2[i]&3);
  int agr=AGEN1+(i&1);
  unsigned int hr;
  u32 reglist=0;
  t=get_reg(i_regs->regmap,rs1[i]);
  s=get_reg(i_regs->regmap,rs2[i]);
  o=get_reg(i_regs->regmap,rs3[i]);
  temp=get_reg(i_regs->regmap,agr);
  if(temp<0) temp=get_reg(i_regs->regmap,-1);
  offset=imm[i];
  for(hr=0;hr<HOST_REGS;hr++) {
    if(i_regs->regmap[hr]>=0) reglist|=1<<hr;
  }
  if(s>=0) {
    if(dualindex)
      c=(i_regs->wasdoingcp>>s)&(i_regs->wasdoingcp>>o)&1;
    else
      c=(i_regs->wasdoingcp>>s)&1;
    if(c) {
      if(dualindex)
        constaddr=cpmap[i][s]+cpmap[i][o];
      else
        constaddr=cpmap[i][s]+offset;
    }
    memtarget=can_direct_write(constaddr);
  }
  if(!c) {
    if(dualindex) {
      c=(i_regs->isconst>>rs2[i])&(i_regs->isconst>>rs3[i])&1;
    } else {
      c=(i_regs->isconst>>rs2[i])&1;
    }
    if(c) {
      if(dualindex)
        constaddr=i_regs->constmap[rs2[i]]+i_regs->constmap[rs3[i]];
      else
        constaddr=i_regs->constmap[rs2[i]]+offset;
      memtarget=can_direct_write(constaddr);
      // In this case, the constant is not already loaded into a register
      if(can_direct_write(constaddr)) {
        emit_movimm(constaddr^(!size),temp);
        map=get_reg(i_regs->regmap,MOREG);
        if(map<0) map=get_alt_reg(i_regs->regmap,-1);
        generate_map_const(constaddr,map);
      }
    }
  }
  assert(t>=0);
  assert(temp>=0);
  if(offset||dualindex||s<0||c) addr=temp;
  else addr=s;
  if(addrmode[i]==PREDEC&&!c&&rt1[i]==rs1[i]) addr=temp; // Old value is written, so decremented address is in a temporary register
  // Swapped value is written, so unswapped value must be used as the address:
  // MOV.L Rm,@Rn and MOV.L Rm,@(0,Rn) with m=n (Virtua Cop 2 points a list
  // head at itself with the latter; the store went to a rotated address)
  if(addr==s&&!c&&rs1[i]==rs2[i]) {
    emit_mov(addr,temp);addr=temp;
  }
  if(!c||memtarget)
  {
    int x=0;
    if (!c&&size==0) x=1; // MOV.B
    cache=get_reg(i_regs->regmap,MMREG);
    map=get_reg(i_regs->regmap,MOREG);
    if(map<0) map=get_alt_reg(i_regs->regmap,-1);
    assert(map>=0);
    assert(map!=temp);
    assert(map!=s);
    reglist&=~(1<<map);
    map=do_map_w(addr,temp,map,cache,x,c,constaddr);
    if (!c&&size==0) addr=temp; // MOV.B
    do_map_w_branch(map,c,constaddr,&jaddr);
  }

  if (size==0) { // MOV.B
    if(!c||memtarget) {
      int x=0;
      emit_writebyte_indexed_map(t,x,temp,map,temp);
    }
    type=STOREB_STUB;
  }
  if (size==1) { // MOV.W
    if(!c||memtarget) {
      emit_writehword_indexed_map(t,0,addr,map,temp);
    }
    type=STOREW_STUB;
  }
  if (size==2) { // MOV.L
    if(!c||memtarget) {
      emit_rorimm(t,16,t);
      emit_writeword_indexed_map(t,0,addr,map,temp);
      if(!(i_regs->u&(1LL<<rs1[i]))) 
        emit_rorimm(t,16,t);
    }
    type=STOREL_STUB;
  }
  if(jaddr) {
    add_stub(type,jaddr,(pointer)out,i,addr,(pointer)i_regs,ccadj[i],reglist);
  } else if(c&&!memtarget) {
    inline_writestub(type,i,constaddr,i_regs->regmap,rs1[i],ccadj[i],reglist);
  }
  if(addrmode[i]==PREDEC) {
    assert(s>=0);
    // Old value is written, so this "pre-decrement" is really post-decrement.
    // With the register a known constant too: it stops being one here
    // (store_alloc), so its host register has to end with the new value.
    if(rt1[i]==rs1[i]) emit_addimm(s,-(1<<size),s);
  }
}

void rmw_assemble(int i,struct regstat *i_regs)
{
  int s,o,t,addr,map=-1,cache=-1;
  pointer jaddr=0;
  int type;
  int memtarget=0,c=0,constaddr=0;
  int dualindex=(addrmode[i]==GBRIND);
  unsigned int hr;
  u32 reglist=0;
  t=get_reg(i_regs->regmap,-1);
  s=get_reg(i_regs->regmap,rs1[i]);
  o=get_reg(i_regs->regmap,rs2[i]);
  for(hr=0;hr<HOST_REGS;hr++) {
    if(i_regs->regmap[hr]>=0) reglist|=1<<hr;
  }
  if(s>=0) {
    if(dualindex)
      c=(i_regs->wasdoingcp>>s)&(i_regs->wasdoingcp>>o)&1;
    else
      c=(i_regs->wasdoingcp>>s)&1;
    if(c) {
      if(dualindex)
         constaddr=cpmap[i][s]+cpmap[i][o];
      else
         constaddr=cpmap[i][s];
    }
    memtarget=1; // FIXME
  }
  if(dualindex||s<0||c) addr=t;
  else addr=s;
  assert(t>=0);
  reglist&=~(1<<t);
  {
    int x=0;
    if (!c) x=1; // MOV.B
    map=get_reg(i_regs->regmap,MOREG);
    cache=get_reg(i_regs->regmap,MMREG);
    assert(map>=0);
    reglist&=~(1<<map);
    map=do_map_w(addr,t,map,cache,x,c,constaddr);
    if (!c) addr=t; // MOV.B
    do_map_w_branch(map,c,constaddr,&jaddr);
  }
  if(opcode2[i]==11) type=RMWT_STUB; // TAS.B
  if(opcode2[i]==13) type=RMWA_STUB; // AND.B
  if(opcode2[i]==14) type=RMWX_STUB; // XOR.B
  if(opcode2[i]==15) type=RMWO_STUB; // OR.B
  if(c&&map<0) {
    // A constant address that is not work RAM: no page to work on in
    // place, the stub does it through the handlers. It takes the address
    // as the code above leaves a register's, with work RAM's byte swap.
    emit_movimm(constaddr^1,addr);
    jaddr=(pointer)out;
    emit_jmp(0);
  }
  else if(!c||memtarget) {
    if(opcode2[i]==11) { // TAS.B
      signed char sr;
      sr=get_reg(i_regs->regmap,SR);
      assert(sr>=0); // Liveness analysis?
      assert(rt1[i]==TBIT);
      if(sr>=0&&!(i_regs->u&(1LL<<TBIT))) emit_sh2tas(addr,map,sr);
      else emit_rmw_orimm(addr,map,0x80); // T ignored, set only
    }
    if(opcode2[i]==13) emit_rmw_andimm(addr,map,imm[i]); // AND.B
    if(opcode2[i]==14) emit_rmw_xorimm(addr,map,imm[i]); // XOR.B
    if(opcode2[i]==15) emit_rmw_orimm(addr,map,imm[i]); // OR.B
  }
  if(jaddr)
    add_stub(type,jaddr,(pointer)out,i,addr,(pointer)i_regs,ccadj[i],reglist);
}

void pcrel_assemble(int i,struct regstat *i_regs)
{
  int t;
  int constaddr;
  unsigned int hr;
  u32 reglist=0;
  t=get_reg(i_regs->regmap,rt1[i]);
  for(hr=0;hr<HOST_REGS;hr++) {
    if(i_regs->regmap[hr]>=0) reglist|=1<<hr;
  }
  if(i_regs->regmap[HOST_CCREG]==CCREG) reglist&=~(1<<HOST_CCREG);
  if(t>=0) {
    if(!((i_regs->isdoingcp>>t)&1)) {
      // This is to handle the exceptional case where we can not do constant propagation
      reglist&=~(1<<t);
      if(is_delayslot&&i>0&&itype[i-1]==RJUMP&&ba[i-1]==(u32)-1) {
        // The delay slot of a jump to a register's address: from the target
        // rjump_assemble left in master_pc, through the handlers
        save_regs(reglist);
        emit_readword(slave?(pointer)&slave_pc:(pointer)&master_pc,0);
        emit_addimm(0,2,0);
        if(opcode[i]!=9) emit_andimm(0,~3,0);
        emit_addimm(0,imm[i],0);
        if(opcode[i]==9) {
          emit_call((pointer)DynarecReadWord);
          emit_movswl_reg(0,t);
        }
        else {
          if(opcode[i]!=12) emit_call((pointer)DynarecReadLong);
          if(t!=0) emit_mov(0,t);
        }
        restore_regs(reglist);
        return;
      }
      constaddr=((pcrel_pc(i)+4)&~3)+imm[i];
      if(opcode[i]==9) constaddr=(pcrel_pc(i)+4)+imm[i]; // MOV.W
      if(opcode[i]==12) { // MOVA in a BT/S or BF/S delay slot
        emit_movimm(constaddr,t);
        return;
      }
      assem_debug("Can't do constant propagation, doing PC-relatve load\n");
      if(!can_direct_read(constaddr)) {
        // Code in VDP1/VDP2 RAM: the literal is read through the handlers
        // (map_address() only knows BIOS and work RAM)
        inline_readstub(opcode[i]==9?LOADW_STUB:LOADL_STUB,i,constaddr,i_regs->regmap,rt1[i],ccadj[i],reglist);
        return;
      }
      #ifndef HOST_IMM_ADDR32
      emit_movimm_ptr(map_address(constaddr),t);
      #endif
      if(opcode[i]==9) { // MOV.W
        // direct load
        #ifdef HOST_IMM_ADDR32
        emit_movswl(map_address(constaddr),t);
        #else
        emit_movswl_indexed(0,t,t);
        #endif
      }
      else { // MOV.L
        // direct load
        #ifdef HOST_IMM_ADDR32
        emit_readword(map_address(constaddr),t);
        #else
        emit_readword_indexed(0,t,t);
        #endif
        emit_rorimm(t,16,t);
      }
    }
  }
}

#ifndef multdiv_assemble
void multdiv_assemble(int i,struct regstat *i_regs)
{
  if(opcode[i]==0) {
    if(opcode2[i]==7) // MUL.L
    {
      int s1=get_reg(i_regs->regmap,rs1[i]);
      int s2=get_reg(i_regs->regmap,rs2[i]);
      int t=get_reg(i_regs->regmap,MACL);
      if(t>=0) emit_multiply(s1,s2,t);
    }
    if(opcode2[i]==8) // CLRMAC
    {
      int t1=get_reg(i_regs->regmap,rt1[i]);
      int t2=get_reg(i_regs->regmap,rt2[i]);
      if(!(i_regs->u&(1LL<<MACH))) 
        emit_zeroreg(t1);
      if(!(i_regs->u&(1LL<<MACL))) 
        emit_zeroreg(t2);
    }
    if(opcode2[i]==9) // DIV0U
    {
      int sr=get_reg(i_regs->regmap,SR);
      emit_andimm(sr,0xfe,sr);
    }
  }
  if(opcode[i]==2) {
    if(opcode2[i]==7) // DIV0S
    {
      int s1=get_reg(i_regs->regmap,rs1[i]);
      int s2=get_reg(i_regs->regmap,rs2[i]);
      int sr=get_reg(i_regs->regmap,SR);
      int temp=get_reg(i_regs->regmap,-1);
      assert(s1>=0);
      assert(s2>=0);
      assert(sr>=0);
      emit_div0s(s1,s2,sr,temp);
    }
    if(opcode2[i]==14||opcode2[i]==15) // MULU.W / MULS.W
    {
      int s1=get_reg(i_regs->regmap,rs1[i]);
      int s2=get_reg(i_regs->regmap,rs2[i]);
      int t=get_reg(i_regs->regmap,MACL);
      #ifdef HOST_TEMPREG
      int temp=HOST_TEMPREG;
      #else
      int temp=get_reg(i_regs->regmap,-1);
      #endif
      if(t>=0) {
        assert(temp>=0);
        if(opcode2[i]==14) { // MULU.W
          emit_movzwl_reg(s1,t);
          emit_movzwl_reg(s2,temp);
        }else{ // MULS.W
          emit_movswl_reg(s1,t);
          emit_movswl_reg(s2,temp);
        }
        emit_multiply(t,temp,t);
      }
    }
  }
  if(opcode[i]==3) {
    int s1=get_reg(i_regs->regmap,rs1[i]);
    int s2=get_reg(i_regs->regmap,rs2[i]);
    int th=get_reg(i_regs->regmap,MACH);
    int tl=get_reg(i_regs->regmap,MACL);
    if(th>=0) {
      // DMULU.L / DMULS.L
      #if defined(__i386__)
      // mul and imul take one factor in EAX and write EDX:EAX. With MACH in EDX and MACL in EAX, or
      // in no register when the pass that drops unneeded registers took it (see below), the
      // multiply writes them in place, EAX's own value kept around it in the second case.
      // Elsewhere emit_dmul_anyreg goes through the stack
      if(th==EDX&&(tl==EAX||tl<0)) {
        int f=s2;
        if(tl!=EAX) emit_pushreg(EAX);
        if(s2==EAX) f=s1; // the factor in EAX stays there, the other one is the operand
        else if(s1!=EAX) emit_mov(s1,EAX);
        if(opcode2[i]==5) emit_mul(f); // DMULU.L
        if(opcode2[i]==13) emit_imul(f); // DMULS.L
        if(tl!=EAX) emit_popreg(EAX);
      }
      else emit_dmul_anyreg(s1,s2,th,tl,opcode2[i]==13);
      #else
      // MACL can be without a register where MACH has one (the pass that
      // drops unneeded registers takes it from the copy of a delay slot
      // that a branch lands on): the low word then goes to the scratch
      // register, not to whichever register number -1 names
      #ifdef HOST_TEMPREG
      if(tl<0) tl=HOST_TEMPREG;
      #endif
      if(opcode2[i]==5) emit_umull(s1,s2,th,tl); // DMULU.L
      if(opcode2[i]==13) emit_smull(s1,s2,th,tl); // DMULS.L
      #endif
    }else if(tl>=0) {
      // MACH is unneeded, 32-bit result only
      emit_multiply(s1,s2,tl);
    }
  }
}
#endif

void mov_assemble(int i,struct regstat *i_regs)
{
  signed char s,t;
  t=get_reg(i_regs->regmap,rt1[i]);
  if(t>=0) {
    s=get_reg(i_regs->regmap,rs1[i]);
    if(s>=0) {if(s!=t) emit_mov(s,t);}
    else emit_loadreg(rs1[i],t);
    if(rt1[i]==SR) emit_andimm(t,SR_MASK,t); // LDC Rm,SR
  }
}

void ext_assemble(int i,struct regstat *i_regs)
{
  signed char s,t;
  t=get_reg(i_regs->regmap,rt1[i]);
  if(t>=0) {
    s=get_reg(i_regs->regmap,rs1[i]);
    if(s>=0) {
      if(opcode2[i]==12) emit_movzbl_reg(s,t);
      if(opcode2[i]==13) emit_movzwl_reg(s,t);
      if(opcode2[i]==14) emit_movsbl_reg(s,t);
      if(opcode2[i]==15) emit_movswl_reg(s,t);
    }
    else
    {
      emit_loadreg(rs1[i],t); // Fix - do byte/halfword loads?
      if(opcode2[i]==12) emit_movzbl_reg(t,t);
      if(opcode2[i]==13) emit_movzwl_reg(t,t);
      if(opcode2[i]==14) emit_movsbl_reg(t,t);
      if(opcode2[i]==15) emit_movswl_reg(t,t);
    }
  }
}

void flags_assemble(int i,struct regstat *i_regs)
{
  signed char sr,t;
  sr=get_reg(i_regs->regmap,SR);
  if(opcode2[i]==8) { // CLRT/SETT
    if(opcode3[i]==0) emit_andimm(sr,~1,sr);
    if(opcode3[i]==1) emit_orimm(sr,1,sr);
  }else
  if(opcode2[i]==9) { // MOVT
    t=get_reg(i_regs->regmap,rt1[i]);
    if(t>=0)
      emit_andimm(sr,1,t);
  }
}

void complex_assemble(int i,struct regstat *i_regs)
{
  if(opcode[i]==3&&opcode2[i]==4) { // DIV1
    #ifdef HOST_TEMPREG
    if(rs1[i]==rs2[i]) {
      // DIV1 Rn,Rn: Rn is in register 0 only (complex_alloc). As in
      // sh2int.c the divisor is Rn after the shift: (Rn<<1)|T into 1.
      emit_andimm(2,1,HOST_TEMPREG);
      emit_shlimm(0,1,1);
      emit_or(1,HOST_TEMPREG,1);
    }
    #elif defined(__i386__)
    if(rs1[i]==rs2[i]) {
      // The same in ECX from Rn in EAX and SR in EDX, without a spare register: T + Rn + Rn
      emit_mov(EDX,ECX);
      emit_andimm(ECX,1,ECX);
      emit_add(ECX,EAX,ECX);
      emit_add(ECX,EAX,ECX);
    }
    #endif
    emit_call((pointer)div1);
  }
  if(opcode[i]==0&&opcode2[i]==15) { // MAC.L
    load_regs(i_regs->regmap_entry,i_regs->regmap,MACL,MACH,MACH);
    // If both registers are the same, the register is incremented twice.
    // Pre-increment one of the function arguments.
    #if defined(__i386__)
    if(rs1[i]==rs2[i]) {emit_mov(EDI,EBP);emit_addimm(EDI,4,EDI);}
    #else
    #if defined(__arm__) || defined(DRC_64)
    if(rs1[i]==rs2[i]) {emit_mov(6,5);emit_addimm(6,4,6);}
    #else
    // FIXME
    assert(0);
    #endif
    #endif
    emit_call((pointer)macl);
  }
  if(opcode[i]==4&&opcode2[i]==15) { // MAC.W
    load_regs(i_regs->regmap_entry,i_regs->regmap,MACL,MACH,MACH);
    // If both registers are the same, the register is incremented twice.
    // Pre-increment one of the function arguments.
    #if defined(__i386__)
    if(rs1[i]==rs2[i]) {emit_mov(EDI,EBP);emit_addimm(EDI,2,EDI);}
    #else
    #if defined(__arm__) || defined(DRC_64)
    if(rs1[i]==rs2[i]) {emit_mov(6,5);emit_addimm(6,2,6);}
    #else
    // FIXME
    assert(0);
    #endif
    #endif
    emit_call((pointer)macw);
  }
}

void ds_assemble(int i,struct regstat *i_regs)
{
  is_delayslot=1;
  switch(itype[i]) {
    case ALU:
      alu_assemble(i,i_regs);break;
    case IMM8:
      imm8_assemble(i,i_regs);break;
    case SHIFTIMM:
      shiftimm_assemble(i,i_regs);break;
    case LOAD:
      load_assemble(i,i_regs);break;
    case STORE:
      store_assemble(i,i_regs);break;
    case RMW:
      rmw_assemble(i,i_regs);break;
    case PCREL:
      pcrel_assemble(i,i_regs);break;
    case MULTDIV:
      multdiv_assemble(i,i_regs);break;
    case MOV:
      mov_assemble(i,i_regs);break;
    case EXT:
      ext_assemble(i,i_regs);break;
    case FLAGS:
      flags_assemble(i,i_regs);break;
    case COMPLEX:
      complex_assemble(i,i_regs);break;
    case SYSTEM:
    case SYSCALL:
    case UJUMP:
    case RJUMP:
    case CJUMP:
    case SJUMP:
      printf("Jump in the delay slot.  This is probably a bug.\n");
  }
  is_delayslot=0;
}

// Is the branch target a valid internal jump?
/* Back-ups to a branch target in one block's decoding (sh2_recompile_block),
   and the targets backed up to */
#define MAX_BACKUPS 1024
#define MAX_BACKED 64
static int n_backups, n_backed;
static u32 backed[MAX_BACKED];

/* Past MAX_BACKUPS, a target backed up to and the instruction after it (the
   back-up is taken when either is data) are no longer skipped as data */
static int keep_as_code(u32 addr)
{
  int k;
  if(n_backups<=MAX_BACKUPS) return 0;
  for(k=0;k<n_backed;k++) if(addr==backed[k]||addr==backed[k]+2) return 1;
  return 0;
}

/* TRAPA (an invalid opcode too, compiled as TRAPA #4) outside a delay slot
   is the block's last instruction, as a write to SR is: the handler returns
   by RTE, which enters the instruction after it as a block of its own.
   Decoding on ran into what follows a TRAPA that never returns, or returns
   past words it reads: Marvel Super Heroes vs. Street Fighter's TRAPA #0x3F,
   a task switch, is followed by a constant pool, then variables (0x060771E8)
   the game writes every few frames, each store throwing the block away. The
   block stops there, without the constant pool skip that follows a jump:
   after a TRAPA the register allocator's passes keep no data words (the
   block's constants past its end are loaded when it runs, not folded). */
static int trapa_ends_block(int i)
{
  return itype[i]==SYSTEM&&opcode[i]==12&&
         !(i>0&&(itype[i-1]==UJUMP||itype[i-1]==RJUMP||itype[i-1]==SJUMP));
}

int internal_branch(int addr)
{
  if(addr&1) return 0; // Indirect (register) jump
  if(addr>=start && addr<start+slen*2-2)
  {
    int t=(addr-start)>>1;
    // Entered directly, a PC-relative instruction in a delay slot addresses
    // from itself, not from the branch target (pcrel_pc): run it as the
    // start of its own block
    if(t>0&&itype[t]==PCREL&&(itype[t-1]==UJUMP||itype[t-1]==RJUMP||itype[t-1]==SJUMP)) return 0;
    return 1;
  }
  return 0;
}

#ifndef wb_invalidate
void wb_invalidate(signed char pre[],signed char entry[],u32 dirty, u64 u)
{
  int hr;
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG) {
      if(pre[hr]!=entry[hr]) {
        if(pre[hr]>=0) {
          if((dirty>>hr)&1) {
            if(!((u>>pre[hr])&1)) {
              int nr;
              if((nr=get_reg(entry,pre[hr]))<0) {
                emit_storereg(pre[hr],hr);
              }else{
                // Register move would overwrite another register, so write back
                if(pre[nr]>=0)
                  if(get_reg(entry,pre[nr])>=0)
                    emit_storereg(pre[hr],hr);
              }
            }
          }
        }
      }
    }
  }
  // Move from one register to another (no writeback)
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG) {
      if(pre[hr]!=entry[hr]) {
        if(pre[hr]>=0&&(pre[hr]&63)<TEMPREG) {
          int nr;
          if((nr=get_reg(entry,pre[hr]))>=0) {
            if(pre[nr]<0||get_reg(entry,pre[nr])<0) {
              emit_mov(hr,nr);
            }
          }
        }
      }
    }
  }
  // Reload registers that couldn't be directly moved
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG) {
      if(pre[hr]!=entry[hr]) {
        if(pre[hr]>=0&&(pre[hr]&63)<TEMPREG) {
          int nr;
          if((nr=get_reg(entry,pre[hr]))>=0) {
            if(pre[nr]>=0) {
              if(get_reg(entry,pre[nr])>=0) {
                emit_loadreg(pre[hr],nr);
              }
            }
          }
        }
      }
    }
  }
}
#endif

// Load the specified registers
// This only loads the registers given as arguments because
// we don't want to load things that will be overwritten
void load_regs(signed char entry[],signed char regmap[],int rs1,int rs2,int rs3)
{
  int hr;
  if(rs1==TBIT) rs1=SR;
  if(rs2==TBIT) rs2=SR;
  if(rs3==TBIT) rs3=SR;
  // Load 32-bit regs
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG&&regmap[hr]>=0) {
      if(entry[hr]!=regmap[hr]) {
        if(regmap[hr]==rs1||regmap[hr]==rs2||regmap[hr]==rs3)
        {
          emit_loadreg(regmap[hr],hr);
        }
      }
    }
  }
}

// wb_invalidate() from a branch's registers to branch_regs: the dirty bits of
// branch_regs are worked out per host register (clean_registers), so a dirty
// register moved to another host register can arrive there clean and never be
// written back. Write those back first.
static void wb_invalidate_moved(signed char pre[],signed char entry[],u32 dirty,u32 entry_dirty,u64 u)
{
  int hr,nr;
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG&&pre[hr]>=0&&pre[hr]<TBIT&&((dirty>>hr)&1)&&!((u>>pre[hr])&1)) {
      nr=get_reg(entry,pre[hr]);
      if(nr>=0&&nr!=hr&&!((entry_dirty>>nr)&1)) emit_storereg(pre[hr],hr);
    }
  }
  wb_invalidate(pre,entry,dirty,u);
}

// load_regs() after wb_invalidate(pre,regmap,...): a register that was in a
// host register in pre has been moved (or reloaded) to its place in regmap.
// Loading it again from memory would lose it when it is dirty or a constant
// (a delay slot assembled with branch_regs, e.g. DIV1 with its fixed registers).
static void load_regs_moved(signed char pre[],signed char regmap[],int rs1,int rs2,int rs3)
{
  signed char moved[HOST_REGS];
  int hr;
  for(hr=0;hr<HOST_REGS;hr++) {
    int r=regmap[hr];
    if(hr!=EXCLUDE_REG&&r>=0&&(r&63)<TEMPREG&&get_reg(pre,r)>=0) moved[hr]=r;
    else moved[hr]=pre[hr];
  }
  load_regs(moved,regmap,rs1,rs2,rs3);
}

// Load registers prior to the start of a loop
// so that they are not loaded within the loop
static void loop_preload(signed char pre[],signed char entry[])
{
  int hr;
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG) {
      if(pre[hr]!=entry[hr]) {
        if(entry[hr]>=0) {
          if(get_reg(pre,entry[hr])<0) {
            assem_debug("loop preload:\n");
            if(entry[hr]<TEMPREG)
            {
              emit_loadreg(entry[hr],hr);
            }
          }
        }
      }
    }
  }
}

// Generate address for load/store instruction
void address_generation(int i,struct regstat *i_regs,signed char entry[])
{
  if(itype[i]==LOAD||itype[i]==STORE||itype[i]==RMW) {
    int rs,ri;
    int rm;
    int ra;
    int agr=AGEN1+(i&1);
    int mgr=MGEN1+(i&1);
    if(itype[i]==LOAD) {
      ra=get_reg(i_regs->regmap,rt1[i]);
      if(ra<0||rt1[i]==TBIT) ra=get_reg(i_regs->regmap,-1);
      assert(ra>=0);
    }
    if(itype[i]==STORE||itype[i]==RMW) {
      ra=get_reg(i_regs->regmap,agr);
      if(ra<0) ra=get_reg(i_regs->regmap,-1);
      assert(ra>=0);
    }
    if(itype[i]==STORE) {
      rs=get_reg(i_regs->regmap,rs2[i]);
      ri=get_reg(i_regs->regmap,rs3[i]);
    }else{
      rs=get_reg(i_regs->regmap,rs1[i]);
      ri=get_reg(i_regs->regmap,rs2[i]);
    }
    rm=get_reg(i_regs->regmap,MOREG);
    if(rm<0) rm=get_alt_reg(i_regs->regmap,-1);
    if(ra>=0) {
      int offset=imm[i];
      int c;
      u32 constaddr;
      // constaddr is read only where c is set
      constaddr=0;
      if(addrmode[i]==DUALIND||addrmode[i]==GBRIND) {
        c=doingcp(i_regs->wasdoingcp,rs)&&doingcp(i_regs->wasdoingcp,ri);
        if(c) constaddr=cpmap[i][rs]+cpmap[i][ri];
      }else{
        c=doingcp(i_regs->wasdoingcp,rs);
        if(c) constaddr=cpmap[i][rs]+offset;
        // A constant address register has had its increment already
        // (load_alloc), except when it is also the register loaded
        // (MOV @Rm+,Rm: the constant ends there and was left as it was)
        if(addrmode[i]==POSTINC&&!(itype[i]==LOAD&&rt1[i]==rt2[i])) constaddr-=1<<((opcode[i]==4)?2:(opcode2[i]&3));
      }
      if(addrmode[i]==PREDEC&&!c) {
        if(rt1[i]!=rs1[i]) emit_addimm(rs,-(1<<((opcode[i]==4)?2:(opcode2[i]&3))),rs);
        else offset=-(1<<((opcode[i]==4)?2:(opcode2[i]&3)));
      }
      if(rs<0) {
        if(itype[i]==LOAD) {
          if(!entry||entry[ra]!=rs1[i])
            emit_loadreg(rs1[i],ra);
        }
        if(itype[i]==STORE) {
          if(!entry||entry[ra]!=rs2[i])
            emit_loadreg(rs2[i],ra);
        }
        if(itype[i]==RMW) {
          // TAS.B @Rn with Rn not kept in a register (not needed again):
          // without this load the address was whatever the temp held
          if(!entry||entry[ra]!=rs1[i])
            emit_loadreg(rs1[i],ra);
        }
      }
      else if(c) {
        // Stores to memory go thru the mapper to detect self-modifying
        // code, loads don't.
        if(rm>=0) {
          if(!entry||entry[rm]!=mgr) {
            if(itype[i]==STORE) {
              if(can_direct_write(constaddr))
                generate_map_const(constaddr,rm);
            }
            if(itype[i]==RMW) {
              generate_map_const(constaddr,rm);
            }
          }
        }
        if((opcode2[i]&3)==0||itype[i]==RMW) constaddr^=1; // byteswap for little-endian
        if(rs1[i]!=rt1[i]||itype[i]!=LOAD||addrmode[i]==DUALIND||addrmode[i]==GBRIND) {
          if(!entry||entry[ra]!=agr) {
            #ifdef HOST_IMM_ADDR32
            if(itype[i]==RMW || (itype[i]==STORE && can_direct_write(constaddr)))
            #endif
            {
              if(itype[i]==LOAD&&can_direct_read(constaddr))
                emit_movimm_ptr(map_address(constaddr),ra);
              else
                emit_movimm(constaddr,ra);
            }
          } // else did it in the previous cycle
        } // else load_consts already did it
      }
      if(!c) {
        if(rs>=0) {
          if(addrmode[i]==DUALIND||addrmode[i]==GBRIND)
            emit_add(rs,ri,ra);
          else
            if(offset) emit_addimm(rs,offset,ra);
        }else{
          if(addrmode[i]==DUALIND||addrmode[i]==GBRIND)
            emit_add(ra,ri,ra);
          else
            if(offset) emit_addimm(ra,offset,ra);
        }
      }
    }
  }
  // Preload constants for next instruction
  if(itype[i+1]==LOAD||itype[i+1]==STORE||itype[i+1]==RMW) {
    int agr,ra;
    #ifndef HOST_IMM_ADDR32
    int rm;
    // Mapper entry
    agr=MGEN1+((i+1)&1);
    rm=get_reg(i_regs->regmap,agr);
    if(rm>=0) {
      int rs,ri;
      if(itype[i+1]==STORE) {
        rs=get_reg(regs[i+1].regmap,rs2[i+1]);
        ri=get_reg(regs[i+1].regmap,rs3[i+1]);
      }else{
        rs=get_reg(regs[i+1].regmap,rs1[i+1]);
        ri=get_reg(regs[i+1].regmap,rs2[i+1]);
      }
      int offset=imm[i+1];
      int c;
      u32 constaddr;
      constaddr=0;
      if(addrmode[i+1]==DUALIND||addrmode[i+1]==GBRIND) {
        c=doingcp(regs[i+1].wasdoingcp,rs)&&doingcp(regs[i+1].wasdoingcp,ri);
        if(c) constaddr=cpmap[i+1][rs]+cpmap[i+1][ri];
      }else{
        c=doingcp(regs[i+1].wasdoingcp,rs);
        if(c) constaddr=cpmap[i+1][rs]+offset;
        if(addrmode[i+1]==POSTINC&&!(itype[i+1]==LOAD&&rt1[i+1]==rt2[i+1])) constaddr-=1<<((opcode[i+1]==4)?2:(opcode2[i+1]&3));
      }
      if((opcode2[i+1]&3)==0||itype[i+1]==RMW) constaddr^=1; // byteswap for little-endian
      if(c) {
        // Stores to memory go thru the mapper to detect self-modifying
        // code, loads don't.
        if(itype[i+1]==STORE) {
          if(can_direct_write(constaddr))
            generate_map_const(constaddr,rm);
        }
        if(itype[i+1]==RMW) {
          generate_map_const(constaddr,rm);
        }
      }
    }
    #endif
    // Actual address
    agr=AGEN1+((i+1)&1);
    ra=get_reg(i_regs->regmap,agr);
    if(ra>=0) {
      int c;
      int offset;
      int rs,ri;
      u32 constaddr;
      if(itype[i+1]==STORE) {
        rs=get_reg(regs[i+1].regmap,rs2[i+1]);
        ri=get_reg(regs[i+1].regmap,rs3[i+1]);
      }else{
        rs=get_reg(regs[i+1].regmap,rs1[i+1]);
        ri=get_reg(regs[i+1].regmap,rs2[i+1]);
      }
      offset=imm[i+1];
      constaddr=0;
      if(addrmode[i+1]==DUALIND||addrmode[i+1]==GBRIND) {
        c=doingcp(regs[i+1].wasdoingcp,rs)&&doingcp(regs[i+1].wasdoingcp,ri);
        if(c) constaddr=cpmap[i+1][rs]+cpmap[i+1][ri];
      }else{
        c=doingcp(regs[i+1].wasdoingcp,rs);
        if(c) constaddr=cpmap[i+1][rs]+offset;
        if(addrmode[i+1]==POSTINC&&!(itype[i+1]==LOAD&&rt1[i+1]==rt2[i+1])) constaddr-=1<<((opcode[i+1]==4)?2:(opcode2[i+1]&3));
      }
      if((opcode2[i+1]&3)==0||itype[i+1]==RMW) constaddr^=1; // byteswap for little-endian
      if(c&&(rs1[i+1]!=rt1[i+1]||itype[i+1]!=LOAD||addrmode[i+1]==DUALIND||addrmode[i+1]==GBRIND)) {
        #ifdef HOST_IMM_ADDR32
        if(itype[i+1]==RMW || (itype[i+1]==STORE && can_direct_write(constaddr)))
        #endif
        {
          if(itype[i+1]==LOAD&&can_direct_read(constaddr))
            emit_movimm_ptr(map_address(constaddr),ra);
          else
            emit_movimm(constaddr,ra);
        }
      }
    }
  }
}

int get_final_value(int hr, int i, pointer *value)
{
  int reg=regs[i].regmap[hr];
  while(i<slen-1) {
    if(regs[i+1].regmap[hr]!=reg) break;
    if(!((regs[i+1].isdoingcp>>hr)&1)) break;
    if(bt[i+1]) break;
    i++;
  }
  if(i<slen-1) {
    if(itype[i]==UJUMP||itype[i]==RJUMP||itype[i]==CJUMP||itype[i]==SJUMP) {
      *value=cpmap[i][hr];
      return 1;
    }
    if(!bt[i+1]) {
      if(itype[i+1]==UJUMP||itype[i+1]==RJUMP||itype[i+1]==SJUMP) {
        // Load in delay slot, out-of-order execution
        if(itype[i+2]==LOAD&&rs1[i+2]==reg&&rt1[i+2]==reg&&((regs[i+1].wasdoingcp>>hr)&1))
        {
          if(addrmode[i+2]==DUALIND||addrmode[i+2]==GBRIND) {
            *value=cpmap[i][hr];
            return 1;
          }
          // Don't load address if can_direct_read and HOST_IMM_ADDR32
          #ifdef HOST_IMM_ADDR32
          if(can_direct_read(cpmap[i][hr]+imm[i+2])) return 0;
          #endif
          // Precompute load address
          *value=cpmap[i][hr]+imm[i+2];
          if(can_direct_read(*value)) *value=map_address(*value);
          if((opcode2[i+2]&3)==0) *value^=1; // byteswap for little-endian
          return 1;
        }
      }
      if(itype[i+1]==LOAD&&rs1[i+1]==reg&&rt1[i+1]==reg)
      {
        if(addrmode[i+1]==DUALIND||addrmode[i+1]==GBRIND) {
          *value=cpmap[i][hr];
          return 1;
        }
        // Don't load address if can_direct_read and HOST_IMM_ADDR32
        #ifdef HOST_IMM_ADDR32
        if(can_direct_read(cpmap[i][hr]+imm[i+1])) return 0;
        #endif
        // Precompute load address
        *value=cpmap[i][hr]+imm[i+1];
        if(can_direct_read(*value)) *value=map_address(*value);
        if((opcode2[i+1]&3)==0) *value^=1; // byteswap for little-endian
        return 1;
      }
    }
  }
  *value=cpmap[i][hr];
  if(i==slen-1) return 1;
  return !((unneeded_reg[i+1]>>reg)&1);
}

// Load registers with known constants
void load_consts(signed char pre[],signed char regmap[],int i)
{
  int hr;
  // Load 32-bit regs
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG&&regmap[hr]>=0) {
      if(i==0||!((regs[i-1].isdoingcp>>hr)&1)||pre[hr]!=regmap[hr]||bt[i]) {
        if(((regs[i].isdoingcp>>hr)&1)&&regmap[hr]<64&&regmap[hr]>=0) {
          pointer value;
          if(get_final_value(hr,i,&value)) {
            emit_movimm_ptr(value,hr);
          }
        }
      }
    }
  }
}
void load_all_consts(signed char regmap[],u32 dirty,int i)
{
  int hr;
  // Load 32-bit regs
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG&&regmap[hr]>=0&&((dirty>>hr)&1)) {
      if(((regs[i].isdoingcp>>hr)&1)&&regmap[hr]<64&&regmap[hr]>=0) {
        int value=cpmap[i][hr];
        emit_movimm(value,hr);
      }
    }
  }
}

// Write out all dirty registers (except cycle count)
void wb_dirtys(signed char i_regmap[],u32 i_dirty)
{
  int hr;
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG) {
      if(i_regmap[hr]>=0) {
        if(i_regmap[hr]!=CCREG) {
          if((i_dirty>>hr)&1) {
            emit_storereg(i_regmap[hr],hr);
          }
        }
      }
    }
  }
}
// Write out dirty registers that we need to reload (pair with load_needed_regs)
// This writes the registers not written by store_regs_bt
void wb_needed_dirtys(signed char i_regmap[],u32 i_dirty,int addr)
{
  int hr;
  int t=(addr-start)>>1;
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG) {
      if(i_regmap[hr]>=0) {
        if(i_regmap[hr]!=CCREG) {
          if((i_regmap[hr]==regs[t].regmap_entry[hr] && ((regs[t].dirty>>hr)&1)) || i_regmap[hr]==SR || i_regmap[hr]==15) {
            if((i_dirty>>hr)&1) {
              emit_storereg(i_regmap[hr],hr);
            }
          }
        }
      }
    }
  }
}

// Load all registers (except cycle count)
void load_all_regs(signed char i_regmap[])
{
  int hr;
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG) {
      if(i_regmap[hr]>=0 && i_regmap[hr]<TEMPREG && i_regmap[hr]!=CCREG)
      {
        emit_loadreg(i_regmap[hr],hr);
      }
    }
  }
}

// Load all current registers also needed by next instruction
void load_needed_regs(signed char i_regmap[],signed char next_regmap[])
{
  int hr;
  for(hr=0;hr<HOST_REGS;hr++) {
    if(hr!=EXCLUDE_REG) {
      if(get_reg(next_regmap,i_regmap[hr])>=0) {
        if(i_regmap[hr]>=0 && i_regmap[hr]<TEMPREG && i_regmap[hr]!=CCREG)
        {
          emit_loadreg(i_regmap[hr],hr);
        }
      }
    }
  }
}

// Load all regs, storing cycle count if necessary
void load_regs_entry(int t)
{
  int hr;
  if(is_ds[t]) emit_addimm(HOST_CCREG,CLOCK_DIVIDER,HOST_CCREG);
  else if(ccadj[t]) emit_addimm(HOST_CCREG,-ccadj[t]*CLOCK_DIVIDER,HOST_CCREG);
  if(regs[t].regmap_entry[HOST_CCREG]!=CCREG) {
    emit_storereg(CCREG,HOST_CCREG);
  }
  // Load 32-bit regs
  for(hr=0;hr<HOST_REGS;hr++) {
    if(regs[t].regmap_entry[hr]>=0&&regs[t].regmap_entry[hr]<TEMPREG) {
      if(regs[t].regmap_entry[hr]!=CCREG)
      {
        emit_loadreg(regs[t].regmap_entry[hr],hr);
      }
    }
  }
}

// Store dirty registers prior to branch
void store_regs_bt(signed char i_regmap[],u32 i_dirty,int addr)
{
  if(internal_branch(addr))
  {
    int t=(addr-start)>>1;
    int hr;
    for(hr=0;hr<HOST_REGS;hr++) {
      if(hr!=EXCLUDE_REG) {
        if(i_regmap[hr]>=0 && i_regmap[hr]!=CCREG) {
          if(i_regmap[hr]!=regs[t].regmap_entry[hr] || !((regs[t].dirty>>hr)&1) ) {
            if((i_dirty>>hr)&1) {
              if(!((unneeded_reg[t]>>i_regmap[hr])&1)) {
                emit_storereg(i_regmap[hr],hr);
              }
            }
          }
        }
      }
    }
  }
  else
  {
    // Branch out of this block, write out all dirty regs
    wb_dirtys(i_regmap,i_dirty);
  }
}

// Load all needed registers for branch target
void load_regs_bt(signed char i_regmap[],u32 i_dirty,int addr)
{
  if(internal_branch(addr))
  {
    int t=(addr-start)>>1;
    int hr;
    // Store the cycle count before loading something else
    if(i_regmap[HOST_CCREG]!=CCREG) {
      assert(i_regmap[HOST_CCREG]==-1);
    }
    if(regs[t].regmap_entry[HOST_CCREG]!=CCREG) {
      emit_storereg(CCREG,HOST_CCREG);
    }
    // Load 32-bit regs
    for(hr=0;hr<HOST_REGS;hr++) {
      if(hr!=EXCLUDE_REG&&regs[t].regmap_entry[hr]>=0&&regs[t].regmap_entry[hr]<TEMPREG) {
        if(i_regmap[hr]!=regs[t].regmap_entry[hr] ) {
          if(regs[t].regmap_entry[hr]!=CCREG)
          {
            emit_loadreg(regs[t].regmap_entry[hr],hr);
          }
        }
      }
    }
  }
}

int match_bt(signed char i_regmap[],u32 i_dirty,int addr)
{
  if(addr>=start && addr<start+slen*2-2)
  {
    int t=(addr-start)>>1;
    int hr;
    if(regs[t].regmap_entry[HOST_CCREG]!=CCREG) return 0;
    for(hr=0;hr<HOST_REGS;hr++)
    {
      if(hr!=EXCLUDE_REG)
      {
        if(i_regmap[hr]!=regs[t].regmap_entry[hr])
        {
          if(regs[t].regmap_entry[hr]>=0&&regs[t].regmap_entry[hr]<TEMPREG)
          {
            return 0;
          }
          else 
          if((i_dirty>>hr)&1)
          {
            if(!((unneeded_reg[t]>>i_regmap[hr])&1))
              return 0;
          }
        }
        else // Same register but is it dirty?
        if(i_regmap[hr]>=0)
        {
          if(!((regs[t].dirty>>hr)&1))
          {
            if((i_dirty>>hr)&1)
            {
              if(!((unneeded_reg[t]>>i_regmap[hr])&1))
              {
                return 0;
              }
            }
          }
        }
      }
    }
    // Delay slots require additional processing, so do not match
    if(is_ds[t]) return 0;
  }
  else
  {
    int hr;
    for(hr=0;hr<HOST_REGS;hr++)
    {
      if(hr!=EXCLUDE_REG)
      {
        if(i_regmap[hr]>=0)
        {
          if(hr!=HOST_CCREG||i_regmap[hr]!=CCREG)
          {
            if((i_dirty>>hr)&1)
            {
              return 0;
            }
          }
        }
      }
    }
  }
  return 1;
}

// Used when a branch jumps into the delay slot of another branch. i is the
// jumping branch and t the slot instruction; every case assembles t (Assault
// Suit Leynos 2's "may the mech move" test returns its answer in the T bit
// through a CLRT reached this way).
void ds_assemble_entry(int i)
{
  int t=(ba[i]-start)>>1;
  if(!instr_addr[t]) instr_addr[t]=(pointer)out;
  assem_debug("Assemble delay slot at %x\n",ba[i]);
  assem_debug("<->\n");
  if(regs[t].regmap_entry[HOST_CCREG]==CCREG&&regs[t].regmap[HOST_CCREG]!=CCREG)
    wb_register(CCREG,regs[t].regmap_entry,regs[t].wasdirty);
  load_regs(regs[t].regmap_entry,regs[t].regmap,rs1[t],rs2[t],rs3[t]);
  // As the main loop loads them: SR for an instruction that writes T (T goes
  // into SR's register, which held anything when SR was not live here), and
  // the memory map for TAS.B and the other read-modify-writes too
  if(rt1[t]==TBIT||rt2[t]==TBIT) load_regs(regs[t].regmap_entry,regs[t].regmap,SR,SR,SR);
  address_generation(t,&regs[t],regs[t].regmap_entry);
  if(itype[t]==LOAD||itype[t]==STORE||itype[t]==RMW)
    load_regs(regs[t].regmap_entry,regs[t].regmap,MMREG,MMREG,MMREG);
  is_delayslot=0;
  switch(itype[t]) {
    case ALU:
      alu_assemble(t,&regs[t]);break;
    case IMM8:
      imm8_assemble(t,&regs[t]);break;
    case SHIFTIMM:
      shiftimm_assemble(t,&regs[t]);break;
    case LOAD:
      load_assemble(t,&regs[t]);break;
    case STORE:
      store_assemble(t,&regs[t]);break;
    case RMW:
      rmw_assemble(t,&regs[t]);break;
    case PCREL:
      pcrel_assemble(t,&regs[t]);break;
    case MULTDIV:
      multdiv_assemble(t,&regs[t]);break;
    case MOV:
      mov_assemble(t,&regs[t]);break;
    case EXT:
      ext_assemble(t,&regs[t]);break;
    case FLAGS:
      flags_assemble(t,&regs[t]);break;
    case COMPLEX:
      complex_assemble(t,&regs[t]);break;
    case SYSTEM:
    case SYSCALL:
    case UJUMP:
    case RJUMP:
    case CJUMP:
    case SJUMP:
      printf("Jump in the delay slot.  This is probably a bug.\n");
  }
  store_regs_bt(regs[t].regmap,regs[t].dirty,ba[i]+2);
  load_regs_bt(regs[t].regmap,regs[t].dirty,ba[i]+2);
  // The instruction after the slot is another block's when it is this
  // block's last or a PC-relative one (internal_branch): the registers
  // are written back above and the jump is linked as an external one
  if(internal_branch(ba[i]+2))
    assem_debug("branch: internal\n");
  else
    assem_debug("branch: external\n");
  add_to_linker((pointer)out,ba[i]+2,internal_branch(ba[i]+2));
  emit_jmp(0);
}

/* Fighters Megamix: at subroutine calls and returns (BSR, BSRF, JSR, RTS) a CPU
   gives up its slice only when it is more than YAB_CALLCAP cycles over budget, so slices end at
   loop branches instead. FM's slave was paused between reading a command-list slot and storing
   its read position (a JSR/RTS pair) while the master rebuilt the list; it resumed with stale
   data and called address 0. */
static int is_call_or_return(int i)
{
  u16 op = source[i];
  return op == 0x000B                 /* RTS */
      || (op & 0xF0FF) == 0x400B      /* JSR @Rm */
      || (op & 0xF0FF) == 0x0003      /* BSRF Rm */
      || (op & 0xF000) == 0xB000;     /* BSR disp */
}

void do_cc(int i,signed char i_regmap[],int *adj,int addr,int taken,int invert)
{
  int count;
  pointer jaddr;
  pointer idle=0;
  if(itype[i]==RJUMP)
  {
    *adj=0;
  }
  if(internal_branch(ba[i]))
  {
    int t=(ba[i]-start)>>1;
    if(is_ds[t]) *adj=ccadj[t+1]-cycles[t]; // Branch into delay slot adds an extra cycle
    else *adj=ccadj[t];
  }
  else
  {
    *adj=0;
  }
  if(itype[i]==CJUMP) *adj-=2+cycles[i]; // Two extra cycles for taken BT/BF
  if(itype[i]==SJUMP) *adj-=1+cycles[i]+cycles[i+1]; // One extra cycle for taken BT/BF with delay slot
  count=ccadj[i]+((taken==NODS)?0:cycles[i]+cycles[i+1]);
  if(taken==TAKEN && i==(ba[i]-start)>>1 && source[i+1]==0) {
    // Idle loop
    idle=(pointer)out;
    emit_andimm(HOST_CCREG,3,HOST_CCREG);
    jaddr=(pointer)out;
    emit_jmp(0);
  }
  else if(is_call_or_return(i)) {
    if(*adj==0||invert) {
      emit_addimm(HOST_CCREG,CLOCK_DIVIDER*count,HOST_CCREG);
      emit_cmpimm(HOST_CCREG,CLOCK_DIVIDER*diag20_callcap()); /* PERFDIAG diag20 */
    } else
      emit_cmpimm(HOST_CCREG,CLOCK_DIVIDER*(diag20_callcap()-count)); /* PERFDIAG diag20 */
    jaddr=(pointer)out;
    emit_jge(0);
  }
  else if(*adj==0||invert) {
    emit_addimm_and_set_flags(CLOCK_DIVIDER*count,HOST_CCREG);
    jaddr=(pointer)out;
    emit_jns(0);
  }
  else
  {
    emit_cmpimm(HOST_CCREG,-CLOCK_DIVIDER*count);
    jaddr=(pointer)out;
    emit_jns(0);
  }
  add_stub(CC_STUB,jaddr,idle?idle:(pointer)out,(*adj==0||invert||idle)?0:count,i,addr,taken,0);
}

// The slice ends: to the frame loop, which comes back here when this CPU
// runs again. Everything in host registers but the cycle count is lost.
static void emit_slice_end(void); /* PERFDIAG diag20: fwd for fallthrough check */
/* PERFDIAG diag20: cc check at a block fallthrough end. Fallthrough ends
   (page limit / MAXBLOCK / DATA) previously jumped straight into the next
   block with no cycle check, so a chain of straight-line blocks could run
   arbitrarily far past the slice budget (master lead unbounded). Registers
   are already written back (store_regs_bt) and cc is in HOST_CCREG at both
   call sites; r0 is free for the PC store, as in do_ccstub. Resume lands
   on the linker jump after the check. */
static void diag20_fallthrough_cc_check(int next_pc)
{
  pointer skip;
  emit_cmpimm(HOST_CCREG,0);
  skip=(pointer)out;
  emit_jl(0);
  emit_movimm(next_pc,0);
  emit_writeword(0,slave?(pointer)&slave_pc:(pointer)&master_pc);
  emit_slice_end();
  set_jump_target(skip,(pointer)out);
}
static void emit_slice_end(void)
{
  if(slave) {
    emit_load_return_address(SLAVERA_REG);
    emit_jmp(SLICE_EXIT_SLAVE);
  }
  else {
    emit_call(SLICE_EXIT_MASTER);
  }
#ifdef DRC_64
  if(drc_junk&2) emit_junk(0x17FF,1);
#endif
}

void do_ccstub(int n)
{
  int i;
  int target=-1; // the host register a register jump's address is in
#ifdef DRC_64
  int every=0; // YAB_DRC_STUBS: 1 the check was "cycle count >= 0", 2 ">= YAB_CALLCAP"
  int limit=0; // the cycle count that ends the slice
  int again=0; // this stub goes back to before its check
  pointer passed=(pointer)dynarec_local+DL_STUBPASS+4*slave;
#endif
  literal_pool(256);
  assem_debug("do_ccstub %x\n",start+stubs[n][4]*2);
  i=stubs[n][4];
#ifdef DRC_64
  if(drc_stubs) {
    // The check's conditional branch becomes a plain one; the test is made
    // again below, around the slice's end
    every=cc_check_kind(stubs[n][1]);
    if(every) cc_check_always(stubs[n][1]);
    if(every==2) limit=CLOCK_DIVIDER*diag20_callcap(); /* PERFDIAG diag20 */
    again=every&&stubs[n][6]==NODS&&(bt[i]||i==0);
  }
#endif
  set_jump_target(stubs[n][1],(pointer)out);
#ifdef DRC_64
  if(again) {
    // Back from this stub the check runs again and would come here for
    // ever: the second time (the stub left a mark) the check is made here
    pointer first;
    emit_readword(passed,HOST_TEMPREG);
    emit_test(HOST_TEMPREG,HOST_TEMPREG);
    first=(pointer)out;
    emit_jeq(0);
    emit_zeroreg(HOST_TEMPREG);
    emit_writeword(HOST_TEMPREG,passed);
    emit_cmpimm(HOST_CCREG,limit-CLOCK_DIVIDER*(int)stubs[n][3]);
    emit_jl(stubs[n][2]);
    set_jump_target(first,(pointer)out);
  }
#endif
  if(stubs[n][6]==NODS) {
    if(itype[i+1]==LOAD&&rs1[i+1]==rt1[i+1]&&addrmode[i+1]!=DUALIND&&addrmode[i+1]!=GBRIND) {
      int hr=get_reg(regs[i].regmap,rs1[i+1]);
      if(hr>=0&&((regs[i].wasdoingcp>>hr)&1))
      {
        emit_movimm(cpmap[i][hr],hr);
      }
    }
    wb_dirtys(regs[i].regmap_entry,regs[i].dirty);
  }
  else if(stubs[n][6]!=TAKEN) {
    wb_dirtys(branch_regs[i].regmap,branch_regs[i].dirty);
  }
  else {
    if(internal_branch(ba[i]))
      wb_needed_dirtys(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);
  }
  if(stubs[n][5]!=-1)
  {
    // Save PC as return address
    emit_movimm(stubs[n][5],0);
    emit_writeword(0,slave?(pointer)&slave_pc:(pointer)&master_pc);
  }
  else
  {
    // Return address is branch target
    if(itype[i]==RJUMP)
    {
      int r=get_reg(branch_regs[i].regmap,rs1[i]);
      if(rs1[i]==rt1[i+1]||rs1[i]==rt2[i+1]) {
        r=get_reg(branch_regs[i].regmap,RTEMP);
      }
      else if(opcode[i]==0&&opcode2[i]==3) {  // BSRF/BRAF
        r=get_reg(branch_regs[i].regmap,RTEMP);
      }
      else if(opcode[i]==0&&opcode2[i]==11&&opcode3[i]==2) {  // RTE
        r=get_reg(branch_regs[i].regmap,RTEMP);
      }
      emit_writeword(r,slave?(pointer)&slave_pc:(pointer)&master_pc);
      target=r;
    }
    else drc_fatal("unknown branch type in do_ccstub");
  }
  // Update cycle count
  if(stubs[n][6]==NODS) assert(regs[i].regmap[HOST_CCREG]==CCREG||regs[i].regmap[HOST_CCREG]==-1);
  else assert(branch_regs[i].regmap[HOST_CCREG]==CCREG||branch_regs[i].regmap[HOST_CCREG]==-1);
  if(stubs[n][3]) emit_addimm(HOST_CCREG,CLOCK_DIVIDER*stubs[n][3],HOST_CCREG);
#ifdef DRC_64
  if(every) {
    // With cycles left the stub goes on at once; past the limit the slice ends
    pointer ended,skip=0;
    emit_cmpimm(HOST_CCREG,limit);
    ended=(pointer)out;
    emit_jge(0);
    if(again) {
      emit_movimm(1,HOST_TEMPREG);
      emit_writeword(HOST_TEMPREG,passed);
    }
    skip=(pointer)out;
    emit_jmp(0);
    set_jump_target(ended,(pointer)out);
    if(slave) {
      emit_load_return_address(SLAVERA_REG);
      emit_jmp(SLICE_EXIT_SLAVE);
    }
    else {
      emit_call(SLICE_EXIT_MASTER);
    }
    if(skip) set_jump_target(skip,(pointer)out);
    if(drc_junk&2) emit_junk(0x17FF,1);
  }
  else
#endif
  emit_slice_end();
  if(stubs[n][3]&&stubs[n][6]!=NODS) emit_addimm(HOST_CCREG,-CLOCK_DIVIDER*stubs[n][3],HOST_CCREG);
  if(stubs[n][6]==TAKEN) {
    if(internal_branch(ba[i]))
      load_needed_regs(branch_regs[i].regmap,regs[(ba[i]-start)>>1].regmap_entry);
    else if(itype[i]==RJUMP&&target>=0) {
      // The address comes back in the register it was saved from, the one
      // the jump after this stub reads (not RTEMP's, which an earlier BRAF,
      // BSRF or RTE of the block can leave mapped). A jump to a constant
      // address needs no register.
      emit_readword(slave?(pointer)&slave_pc:(pointer)&master_pc,target);
    }
  }else if(stubs[n][6]==NOTTAKEN) {
    if(i<slen-2) load_needed_regs(branch_regs[i].regmap,regmap_pre[i+2]);
    else load_all_regs(branch_regs[i].regmap);
  }else{
    if(stubs[n][6]==NODS) {
      if(bt[i]||i==0) ccstub_return[i]=(pointer)out;
      else {
        if(stubs[n][3]) emit_addimm(HOST_CCREG,-CLOCK_DIVIDER*stubs[n][3],HOST_CCREG);
        load_all_regs(regs[i].regmap);
        load_consts(regmap_pre[i],regs[i].regmap,i);
        if(itype[i+1]==LOAD&&rs1[i+1]==rt1[i+1]&&addrmode[i+1]!=DUALIND&&addrmode[i+1]!=GBRIND) {
          int hr=get_reg(regs[i].regmap,rs1[i+1]);
          if(hr>=0&&((regs[i].wasdoingcp>>hr)&1))
          {
            #ifdef HOST_IMM_ADDR32
            if(!can_direct_read(cpmap[i][hr]+imm[i+1]))
            #endif
            {
              pointer value=cpmap[i][hr]+imm[i+1];
              if(can_direct_read(value)) value=map_address(value);
              if((opcode2[i+1]&3)==0) value^=1; // byteswap for little-endian
              emit_movimm_ptr(value,hr);
            }
          }
        }
        ccstub_return[i]=0;
      }
    }
    else load_all_regs(branch_regs[i].regmap);
  }
  emit_jmp(stubs[n][2]); // return address
}

void add_to_linker(pointer addr,int target,int ext)
{
  link_addr[linkcount][0]=addr;
  link_addr[linkcount][1]=target|slave;
  link_addr[linkcount][2]=ext;  
  linkcount++;
}

// Conditional branch to a block the linker fills in (taken if not equal /
// equal). AArch64's conditional branches reach 1 MB, less than the code
// buffer, so there a branch out of the block skips over an unconditional one.
static void emit_linked_jcc(int ne,int target,int internal)
{
#ifdef __aarch64__
  if(!internal) {
    pointer skip=(pointer)out;
    if(ne) emit_jeq(0); else emit_jne(0);
    add_to_linker((pointer)out,target,internal);
    emit_jmp(0);
    set_jump_target(skip,(pointer)out);
    return;
  }
#endif
  add_to_linker((pointer)out,target,internal);
  if(ne) emit_jne(0); else emit_jeq(0);
}
#define emit_linked_jne(target,internal) emit_linked_jcc(1,target,internal)
#define emit_linked_jeq(target,internal) emit_linked_jcc(0,target,internal)

void ujump_assemble(int i,struct regstat *i_regs)
{
  u64 bc_unneeded;
  int cc,adj;
  if(i==(ba[i]-start)>>1) assem_debug("idle loop\n");
  #ifdef REG_PREFETCH
  int temp=get_reg(branch_regs[i].regmap,PTEMP);
  if(rt1[i]==PR&&temp>=0) 
  {
    int return_address=start+i*2+4;
    if(get_reg(branch_regs[i].regmap,PR)>0) 
    if(i_regmap[temp]==PTEMP) emit_movimm((int)hash_table[((return_address>>16)^return_address)&0xFFFF],temp);
  }
  #endif
  if(rt1[i]==PR) {
    // BSR: as for JSR in rjump_assemble, the slot sees the new PR
    if(rt1[i+1]==PR||rt2[i+1]==PR||rs1[i+1]==PR||rs2[i+1]==PR||rs3[i+1]==PR) {
      int rt;
      unsigned int return_address;
      rt=get_reg(regs[i].regmap,PR);
      return_address=start+i*2+4;
      assert(rt>=0);
      if(rt>=0) {
        #ifdef REG_PREFETCH
        if(temp>=0) 
        {
          if(i_regmap[temp]!=PTEMP) emit_movimm((int)hash_table[((return_address>>16)^return_address)&0xFFFF],temp);
        }
        #endif
        emit_movimm(return_address,rt); // PC into link register
      }
    }
  }
  // The slot's address after PR is set: a load into PR from a constant
  // address (LDS.L @Rm+,PR) keeps the address in PR's register
  address_generation(i+1,i_regs,regs[i].regmap_entry);
  ds_assemble(i+1,i_regs);
  bc_unneeded=regs[i].u;
  bc_unneeded|=regbit(rt1[i]);
  wb_invalidate_moved(regs[i].regmap,branch_regs[i].regmap,regs[i].dirty,branch_regs[i].dirty,
                bc_unneeded);
  load_regs_moved(regs[i].regmap,branch_regs[i].regmap,CCREG,CCREG,CCREG);
  if(rt1[i]==PR) {
    int rt;
    unsigned int return_address;
    rt=get_reg(branch_regs[i].regmap,PR);
    assem_debug("branch(%d): eax=%d ecx=%d edx=%d ebx=%d ebp=%d esi=%d edi=%d\n",i,branch_regs[i].regmap[0],branch_regs[i].regmap[1],branch_regs[i].regmap[2],branch_regs[i].regmap[3],branch_regs[i].regmap[5],branch_regs[i].regmap[6],branch_regs[i].regmap[7]);
    return_address=start+i*2+4;
    if(rt>=0&&rt1[i+1]!=PR&&rt2[i+1]!=PR) {
      #ifdef USE_MINI_HT
      if(internal_branch(return_address)) {
        int temp=rt+1;
        if(temp==EXCLUDE_REG||temp>=HOST_REGS||
           branch_regs[i].regmap[temp]>=0)
        {
          temp=get_reg(branch_regs[i].regmap,-1);
        }
        #ifdef HOST_TEMPREG
        if(temp<0) temp=HOST_TEMPREG;
        #endif
        if(temp>=0) do_miniht_insert(return_address,rt,temp);
        else emit_movimm(return_address,rt);
      }
      else
      #endif
      {
        #ifdef REG_PREFETCH
        if(temp>=0) 
        {
          if(i_regmap[temp]!=PTEMP) emit_movimm((int)hash_table[((return_address>>16)^return_address)&0xFFFF],temp);
        }
        #endif
        emit_movimm(return_address,rt); // PC into link register
        #ifdef IMM_PREFETCH
        emit_prefetch(hash_table[((return_address>>16)^return_address)&0xFFFF]);
        #endif
      }
    }
  }
  cc=get_reg(branch_regs[i].regmap,CCREG);
  assert(cc==HOST_CCREG);
  store_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);
  #ifdef REG_PREFETCH
  if(rt1[i]==PR&&temp>=0) emit_prefetchreg(temp);
  #endif
  do_cc(i,branch_regs[i].regmap,&adj,ba[i],TAKEN,0);
  if(adj) emit_addimm(cc,CLOCK_DIVIDER*(ccadj[i]+cycles[i]+cycles[i+1]-adj),cc);
  load_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);
  if(internal_branch(ba[i]))
    assem_debug("branch: internal\n");
  else
    assem_debug("branch: external\n");
  if(internal_branch(ba[i])&&is_ds[(ba[i]-start)>>1]) {
    ds_assemble_entry(i);
  }
  else {
    add_to_linker((pointer)out,ba[i],internal_branch(ba[i]));
    emit_jmp(0);
  }
}

void rjump_assemble(int i,struct regstat *i_regs)
{
  signed char *i_regmap=i_regs->regmap;
  int temp;
  int target_saved=0;
  int pc_in_temp=0; // BRAF/BSRF: PC+4 is in RTEMP's register from before the slot
  int rs,cc,adj,rh,ht;
  u64 bc_unneeded;
  int rte=(opcode[i]==0&&opcode2[i]==11&&opcode3[i]==2);
  rs=get_reg(branch_regs[i].regmap,rs1[i]);
  assert(rs>=0);
  if(rte) {
    // RTE pops PC and SR before its delay slot runs (SH-1/SH-2 software
    // manual, RTE: the two reads, then Delay_Slot): the slot sees the new SR
    // and stack pointer, and what it writes to them stays. The pop is a call
    // (DynarecMasterRtePop), which works on the registers in memory and
    // leaves PC in master_pc until the jump below. The stack pointer goes to
    // memory for it; it and SR are read back where the slot has them.
    u32 reglist=0;
    int hr;
    for(hr=0;hr<HOST_REGS;hr++) {
      if(hr==EXCLUDE_REG||i_regmap[hr]<0) continue;
      reglist|=1<<hr;
      if(i_regmap[hr]==15) emit_storereg(15,hr);
    }
    save_regs(reglist);
    emit_call(slave?(pointer)DynarecSlaveRtePop:(pointer)DynarecMasterRtePop);
    restore_regs(reglist);
    for(hr=0;hr<HOST_REGS;hr++)
      if(hr!=EXCLUDE_REG&&(i_regmap[hr]==15||i_regmap[hr]==SR)) emit_loadreg(i_regmap[hr],hr);
  }
  if(!((i_regs->wasdoingcp>>rs)&1)) {
    if(opcode[i]==0&&opcode2[i]==3) {
      // PC-relative branch, put PC in a temporary register
      temp=get_reg(branch_regs[i].regmap,RTEMP);
      assert(temp>=0);
      if(regs[i].regmap[temp]==RTEMP) {
        emit_movimm(start+i*2+4,temp);
        pc_in_temp=1;
      }
    }
    if(!rte&&(rs1[i]==rt1[i+1]||rs1[i]==rt2[i+1])) {
      // Delay slot abuse, make a copy of the branch address register
      temp=get_reg(branch_regs[i].regmap,RTEMP);
      assert(temp>=0);
      assert(regs[i].regmap[temp]==RTEMP);
      if(opcode[i]==0&&opcode2[i]==3) 
        emit_add(rs,temp,temp);
      else
        emit_mov(rs,temp);
      rs=temp;
      // A COMPLEX slot calls a function, which can overwrite the copy:
      // keep it in memory meanwhile
      if(itype[i+1]==COMPLEX) {
        emit_writeword(temp,slave?(pointer)&slave_pc:(pointer)&master_pc);
        target_saved=1;
      }
    }
  }
  if(itype[i+1]==PCREL&&ba[i]==(u32)-1&&!rte) {
    // A PC-relative slot addresses from the jump's target (pcrel_pc):
    // pcrel_assemble finds it in master_pc (RTE's is there since its pop)
    int s=get_reg(i_regmap,rs1[i]);
#ifdef HOST_TEMPREG
    const int tmp=HOST_TEMPREG;
#else
    const int tmp=EAX; // 32-bit x86 has no spare register: EAX is kept on the stack meanwhile
    emit_pushreg(EAX);
#endif
    if(s>=0&&((i_regs->wasdoingcp>>s)&1)) emit_movimm(cpmap[i][s],tmp); // a constant not in its register yet
    else if(s>=0) emit_mov(s,tmp);
    else emit_loadreg(rs1[i],tmp);
    if(opcode[i]==0&&opcode2[i]==3) emit_addimm(tmp,start+i*2+4,tmp); // BRAF, BSRF
    emit_writeword(tmp,slave?(pointer)&slave_pc:(pointer)&master_pc);
#ifndef HOST_TEMPREG
    emit_popreg(EAX);
#endif
  }
  #ifdef REG_PREFETCH
  if(rt1[i]==PR) 
  {
    if((temp=get_reg(branch_regs[i].regmap,PTEMP))>=0) {
      int return_address=start+i*2+4;
      if(i_regmap[temp]==PTEMP) emit_movimm((int)hash_table[((return_address>>16)^return_address)&0xFFFF],temp);
    }
  }
  #endif
  #ifdef USE_MINI_HT
  if(rs1[i]==PR) {
    int rh=get_reg(regs[i].regmap,RHASH);
    if(rh>=0) do_preload_rhash(rh);
  }
  #endif
  if(rt1[i]==PR) {
    // The delay slot sees the new PR (JSR/BSRF set PR first, as the
    // interpreter does): set it before the slot when the slot reads or
    // writes PR (Sonic Jam: "jsr @Rm; sts.l pr,@-r15")
    if(rt1[i+1]==PR||rt2[i+1]==PR||rs1[i+1]==PR||rs2[i+1]==PR||rs3[i+1]==PR) {
      int rt,return_address;
      rt=get_reg(regs[i].regmap,rt1[i]);
      assert(rt>=0);
      if(rt>=0) {
        return_address=start+i*2+4;
        #ifdef REG_PREFETCH
        if(temp>=0) 
        {
          if(i_regmap[temp]!=PTEMP) emit_movimm((int)hash_table[((return_address>>16)^return_address)&0xFFFF],temp);
        }
        #endif
        emit_movimm(return_address,rt); // PC into link register
      }
    }
  }
  // The slot's address after PR is set, as in ujump_assemble
  address_generation(i+1,i_regs,regs[i].regmap_entry);
  ds_assemble(i+1,i_regs);
  bc_unneeded=regs[i].u;
  bc_unneeded|=regbit(rt1[i]);
  bc_unneeded&=~(1LL<<rs1[i]);
  // RTE's SR is the popped one with what the slot did to it
  if(rte) bc_unneeded&=~(1LL<<SR);
  wb_invalidate_moved(regs[i].regmap,branch_regs[i].regmap,regs[i].dirty,branch_regs[i].dirty,
                bc_unneeded);
  load_regs_moved(regs[i].regmap,branch_regs[i].regmap,rs1[i],rte?SR:CCREG,CCREG);
  if(target_saved) emit_readword(slave?(pointer)&slave_pc:(pointer)&master_pc,rs);
  if(rt1[i]==PR) {
    int rt,return_address;
    rt=get_reg(branch_regs[i].regmap,rt1[i]);
    assem_debug("branch(%d): eax=%d ecx=%d edx=%d ebx=%d ebp=%d esi=%d edi=%d\n",i,branch_regs[i].regmap[0],branch_regs[i].regmap[1],branch_regs[i].regmap[2],branch_regs[i].regmap[3],branch_regs[i].regmap[5],branch_regs[i].regmap[6],branch_regs[i].regmap[7]);
    if(rt>=0&&rt1[i+1]!=PR&&rt2[i+1]!=PR) {
      return_address=start+i*2+4;
      #ifdef REG_PREFETCH
      if(temp>=0) 
      {
        if(i_regmap[temp]!=PTEMP) emit_movimm((int)hash_table[((return_address>>16)^return_address)&0xFFFF],temp);
      }
      #endif
      emit_movimm(return_address,rt); // PC into link register
      #ifdef IMM_PREFETCH
      emit_prefetch(hash_table[((return_address>>16)^return_address)&0xFFFF]);
      #endif
    }
  }
  cc=get_reg(branch_regs[i].regmap,CCREG);
  assert(cc==HOST_CCREG);
  #ifdef USE_MINI_HT
  rh=get_reg(branch_regs[i].regmap,RHASH);
  ht=get_reg(branch_regs[i].regmap,RHTBL);
  if(rs1[i]==PR) {
    if(regs[i].regmap[rh]!=RHASH) do_preload_rhash(rh);
    do_preload_rhtbl(ht);
    do_rhash(rs,rh);
  }
  #endif
  if(rte) {
    // Return From Exception: PC and SR were popped before the slot
    temp=get_reg(branch_regs[i].regmap,RTEMP);
    assert(temp>=0);
    emit_readword(slave?(pointer)&slave_pc:(pointer)&master_pc,temp);
    store_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,-1);
    // Take a pending interrupt the handler masked now (as the interpreter does)
    if(temp!=0) emit_mov(temp,0);
    emit_call(slave?(pointer)DynarecSlaveRteInterrupts:(pointer)DynarecMasterRteInterrupts);
    if(temp!=0) emit_mov(0,temp);
    emit_addimm_and_set_flags(CLOCK_DIVIDER*(ccadj[i]+cycles[i]+cycles[i+1]),HOST_CCREG);
    add_stub(CC_STUB,(pointer)out,jump_vaddr_reg[slave][temp],0,i,-1,TAKEN,0);
    emit_jns(0);
    emit_jmp(jump_vaddr_reg[slave][temp]);
  }
  else {
    if((((i_regs->wasdoingcp>>rs)&1)&&regs[i].regmap[rs]==branch_regs[i].regmap[rs])
       ||((i_regs->isconst>>rs1[i])&1)) {
      // Do constant propagation, branch to fixed address
      u32 constaddr;
      if(((i_regs->wasdoingcp>>rs)&1)&&regs[i].regmap[rs]==branch_regs[i].regmap[rs])
        constaddr=cpmap[i][rs];
      else
        constaddr=i_regs->constmap[rs1[i]];
      if(opcode[i]==0&&opcode2[i]==3) {
        // PC-relative branch, add PC+4
        constaddr+=start+i*2+4;
      }
      assert(ba[i]==constaddr);
      store_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);
      do_cc(i,branch_regs[i].regmap,&adj,constaddr,TAKEN,0);
      if(adj) emit_addimm(cc,CLOCK_DIVIDER*(ccadj[i]+cycles[i]+cycles[i+1]-adj),cc);
      load_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);

      if(internal_branch(constaddr)) assert(bt[(constaddr-start)>>1]);
      if(internal_branch(constaddr)&&bt[(constaddr-start)>>1]) {
        assem_debug("branch: internal (constant address)\n");
        if(is_ds[(constaddr-start)>>1]) {
          ds_assemble_entry(i);
        }
        else {
          add_to_linker((pointer)out,constaddr,1/*internal_branch*/);
          emit_jmp(0);
        }
      }
      else
      {
        assem_debug("branch: external (constant address)\n");
        add_to_linker((pointer)out,constaddr,0/*internal_branch*/);
        emit_jmp(0);
      }
    }
    else {
      ba[i]=-1;
      store_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,-1);
      #ifdef REG_PREFETCH
      if(rt1[i]==PR&&temp>=0) emit_prefetchreg(temp);
      #endif
      #ifdef USE_MINI_HT
      if(rs1[i]==PR) {
        do_miniht_load(ht,rh);
      }
      #endif
      if(rs1[i]!=rt1[i+1]&&rs1[i]!=rt2[i+1]) {
        if(opcode[i]==0&&opcode2[i]==3) {
          // PC-relative branch, add offset to PC
          temp=get_reg(branch_regs[i].regmap,RTEMP);
          if(!pc_in_temp) {
            // Load PC if necessary: the slot had the register, or Rn held a constant (no load
            // before the slot) that is not in its register after it
            emit_movimm(start+i*2+4,temp);
          }
          emit_add(rs,temp,temp);
          rs=temp;
        }
      }
      if(is_call_or_return(i)) {
        emit_addimm(HOST_CCREG,CLOCK_DIVIDER*(ccadj[i]+cycles[i]+cycles[i+1]),HOST_CCREG);
        emit_cmpimm(HOST_CCREG,CLOCK_DIVIDER*diag20_callcap()); /* PERFDIAG diag20 */
        add_stub(CC_STUB,(pointer)out,jump_vaddr_reg[slave][rs],0,i,-1,TAKEN,0);
        emit_jge(0);
      } else
      {
      emit_addimm_and_set_flags(CLOCK_DIVIDER*(ccadj[i]+cycles[i]+cycles[i+1]),HOST_CCREG);
      add_stub(CC_STUB,(pointer)out,jump_vaddr_reg[slave][rs],0,i,-1,TAKEN,0);
      emit_jns(0);
      }
      #ifdef USE_MINI_HT
      if(rs1[i]==PR) {
        do_miniht_jump(rs,rh,ht);
      }
      else
      #endif
      {
        emit_jmp(jump_vaddr_reg[slave][rs]);
      }
    }
  }
  #ifdef CORTEX_A8_BRANCH_PREDICTION_HACK
  if(rt1[i]!=PR&&i<slen-2&&(((u32)(pointer)out)&7)) emit_mov(13,13);
  #endif
}

// Polling loop detection. The conditional branch at i is the back edge of
// a short loop inside this block which only loads from memory and computes
// registers from values the loop itself does not change (e.g.
// "mov.b @r1,r0; tst #0x80,r0; bt loop"). Every iteration then does the
// same thing until memory is changed by the other CPU, DMA or an interrupt
// handler, all of which happen between time slices, so the rest of the
// slice can be skipped when the branch is taken. This is the check the
// interpreter does in sh2idle.c.
//
// Returns 1 for such a loop, or 2 if the loop also calls a subroutine
// through "jsr @Rn" (SGL's frame wait calls a user hook that is normally an
// empty function). Whether the callee is empty can only be checked at run
// time: idle_call_desc/idle_call_addr then describe how to find the call
// target, for idle_call_is_empty().
#define IDLE_CALL_REG    0 // target = Rn, which the loop does not change
#define IDLE_CALL_GBR    1 // target = mov.l @(disp,GBR),Rn
#define IDLE_CALL_REGIND 2 // target = mov.l @(disp,Rm),Rn, Rm unchanged
#define IDLE_CALL_ABS    3 // target = mov.l @(disp,PC),Rn (constant address)
static u32 idle_call_desc,idle_call_addr;
static u32 idle_cnt_desc,idle_cnt_iter;

int diag30_idle_skip_off; /* PERFDIAG diag30: menu toggle (glue setter); YAB_DYNAREC_IDLE=0 also sets it at init */

static int idle_loop(int i)
{
  int t,j,k,last,call=-1,via=0;
  u64 all=0,written=0;
  if(diag30_idle_skip_off) return 0; /* PERFDIAG diag30 */
  if(itype[i]!=CJUMP&&itype[i]!=SJUMP) return 0;
  if(ba[i]>start+i*2&&ba[i]-start<0x400) {
    // "top: ... bf skip; <rare work>; skip: bra top; nop": the branch goes
    // forward to an unconditional branch back to the loop start (Panzer
    // Dragoon's slave waiting for the master's FRT input capture). The BRA
    // is often compiled as a block of its own, so it is read from the
    // source. The yield resumes at the BRA, which goes back to the top.
    u16 op=source[(ba[i]-start)>>1];
    u32 top=ba[i]+4+((s32)((u32)op<<20)>>19);
    if((op&0xF000)!=0xA000) return 0; // BRA
    if(source[((ba[i]-start)>>1)+1]!=0x0009) return 0; // NOP in the delay slot
    if(top<start||top>start+i*2) return 0;
    t=(top-start)>>1;
    via=1;
  }
  else {
    if(!internal_branch(ba[i])) return 0;
    t=(ba[i]-start)>>1;
    if(t>i) return 0;
  }
  if(i-t>8||is_ds[t]) return 0;
  last=itype[i]==SJUMP?i+1:i; // include the delay slot
  for(j=t;j<=last;j++) {
    if(j!=i) {
      switch(itype[j]) {
        case NOP: case LOAD: case PCREL: case MOV: case ALU:
        case IMM8: case SHIFTIMM: case EXT: case FLAGS:
          break;
        case RJUMP:
          // JSR @Rn only, once, not in a delay slot
          if(opcode[j]!=4||opcode2[j]!=11||opcode3[j]!=0) return 0;
          if(call>=0||j+1>=i) return 0;
          call=j;
          break;
        default: // stores, branches, calls, system
          return 0;
      }
      if(itype[j]==LOAD&&(addrmode[j]==POSTINC||addrmode[j]==PREDEC)) return 0;
    }
    if(rt1[j]>=0) all|=1LL<<rt1[j];
    if(rt2[j]>=0) all|=1LL<<rt2[j];
  }
  if(all&(1LL<<SR)) return 0;
  // A register the loop writes must be written before it is read in each
  // iteration, otherwise its value carries over between iterations; except
  // one counter, ADD #imm,Rn with Rn used by nothing else in the loop (the
  // slave's FTCSR poll in NiGHTS counts its passes as a load meter): the
  // yield then steps it by the passes the skipped time would have run.
  {
    int cnt=-1;
    for(j=t;j<=last;j++)
      if(j!=i&&(source[j]&0xF000)==0x7000) {
        int r=(source[j]>>8)&15,used=0;
        for(k=t;k<=last;k++)
          if(k!=j&&(rs1[k]==r||rs2[k]==r||rs3[k]==r||rt1[k]==r||rt2[k]==r)) used=1;
        if(!used&&cnt<0) cnt=j;
      }
    if(cnt>=0) {
      written|=1LL<<rt1[cnt];  // as if written first
      idle_cnt_desc=((source[cnt]>>8)&15)|(slave<<8)|((source[cnt]&0xFF)<<16);
    }
    else idle_cnt_desc=0xFFFFFFFF;
  }
  for(j=t;j<=last;j++) {
    signed char s[3];
    s[0]=rs1[j];s[1]=rs2[j];s[2]=rs3[j];
    for(k=0;k<3;k++) {
      int r=s[k];
      if(r<0||r==CCREG) continue;
      if(r==SR) r=TBIT;
      if(((all>>r)&1)&&!((written>>r)&1)) return 0;
    }
    if(rt1[j]>=0) written|=1LL<<rt1[j];
    if(rt2[j]>=0) written|=1LL<<rt2[j];
  }
  if(call>=0) {
    // Find how the call target is computed
    int n=rs1[call],w=-1;
    u16 op;
    for(j=t;j<call;j++) if(rt1[j]==n||rt2[j]==n) w=j;
    if(w<0) {
      if((all>>n)&1) return 0;
      idle_call_desc=IDLE_CALL_REG|(n<<8);
      idle_call_addr=0;
    }
    else {
      op=source[w];
      if((op&0xFF00)==0xC600) { // MOV.L @(disp,GBR),R0
        idle_call_desc=IDLE_CALL_GBR;
        idle_call_addr=(op&0xFF)*4;
      }
      else if((op&0xF000)==0x5000) { // MOV.L @(disp,Rm),Rn
        int m=(op>>4)&15;
        if((all>>m)&1) return 0;
        idle_call_desc=IDLE_CALL_REGIND|(m<<8);
        idle_call_addr=(op&15)*4;
      }
      else if((op&0xF00F)==0x6002) { // MOV.L @Rm,Rn
        int m=(op>>4)&15;
        if((all>>m)&1) return 0;
        idle_call_desc=IDLE_CALL_REGIND|(m<<8);
        idle_call_addr=0;
      }
      else if((op&0xF000)==0xD000) { // MOV.L @(disp,PC),Rn
        idle_call_desc=IDLE_CALL_ABS;
        idle_call_addr=((pcrel_pc(w)+4)&~3)+(op&0xFF)*4;
      }
      else return 0;
    }
    idle_call_desc|=slave<<16;
    if(idle_cnt_desc!=0xFFFFFFFF) return 0;  // not both
    return 2;
  }
  if(idle_cnt_desc!=0xFFFFFFFF) {
    if(via) return 0; // its pass length below assumes the direct back edge
    // Counting loops are skipped on the slave only (NiGHTS', Burning
    // Rangers'). A master's count can be the game's randomness: Batsugun
    // reads the low bits of its idle-pass total (& 3, & 0x7F) to pick
    // things, and counts stepped a slice at a time left its menu ignoring
    // input until it timed out.
    if(!slave) return 0;
    // cycles one pass charges: what the branch adds minus the adjustment of
    // the taken path back to the loop start (see do_cc())
    int adj=is_ds[t]?ccadj[t+1]-cycles[t]:ccadj[t];
    adj-=itype[i]==CJUMP?2+cycles[i]:1+cycles[i]+cycles[i+1];
    idle_cnt_iter=ccadj[i]-adj;
    if((int)idle_cnt_iter<=0) return 0;
    return 3;
  }
  return 1;
}

// Called from a counting idle loop's back edge (registers written back) with
// the cycle counter: steps the counter register once for each pass the rest
// of the slice would have run, and returns the cycle counter they would have
// reached. Like the other idle loops, it resumes at the loop start: frames
// are the same as with the counting loop run (NiGHTS, 600 frames); only the
// counter of an unfinished slice can differ by a few passes.
int FASTCALL idle_counter_skip(int cc,u32 desc,u32 iter)
{
  int *reg=((desc>>8)&1)?slave_reg:master_reg;
  int n=0;
  if(cc<0) n=(-cc+(int)iter-1)/(int)iter;
  reg[desc&15]+=(s8)(desc>>16)*n;
  return cc+n*(int)iter;
}

// Reads for idle_call_is_empty(): straight from the page when memory_map
// maps it (as compiled loads do: host = addr + entry*4, longs stored as two
// host-order halfwords), else through the handlers.
static u32 idle_read_long(SH2_struct *sh,u32 a)
{
#if defined(__arm__)
  u32 e=memory_map[a>>12];
  if(!(e&0x80000000)&&!(a&3)) {
    u32 v=*(u32 *)(pointer)(a+(e<<2));
    return (v>>16)|(v<<16);
  }
#elif defined(DRC_64)
  u64 e=memory_map[a>>12];
  if(!(e>>63)&&!(a&3)) {
    u32 v=*(u32 *)(pointer)(a+(e<<2));
    return (v>>16)|(v<<16);
  }
#endif
  return MappedMemoryReadLongNocache(sh,a);
}
static u16 idle_read_word(SH2_struct *sh,u32 a)
{
#if defined(__arm__)
  u32 e=memory_map[a>>12];
  if(!(e&0x80000000)&&!(a&1)) return *(u16 *)(pointer)(a+(e<<2));
#elif defined(DRC_64)
  u64 e=memory_map[a>>12];
  if(!(e>>63)&&!(a&1)) return *(u16 *)(pointer)(a+(e<<2));
#endif
  return MappedMemoryReadWordNocache(sh,a);
}

// Called from an idle loop's back edge (registers written back): is the
// subroutine the loop calls still just "rts; nop"?
int FASTCALL idle_call_is_empty(u32 desc,u32 addr)
{
  SH2_struct *sh=(desc>>16)?SSH2:MSH2;
  int *reg=(desc>>16)?slave_reg:master_reg;
  u32 target;
  switch(desc&0xFF) {
    case IDLE_CALL_REG: target=reg[(desc>>8)&0xFF]; break;
    case IDLE_CALL_GBR: target=idle_read_long(sh,reg[GBR]+addr); break;
    case IDLE_CALL_REGIND: target=idle_read_long(sh,reg[(desc>>8)&0xFF]+addr); break;
    default: target=idle_read_long(sh,addr); break;
  }
  if(idle_read_word(sh,target)==0x000B && // RTS
     idle_read_word(sh,target+2)==0x0009) // NOP
    return 1;
  // A hook that returns at once while its flag is clear (Panzer Dragoon's
  // frame wait): "mov.l @(d,PC),Ra; mov.b @Ra,R0 (or @(0,Ra)); tst R0,R0;
  // bt <rts; nop>". With the flag clear a pass only sets Ra, R0, T and PR,
  // to the same values every time, like the rest of the loop.
  {
    u16 op0=idle_read_word(sh,target),op1=idle_read_word(sh,target+2);
    u16 op2=idle_read_word(sh,target+4),op3=idle_read_word(sh,target+6);
    u32 ra,lit,flag,ret;
    if((op0&0xF000)!=0xD000) return 0;
    ra=(op0>>8)&15;
    if(op1!=(0x8400|(ra<<4))&&op1!=(0x6000|(ra<<4))) return 0; // MOV.B @(0,Ra),R0 / MOV.B @Ra,R0
    if(op2!=0x2008) return 0;                                    // TST R0,R0
    if((op3&0xFF00)!=0x8900) return 0;                           // BT
    ret=target+6+4+((s32)(s8)(op3&0xFF))*2;
    if(idle_read_word(sh,ret)!=0x000B||idle_read_word(sh,ret+2)!=0x0009) return 0;
    lit=((target+4)&~3)+(op0&0xFF)*4;
    flag=idle_read_long(sh,lit);
    return ((idle_read_word(sh,flag&~1)>>((flag&1)?0:8))&0xFF)==0;
  }
}

// Taken branch of a polling loop: end the time slice now and resume at the
// top of the loop, so the next slice starts with a fresh read. (Ending it
// one iteration later would act on a value read before the slice boundary
// and add a slice of latency, which loses back-to-back signals such as the
// master kicking the slave twice via the FRT input capture flag.)
// The branch has taken off the cycles the block counts before the loop's top
// (do_cc's adj), as a jump inside the block would. A loop whose call is not
// empty goes on through an external link instead, into a block that starts at
// the top and counts from 0, so those cycles are added back: without that each
// pass ran back the CPU's time, and the loop spun until the count wrapped
// (Radiant Silvergun's master waiting for the sound driver's mailbox).
static void idle_yield(int i,int idle,signed char i_regmap[],u32 i_dirty)
{
  pointer nonidle=0;
  int pre=0;
  if(internal_branch(ba[i])) {
    int t=(ba[i]-start)>>1;
    pre=is_ds[t]?ccadj[t+1]-cycles[t]:ccadj[t];
  }
  assem_debug("idle loop yield\n");
  wb_dirtys(i_regmap,i_dirty);
  if(idle==2) {
    emit_movimm(idle_call_desc,ARG1_REG);
    emit_movimm(idle_call_addr,ARG2_REG);
    emit_call((pointer)idle_call_is_empty);
    emit_test(0,0);
    nonidle=(pointer)out;
    emit_jeq(0);
  }
  if(idle==3) {
    emit_mov(HOST_CCREG,ARG1_REG);
    emit_movimm(idle_cnt_desc,ARG2_REG);
    emit_movimm(idle_cnt_iter,ARG3_REG);
    emit_call((pointer)idle_counter_skip);
    emit_mov(0,HOST_CCREG);
  }
  emit_movimm(ba[i],0);
  emit_writeword(0,slave?(pointer)&slave_pc:(pointer)&master_pc);
  if(idle!=3) emit_andimm(HOST_CCREG,3,HOST_CCREG);
  emit_slice_end();
  if(nonidle) {
    set_jump_target(nonidle,(pointer)out);
    if(pre) emit_addimm(HOST_CCREG,CLOCK_DIVIDER*pre,HOST_CCREG);
  }
  add_to_linker((pointer)out,ba[i],0);
  emit_jmp(0);
}

void cjump_assemble(int i,struct regstat *i_regs)
{
  signed char *i_regmap=i_regs->regmap;
  int cc;
  int match;
  int sr;
  int unconditional=0,nop=0;
  int adj;
  int invert=0;
  int internal;
  int idle=idle_loop(i);
  match=match_bt(regs[i].regmap,regs[i].dirty,ba[i]);
  assem_debug("match=%d\n",match);
  internal=internal_branch(ba[i]);
  if(i==(ba[i]-start)>>1) assem_debug("idle loop\n");
  if(!match) invert=1;
  #ifdef CORTEX_A8_BRANCH_PREDICTION_HACK
  if(i>(ba[i]-start)>>1) invert=1;
  #endif
  if(idle) invert=1; // the taken path needs its own code
  sr=get_reg(i_regmap,SR);
  assert(sr>=0);
  cc=get_reg(i_regmap,CCREG);
  assert(cc==HOST_CCREG);
  do_cc(i,regs[i].regmap,&adj,start+i*2,NODS,invert);
  if(unconditional) 
    store_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);
  if(unconditional) {
    do_cc(i,branch_regs[i].regmap,&adj,ba[i],TAKEN,0);
    if(i!=(ba[i]-start)>>1 || source[i+1]!=0) {
      if(adj) emit_addimm(cc,CLOCK_DIVIDER*(ccadj[i]+2-adj),cc);
      load_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);
      if(internal)
        assem_debug("branch: internal\n");
      else
        assem_debug("branch: external\n");
      if(internal&&is_ds[(ba[i]-start)>>1]) {
        ds_assemble_entry(i);
      }
      else {
        add_to_linker((pointer)out,ba[i],internal);
        emit_jmp(0);
      }
      #ifdef CORTEX_A8_BRANCH_PREDICTION_HACK
      if(((u32)(pointer)out)&7) emit_addnop(0);
      #endif
    }
  }
  else if(nop) {
    pointer jaddr;
    emit_addimm_and_set_flags(CLOCK_DIVIDER*(ccadj[i]+2),cc);
    jaddr=(pointer)out;
    emit_jns(0);
    add_stub(CC_STUB,jaddr,(pointer)out,0,i,start+i*2+4,NOTTAKEN,0);
  }
  else {
    pointer taken=0,nottaken=0;
    if(adj&&!invert) emit_addimm(cc,CLOCK_DIVIDER*(ccadj[i]-adj),cc);
    
    emit_testimm(sr,1);
    if(opcode2[i]==9) // BT
    {
      if(invert){
        nottaken=(pointer)out;
        emit_jeq(1);
      }else{
        emit_linked_jne(ba[i],internal);
      }
    }
    if(opcode2[i]==11) // BF
    {
      if(invert){
        nottaken=(pointer)out;
        emit_jne(1);
      }else{
        emit_linked_jeq(ba[i],internal);
      }
    }
    if(invert) {
      if(taken) set_jump_target(taken,(pointer)out);
      #ifdef CORTEX_A8_BRANCH_PREDICTION_HACK
      if(match&&!idle&&(!internal||!is_ds[(ba[i]-start)>>1])) {
        if(adj) {
          emit_addimm(cc,-CLOCK_DIVIDER*adj,cc);
          add_to_linker((pointer)out,ba[i],internal);
        }else{
          emit_addnop(13);
          add_to_linker((pointer)out,ba[i],internal*2);
        }
        emit_jmp(0);
      }else
      #endif
      {
        if(adj) emit_addimm(cc,-CLOCK_DIVIDER*adj,cc);
        if(idle) idle_yield(i,idle,regs[i].regmap,regs[i].dirty);
        else {
        store_regs_bt(regs[i].regmap,regs[i].dirty,ba[i]);
        load_regs_bt(regs[i].regmap,regs[i].dirty,ba[i]);
        if(internal)
          assem_debug("branch: internal\n");
        else
          assem_debug("branch: external\n");
        if(internal&&is_ds[(ba[i]-start)>>1]) {
          ds_assemble_entry(i);
        }
        else {
          add_to_linker((pointer)out,ba[i],internal);
          emit_jmp(0);
        }
        }
      }
      set_jump_target(nottaken,(pointer)out);
    }

    if(adj&&!invert) emit_addimm(cc,CLOCK_DIVIDER*adj,cc);
  } // (!unconditional)
}

void sjump_assemble(int i,struct regstat *i_regs)
{
  signed char *i_regmap=i_regs->regmap;
  int cc;
  int adj;
  int match;
  int sr;
  int unconditional=0,nop=0;
  int invert=0;
  int internal=internal_branch(ba[i]);
  int idle=idle_loop(i);
  match=match_bt(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);
  assem_debug("match=%d\n",match);
  internal=internal_branch(ba[i]);
  if(i==(ba[i]-start)>>1) assem_debug("idle loop\n");
  if(!match) invert=1;
  #ifdef CORTEX_A8_BRANCH_PREDICTION_HACK
  if(i>(ba[i]-start)>>1) invert=1;
  #endif
  if(idle) invert=1; // the taken path needs its own code
  
  if(ooo[i]) {
    sr=get_reg(branch_regs[i].regmap,SR);
  }
  else {
    sr=get_reg(i_regmap,SR);
  }

  cc=get_reg(i_regmap,CCREG);
  assert(cc==HOST_CCREG);

  if(ooo[i]) {
    u64 bc_unneeded;
    // Out of order execution (delay slot first)
    do_cc(i,regs[i].regmap,&adj,start+i*2,NODS,invert);
    address_generation(i+1,i_regs,regs[i].regmap_entry);
    ds_assemble(i+1,i_regs);
    bc_unneeded=regs[i].u;
    bc_unneeded&=~((1LL<<rs1[i])|(1LL<<rs2[i]));
    wb_invalidate_moved(regs[i].regmap,branch_regs[i].regmap,regs[i].dirty,branch_regs[i].dirty,
                  bc_unneeded);
    load_regs_moved(regs[i].regmap,branch_regs[i].regmap,CCREG,SR,SR);
    cc=get_reg(branch_regs[i].regmap,CCREG);
    assert(cc==HOST_CCREG);
    if(unconditional) 
      store_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);
    if(unconditional) {
      do_cc(i,branch_regs[i].regmap,&adj,ba[i],TAKEN,0);
      if(i!=(ba[i]-start)>>1 || source[i+1]!=0) {
        if(adj) emit_addimm(cc,CLOCK_DIVIDER*(ccadj[i]+2-adj),cc);
        load_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);
        if(internal)
          assem_debug("branch: internal\n");
        else
          assem_debug("branch: external\n");
        if(internal&&is_ds[(ba[i]-start)>>1]) {
          ds_assemble_entry(i);
        }
        else {
          add_to_linker((pointer)out,ba[i],internal);
          emit_jmp(0);
        }
        #ifdef CORTEX_A8_BRANCH_PREDICTION_HACK
        if(((u32)(pointer)out)&7) emit_addnop(0);
        #endif
      }
    }
    else if(nop) {
      pointer jaddr;
      emit_addimm_and_set_flags(CLOCK_DIVIDER*(ccadj[i]+2),cc);
      jaddr=(pointer)out;
      emit_jns(0);
      add_stub(CC_STUB,jaddr,(pointer)out,0,i,start+i*2+4,NOTTAKEN,0);
    }
    else {
      pointer taken=0,nottaken=0,nottaken1=0;
      if(adj&&!invert) emit_addimm(cc,CLOCK_DIVIDER*(ccadj[i]-adj),cc);
      
      assert(sr>=0);
      emit_testimm(sr,1);
      if(opcode2[i]==13) // BT/S
      {
        if(invert){
          nottaken=(pointer)out;
          emit_jeq(1);
        }else{
          emit_linked_jne(ba[i],internal);
        }
      }
      if(opcode2[i]==15) // BF/S
      {
        if(invert){
          nottaken=(pointer)out;
          emit_jne(1);
        }else{
          emit_linked_jeq(ba[i],internal);
        }
      }
      if(invert) {
        if(taken) set_jump_target(taken,(pointer)out);
        #ifdef CORTEX_A8_BRANCH_PREDICTION_HACK
        if(match&&!idle&&(!internal||!is_ds[(ba[i]-start)>>1])) {
          if(adj) {
            emit_addimm(cc,-CLOCK_DIVIDER*adj,cc);
            add_to_linker((pointer)out,ba[i],internal);
          }else{
            emit_addnop(13);
            add_to_linker((pointer)out,ba[i],internal*2);
          }
          emit_jmp(0);
        }else
        #endif
        {
          if(adj) emit_addimm(cc,-CLOCK_DIVIDER*adj,cc);
          if(idle) idle_yield(i,idle,branch_regs[i].regmap,branch_regs[i].dirty);
          else {
          store_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);
          load_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);
          if(internal)
            assem_debug("branch: internal\n");
          else
            assem_debug("branch: external\n");
          if(internal&&is_ds[(ba[i]-start)>>1]) {
            ds_assemble_entry(i);
          }
          else {
            add_to_linker((pointer)out,ba[i],internal);
            emit_jmp(0);
          }
          }
        }
        set_jump_target(nottaken,(pointer)out);
      }

      if(nottaken1) set_jump_target(nottaken1,(pointer)out);
      if(adj&&!invert) emit_addimm(cc,CLOCK_DIVIDER*adj,cc);
    } // (!unconditional)
  } // if(ooo)
  else
  {
    // In-order execution (branch first)
    u64 ds_unneeded;
    pointer taken=0,nottaken=0,nottaken1=0;
    do_cc(i,regs[i].regmap,&adj,start+i*2,NODS,1);
    if(!unconditional&&!nop) {
      assert(sr>=0);
      emit_testimm(sr,1);
      if(opcode2[i]==13) // BT/S
      {
        nottaken=(pointer)out;
        emit_jeq(2);
      }
      if(opcode2[i]==15) // BF/S
      {
        nottaken=(pointer)out;
        emit_jne(2);
      }
    } // if(!unconditional)
    ds_unneeded=regs[i].u;
    ds_unneeded&=~(regbit(rs1[i+1])|regbit(rs2[i+1])|regbit(rs3[i+1]));
    // branch taken
    if(!nop) {
      if(taken) set_jump_target(taken,(pointer)out);
      assem_debug("1:\n");
      wb_invalidate_moved(regs[i].regmap,branch_regs[i].regmap,regs[i].dirty,branch_regs[i].dirty,
                    ds_unneeded);
      // load regs
      load_regs_moved(regs[i].regmap,branch_regs[i].regmap,rs1[i+1],rs2[i+1],rs3[i+1]);
      address_generation(i+1,&branch_regs[i],0);
      if(itype[i+1]==COMPLEX) {
        if((opcode[i+1]|4)==4&&opcode2[i+1]==15) { // MAC.W/MAC.L
          load_regs_moved(regs[i].regmap,branch_regs[i].regmap,MACL,MACH,MACH);
        }
      }
      load_regs_moved(regs[i].regmap,branch_regs[i].regmap,CCREG,CCREG,CCREG);
      slot_taken=1;
      ds_assemble(i+1,&branch_regs[i]);
      slot_taken=0;
      cc=get_reg(branch_regs[i].regmap,CCREG);
      if(cc==-1) {
        emit_loadreg(CCREG,cc=HOST_CCREG);
        // CHECK: Is the following instruction (fall thru) allocated ok?
      }
      assert(cc==HOST_CCREG);
      store_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);
      assem_debug("cycle count (adj)\n");
      if(adj) emit_addimm(cc,-CLOCK_DIVIDER*adj,cc);
      if(idle) idle_yield(i,idle,branch_regs[i].regmap,branch_regs[i].dirty);
      else {
      load_regs_bt(branch_regs[i].regmap,branch_regs[i].dirty,ba[i]);
      if(internal)
        assem_debug("branch: internal\n");
      else
        assem_debug("branch: external\n");
      if(internal&&is_ds[(ba[i]-start)>>1]) {
        ds_assemble_entry(i);
      }
      else {
        add_to_linker((pointer)out,ba[i],internal);
        emit_jmp(0);
      }
      }
    }
    // branch not taken
    if(!unconditional) {
      if(nottaken1) set_jump_target(nottaken1,(pointer)out);
      set_jump_target(nottaken,(pointer)out);
      assem_debug("2:\n");
      wb_invalidate_moved(regs[i].regmap,branch_regs[i].regmap,regs[i].dirty,branch_regs[i].dirty,
                    ds_unneeded);
      load_regs_moved(regs[i].regmap,branch_regs[i].regmap,rs1[i+1],rs2[i+1],rs3[i+1]);
      address_generation(i+1,&branch_regs[i],0);
      if(itype[i+1]==COMPLEX) {
        if((opcode[i+1]|4)==4&&opcode2[i+1]==15) { // MAC.W/MAC.L
          load_regs_moved(regs[i].regmap,branch_regs[i].regmap,MACL,MACH,MACH);
        }
      }
      load_regs_moved(regs[i].regmap,branch_regs[i].regmap,CCREG,CCREG,CCREG);
      ds_assemble(i+1,&branch_regs[i]);
    }
  }
}

void system_assemble(int i,struct regstat *i_regs)
{
  assert(get_reg(i_regs->regmap,CCREG)==HOST_CCREG);
  assert(!is_delayslot);
  if(opcode[i]==0&&opcode2[i]==11&&opcode3[i]==1) { // SLEEP
    pointer jaddr, return_address;
    // The cycles up to here, with the flags the branch reads: while the slice
    // has time left (the count is negative) the CPU sleeps through it, the
    // count set to zero; a count past the slice's end is kept as it is.
    emit_addimm_and_set_flags(CLOCK_DIVIDER*ccadj[i],HOST_CCREG);
    jaddr=(pointer)out;
    emit_jns(0);
    return_address=(pointer)out;
    emit_zeroreg(HOST_CCREG);
    set_jump_target(jaddr,(pointer)out);
    add_stub(CC_STUB,(pointer)out,return_address,0,i,start+i*2,TAKEN,0);
    emit_jmp(0);
    emit_jmp(return_address);
  }
  else {
    int b,t,sr,st,map=-1,cache=-1;
    pointer jaddr=0;
    unsigned int hr;
    u32 reglist=0;
    assert(opcode[i]==12); // TRAPA
    // The cycle count is none of TRAPA's rs1-rs3 (SR, VBR and R15): the loads
    // before this leave it out, and after a DIV1 or MAC, which free every
    // register, its host register holds something else until read back here.
    if(i_regs->regmap_entry[HOST_CCREG]!=CCREG) emit_loadreg(CCREG,HOST_CCREG);
    t=get_reg(i_regs->regmap,-1);
    b=get_reg(i_regs->regmap,VBR);
    sr=get_reg(i_regs->regmap,SR);
    st=get_reg(i_regs->regmap,15); // STACK
    for(hr=0;hr<HOST_REGS;hr++) {
      if(i_regs->regmap[hr]>=0) reglist|=1<<hr;
    }
    assert(t>=0);
    assert(b>=0);
    assert(sr>=0);
    assert(st>=0);
    emit_addimm(st,-4,st);
    map=get_reg(i_regs->regmap,MOREG);
    cache=get_reg(i_regs->regmap,MMREG);
    assert(map>=0);
    reglist&=~(1<<map);
    map=do_map_w(st,st,map,cache,0,0,0);
    do_map_w_branch(map,0,0,&jaddr);
    // Save SR
    emit_rorimm(sr,16,sr);
    emit_writeword_indexed_map(sr,0,st,map,map);
    emit_rorimm(sr,16,sr);
    if(jaddr) {
      add_stub(STOREL_STUB,jaddr,(pointer)out,i,st,(pointer)i_regs,ccadj[i],reglist);
    }
    emit_addimm(st,-4,st);
    store_regs_bt(i_regs->regmap,i_regs->dirty,-1);
    // r15 is lowered by this instruction, so the dirty set before it may not
    // list it: the handler would start with the old stack pointer.
    emit_storereg(15,st);
    // TRAPA saves the address of the next instruction, an invalid opcode its
    // own (SH7604 hardware manual, 4.5.4)
    emit_movimm(start+i*2+((source[i]&0xFF00)==0xC300?2:0),sr);
    emit_addimm(b,imm[i]<<2,b);
    map=do_map_w(st,st,map,cache,0,0,0);
    do_map_w_branch(map,0,0,&jaddr);
    // Save PC
    emit_rorimm(sr,16,sr);
    emit_writeword_indexed_map(sr,0,st,map,map);
    if(jaddr) {
      add_stub(STOREL_STUB,jaddr,(pointer)out,i,st,(pointer)i_regs,ccadj[i],reglist);
    }
    // Load PC
    map=do_map_r(b,b,map,cache,0,-1,-1,0,0);
    do_map_r_branch(map,0,0,&jaddr);
    emit_readword_indexed_map(0,b,map,t);
    emit_rorimm(t,16,t);
    if(jaddr)
      add_stub(LOADL_STUB,jaddr,(pointer)out,i,t,(pointer)i_regs,ccadj[i],reglist);
    if(i_regs->regmap[HOST_CCREG]!=CCREG) {
      emit_loadreg(CCREG,HOST_CCREG);
    }
    emit_addimm_and_set_flags(CLOCK_DIVIDER*(ccadj[i]+cycles[i]),HOST_CCREG);
    if((source[i]&0xFF00)!=0xC300) {
      // An invalid opcode: its handler may be junk too, and ILLEGAL -> handler ->
      // ILLEGAL would never reach a cycle check. End the slice here when the
      // cycles are used up (as do_ccstub does for a register jump).
      pointer slow=(pointer)out;
      emit_jns(0);
      emit_jmp(jump_vaddr_reg[slave][t]);
      set_jump_target(slow,(pointer)out);
      emit_writeword(t,slave?(pointer)&slave_pc:(pointer)&master_pc);
      emit_slice_end();
      emit_readword(slave?(pointer)&slave_pc:(pointer)&master_pc,t);
    }
    emit_jmp(jump_vaddr_reg[slave][t]);
  }
}

void bios_assemble(int i,struct regstat *i_regs)
{
  assert(get_reg(i_regs->regmap,CCREG)==HOST_CCREG);
  assert(!is_delayslot);
  emit_movimm(start+i*2,0);
  emit_addimm(HOST_CCREG,CLOCK_DIVIDER*ccadj[i],HOST_CCREG);
  if(slave)
    emit_call((pointer)slave_handle_bios); // Probably doesn't work
  else
    emit_call((pointer)master_handle_bios);
}

// MAC.L and MAC.W read MACH and MACL (the accumulator is not one of their rs*)
static u64 unneeded_mac(u64 u,int i)
{
  if(itype[i]==COMPLEX&&(opcode[i]|4)==4&&opcode2[i]==15) u&=~((1LL<<MACH)|(1LL<<MACL));
  return u;
}

// T is a bit of SR (TBIT stands for it alone): an instruction reading SR
// (DIV1, STC SR, ...) needs T, one reading T needs the SR register
static u64 unneeded_sr_t(u64 u,int i)
{
  if(rs1[i]==SR||rs2[i]==SR||rs3[i]==SR) u&=~(1LL<<TBIT);
  if(rs1[i]==TBIT||rs2[i]==TBIT||rs3[i]==TBIT) u&=~(1LL<<SR);
  return u;
}

// The registers unneeded before instruction i, from those unneeded after it
// (u): what i writes is unneeded, what it reads is needed
static u64 unneeded_step(u64 u,int i)
{
  if(rt1[i]>=0) u|=1LL<<rt1[i];
  if(rt2[i]>=0) u|=1LL<<rt2[i];
  if(rs1[i]>=0) u&=~(1LL<<rs1[i]);
  if(rs2[i]>=0) u&=~(1LL<<rs2[i]);
  if(rs3[i]>=0) u&=~(1LL<<rs3[i]);
  u=unneeded_mac(u,i);
  u=unneeded_sr_t(u,i);
  return u;
}

// A delay slot allocated on its own (after its branch's test, or as the
// place another branch lands on): what it reads is needed, and so is SR when
// it reads or writes T, as for any instruction (sh2_recompile_block, pass 3),
// even with SR dead after the slot (an RTE or LDC follows): NEGC, ADDC, SUBC,
// the rotates through T and the compares need SR in a register.
static u64 slot_needs(u64 u,int i)
{
  if(rs1[i]>=0) u&=~(1LL<<rs1[i]);
  if(rs2[i]>=0) u&=~(1LL<<rs2[i]);
  if(rs3[i]>=0) u&=~(1LL<<rs3[i]);
  u=unneeded_mac(u,i);
  if(rs1[i]==TBIT||rs2[i]==TBIT||rs3[i]==TBIT) u&=~(1LL<<SR);
  if(rt1[i]==TBIT||rt2[i]==TBIT) u&=~(1LL<<SR);
  return u;
}

// Basic liveness analysis for SH2 registers
void unneeded_registers(int istart,int iend,int r)
{
  int i;
  u64 u,b;
  u64 temp_u;
  if(iend==slen-1) {
    u=0;
  }else{
    u=unneeded_reg[iend+1];
    u=0;
  }
  for (i=iend;i>=istart;i--)
  {
    if(itype[i]==RJUMP||itype[i]==UJUMP||itype[i]==CJUMP||itype[i]==SJUMP)
    {
      if(ba[i]<start || ba[i]>=(start+slen*2))
      {
        // Branch out of this block, flush all regs
        u=0;
        branch_unneeded_reg[i]=u;
        if(itype[i]!=CJUMP) {
          // Merge in delay slot
          u=unneeded_step(u,i+1);
        }
      }
      else
      {
        if(ba[i]<=start+i*2) {
          // Backward branch
          if(itype[i]==UJUMP||itype[i]==RJUMP)
          {
            // Unconditional branch
            temp_u=0;
          } else if(itype[i]==CJUMP) {
            // Conditional branch (not taken case)
            temp_u=unneeded_reg[i+1];
          } else {
            // Conditional branch (not taken case)
            temp_u=unneeded_reg[i+2];
          }
          if(itype[i]!=CJUMP) {
            // Merge in delay slot
            temp_u=unneeded_step(temp_u,i+1);
          }
          temp_u=unneeded_step(temp_u,i);
          unneeded_reg[i]=temp_u;
          // Only go three levels deep.  This recursion can take an
          // excessive amount of time if there are a lot of nested loops.
          if(r<2) {
            unneeded_registers((ba[i]-start)>>1,i-1,r+1);
          }else{
            unneeded_reg[(ba[i]-start)>>1]=0;
          }
        } /*else*/ if(1) {
          if(itype[i]==UJUMP||itype[i]==RJUMP)
          {
            // Unconditional branch
            u=unneeded_reg[(ba[i]-start)>>1];
            // Always need stack and status in case of interrupt
            u&=~((1LL<<15)|(1LL<<SR));
            branch_unneeded_reg[i]=u;
            // Merge in delay slot
            u=unneeded_step(u,i+1);
          } else {
            // Conditional branch
            b=unneeded_reg[(ba[i]-start)>>1];
            branch_unneeded_reg[i]=b;
            // Branch delay slot
            if(itype[i]!=CJUMP) {
              b=unneeded_step(b,i+1);
            }
            u&=b;
            // Always need stack and status in case of interrupt
            u&=~((1LL<<15)|(1LL<<SR));
            if(itype[i]!=CJUMP) {
              if(i<slen-1) {
                branch_unneeded_reg[i]&=unneeded_reg[i+2];
              } else {
                branch_unneeded_reg[i]=0;
              }
            }else{
              if(i<slen) {
                branch_unneeded_reg[i]&=unneeded_reg[i+1];
              } else {
                branch_unneeded_reg[i]=0;
              }
            }
          }
        }
      }
    }
    else if(itype[i]==RJUMP && source[i]==0x2b)
    {
      // RTE instruction (return from exception)
      u=(1<<SR);
    }
    else if(itype[i]==SYSTEM && opcode[i]==12)
    {
      // TRAPA instruction (syscall)
      u=0;
    }
    // Written registers are unneeded, except MACH/MACL: MAC.L and MAC.W
    // read the accumulator inside macl()/macw() without listing it as a
    // source, so a DMULS.L result feeding a MAC.L looked dead and was never
    // written back (Sega Rally's polygon culling, then its own fatal-error
    // trap). The same fix as YabaSanshiro's.
    if(rt1[i]>=0 && rt1[i]!=MACH && rt1[i]!=MACL) u|=1LL<<rt1[i];
    if(rt2[i]>=0 && rt2[i]!=MACH && rt2[i]!=MACL) u|=1LL<<rt2[i];
    // Accessed registers are needed
    if(rs1[i]>=0) u&=~(1LL<<rs1[i]);
    if(rs2[i]>=0) u&=~(1LL<<rs2[i]);
    if(rs3[i]>=0) u&=~(1LL<<rs3[i]);
    u=unneeded_mac(u,i);
    u=unneeded_sr_t(u,i);
    if(u&(1<<SR)) u|=(1<<TBIT);
    // Save it
    unneeded_reg[i]=u;
  }
}

// Write back dirty registers as soon as we will no longer modify them,
// so that we don't end up with lots of writes at the branches.
// A MAC.L or MAC.W in a delay slot writes MACH and MACL too, which are not
// its rt1 and rt2 (those are the two address registers): counted here, the
// registers holding them stay dirty past the branch and the sum is written
// back
static int mac_slot_target(int i,int reg)
{
  return (reg==MACH||reg==MACL)&&itype[i+1]==COMPLEX&&(opcode[i+1]|4)==4&&opcode2[i+1]==15;
}

void clean_registers(int istart,int iend,int wr)
{
  int i;
  int r;
  u32 freem,m;
  u32 will_dirty_i,will_dirty_next,temp_will_dirty;
  u32 wont_dirty_i,wont_dirty_next,temp_wont_dirty;
  if(iend==slen-1) {
    will_dirty_i=will_dirty_next=0;
    wont_dirty_i=wont_dirty_next=0;
  }else{
    will_dirty_i=will_dirty_next=will_dirty[iend+1];
    wont_dirty_i=wont_dirty_next=wont_dirty[iend+1];
  }
  for (i=iend;i>=istart;i--)
  {
    if(itype[i]==RJUMP||itype[i]==UJUMP||itype[i]==CJUMP||itype[i]==SJUMP)
    {
      if(ba[i]<start || ba[i]>=(start+slen*2))
      {
        // Branch out of this block, flush all regs
        if(itype[i]==RJUMP||itype[i]==UJUMP)
        {
          // Unconditional branch
          will_dirty_i=0;
          wont_dirty_i=0;
          // Merge in delay slot (will dirty)
          for(r=0;r<HOST_REGS;r++) {
            if(r!=EXCLUDE_REG) {
              if((branch_regs[i].regmap[r]&63)==rt1[i]) will_dirty_i|=1<<r;
              if((branch_regs[i].regmap[r]&63)==rt2[i]) will_dirty_i|=1<<r;
              if((branch_regs[i].regmap[r]&63)==rt1[i+1]) will_dirty_i|=1<<r;
              if((branch_regs[i].regmap[r]&63)==rt2[i+1]) will_dirty_i|=1<<r;
              if(mac_slot_target(i,branch_regs[i].regmap[r])) will_dirty_i|=1<<r;
              if((branch_regs[i].regmap[r]&63)>TBIT) will_dirty_i&=~(1<<r);
              if(branch_regs[i].regmap[r]<0) will_dirty_i&=~(1<<r);
              if(branch_regs[i].regmap[r]==CCREG) will_dirty_i|=1<<r;
              if((regs[i].regmap[r]&63)==rt1[i]) will_dirty_i|=1<<r;
              if((regs[i].regmap[r]&63)==rt2[i]) will_dirty_i|=1<<r;
              if((regs[i].regmap[r]&63)==rt1[i+1]) will_dirty_i|=1<<r;
              if((regs[i].regmap[r]&63)==rt2[i+1]) will_dirty_i|=1<<r;
              if(mac_slot_target(i,regs[i].regmap[r])) will_dirty_i|=1<<r;
              if((regs[i].regmap[r]&63)>TBIT) will_dirty_i&=~(1<<r);
              if(regs[i].regmap[r]<0) will_dirty_i&=~(1<<r);
              if(regs[i].regmap[r]==CCREG) will_dirty_i|=1<<r;
              if(rt1[i]==TBIT||rt2[i]==TBIT||rt1[i+1]==TBIT||rt2[i+1]==TBIT) {
                if(regs[i].regmap[r]==SR) will_dirty_i|=1<<r;
                if(branch_regs[i].regmap[r]==SR) will_dirty_i|=1<<r;
              }
            }
          }
        }
        else
        {
          // Conditional branch
          will_dirty_i=0;
          wont_dirty_i=wont_dirty_next;
          // Merge in delay slot (will dirty)
          for(r=0;r<HOST_REGS;r++) {
            if(r!=EXCLUDE_REG) {
              if(itype[i]==SJUMP) {
                // Only conditional branches with delay slots
                if((branch_regs[i].regmap[r]&63)==rt1[i]) will_dirty_i|=1<<r;
                if((branch_regs[i].regmap[r]&63)==rt2[i]) will_dirty_i|=1<<r;
                if((branch_regs[i].regmap[r]&63)==rt1[i+1]) will_dirty_i|=1<<r;
                if((branch_regs[i].regmap[r]&63)==rt2[i+1]) will_dirty_i|=1<<r;
                if(mac_slot_target(i,branch_regs[i].regmap[r])) will_dirty_i|=1<<r;
                if((branch_regs[i].regmap[r]&63)>TBIT) will_dirty_i&=~(1<<r);
                if(branch_regs[i].regmap[r]==CCREG) will_dirty_i|=1<<r;
                if((regs[i].regmap[r]&63)==rt1[i+1]) will_dirty_i|=1<<r;
                if((regs[i].regmap[r]&63)==rt2[i+1]) will_dirty_i|=1<<r;
                if(mac_slot_target(i,regs[i].regmap[r])) will_dirty_i|=1<<r;
                if((regs[i].regmap[r]&63)>TBIT) will_dirty_i&=~(1<<r);
                if(regs[i].regmap[r]<0) will_dirty_i&=~(1<<r);
                if(regs[i].regmap[r]==CCREG) will_dirty_i|=1<<r;
                if(rt1[i]==TBIT||rt2[i]==TBIT||rt1[i+1]==TBIT||rt2[i+1]==TBIT) {
                  if(regs[i].regmap[r]==SR) will_dirty_i|=1<<r;
                  if(branch_regs[i].regmap[r]==SR) will_dirty_i|=1<<r;
                }
              }
            }
          }
        }
        // Merge in delay slot (wont dirty)
        for(r=0;r<HOST_REGS;r++) {
          if(r!=EXCLUDE_REG) {
            if((regs[i].regmap[r]&63)==rt1[i]) wont_dirty_i|=1<<r;
            if((regs[i].regmap[r]&63)==rt2[i]) wont_dirty_i|=1<<r;
            if((regs[i].regmap[r]&63)==rt1[i+1]) wont_dirty_i|=1<<r;
            if((regs[i].regmap[r]&63)==rt2[i+1]) wont_dirty_i|=1<<r;
            if(mac_slot_target(i,regs[i].regmap[r])) wont_dirty_i|=1<<r;
            if(regs[i].regmap[r]==CCREG) wont_dirty_i|=1<<r;
            if((branch_regs[i].regmap[r]&63)==rt1[i]) wont_dirty_i|=1<<r;
            if((branch_regs[i].regmap[r]&63)==rt2[i]) wont_dirty_i|=1<<r;
            if((branch_regs[i].regmap[r]&63)==rt1[i+1]) wont_dirty_i|=1<<r;
            if((branch_regs[i].regmap[r]&63)==rt2[i+1]) wont_dirty_i|=1<<r;
            if(mac_slot_target(i,branch_regs[i].regmap[r])) wont_dirty_i|=1<<r;
            if(branch_regs[i].regmap[r]==CCREG) wont_dirty_i|=1<<r;
            if(rt1[i]==TBIT||rt2[i]==TBIT||rt1[i+1]==TBIT||rt2[i+1]==TBIT) {
              if(regs[i].regmap[r]==SR) wont_dirty_i|=1<<r;
              if(branch_regs[i].regmap[r]==SR) wont_dirty_i|=1<<r;
            }
            if(opcode[i]==0&&opcode2[i]==11&&opcode3[i]==2)
            {
              // RTE instruction (return from interrupt)
              if(regs[i].regmap[r]==15||branch_regs[i].regmap[r]==15) {
                wont_dirty_i|=1<<r;
                will_dirty_i|=1<<r;
              }
              if(regs[i].regmap[r]==SR||branch_regs[i].regmap[r]==SR) {
                wont_dirty_i|=1<<r;
                will_dirty_i|=1<<r;
              }
            }
          }
        }
        if(wr) {
          branch_regs[i].dirty&=wont_dirty_i;
          branch_regs[i].dirty|=will_dirty_i;
        }
      }
      else
      {
        // Internal branch
        if(ba[i]<=start+i*2) {
          // Recursively evaluate backward branches
          if(itype[i]==RJUMP||itype[i]==UJUMP)
          {
            // Unconditional branch
            temp_will_dirty=0;
            temp_wont_dirty=0;
            // Merge in delay slot (will dirty)
            for(r=0;r<HOST_REGS;r++) {
              if(r!=EXCLUDE_REG) {
                if((branch_regs[i].regmap[r]&63)==rt1[i]) temp_will_dirty|=1<<r;
                if((branch_regs[i].regmap[r]&63)==rt2[i]) temp_will_dirty|=1<<r;
                if((branch_regs[i].regmap[r]&63)==rt1[i+1]) temp_will_dirty|=1<<r;
                if((branch_regs[i].regmap[r]&63)==rt2[i+1]) temp_will_dirty|=1<<r;
                if(mac_slot_target(i,branch_regs[i].regmap[r])) temp_will_dirty|=1<<r;
                if((branch_regs[i].regmap[r]&63)>TBIT) temp_will_dirty&=~(1<<r);
                if(branch_regs[i].regmap[r]<0) temp_will_dirty&=~(1<<r);
                if(branch_regs[i].regmap[r]==CCREG) temp_will_dirty|=1<<r;
                if((regs[i].regmap[r]&63)==rt1[i]) temp_will_dirty|=1<<r;
                if((regs[i].regmap[r]&63)==rt2[i]) temp_will_dirty|=1<<r;
                if((regs[i].regmap[r]&63)==rt1[i+1]) temp_will_dirty|=1<<r;
                if((regs[i].regmap[r]&63)==rt2[i+1]) temp_will_dirty|=1<<r;
                if(mac_slot_target(i,regs[i].regmap[r])) temp_will_dirty|=1<<r;
                if((regs[i].regmap[r]&63)>TBIT) temp_will_dirty&=~(1<<r);
                if(regs[i].regmap[r]<0) temp_will_dirty&=~(1<<r);
                if(regs[i].regmap[r]==CCREG) temp_will_dirty|=1<<r;
                if(rt1[i]==TBIT||rt2[i]==TBIT||rt1[i+1]==TBIT||rt2[i+1]==TBIT) {
                  if(regs[i].regmap[r]==SR) temp_will_dirty|=1<<r;
                  if(branch_regs[i].regmap[r]==SR) temp_will_dirty|=1<<r;
                }
              }
            }
          } else {
            // Conditional branch (not taken case)
            temp_will_dirty=will_dirty_next;
            temp_wont_dirty=wont_dirty_next;
            // Merge in delay slot (will dirty)
            for(r=0;r<HOST_REGS;r++) {
              if(r!=EXCLUDE_REG) {
                if(itype[i]==SJUMP) {
                  // Only /S instructions have a delay slot
                  if((branch_regs[i].regmap[r]&63)==rt1[i]) temp_will_dirty|=1<<r;
                  if((branch_regs[i].regmap[r]&63)==rt2[i]) temp_will_dirty|=1<<r;
                  if((branch_regs[i].regmap[r]&63)==rt1[i+1]) temp_will_dirty|=1<<r;
                  if((branch_regs[i].regmap[r]&63)==rt2[i+1]) temp_will_dirty|=1<<r;
                  if(mac_slot_target(i,branch_regs[i].regmap[r])) temp_will_dirty|=1<<r;
                  if((branch_regs[i].regmap[r]&63)>TBIT) temp_will_dirty&=~(1<<r);
                  if(branch_regs[i].regmap[r]==CCREG) temp_will_dirty|=1<<r;
                  if((regs[i].regmap[r]&63)==rt1[i+1]) temp_will_dirty|=1<<r;
                  if((regs[i].regmap[r]&63)==rt2[i+1]) temp_will_dirty|=1<<r;
                  if(mac_slot_target(i,regs[i].regmap[r])) temp_will_dirty|=1<<r;
                  if((regs[i].regmap[r]&63)>TBIT) temp_will_dirty&=~(1<<r);
                  if(regs[i].regmap[r]<0) temp_will_dirty&=~(1<<r);
                  if(regs[i].regmap[r]==CCREG) temp_will_dirty|=1<<r;
                  if(rt1[i]==TBIT||rt2[i]==TBIT||rt1[i+1]==TBIT||rt2[i+1]==TBIT) {
                    if(regs[i].regmap[r]==SR) temp_will_dirty|=1<<r;
                    if(branch_regs[i].regmap[r]==SR) temp_will_dirty|=1<<r;
                  }
                }
              }
            }
          }
          // Merge in delay slot (wont dirty)
          for(r=0;r<HOST_REGS;r++) {
            if(r!=EXCLUDE_REG) {
              if((regs[i].regmap[r]&63)==rt1[i]) temp_wont_dirty|=1<<r;
              if((regs[i].regmap[r]&63)==rt2[i]) temp_wont_dirty|=1<<r;
              if((regs[i].regmap[r]&63)==rt1[i+1]) temp_wont_dirty|=1<<r;
              if((regs[i].regmap[r]&63)==rt2[i+1]) temp_wont_dirty|=1<<r;
              if(mac_slot_target(i,regs[i].regmap[r])) temp_wont_dirty|=1<<r;
              if(regs[i].regmap[r]==CCREG) temp_wont_dirty|=1<<r;
              if((branch_regs[i].regmap[r]&63)==rt1[i]) temp_wont_dirty|=1<<r;
              if((branch_regs[i].regmap[r]&63)==rt2[i]) temp_wont_dirty|=1<<r;
              if((branch_regs[i].regmap[r]&63)==rt1[i+1]) temp_wont_dirty|=1<<r;
              if((branch_regs[i].regmap[r]&63)==rt2[i+1]) temp_wont_dirty|=1<<r;
              if(mac_slot_target(i,branch_regs[i].regmap[r])) temp_wont_dirty|=1<<r;
              if(branch_regs[i].regmap[r]==CCREG) temp_wont_dirty|=1<<r;
              if(rt1[i]==TBIT||rt2[i]==TBIT||rt1[i+1]==TBIT||rt2[i+1]==TBIT) {
                if(regs[i].regmap[r]==SR) temp_wont_dirty|=1<<r;
                if(branch_regs[i].regmap[r]==SR) temp_wont_dirty|=1<<r;
              }
            }
          }
          // Deal with changed mappings
          if(i<iend) {
            for(r=0;r<HOST_REGS;r++) {
              if(r!=EXCLUDE_REG) {
                if(regs[i].regmap[r]!=regmap_pre[i][r]) {
                  temp_will_dirty&=~(1<<r);
                  temp_wont_dirty&=~(1<<r);
                  if((regmap_pre[i][r]&63)>=0 && (regmap_pre[i][r]&63)<TBIT) {
                    temp_will_dirty|=((unneeded_reg[i]>>(regmap_pre[i][r]&63))&1)<<r;
                    temp_wont_dirty|=((unneeded_reg[i]>>(regmap_pre[i][r]&63))&1)<<r;
                  } else {
                    temp_will_dirty|=1<<r;
                    temp_wont_dirty|=1<<r;
                  }
                }
              }
            }
          }
          if(wr) {
            will_dirty[i]=temp_will_dirty;
            wont_dirty[i]=temp_wont_dirty;
            clean_registers((ba[i]-start)>>1,i-1,0);
          }else{
            // Limit recursion.  It can take an excessive amount
            // of time if there are a lot of nested loops.
            will_dirty[(ba[i]-start)>>1]=0;
            wont_dirty[(ba[i]-start)>>1]=-1;
          }
        }
        /*else*/ if(1)
        {
          if(itype[i]==RJUMP||itype[i]==UJUMP)
          {
            // Unconditional branch
            will_dirty_i=0;
            wont_dirty_i=0;
            for(r=0;r<HOST_REGS;r++) {
              if(r!=EXCLUDE_REG) {
                if(branch_regs[i].regmap[r]==regs[(ba[i]-start)>>1].regmap_entry[r]) {
                  will_dirty_i|=will_dirty[(ba[i]-start)>>1]&(1<<r);
                  wont_dirty_i|=wont_dirty[(ba[i]-start)>>1]&(1<<r);
                }
                if(branch_regs[i].regmap[r]>=0) {
                  will_dirty_i|=((unneeded_reg[(ba[i]-start)>>1]>>branch_regs[i].regmap[r])&1)<<r;
                  wont_dirty_i|=((unneeded_reg[(ba[i]-start)>>1]>>branch_regs[i].regmap[r])&1)<<r;
                }
              }
            }
            // Merge in delay slot
            for(r=0;r<HOST_REGS;r++) {
              if(r!=EXCLUDE_REG) {
                if((branch_regs[i].regmap[r]&63)==rt1[i]) will_dirty_i|=1<<r;
                if((branch_regs[i].regmap[r]&63)==rt2[i]) will_dirty_i|=1<<r;
                if((branch_regs[i].regmap[r]&63)==rt1[i+1]) will_dirty_i|=1<<r;
                if((branch_regs[i].regmap[r]&63)==rt2[i+1]) will_dirty_i|=1<<r;
                if(mac_slot_target(i,branch_regs[i].regmap[r])) will_dirty_i|=1<<r;
                if((branch_regs[i].regmap[r]&63)>TBIT) will_dirty_i&=~(1<<r);
                if(branch_regs[i].regmap[r]<0) will_dirty_i&=~(1<<r);
                if(branch_regs[i].regmap[r]==CCREG) will_dirty_i|=1<<r;
                if((regs[i].regmap[r]&63)==rt1[i]) will_dirty_i|=1<<r;
                if((regs[i].regmap[r]&63)==rt2[i]) will_dirty_i|=1<<r;
                if((regs[i].regmap[r]&63)==rt1[i+1]) will_dirty_i|=1<<r;
                if((regs[i].regmap[r]&63)==rt2[i+1]) will_dirty_i|=1<<r;
                if(mac_slot_target(i,regs[i].regmap[r])) will_dirty_i|=1<<r;
                if((regs[i].regmap[r]&63)>TBIT) will_dirty_i&=~(1<<r);
                if(regs[i].regmap[r]<0) will_dirty_i&=~(1<<r);
                if(regs[i].regmap[r]==CCREG) will_dirty_i|=1<<r;
                if(rt1[i]==TBIT||rt2[i]==TBIT||rt1[i+1]==TBIT||rt2[i+1]==TBIT) {
                  if(regs[i].regmap[r]==SR) will_dirty_i|=1<<r;
                  if(branch_regs[i].regmap[r]==SR) will_dirty_i|=1<<r;
                }
              }
            }
          } else {
            // Conditional branch
            will_dirty_i=will_dirty_next;
            wont_dirty_i=wont_dirty_next;
            for(r=0;r<HOST_REGS;r++) {
              if(r!=EXCLUDE_REG) {
                signed char target_reg=(itype[i]==CJUMP)?regs[i].regmap[r]:branch_regs[i].regmap[r];
                if(target_reg==regs[(ba[i]-start)>>1].regmap_entry[r]) {
                  will_dirty_i&=will_dirty[(ba[i]-start)>>1]&(1<<r);
                  wont_dirty_i|=wont_dirty[(ba[i]-start)>>1]&(1<<r);
                }
                else if(target_reg>=0) {
                  will_dirty_i&=((unneeded_reg[(ba[i]-start)>>1]>>target_reg)&1)<<r;
                  wont_dirty_i|=((unneeded_reg[(ba[i]-start)>>1]>>target_reg)&1)<<r;
                }
              }
            }
            // Merge in delay slot
            for(r=0;r<HOST_REGS;r++) {
              if(r!=EXCLUDE_REG) {
                if(itype[i]==SJUMP) {
                  // Only /S branches have delay slots
                  if((branch_regs[i].regmap[r]&63)==rt1[i]) will_dirty_i|=1<<r;
                  if((branch_regs[i].regmap[r]&63)==rt2[i]) will_dirty_i|=1<<r;
                  if((branch_regs[i].regmap[r]&63)==rt1[i+1]) will_dirty_i|=1<<r;
                  if((branch_regs[i].regmap[r]&63)==rt2[i+1]) will_dirty_i|=1<<r;
                  if(mac_slot_target(i,branch_regs[i].regmap[r])) will_dirty_i|=1<<r;
                  if((branch_regs[i].regmap[r]&63)>TBIT) will_dirty_i&=~(1<<r);
                  if(branch_regs[i].regmap[r]<0) will_dirty_i&=~(1<<r);
                  if(branch_regs[i].regmap[r]==CCREG) will_dirty_i|=1<<r;
                  if((regs[i].regmap[r]&63)==rt1[i+1]) will_dirty_i|=1<<r;
                  if((regs[i].regmap[r]&63)==rt2[i+1]) will_dirty_i|=1<<r;
                  if(mac_slot_target(i,regs[i].regmap[r])) will_dirty_i|=1<<r;
                  if((regs[i].regmap[r]&63)>TBIT) will_dirty_i&=~(1<<r);
                  if(regs[i].regmap[r]<0) will_dirty_i&=~(1<<r);
                  if(regs[i].regmap[r]==CCREG) will_dirty_i|=1<<r;
                  if(rt1[i]==TBIT||rt2[i]==TBIT||rt1[i+1]==TBIT||rt2[i+1]==TBIT) {
                    if(regs[i].regmap[r]==SR) will_dirty_i|=1<<r;
                    if(branch_regs[i].regmap[r]==SR) will_dirty_i|=1<<r;
                  }
                }
              }
            }
          }
          // Merge in delay slot (won't dirty)
          for(r=0;r<HOST_REGS;r++) {
            if(r!=EXCLUDE_REG) {
              if((regs[i].regmap[r]&63)==rt1[i]) wont_dirty_i|=1<<r;
              if((regs[i].regmap[r]&63)==rt2[i]) wont_dirty_i|=1<<r;
              if((regs[i].regmap[r]&63)==rt1[i+1]) wont_dirty_i|=1<<r;
              if((regs[i].regmap[r]&63)==rt2[i+1]) wont_dirty_i|=1<<r;
              if(mac_slot_target(i,regs[i].regmap[r])) wont_dirty_i|=1<<r;
              if(regs[i].regmap[r]==CCREG) wont_dirty_i|=1<<r;
              if((branch_regs[i].regmap[r]&63)==rt1[i]) wont_dirty_i|=1<<r;
              if((branch_regs[i].regmap[r]&63)==rt2[i]) wont_dirty_i|=1<<r;
              if((branch_regs[i].regmap[r]&63)==rt1[i+1]) wont_dirty_i|=1<<r;
              if((branch_regs[i].regmap[r]&63)==rt2[i+1]) wont_dirty_i|=1<<r;
              if(mac_slot_target(i,branch_regs[i].regmap[r])) wont_dirty_i|=1<<r;
              if(branch_regs[i].regmap[r]==CCREG) wont_dirty_i|=1<<r;
              if(rt1[i]==TBIT||rt2[i]==TBIT||rt1[i+1]==TBIT||rt2[i+1]==TBIT) {
                if(regs[i].regmap[r]==SR) wont_dirty_i|=1<<r;
                if(branch_regs[i].regmap[r]==SR) wont_dirty_i|=1<<r;
              }
            }
          }
          if(wr) {
            branch_regs[i].dirty&=wont_dirty_i;
            branch_regs[i].dirty|=will_dirty_i;
          }
        }
      }
    }
    else if(itype[i]==SYSCALL) // FIXME
    {
      // SYSCALL instruction (software interrupt)
      will_dirty_i=0;
      wont_dirty_i=0;
    }
    will_dirty_next=will_dirty_i;
    wont_dirty_next=wont_dirty_i;
    // A register free in the current map (-1) ends up not "will dirty", and
    // "won't dirty" only if an instruction's target is (-1&63): no need to
    // test each one
    freem=0;
    for(r=0;r<HOST_REGS;r++)
      if(r!=EXCLUDE_REG&&regs[i].regmap[r]==-1) freem|=1<<r;
    will_dirty_i&=~freem;
    if(rt1[i]==(-1&63)||rt2[i]==(-1&63)||
       (i>istart&&itype[i]!=RJUMP&&itype[i]!=UJUMP&&itype[i]!=CJUMP&&itype[i]!=SJUMP&&
        (rt1[i-1]==(-1&63)||rt2[i-1]==(-1&63))))
      wont_dirty_i|=freem;
    for(m=~freem&((1<<HOST_REGS)-1);m;m&=m-1) {
      r=__builtin_ctz(m);
      if(r!=EXCLUDE_REG) {
        if((regs[i].regmap[r]&63)==rt1[i]) will_dirty_i|=1<<r;
        if((regs[i].regmap[r]&63)==rt2[i]) will_dirty_i|=1<<r;
        if(rt1[i]==TBIT||rt2[i]==TBIT)
          if(regs[i].regmap[r]==SR) will_dirty_i|=1<<r;
        if((regs[i].regmap[r]&63)>TBIT) will_dirty_i&=~(1<<r);
        if(regs[i].regmap[r]<0) will_dirty_i&=~(1<<r);
        if(regs[i].regmap[r]==CCREG) will_dirty_i|=1<<r;
        if((regs[i].regmap[r]&63)==rt1[i]) wont_dirty_i|=1<<r;
        if((regs[i].regmap[r]&63)==rt2[i]) wont_dirty_i|=1<<r;
        if(rt1[i]==TBIT||rt2[i]==TBIT)
          if(regs[i].regmap[r]==SR) wont_dirty_i|=1<<r;
        if(regs[i].regmap[r]==CCREG) wont_dirty_i|=1<<r;
        if(itype[i]==COMPLEX)
        {
          if((opcode[i]|4)==4&&opcode2[i]==15) { // MAC.L/MAC.W
            if(regs[i].regmap[r]==MACL||regs[i].regmap[r]==MACH) {
              wont_dirty_i|=1<<r;
              will_dirty_i|=1<<r;
            }
          }
        }
        if(i>istart) {
          if(itype[i]!=RJUMP&&itype[i]!=UJUMP&&itype[i]!=CJUMP&&itype[i]!=SJUMP) 
          {
            // Don't store a register immediately after writing it,
            // may prevent dual-issue.
            if((regs[i].regmap[r]&63)==rt1[i-1]) wont_dirty_i|=1<<r;
            if((regs[i].regmap[r]&63)==rt2[i-1]) wont_dirty_i|=1<<r;
          }
        }
      }
    }
    // Save it
    will_dirty[i]=will_dirty_i;
    wont_dirty[i]=wont_dirty_i;
    // Mark registers that won't be dirtied as not dirty
    if(wr) {
      regs[i].dirty|=will_dirty_i;
      regs[i].dirty&=wont_dirty_i;
      if(itype[i]==RJUMP||itype[i]==UJUMP||itype[i]==SJUMP)
      {
        if(i<iend-1&&itype[i]!=RJUMP&&itype[i]!=UJUMP) {
          for(r=0;r<HOST_REGS;r++) {
            if(r!=EXCLUDE_REG) {
              if(regs[i].regmap[r]==regmap_pre[i+2][r]) {
                regs[i+2].wasdirty&=wont_dirty_i|~(1<<r);
              }
            }
          }
        }
      }
      else
      {
        if(i<iend) {
          for(r=0;r<HOST_REGS;r++) {
            if(r!=EXCLUDE_REG) {
              if(regs[i].regmap[r]==regmap_pre[i+1][r]) {
                regs[i+1].wasdirty&=wont_dirty_i|~(1<<r);
              }
            }
          }
        }
      }
    }
    // Deal with changed mappings
    temp_will_dirty=will_dirty_i;
    temp_wont_dirty=wont_dirty_i;
    // registers free in both maps keep their will/won't bits: only wasdirty
    // changes for them, the same way for all
    freem=0;
    for(r=0;r<HOST_REGS;r++)
      if(r!=EXCLUDE_REG&&(regs[i].regmap[r]&regmap_pre[i][r])==-1) freem|=1<<r;
    if(wr) {
      regs[i].wasdirty&=wont_dirty_i|~freem;
      regs[i].wasdirty|=will_dirty_i&freem;
    }
    for(m=~freem&((1<<HOST_REGS)-1);m;m&=m-1) {
      r=__builtin_ctz(m);
      if(r!=EXCLUDE_REG) {
        int nr;
        if(regs[i].regmap[r]==regmap_pre[i][r]) {
          if(wr) {
            regs[i].wasdirty&=wont_dirty_i|~(1<<r);
            regs[i].wasdirty|=will_dirty_i&(1<<r);
          }
        }
        else if(regmap_pre[i][r]>=0&&(nr=get_reg(regs[i].regmap,regmap_pre[i][r]))>=0) {
          // Register moved to a different register
          will_dirty_i&=~(1<<r);
          wont_dirty_i&=~(1<<r);
          will_dirty_i|=((temp_will_dirty>>nr)&1)<<r;
          wont_dirty_i|=((temp_wont_dirty>>nr)&1)<<r;
          if(wr) {
            regs[i].wasdirty&=wont_dirty_i|~(1<<r);
            regs[i].wasdirty|=will_dirty_i&(1<<r);
          }
        }
        else {
          will_dirty_i&=~(1<<r);
          wont_dirty_i&=~(1<<r);
          if((regmap_pre[i][r]&63)>=0 && (regmap_pre[i][r]&63)<TBIT) {
            will_dirty_i|=((unneeded_reg[i]>>(regmap_pre[i][r]&63))&1)<<r;
            wont_dirty_i|=((unneeded_reg[i]>>(regmap_pre[i][r]&63))&1)<<r;
          } else {
            wont_dirty_i|=1<<r;
          }
        }
      }
    }
  }
}

  /* disassembly */
void disassemble_inst(int i)
{
    if (bt[i]) printf("*"); else printf(" ");
    switch(itype[i]) {
      case UJUMP:
      case CJUMP:
      case SJUMP:
        printf (" %x: %s %8x\n",start+i*2,insn[i],ba[i]);break;
      case RJUMP:
        printf (" %x: %s r%d\n",start+i*2,insn[i],rs1[i]);break;
      case IMM8:
        printf (" %x: %s #%d,r%d\n",start+i*2,insn[i],imm[i],opcode[i]==14?rt1[i]:rs1[i]);
        break;
      case LOAD:
        switch(addrmode[i])
        {
          case REGIND:
            printf (" %x: %s @r%d,r%d\n",start+i*2,insn[i],rs1[i],rt1[i]);
            break;
          case POSTINC:
            printf (" %x: %s @r%d+,r%d\n",start+i*2,insn[i],rs1[i],rt1[i]);
            break;
          case PREDEC:
            printf (" %x: %s @-r%d,r%d\n",start+i*2,insn[i],rs1[i],rt1[i]);
            break;
          case DUALIND:
            printf (" %x: %s @(R0,r%d),r%d\n",start+i*2,insn[i],rs1[i],rt1[i]);
            break;
          case GBRIND:
            printf (" %x: %s #%d,@(R0,GBR)\n",start+i*2,insn[i],imm[i]);
            break;
          case GBRDISP:
            printf (" %x: %s @(%d,GBR),r%d\n",start+i*2,insn[i],imm[i],rt1[i]);
            break;
          case REGDISP:
            printf (" %x: %s @(%d,r%d),r%d\n",start+i*2,insn[i],imm[i],rs1[i],rt1[i]);
            break;
        }
        break;
      case STORE:
        switch(addrmode[i])
        {
          case REGIND:
            printf (" %x: %s r%d,@r%d\n",start+i*2,insn[i],rs1[i],rs2[i]);
            break;
          case POSTINC:
            printf (" %x: %s r%d,@r%d+\n",start+i*2,insn[i],rs1[i],rs2[i]);
            break;
          case PREDEC:
            printf (" %x: %s r%d,@-r%d\n",start+i*2,insn[i],rs1[i],rs2[i]);
            break;
          case DUALIND:
            printf (" %x: %s r%d,@(R0,r%d)\n",start+i*2,insn[i],rs1[i],rs2[i]);
            break;
          case GBRDISP:
            printf (" %x: %s r%d,@(%d,GBR)\n",start+i*2,insn[i],rs1[i],imm[i]);
            break;
          case REGDISP:
            printf (" %x: %s r%d,@(%d,r%d)\n",start+i*2,insn[i],rs1[i],imm[i],rs2[i]);
            break;
        }
        break;
      case RMW:
        switch(addrmode[i])
        {
          case REGIND:
            printf (" %x: %s @r%d\n",start+i*2,insn[i],rs1[i]);
            break;
          case GBRIND:
            printf (" %x: %s #%d,@(R0,GBR)\n",start+i*2,insn[i],imm[i]);
            break;
        }
        break;
      case PCREL:
        printf (" %x: %s @(%x,PC),r%d (PC+%d=%x)",start+i*2,insn[i],imm[i],rt1[i],imm[i],((start+i*2+4)&(opcode[i]==9?~1:~3))+imm[i]);
        if (opcode[i]==9 && (unsigned)(i+(imm[i]>>1))<slen)
          printf(" [%x]\n",(s16)source[((start+i*2+4)+imm[i]-start)>>1]); // MOV.W
        else if (opcode[i]==13 && (unsigned)(i+(imm[i]>>1))<slen)
          printf(" [%8x]\n",((u32)source[(((start+i*2+4)&~3)+imm[i]-start)>>1]<<16)+source[(((start+i*2+4)&~3)+imm[i]+2-start)>>1]); // MOV.L
        else printf("\n");
        if (opcode[i]==13 && (unsigned)(i+(imm[i]>>1))<slen)
          if(((u32)source[(((start+i*2+4)&~3)+imm[i]-start)>>1]<<16)+source[(((start+i*2+4)&~3)+imm[i]+2-start)>>1]-(start+i*2)<(unsigned)1024)
            printf("Within 1024\n");
        break;
      case ALU:
        if(rs1[i]<0&&rs2[i]<0) // XOR reg,reg case
          printf (" %x: %s r%d,r%d\n",start+i*2,insn[i],rt1[i],rt1[i]);          
        else if(rs2[i]>=0&&rs2[i]!=TBIT)
          printf (" %x: %s r%d,r%d\n",start+i*2,insn[i],rs1[i],rs2[i]);
        else if(rt1[i]!=rs1[i])
          printf (" %x: %s r%d,r%d\n",start+i*2,insn[i],rs1[i],rt1[i]);
        else
          printf (" %x: %s r%d\n",start+i*2,insn[i],rs1[i]);
        break;
      case MULTDIV:
        printf (" %x: %s r%d,r%d\n",start+i*2,insn[i],rs1[i],rs2[i]);
        break;
      case SHIFTIMM:
        if(rs2[i]>=0) printf (" %x: %s r%d,r%d #%d\n",start+i*2,insn[i],rs1[i],rs2[i],imm[i]);
        else printf (" %x: %s r%d #%d\n",start+i*2,insn[i],rt1[i],imm[i]);
        break;
      case MOV:
        printf (" %x: %s r%d,r%d\n",start+i*2,insn[i],rs1[i],rt1[i]);
        break;
      case EXT:
        printf (" %x: %s r%d,r%d\n",start+i*2,insn[i],rs1[i],rt1[i]);
        break;
      case FLAGS:
        if(opcode2[i]==9) printf (" %x: %s r%d\n",start+i*2,insn[i],rt1[i]);
        else printf (" %x: %s\n",start+i*2,insn[i]);
        break;
      case COMPLEX:
        printf (" %x: %s r%d,r%d\n",start+i*2,insn[i],rs1[i],rs2[i]);
        break;
      case DATA:
        printf (" %x: WORD %4x\n",start+i*2,source[i]&0xFFFF); // Constant data
        break;
      default:
        printf (" %x: %s\n",start+i*2,insn[i]);
    }
}

int sh2_dynarec_init_failed; /* PERFDIAG diag9: glue disables the dynarec when set */
void sh2_dynarec_init()
{
  sh2_dynarec_init_failed = 0; /* PERFDIAG diag9 */
  diag30_idle_skip_off |= getenv("YAB_DYNAREC_IDLE") && !atoi(getenv("YAB_DYNAREC_IDLE")); /* PERFDIAG diag30: keep menu toggle set before init */
  drc_junk = getenv("YAB_DRC_JUNK") ? atoi(getenv("YAB_DRC_JUNK")) : 0;
  drc_stubs = getenv("YAB_DRC_STUBS") && atoi(getenv("YAB_DRC_STUBS"));
  drc_slice_tenths = getenv("YAB_SLICE_TENTHS") ? atoi(getenv("YAB_SLICE_TENTHS")) : 5;
  if (drc_slice_tenths < 1) drc_slice_tenths = 1;
#ifndef DRC_64
  drc_junk = drc_stubs = 0;
#endif
  int n;
  out=(u8 *)BASE_ADDR;
#if defined(__arm__) || defined(DRC_64)
  // The code buffer is a page-aligned array in our own .bss (see
  // linkage_arm.s); make it executable in place rather than mapping over it.
  if (mprotect (out, 1<<TARGET_SIZE_2,
                PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {printf("mprotect() failed\n"); sh2_dynarec_init_failed = 1; /* PERFDIAG diag9 */}
#else
  if (mmap (out, 1<<TARGET_SIZE_2,
            PROT_READ | PROT_WRITE | PROT_EXEC,
            MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS,
            -1, 0) <= 0) {printf("mmap() failed\n");}
#endif
  // Blocks from a previous session (YabauseInit is re-run on reset) point
  // into the buffer that is about to be reused
  for(n=0;n<2048;n++) ll_clear(jump_in+n);
  for(n=0;n<2048;n++) ll_clear(jump_out+n);
  for(n=0;n<2048;n++) ll_clear(jump_dirty+n);
  for(n=0;n<131072;n++)
    cached_code[n]=0;
  for(n=0;n<262144;n++)
    cached_code_words[n]=0;
  for(n=0;n<65536;n++)
    hash_table[n][0]=hash_table[n][2]=-1;
  memset(mini_ht_master,-1,sizeof(mini_ht_master));
  memset(mini_ht_slave,-1,sizeof(mini_ht_slave));
  memset(restore_candidate,0,sizeof(restore_candidate));
  memset(write_hot_until,0,sizeof(write_hot_until));
  copy=shadow;
  expirep=16384; // Expiry pointer, +2 blocks
  literalcount=0;
  stop_after_jal=0;
#if !defined(__arm__) && !defined(DRC_64)
  if (mmap ((void *)0x80000000, 4194304,
            PROT_READ | PROT_WRITE,
            MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS,
            -1, 0) <= 0) {printf("mmap() failed\n");}
#endif

  // This has to be done after BiosRom etc are allocated
  for(n=0;n<1048576;n++) {
    if(n<0x100) {
      #ifdef POINTERS_64BIT
      memory_map[n]=(((u64)BiosRom-((n<<12)&0x80000))>>2)|0x4000000000000000LL;
      #else
      memory_map[n]=(((u32)BiosRom-((n<<12)&0x80000))>>2)|0x40000000;
      #endif
    }else
    if(n>=0x0200&&n<0x0300) {
      #ifdef POINTERS_64BIT
      memory_map[n]=((u64)LowWram-((n<<12)&0xFFF00000))>>2;
      #else
      memory_map[n]=((pointer)LowWram-((n<<12)&0xFFF00000))>>2;
      #endif
    }else
    if(n>=0x6000&&n<0x8000) {
      #ifdef POINTERS_64BIT
      memory_map[n]=((u64)HighWram-((n<<12)&0xFFF00000))>>2;
      #else
      memory_map[n]=((pointer)HighWram-((n<<12)&0xFFF00000))>>2;
      #endif
    }else
    if(n>=0x20200&&n<0x20300) {
      #ifdef POINTERS_64BIT
      memory_map[n]=((u64)LowWram-((n<<12)&0xFFF00000))>>2;
      #else
      memory_map[n]=((pointer)LowWram-((n<<12)&0xFFF00000))>>2;
      #endif
    }else
    if(n>=0x26000&&n<0x28000) {
      #ifdef POINTERS_64BIT
      memory_map[n]=((u64)HighWram-((n<<12)&0xFFF00000))>>2;
      #else
      memory_map[n]=((pointer)HighWram-((n<<12)&0xFFF00000))>>2;
      #endif
    }else
      memory_map[n]=-1LL;
  }

  master_cc=slave_cc=0;
  slave_ip=(void *)0; // Slave not running, go directly to interrupt handler
  CurrentSH2=MSH2;

  arch_init();
}

void SH2DynarecReset(SH2_struct *context) {
  icache_shadow_page=-1;
  cachefix_flags=-1;

  if(context==MSH2) master_cc=0;
  if(context==SSH2) { slave_ip=(void*)0; slave_cc=0; }
}

void sh2_dynarec_cleanup()
{
  int n;
#if defined(__arm__) || defined(DRC_64)
  // The code buffer is part of our .bss (see sh2_dynarec_init): unmapping it
  // took the pages away from under the library, so the next access (and a
  // later sh2_dynarec_init for another game) faulted. Just drop exec rights.
  if (mprotect ((void *)BASE_ADDR, 1<<TARGET_SIZE_2, PROT_READ | PROT_WRITE) != 0) {printf("mprotect() failed\n");}
  // The next sh2_dynarec_init starts the buffer over and rebuilds the memory
  // map entry by entry: their pages go back to the system between games
  YabReleasePages((void *)BASE_ADDR, 1<<TARGET_SIZE_2);
  YabReleasePages(memory_map, sizeof(memory_map));
#else
  if (munmap ((void *)BASE_ADDR, 1<<TARGET_SIZE_2) < 0) {printf("munmap() failed\n");}
#endif
  for(n=0;n<2048;n++) ll_clear(jump_in+n);
  for(n=0;n<2048;n++) ll_clear(jump_out+n);
  for(n=0;n<2048;n++) ll_clear(jump_dirty+n);
}

/* Code in VDP1 RAM (Fighting Vipers) or VDP2 VRAM (Virtua Cop 2 keeps a
   routine there). Those regions are stored as big-endian bytes, while
   blocks are compiled from (and checked against) host-order halfwords like
   work RAM, so code there is compiled from a host-order shadow of the
   region. Every 4 KB page that has been shadowed is kept up to date on
   writes (SH2DynarecVramWrite), which also invalidates the page's blocks,
   as a write to code in work RAM does. */
static u16 vram_shadow[2][0x40000];
static u32 vram_shadow_pages[2][4];       // 128 pages of 4 KB per region
int vram_shadow_any;                      // any page shadowed yet
extern u8 *Vdp1Ram, *Vdp2Ram;

static void vram_shadow_fill(int r, u32 off, u32 len)
{
  /* PERFDIAG diag9: Mednafen VRAM is uint16 (T2), not big-endian bytes,
     so read guest bytes through the glue helper. */
  u32 i;
  for(i=off&~1;i<off+len&&i<0x80000;i+=2)
    vram_shadow[r][i>>1]=(DynarecGlueVramByte(r,i)<<8)|DynarecGlueVramByte(r,i+1);
}

static u16 *vram_shadow_source(int r, u32 off)
{
  u32 first=off>>12, last=(off+0x3FFF)>>12, p;
  if(last>127) last=127;
  for(p=first;p<=last;p++) {
    if(!((vram_shadow_pages[r][p>>5]>>(p&31))&1)) {
      vram_shadow_fill(r,p<<12,0x1000);
      vram_shadow_pages[r][p>>5]|=1u<<(p&31);
    }
  }
  vram_shadow_any=1;
  return &vram_shadow[r][off>>1];
}

static void vram_shadow_refresh(void)
{
  int r;
  u32 p;
  for(r=0;r<2;r++)
    for(p=0;p<128;p++)
      if((vram_shadow_pages[r][p>>5]>>(p&31))&1)
        vram_shadow_fill(r,p<<12,0x1000);
}

/* A write of size bytes at offset addr of VDP1 RAM (r=0) or VDP2 VRAM (r=1) */
void SH2DynarecVramWrite(int r, u32 addr, u32 size)
{
  u32 p=addr>>12, base, m;
  if(!((vram_shadow_pages[r][p>>5]>>(p&31))&1)) return;
  vram_shadow_fill(r,addr,size);
  base=r?0x05E00000:0x05C00000;
  // every address the page can be reached at: cache-through mirror, and the
  // second half of VDP2 VRAM's 1 MB area
  for(m=0;m<(r?4u:2u);m++) {
    u32 v=(base+addr+((m&2)?0x80000:0))^((m&1)?0x20000000:0);
    if((cached_code[v>>15]>>((v>>12)&7))&1) invalidate_blocks(v>>12,v>>12);
  }
}

// Pass 4: cull unused host registers (needed_reg[], and drop allocations
// that are never used). A host register that holds nothing in the maps a
// loop below tests (-1 in each) can only be affected through values that
// are the same for every such register, so those loops work out that
// effect once per instruction and run their per-register tests only for
// the occupied registers: the same result in a third of the steps.
static void cull_unused_regs(void)
{
  int i;
  u64 nr=0;
  
  for (i=slen-1;i>=0;i--)
  {
    int hr;
    u32 free_em=0,free_pem=0,m;
    // free_em: entry and current map both -1; free_pem: also the pre map
    for(hr=0;hr<HOST_REGS;hr++) {
      if((regs[i].regmap_entry[hr]&regs[i].regmap[hr])==-1) {
        free_em|=1<<hr;
        if(regmap_pre[i][hr]==-1) free_pem|=1<<hr;
      }
    }
    if(itype[i]==RJUMP||itype[i]==UJUMP||itype[i]==CJUMP||itype[i]==SJUMP)
    {
      if(ba[i]<start || ba[i]>=(start+slen*2))
      {
        // Branch out of this block, don't need anything
        nr=0;
      }
      else
      {
        // Internal branch
        // Need whatever matches the target
        int t=(ba[i]-start)>>1;
        nr=0;
        for(hr=0;hr<HOST_REGS;hr++)
        {
          if(regs[i].regmap_entry[hr]>=0) {
            if(regs[i].regmap_entry[hr]==regs[t].regmap_entry[hr]) nr|=1<<hr;
          }
        }
      }
      // Conditional branch may need registers for following instructions
      if(itype[i]==SJUMP)
      {
        if(i<slen-2) {
          nr|=needed_reg[i+2];
          for(hr=0;hr<HOST_REGS;hr++)
          {
            if(regmap_pre[i+2][hr]>=0&&get_reg(regs[i+2].regmap_entry,regmap_pre[i+2][hr])<0) nr&=~(1<<hr);
          }
        }
      }
      else if(itype[i]==CJUMP)
      {
        if(i<slen-2) {
          nr|=needed_reg[i+1];
          for(hr=0;hr<HOST_REGS;hr++)
          {
            if(regmap_pre[i+1][hr]>=0&&get_reg(regs[i+1].regmap_entry,regmap_pre[i+1][hr])<0) nr&=~(1<<hr);
          }
        }
      }
      // Don't need stuff which is overwritten
      for(hr=0;hr<HOST_REGS;hr++) {
        if(regs[i].regmap[hr]!=regmap_pre[i][hr]) nr&=~(1<<hr);
        if(regs[i].regmap[hr]<0) nr&=~(1<<hr);
      }
      // Merge in delay slot
      if(itype[i]!=CJUMP) {
      if((rt1[i+1]>=0&&rt1[i+1]==(-1&63))||(rt2[i+1]>=0&&rt2[i+1]==(-1&63))) nr&=~(u64)free_pem;
      for(m=~free_pem&((1<<HOST_REGS)-1);m;m&=m-1)
      {
        hr=__builtin_ctz(m);
        // These are overwritten by the delay slot
        if(rt1[i+1]>=0&&rt1[i+1]==(regs[i].regmap[hr]&63)) nr&=~(1<<hr);
        if(rt2[i+1]>=0&&rt2[i+1]==(regs[i].regmap[hr]&63)) nr&=~(1<<hr);
        if(rs1[i+1]>=0&&rs1[i+1]==regmap_pre[i][hr]) nr|=1<<hr;
        if(rs2[i+1]>=0&&rs2[i+1]==regmap_pre[i][hr]) nr|=1<<hr;
        if(rs3[i+1]>=0&&rs3[i+1]==regmap_pre[i][hr]) nr|=1<<hr;
        if(rs1[i+1]>=0&&rs1[i+1]==regs[i].regmap_entry[hr]) nr|=1<<hr;
        if(rs2[i+1]>=0&&rs2[i+1]==regs[i].regmap_entry[hr]) nr|=1<<hr;
        if(rs3[i+1]>=0&&rs3[i+1]==regs[i].regmap_entry[hr]) nr|=1<<hr;
        if(regs[i].regmap_entry[hr]==SR) nr|=1<<hr;
        if(regs[i].regmap[hr]==SR) nr|=1<<hr;
        if(regmap_pre[i][hr]==SR) nr|=1<<hr;
      }
      }
    }
    else if(itype[i]==SYSTEM)
    {
      // TRAPA instruction (software interrupt)
      nr=0;
      for(hr=0;hr<HOST_REGS;hr++)
      {
        // Source registers are needed
        if(regmap_pre[i][hr]==15) nr|=1<<hr;
        if(regmap_pre[i][hr]==SR) nr|=1<<hr;
        if(regmap_pre[i][hr]==VBR) nr|=1<<hr;
        if(regmap_pre[i][hr]==CCREG) nr|=1<<hr;
        if(regs[i].regmap_entry[hr]==15) nr|=1<<hr;
        if(regs[i].regmap_entry[hr]==SR) nr|=1<<hr;
        if(regs[i].regmap_entry[hr]==VBR) nr|=1<<hr;
        if(regs[i].regmap_entry[hr]==CCREG) nr|=1<<hr;
      }
    }
    else // Non-branch
    {
      if(i<slen-1) {
        for(hr=0;hr<HOST_REGS;hr++) {
          if(regs[i].regmap[hr]<0) {nr&=~(1<<hr);continue;}
          if(regmap_pre[i+1][hr]>=0&&get_reg(regs[i+1].regmap_entry,regmap_pre[i+1][hr])<0) nr&=~(1<<hr);
          if(regs[i].regmap[hr]!=regmap_pre[i+1][hr]) nr&=~(1<<hr);
          if(regs[i].regmap[hr]!=regmap_pre[i][hr]) nr&=~(1<<hr);
        }
      }
    }
    if((rt1[i]>=0&&rt1[i]==(-1&63))||(rt2[i]>=0&&rt2[i]==(-1&63))) nr&=~(u64)free_pem;
    for(m=~free_pem&((1<<HOST_REGS)-1);m;m&=m-1)
    {
      hr=__builtin_ctz(m);
      // Overwritten registers are not needed
      if(rt1[i]>=0&&rt1[i]==(regs[i].regmap[hr]&63)) nr&=~(1<<hr);
      if(rt2[i]>=0&&rt2[i]==(regs[i].regmap[hr]&63)) nr&=~(1<<hr);
      // Source registers are needed
      if(rs1[i]>=0&&rs1[i]==regmap_pre[i][hr]) nr|=1<<hr;
      if(rs2[i]>=0&&rs2[i]==regmap_pre[i][hr]) nr|=1<<hr;
      if(rs3[i]>=0&&rs3[i]==regmap_pre[i][hr]) nr|=1<<hr;
      if(rs1[i]>=0&&rs1[i]==regs[i].regmap_entry[hr]) nr|=1<<hr;
      if(rs2[i]>=0&&rs2[i]==regs[i].regmap_entry[hr]) nr|=1<<hr;
      if(rs3[i]>=0&&rs3[i]==regs[i].regmap_entry[hr]) nr|=1<<hr;
      if(regs[i].regmap_entry[hr]==SR) nr|=1<<hr;
      if(regs[i].regmap[hr]==SR) nr|=1<<hr;
      if(regmap_pre[i][hr]==SR) nr|=1<<hr;
      // Don't store a register immediately after writing it,
      // may prevent dual-issue.
      // But do so if this is a branch target, otherwise we
      // might have to load the register before the branch.
      if(i>0&&!bt[i]&&((regs[i].wasdirty>>hr)&1)) {
        if(regmap_pre[i][hr]>=0&&!((unneeded_reg[i]>>regmap_pre[i][hr])&1)) {
          if(rt1[i-1]==(regmap_pre[i][hr]&63)) nr|=1<<hr;
          if(rt2[i-1]==(regmap_pre[i][hr]&63)) nr|=1<<hr;
        }
        if(regs[i].regmap_entry[hr]>=0&&!((unneeded_reg[i]>>regs[i].regmap_entry[hr])&1)) {
          if(rt1[i-1]==(regs[i].regmap_entry[hr]&63)) nr|=1<<hr;
          if(rt2[i-1]==(regs[i].regmap_entry[hr]&63)) nr|=1<<hr;
        }
      }
    }
    // Cycle count is needed at branches.  Assume it is needed at the target too.
    if(i==0||bt[i]||itype[i]==CJUMP||itype[i]==SJUMP) {
      if(regmap_pre[i][HOST_CCREG]==CCREG) nr|=1<<HOST_CCREG;
      if(regs[i].regmap_entry[HOST_CCREG]==CCREG) nr|=1<<HOST_CCREG;
    }
    // Save it
    needed_reg[i]=nr;
    
    // Deallocate unneeded registers. Outside branches, a register free in the
    // entry and current maps is left alone unless every operand and temporary
    // of the instruction is a register (then -1 matches none of them).
    m=0;
    if(itype[i]!=RJUMP&&itype[i]!=UJUMP&&itype[i]!=SJUMP&&itype[i]!=CJUMP) {
      int temp1=-1,temp2=-1;
      if(itype[i]==LOAD || itype[i]==STORE || itype[i]==RMW ||
         itype[i]==PCREL || itype[i]==SYSTEM )
        temp1=MOREG;
      if(itype[i]==COMPLEX&&(opcode[i]|4)==4&&opcode2[i]==15) { // MAC.L/MAC.W
        temp1=MACH;
        temp2=MACL;
      }
      else if(itype[i]==SYSTEM) {
        temp2=CCREG;
      }
      if(i==0||rt1[i]==-1||rt2[i]==-1||rs1[i]==-1||rs2[i]==-1||rs3[i]==-1||temp1==-1||temp2==-1)
        m=free_em;
    }
    for(m=~(u32)nr&~m&((1<<HOST_REGS)-1);m;m&=m-1)
    {
      hr=__builtin_ctz(m);
      {
        if(regs[i].regmap_entry[hr]!=CCREG) regs[i].regmap_entry[hr]=-1;
        if((regs[i].regmap[hr]&63)!=rs1[i] && (regs[i].regmap[hr]&63)!=rs2[i] &&
           (regs[i].regmap[hr]&63)!=rt1[i] && (regs[i].regmap[hr]&63)!=rt2[i] &&
           (regs[i].regmap[hr]&63)!=PTEMP && (regs[i].regmap[hr]&63)!=CCREG)
        {
          if(itype[i]==CJUMP) {
            regs[i].regmap[hr]=-1;
            regs[i].isdoingcp&=~(1<<hr);
            if(i<slen-1) {
              regmap_pre[i+1][hr]=-1;
              regs[i+1].wasdoingcp&=~(1<<hr);
            }
          }
        }
        if(itype[i]==RJUMP||itype[i]==UJUMP||itype[i]==SJUMP)
        {
          int temp1=-1,temp2=-1;
          if(itype[i+1]==LOAD || itype[i+1]==STORE || 
             itype[i+1]==RMW || itype[i+1]==PCREL ||
             itype[i+1]==SYSTEM || source[i]==0x002B /* RTE */ )
            temp1=MOREG;
          // MAC.L/MAC.W in the delay slot: the accumulator (only then: with
          // another slot, MACH/MACL kept here while culled before the branch
          // would be registers never loaded, written back as garbage)
          if(itype[i+1]==COMPLEX&&(opcode[i+1]|4)==4&&opcode2[i+1]==15) {
            temp1=MACH;
            temp2=MACL;
          }
          if(regs[i].regmap[hr]!=rs1[i] && regs[i].regmap[hr]!=rs2[i] && regs[i].regmap[hr]!=rs3[i] && 
             regs[i].regmap[hr]!=rt1[i] && regs[i].regmap[hr]!=rt2[i] &&
             regs[i].regmap[hr]!=rs1[i+1] && regs[i].regmap[hr]!=rs2[i+1] && regs[i].regmap[hr]!=rs3[i+1] &&
             regs[i].regmap[hr]!=rt1[i+1] && regs[i].regmap[hr]!=rt2[i+1] &&
             regs[i].regmap[hr]!=RHASH && regs[i].regmap[hr]!=RHTBL &&
             regs[i].regmap[hr]!=RTEMP && regs[i].regmap[hr]!=PTEMP &&
             regs[i].regmap[hr]!=CCREG &&
             regs[i].regmap[hr]!=temp1 && regs[i].regmap[hr]!=temp2 )
          {
            regs[i].regmap[hr]=-1;
            regs[i].isdoingcp&=~(1<<hr);
            if(branch_regs[i].regmap[hr]!=rs1[i] && branch_regs[i].regmap[hr]!=rs2[i] && branch_regs[i].regmap[hr]!=rs3[i] &&
               branch_regs[i].regmap[hr]!=rt1[i] && branch_regs[i].regmap[hr]!=rt2[i] &&
               branch_regs[i].regmap[hr]!=rs1[i+1] && branch_regs[i].regmap[hr]!=rs2[i+1] && branch_regs[i].regmap[hr]!=rs3[i+1] &&
               branch_regs[i].regmap[hr]!=rt1[i+1] && branch_regs[i].regmap[hr]!=rt2[i+1] &&
               branch_regs[i].regmap[hr]!=RHASH && branch_regs[i].regmap[hr]!=RHTBL &&
               branch_regs[i].regmap[hr]!=RTEMP && branch_regs[i].regmap[hr]!=PTEMP &&
               branch_regs[i].regmap[hr]!=CCREG &&
               branch_regs[i].regmap[hr]!=temp1 && branch_regs[i].regmap[hr]!=temp2)
            {
              branch_regs[i].regmap[hr]=-1;
              branch_regs[i].regmap_entry[hr]=-1;
              if(itype[i]!=RJUMP&&itype[i]!=UJUMP)
              {
                if(i<slen-2) {
                  regmap_pre[i+2][hr]=-1;
                  regs[i+2].wasdoingcp&=~(1<<hr);
                }
              }
            }
          }
        }
        else
        {
          // Non-branch
          if(i>0)
          {
            int temp1=-1,temp2=-1;
            if(itype[i]==LOAD || itype[i]==STORE || itype[i]==RMW ||
               itype[i]==PCREL || itype[i]==SYSTEM )
              temp1=MOREG;
            if(itype[i]==COMPLEX&&(opcode[i]|4)==4&&opcode2[i]==15) { // MAC.L/MAC.W
              temp1=MACH;
              temp2=MACL;
            }
            else if(itype[i]==SYSTEM) {
              temp2=CCREG;
            }
            if(regs[i].regmap[hr]!=rt1[i] && regs[i].regmap[hr]!=rt2[i] &&
               regs[i].regmap[hr]!=rs1[i] && regs[i].regmap[hr]!=rs2[i] &&
               regs[i].regmap[hr]!=rs3[i] &&
               regs[i].regmap[hr]!=temp1 && regs[i].regmap[hr]!=temp2 &&
               regs[i].regmap[hr]!=CCREG)
            {
              if(i<slen-1&&!is_ds[i]) {
                if(regmap_pre[i+1][hr]!=-1 || regs[i].regmap[hr]!=-1)
                if(regmap_pre[i+1][hr]!=regs[i].regmap[hr])
                {
                  printf("fail: %x (%d %d!=%d)\n",start+i*2,hr,regmap_pre[i+1][hr],regs[i].regmap[hr]);
                  assert(regmap_pre[i+1][hr]==regs[i].regmap[hr]);
                }
                regmap_pre[i+1][hr]=-1;
                if(regs[i+1].regmap_entry[hr]==CCREG) regs[i+1].regmap_entry[hr]=-1;
                regs[i+1].wasdoingcp&=~(1<<hr);
              }
              regs[i].regmap[hr]=-1;
              regs[i].isdoingcp&=~(1<<hr);
            }
          }
        }
      }
    }
  }
}

// LDC Rm,SR and LDC.L @Rm+,SR
static int writes_sr(u16 op)
{
  return (op&0xF0FF)==0x400E||(op&0xF0FF)==0x4007;
}

// The exit of a block that ends with a write to SR. The interpreter takes a
// pending interrupt as soon as the mask allows it; compiled code only between
// slices, so code that opens the mask for an instruction or two (Marvel Super
// Heroes vs. Street Fighter's title waits on a flag that way) never let it in.
// Here the registers are written back and the RTE check runs on the next
// address: it returns the handler, or the next address when nothing is due.
static void sr_write_exit(int i)
{
  int hr=get_reg(regs[i-1].regmap,SR);
  store_regs_bt(regs[i-1].regmap,regs[i-1].dirty,-1);
  if(hr>=0) emit_storereg(SR,hr);
  hr=get_reg(regs[i-1].regmap,15);
  if(hr>=0) emit_storereg(15,hr);
  if(regs[i-1].regmap[HOST_CCREG]!=CCREG)
    emit_loadreg(CCREG,HOST_CCREG);
  emit_addimm(HOST_CCREG,CLOCK_DIVIDER*(ccadj[i-1]+1),HOST_CCREG);
  emit_movimm(start+i*2,0);
  emit_call(slave?(pointer)DynarecSlaveRteInterrupts:(pointer)DynarecMasterRteInterrupts);
  emit_jmp(jump_vaddr_reg[slave][0]);
}

/* What a CPU runs where there is nothing to compile: BRA to itself, the game hangs and the frontend
   stays up. A compile that meets a case the recompiler can't handle (drc_fatal) starts over and
   compiles the block as this loop. */
static u16 bra_self[2] = { 0xAFFE, 0x0009 };
/* PERFDIAG diag10: bogus-block diagnostics for the glue. When a block is
   compiled as the BRA-self loop (compile failure or out-of-region jump),
   record it so the glue can blacklist the address and fall back to the
   interpreter instead of spinning in the cached loop forever. */
int drc_bogus_count;
u32 drc_bogus_last_addr;
static jmp_buf drc_bail;
static int drc_compiling, drc_bogus;
void drc_fatal(const char *why)
{
  char msg[128];
  snprintf(msg, sizeof(msg), "SH-2 recompiler: %s at %08X; that CPU stops there", why, start);
  YabSetError(YAB_ERR_OTHER, msg);
  if (drc_compiling && !drc_bogus) longjmp(drc_bail, 1);
  abort();
}
static int sh2_recompile_block_body(int addr);
int sh2_recompile_block(int addr)
{
  u8 *const out0 = out;
  int r;
  YAB_PROF_BEGIN(PROF_SH2_COMPILE);
  if (setjmp(drc_bail)) {
    out = out0;
    drc_bogus = 1;
  }
  drc_compiling = 1;
  r = sh2_recompile_block_body(addr);
  drc_compiling = drc_bogus = 0;
  YAB_PROF_END(PROF_SH2_COMPILE);
  return r;
}
static int sh2_recompile_block_body(int addr)
{
  pointer beginning;
  int hr;
  int ds=0;
  int i,j;
  int done=0;
  unsigned int type,mode,op,op2,op3;
  int illegal;
  unsigned int lastconst=0;
  unsigned int writelimit=0xFFFFFFFF;
  u32 p_constmap[SH2_REGS];
  u32 p_isconst=0;
  int cached_addr;

  assem_debug("NOTCOMPILED: addr = %x -> %x\n", (int)addr, (pointer)out);
  start = (u32)addr&~1;
  slave = (u32)addr&1;
  cached_addr = start&~0x20000000;
  if (drc_bogus) {
    source = bra_self;
    pagelimit = start + 4;
    drc_bogus_count++; drc_bogus_last_addr = start; /* PERFDIAG diag10 */
  }
  else if (cached_addr >= 0x00000000 && cached_addr < 0x00100000) {
    source = (u16 *)((char *)BiosRom+(start & 0x7FFFF));
    pagelimit = (addr|0x7FFFF) + 1;
  }
  else if (cached_addr >= 0x00200000 && cached_addr < 0x00300000) {
    source = (u16 *)((char *)LowWram+(start & 0xFFFFF));
    pagelimit = (addr|0xFFFFF) + 1;
  }
  else if (cached_addr >= 0x06000000 && cached_addr < 0x08000000) {
    source = (u16 *)((char *)HighWram+(start & 0xFFFFF));
    pagelimit = (addr|0xFFFFF) + 1;
    if(slave&&icache_shadow_page>=0&&((cached_addr&0x0FFFFFFF)>>12)==(u32)icache_shadow_page) {
      source = (u16 *)(icache_shadow+(start & 0xFFF));
      pagelimit = (addr|0xFFF) + 1;
    }
  }
  else if ((cached_addr & 0xFFF80000) == 0x05C00000 || (cached_addr & 0xFFF00000) == 0x05E00000) {
    // VDP1 RAM or VDP2 VRAM: compiled from the region's shadow
    int r = (cached_addr & 0x00200000) != 0;
    source = vram_shadow_source(r, start & 0x7FFFF);
    pagelimit = (addr|0x7FFFF) + 1;
  }
  else {
    // Nothing to compile here: an exception or a jump into garbage. Used to
    // exit(), taking the frontend with it; run an endless loop instead
    // (BRA to itself), so the game hangs but RetroArch stays up.
    printf("Compile at bogus memory address: %x \n", (int)addr);
    drc_bogus_count++; drc_bogus_last_addr = start; /* PERFDIAG diag10 */
    source = bra_self;
    pagelimit = start + 4;
  }
  
  alignedsource=(void *)(((pointer)source)&~3);

  /* Pass 1: disassemble */
  /* Pass 2: register dependencies, branch targets */
  /* Pass 3: register allocation */
  /* Pass 4: branch dependencies */
  /* Pass 5: pre-alloc */
  /* Pass 6: optimize clean/dirty state */
  /* Pass 7: identify interrupt return locations */
  /* Pass 8: assembly */
  /* Pass 9: linker */
  /* Pass 10: garbage collection / free memory */

  slen=MAXBLOCK;
  n_backups=n_backed=0;

  /* Pass 1 disassembly */

  for(i=0;i<8;i++) {
    if(recent_writes[i]<writelimit) {
      if(recent_writes[i]>start) writelimit=recent_writes[i];
    }
  }

  for(i=0;!done;i++) {
    bt[i]=0;ooo[i]=0;op2=0;op3=0;mode=0;
    minimum_free_regs[i]=0;
    opcode[i]=op=source[i]>>12;
    strcpy(insn[i],"???"); type=NI;
    switch(op)
    {
      case 0x00:
        op2=source[i]&0xf;
        op3=(source[i]>>4)&0xf;
        switch(op2)
        {
          case 0x02: strcpy(insn[i],"STC"); type=op3<=2?MOV:NI; break;
          case 0x03:
            switch(op3)
            {
              case 0x00: strcpy(insn[i],"BSRF"); type=RJUMP; break;
              case 0x02: strcpy(insn[i],"BRAF"); type=RJUMP; break;
            }
            break;
          case 0x04: strcpy(insn[i],"MOV.B"); type=STORE;mode=DUALIND; break;
          case 0x05: strcpy(insn[i],"MOV.W"); type=STORE;mode=DUALIND; break;
          case 0x06: strcpy(insn[i],"MOV.L"); type=STORE;mode=DUALIND; break;
          case 0x07: strcpy(insn[i],"MUL.L"); type=MULTDIV; break;
          case 0x08:
            switch(op3)
            {
              case 0x00: strcpy(insn[i],"CLRT"); type=(source[i]&0xF00)?NI:FLAGS; break;
              case 0x01: strcpy(insn[i],"SETT"); type=(source[i]&0xF00)?NI:FLAGS; break;
              case 0x02: strcpy(insn[i],"CLRMAC"); type=(source[i]&0xF00)?NI:MULTDIV; break;
            }
            break;
          case 0x09:
            switch(op3)
            {
              case 0x00: strcpy(insn[i],"NOP"); type=(source[i]&0xF00)?NI:NOP; break;
              case 0x01: strcpy(insn[i],"DIV0U"); type=(source[i]&0xF00)?NI:MULTDIV; break;
              case 0x02: strcpy(insn[i],"MOVT"); type=FLAGS; break;
            }
            break;
          case 0x0A: strcpy(insn[i],"STS"); type=op3<=2?MOV:NI; break;
          case 0x0B:
            switch(op3)
            {
              case 0x00: strcpy(insn[i],"RTS"); type=(source[i]&0xF00)?NI:RJUMP; break;
              case 0x01: strcpy(insn[i],"SLEEP"); type=(source[i]&0xF00)?NI:SYSTEM; break;
              case 0x02: strcpy(insn[i],"RTE"); type=(source[i]&0xF00)?NI:RJUMP; break;
            }
            break;
          case 0x0C: strcpy(insn[i],"MOV.B"); type=LOAD;mode=DUALIND; break;
          case 0x0D: strcpy(insn[i],"MOV.W"); type=LOAD;mode=DUALIND; break;
          case 0x0E: strcpy(insn[i],"MOV.L"); type=LOAD;mode=DUALIND; break;
          case 0x0F: strcpy(insn[i],"MAC.L"); type=COMPLEX; break;
        }
        break;
      case 0x01: strcpy(insn[i],"MOV.L"); type=STORE;mode=REGDISP;op2=2; break;
      case 0x02:
        op2=source[i]&0xf;
        switch(op2)
        {
          case 0x00: strcpy(insn[i],"MOV.B"); type=STORE;mode=REGIND; break;
          case 0x01: strcpy(insn[i],"MOV.W"); type=STORE;mode=REGIND; break;
          case 0x02: strcpy(insn[i],"MOV.L"); type=STORE;mode=REGIND; break;
          case 0x04: strcpy(insn[i],"MOV.B"); type=STORE;mode=PREDEC; break;
          case 0x05: strcpy(insn[i],"MOV.W"); type=STORE;mode=PREDEC; break;
          case 0x06: strcpy(insn[i],"MOV.L"); type=STORE;mode=PREDEC; break;
          case 0x07: strcpy(insn[i],"DIV0S"); type=MULTDIV; break;
          case 0x08: strcpy(insn[i],"TST"); type=ALU; break;
          case 0x09: strcpy(insn[i],"AND"); type=ALU; break;
          case 0x0A: strcpy(insn[i],"XOR"); type=ALU; break;
          case 0x0B: strcpy(insn[i],"OR"); type=ALU; break;
          case 0x0C: strcpy(insn[i],"CMP/ST"); type=ALU; break;
          case 0x0D: strcpy(insn[i],"XTRCT"); type=SHIFTIMM; break;
          case 0x0E: strcpy(insn[i],"MULU.W"); type=MULTDIV; break;
          case 0x0F: strcpy(insn[i],"MULS.W"); type=MULTDIV; break;
        }
        break;
      case 0x03:
        op2=source[i]&0xf;
        switch(op2)
        {
          case 0x00: strcpy(insn[i],"CMP/EQ"); type=ALU; break;
          case 0x02: strcpy(insn[i],"CMP/HS"); type=ALU; break;
          case 0x03: strcpy(insn[i],"CMP/GE"); type=ALU; break;
          case 0x04: strcpy(insn[i],"DIV1"); type=COMPLEX; break;
          case 0x05: strcpy(insn[i],"DMULU.L"); type=MULTDIV; break;
          case 0x06: strcpy(insn[i],"CMP/HI"); type=ALU; break;
          case 0x07: strcpy(insn[i],"CMP/GT"); type=ALU; break;
          case 0x08: strcpy(insn[i],"SUB"); type=ALU; break;
          case 0x0A: strcpy(insn[i],"SUBC"); type=ALU; break;
          case 0x0B: strcpy(insn[i],"SUBV"); type=ALU; break;
          case 0x0C: strcpy(insn[i],"ADD"); type=ALU; break;
          case 0x0D: strcpy(insn[i],"DMULS.L"); type=MULTDIV; break;
          case 0x0E: strcpy(insn[i],"ADDC"); type=ALU; break;
          case 0x0F: strcpy(insn[i],"ADDV"); type=ALU; break;
        }
        break;
      case 0x04:
        op2=source[i]&0xf;
        op3=(source[i]>>4)&0xf;
        switch(op2)
        {
          case 0x00:
            switch(op3)
            {
              case 0x00: strcpy(insn[i],"SHLL"); type=SHIFTIMM; break;
              case 0x01: strcpy(insn[i],"DT"); type=ALU; break;
              case 0x02: strcpy(insn[i],"SHAL"); type=SHIFTIMM; break;
            }
            break;
          case 0x01:
            switch(op3)
            {
              case 0x00: strcpy(insn[i],"SHLR"); type=SHIFTIMM; break;
              case 0x01: strcpy(insn[i],"CMP/PZ"); type=ALU; break;
              case 0x02: strcpy(insn[i],"SHAR"); type=SHIFTIMM; break;
            }
            break;
          case 0x02: strcpy(insn[i],"STS.L"); type=op3<=2?STORE:NI;mode=PREDEC; break;
          case 0x03: strcpy(insn[i],"STC.L"); type=op3<=2?STORE:NI;mode=PREDEC; break;
          case 0x04:
            switch(op3)
            {
              case 0x00: strcpy(insn[i],"ROTL"); type=SHIFTIMM; break;
              case 0x02: strcpy(insn[i],"ROTCL"); type=SHIFTIMM; break;
            }
            break;
          case 0x05:
            switch(op3)
            {
              case 0x00: strcpy(insn[i],"ROTR"); type=SHIFTIMM; break;
              case 0x01: strcpy(insn[i],"CMP/PL"); type=ALU; break;
              case 0x02: strcpy(insn[i],"ROTCR"); type=SHIFTIMM; break;
            }
            break;
          case 0x06: strcpy(insn[i],"LDS.L"); type=op3<=2?LOAD:NI;mode=POSTINC; break;
          case 0x07: strcpy(insn[i],"LDC.L"); type=op3<=2?LOAD:NI;mode=POSTINC; break;
          case 0x08:
            switch(op3)
            {
              case 0x00: strcpy(insn[i],"SHLL2"); type=SHIFTIMM; break;
              case 0x01: strcpy(insn[i],"SHLL8"); type=SHIFTIMM; break;
              case 0x02: strcpy(insn[i],"SHLL16"); type=SHIFTIMM; break;
            }
            break;
          case 0x09:
            switch(op3)
            {
              case 0x00: strcpy(insn[i],"SHLR2"); type=SHIFTIMM; break;
              case 0x01: strcpy(insn[i],"SHLR8"); type=SHIFTIMM; break;
              case 0x02: strcpy(insn[i],"SHLR16"); type=SHIFTIMM; break;
            }
            break;
          case 0x0A: strcpy(insn[i],"LDS"); type=op3<=2?MOV:NI; break;
          case 0x0B:
            switch(op3)
            {
              case 0x00: strcpy(insn[i],"JSR"); type=RJUMP; break;
              case 0x01: strcpy(insn[i],"TAS.B"); type=RMW;mode=REGIND; break;
              case 0x02: strcpy(insn[i],"JMP"); type=RJUMP; break;
            }
            break;
          case 0x0E: strcpy(insn[i],"LDC"); type=op3<=2?MOV:NI; break;
          case 0x0F: strcpy(insn[i],"MAC.W"); type=COMPLEX; break;
        }
        break;
      case 0x05: strcpy(insn[i],"MOV.L"); type=LOAD;mode=REGDISP;op2=2; break;
      case 0x06:
        op2=source[i]&0xf;
        switch(op2)
        {
          case 0x00: strcpy(insn[i],"MOV.B"); type=LOAD;mode=REGIND; break;
          case 0x01: strcpy(insn[i],"MOV.W"); type=LOAD;mode=REGIND; break;
          case 0x02: strcpy(insn[i],"MOV.L"); type=LOAD;mode=REGIND; break;
          case 0x03: strcpy(insn[i],"MOV"); type=MOV; break;
          case 0x04: strcpy(insn[i],"MOV.B"); type=LOAD;mode=POSTINC; break;
          case 0x05: strcpy(insn[i],"MOV.W"); type=LOAD;mode=POSTINC; break;
          case 0x06: strcpy(insn[i],"MOV.L"); type=LOAD;mode=POSTINC; break;
          case 0x07: strcpy(insn[i],"NOT"); type=ALU; break;
          case 0x08: strcpy(insn[i],"SWAP.B"); type=ALU; break;
          case 0x09: strcpy(insn[i],"SWAP.W"); type=ALU; break;
          case 0x0A: strcpy(insn[i],"NEGC"); type=ALU; break;
          case 0x0B: strcpy(insn[i],"NEG"); type=ALU; break;
          case 0x0C: strcpy(insn[i],"EXTU.B"); type=EXT; break;
          case 0x0D: strcpy(insn[i],"EXTU.W"); type=EXT; break;
          case 0x0E: strcpy(insn[i],"EXTS.B"); type=EXT; break;
          case 0x0F: strcpy(insn[i],"EXTS.W"); type=EXT; break;
        }
        break;
      case 0x07: strcpy(insn[i],"ADD"); type=IMM8; break;
      case 0x08:
        op2=(source[i]>>8)&0xf;
        switch(op2)
        {
          case 0x00: strcpy(insn[i],"MOV.B"); type=STORE;mode=REGDISP; break;
          case 0x01: strcpy(insn[i],"MOV.W"); type=STORE;mode=REGDISP; break;
          case 0x04: strcpy(insn[i],"MOV.B"); type=LOAD;mode=REGDISP; break;
          case 0x05: strcpy(insn[i],"MOV.W"); type=LOAD;mode=REGDISP; break;
          case 0x08: strcpy(insn[i],"CMP/EQ"); type=IMM8; break;
          case 0x09: strcpy(insn[i],"BT"); type=CJUMP; break;
          case 0x0B: strcpy(insn[i],"BF"); type=CJUMP; break;
          case 0x0D: strcpy(insn[i],"BT/S"); type=SJUMP; break;
          case 0x0F: strcpy(insn[i],"BF/S"); type=SJUMP; break;
        }
        break;
      case 0x09: strcpy(insn[i],"MOV.W"); type=PCREL; break;
      case 0x0A: strcpy(insn[i],"BRA"); type=UJUMP; break;
      case 0x0B: strcpy(insn[i],"BSR"); type=UJUMP; break;
      case 0x0C:
        op2=(source[i]>>8)&0xf;
        switch(op2)
        {
          case 0x00: strcpy(insn[i],"MOV.B"); type=STORE;mode=GBRDISP; break;
          case 0x01: strcpy(insn[i],"MOV.W"); type=STORE;mode=GBRDISP; break;
          case 0x02: strcpy(insn[i],"MOV.L"); type=STORE;mode=GBRDISP; break;
          case 0x03: strcpy(insn[i],"TRAPA"); type=SYSTEM; break;
          case 0x04: strcpy(insn[i],"MOV.B"); type=LOAD;mode=GBRDISP; break;
          case 0x05: strcpy(insn[i],"MOV.W"); type=LOAD;mode=GBRDISP; break;
          case 0x06: strcpy(insn[i],"MOV.L"); type=LOAD;mode=GBRDISP; break;
          case 0x07: strcpy(insn[i],"MOVA"); type=PCREL; break;
          case 0x08: strcpy(insn[i],"TST"); type=IMM8; break;
          case 0x09: strcpy(insn[i],"AND"); type=IMM8; break;
          case 0x0A: strcpy(insn[i],"XOR"); type=IMM8; break;
          case 0x0B: strcpy(insn[i],"OR"); type=IMM8; break;
          case 0x0C: strcpy(insn[i],"TST.B"); type=LOAD;mode=GBRIND; break;
          case 0x0D: strcpy(insn[i],"AND.B"); type=RMW;mode=GBRIND; break;
          case 0x0E: strcpy(insn[i],"XOR.B"); type=RMW;mode=GBRIND; break;
          case 0x0F: strcpy(insn[i],"OR.B"); type=RMW;mode=GBRIND; break;
        }
        break;
      case 0x0D: strcpy(insn[i],"MOV.L"); type=PCREL; break;
      case 0x0E: strcpy(insn[i],"MOV"); type=IMM8; break;
      default: strcpy(insn[i],"???"); type=NI; break;
    }
    // An invalid opcode takes the illegal instruction exception (vector 4), as
    // in the interpreter: compiled as TRAPA #4. In a delay slot it stays a no-op.
    // CLRT, SETT, CLRMAC, NOP, DIV0U, RTS, SLEEP and RTE have bits 8-11 clear.
    // LDS/LDC/STS/STC name their register in bits 4-7, 0 to 2 only: read as
    // MACH/SR plus the field, a higher one named the recompiler's own
    // registers. Marvel Super Heroes vs. Street Fighter keeps a call's target
    // after its TRAPA #0x3E; its low half 0x4F76 read as LDS.L into MOREG
    // made the memory map register look unneeded before it, and the TRAPA's
    // stack push went to the raw SH-2 address (a crash mid-fight).
    illegal=0;
    if(type==NI&&!(i>0&&(itype[i-1]==UJUMP||itype[i-1]==RJUMP||itype[i-1]==SJUMP))) {
      strcpy(insn[i],"ILLEGAL"); type=SYSTEM; opcode[i]=op=12; op2=op3=0; illegal=1;
    }
    itype[i]=type;
    addrmode[i]=mode;
    opcode2[i]=op2;
    opcode3[i]=op3;
    /* Get registers/immediates */
    rs1[i]=-1;
    rs2[i]=-1;
    rs3[i]=-1;
    rt1[i]=-1;
    rt2[i]=-1;
    lt1[i]=-1;
    cycles[i]=1;
    switch(type) {
      case LOAD:
        if(mode==GBRDISP||mode==GBRIND) rs1[i]=GBR;
        else rs1[i]=(source[i]>>4)&0xf;
        if(mode==DUALIND||mode==GBRIND) rs2[i]=0;
        if(op==4) {
          // LDS/LDC
          rs1[i]=(source[i]>>8)&0xf;
          if(op2==6) rt1[i]=((source[i]>>4)&0xf)+MACH;
          if(op2==7) {rt1[i]=((source[i]>>4)&0xf)+SR;cycles[i]=3;}
          if(rt1[i]==SR) rt2[i]=TBIT;
        }
        else if(op==8)
          rt1[i]=0; // (@disp,rm),r0
        else if(op==12) {
          if(op2!=12)
            rt1[i]=0; // (@disp,GBR),r0
          else {
            imm[i]=(unsigned int)((unsigned char)source[i]);
            rt1[i]=TBIT; // TST.B
            cycles[i]=3;
          }
        }
        else {
          rt1[i]=(source[i]>>8)&0xf;
        }
        if(mode==REGDISP) {
          imm[i]=(unsigned int)source[i]&0xF;
          if(op==5) imm[i]<<=2; // MOV.L
          if(op==8&&op2==5) imm[i]<<=1; // MOV.W
        }
        else if(mode==GBRDISP) {
          imm[i]=(unsigned int)((unsigned char)source[i])<<(op2&3);
        }
        else if(mode!=GBRIND) imm[i]=0;
        if(mode==POSTINC) rt2[i]=rs1[i];
        break;
      case STORE:
        if(op==4) {
          // STS/STC
          if(op2==2) rs1[i]=((source[i]>>4)&0xf)+MACH;
          if(op2==3) {rs1[i]=((source[i]>>4)&0xf)+SR;cycles[i]=2;}
          if(rs1[i]==SR) rs3[i]=TBIT;
        }
        else
        if(op==8) 
          rs1[i]=0; // r0,(@disp,rn)
        else if(op==12) 
          rs1[i]=0; // r0,(@disp,GBR)
        else
          rs1[i]=(source[i]>>4)&0xf;
        if(mode==GBRDISP) rs2[i]=GBR;
        else if(op==8) rs2[i]=(source[i]>>4)&0xf; // r0,(@disp,rn)
        else rs2[i]=(source[i]>>8)&0xf;
        if(mode==DUALIND) rs3[i]=0;
        if(mode==REGDISP) {
          imm[i]=(unsigned int)source[i]&0xF;
          if(op==1) imm[i]<<=2; // MOV.L
          if(op==8&&op2==1) imm[i]<<=1; // MOV.W
        }
        else if(mode==GBRDISP) {
          imm[i]=(unsigned int)((unsigned char)source[i])<<(op2&3);
        }
        else imm[i]=0;
        if(mode==PREDEC) rt1[i]=rs2[i];
        if( (mode==DUALIND&&((p_isconst>>rs2[i])&(p_isconst>>rs3[i])&1)) ||
            (mode!=DUALIND&&((p_isconst>>rs2[i])&1)) )
        {
          u32 addr=0;
          if(mode==DUALIND) addr=p_constmap[rs2[i]]+p_constmap[rs3[i]];
          if(mode==REGDISP||mode==GBRDISP) addr=p_constmap[rs2[i]]+imm[i];
          if(mode==PREDEC) addr=(p_constmap[rs2[i]]-=4);
          if(mode==REGIND) addr=p_constmap[rs2[i]];
          if(addr>start+i*2&&addr<writelimit) writelimit=addr;
          assem_debug("Instruction at %x possibly writes %x (limit=%x)\n",start+i*2,addr,writelimit);
        }
        break;
      case RMW:
        if(op==4) // TAS.B
        {
          rs1[i]=(source[i]>>8)&0xf;
          rt1[i]=TBIT;
          imm[i]=0;
          cycles[i]=4;
        }
        if(op==12) // AND.B/XOR.B/OR.B
        {
          rs1[i]=GBR;
          rs2[i]=0;
          imm[i]=(unsigned int)((unsigned char)source[i]);
          cycles[i]=3;
        }
        break;
      case PCREL:
        imm[i]=(signed int)((unsigned char)source[i]);
        if(op==12) rt1[i]=0; // MOVA
        else rt1[i]=(source[i]>>8)&0xf;
        if(op==9) imm[i]<<=1; // MOV.W
        else imm[i]<<=2;
        // Extend block to include consts
        // FIXME: Don't go past limit
        if (op==9 && lastconst < (pcrel_pc(i)+4)+imm[i]) // MOV.W
          lastconst = (pcrel_pc(i)+4)+imm[i];
        if (op==13 && lastconst < ((pcrel_pc(i)+4)&~3)+imm[i]+2) // MOV.L
          lastconst = ((pcrel_pc(i)+4)&~3)+imm[i]+2;
        break;
      case MOV:
        if(op==6) {
          rs1[i]=(source[i]>>4)&0xf;
          rt1[i]=(source[i]>>8)&0xf;
        }
        if(op==0) { // STC/STS
          if(op2==2) rs1[i]=((source[i]>>4)&0xf)+SR; //STC
          if(op2==10) rs1[i]=((source[i]>>4)&0xf)+MACH; //STS
          rt1[i]=(source[i]>>8)&0xf;
          if(rs1[i]==SR) rs2[i]=TBIT; // For liveness analysis
        }
        if(op==4) { // LDC/LDS
          if(op2==14) rt1[i]=((source[i]>>4)&0xf)+SR; //LDC
          if(op2==10) rt1[i]=((source[i]>>4)&0xf)+MACH; //LDS
          rs1[i]=(source[i]>>8)&0xf;
          if(rt1[i]==SR) rt2[i]=TBIT; // For liveness analysis
        }
        break;
      case IMM8:
        if(op==8) { // CMP/EQ r0
          rs1[i]=0;
          rt1[i]=TBIT;
          imm[i]=(signed int)((signed char)source[i]);
        }else
        if(op==12) {
          rs1[i]=0;
          if(op2==8)
            rt1[i]=TBIT; // TST
          else
            rt1[i]=0; // AND/XOR/OR
          imm[i]=(unsigned int)((unsigned char)source[i]);
        }else{ // ADD/MOV
          if(op==7) rs1[i]=(source[i]>>8)&0xf; // ADD
          rt1[i]=(source[i]>>8)&0xf;
          imm[i]=(signed int)((signed char)source[i]);
        }
        break;
      case FLAGS:
        if(op2==8) rt1[i]=TBIT; // CLRT/SETT
        if(op2==9) {rs1[i]=TBIT;rt1[i]=(source[i]>>8)&0xf;} // MOVT
        break;
      case ALU:
        if(op==2) {
          if(op2==8||op2==12) { // TST or CMP/STR
            rs1[i]=(source[i]>>4)&0xf;
            rs2[i]=(source[i]>>8)&0xf;
            rt1[i]=TBIT;
          }
          else
          { // AND/OR/XOR
            rs1[i]=(source[i]>>4)&0xf;
            rs2[i]=(source[i]>>8)&0xf;
            rt1[i]=(source[i]>>8)&0xf;
            if(op2==10&&rs1[i]==rs2[i]) {
              rs1[i]=-1;rs2[i]=-1; // Optimize XOR reg,reg
            }
          }
        }
        if(op==3) {
          if(op2<8) { // CMP
            rs1[i]=(source[i]>>4)&0xf;
            rs2[i]=(source[i]>>8)&0xf;
            rt1[i]=TBIT;
          }
          else
          { // ADD/SUB
            rs1[i]=(source[i]>>4)&0xf;
            rs2[i]=(source[i]>>8)&0xf;
            rt1[i]=(source[i]>>8)&0xf;
            if(op2==10||op2==14) rs3[i]=TBIT; // ADDC/SUBC read T bit
            if(op2!=8&&op2!=12) // ADDC/ADDV/SUBC/SUBV set T bit
              rt2[i]=TBIT;
          }
        }
        if(op==4) { // DT and compare with zero
          rs1[i]=(source[i]>>8)&0xf;
          if(op2==0) rt1[i]=(source[i]>>8)&0xf; // DT
          rt2[i]=TBIT;
        }
        if(op==6) { // NOT/NEG/NEGC/SWAP
          rs1[i]=(source[i]>>4)&0xf;
          rt1[i]=(source[i]>>8)&0xf;
          if(op2==10)
            rs2[i]=rt2[i]=TBIT; // NEGC sets T bit
        }
        break;
      case EXT:
        rs1[i]=(source[i]>>4)&0xf;
        rt1[i]=(source[i]>>8)&0xf;
        break;
      case MULTDIV:
        if(op==0) {
          if(op2==7) // MUL.L
          {
            rs1[i]=(source[i]>>4)&0xf;
            rs2[i]=(source[i]>>8)&0xf;
            rt1[i]=MACL;
            cycles[i]=2;
          }
          if(op2==8) // CLRMAC
          {
            rt1[i]=MACH;
            rt2[i]=MACL;
          }
          if(op2==9) // DIV0U
          {
            rs1[i]=SR;
            rt1[i]=SR;
            rt2[i]=TBIT;
          }
        }
        if(op==2) {
          if(op2==7) // DIV0S
          {
            rs1[i]=(source[i]>>4)&0xf;
            rs2[i]=(source[i]>>8)&0xf;
            rs3[i]=SR;
            rt1[i]=SR;
            rt2[i]=TBIT;
          }
          if(op2==14) // MULU.W
          {
            rs1[i]=(source[i]>>4)&0xf;
            rs2[i]=(source[i]>>8)&0xf;
            rt1[i]=MACL;
          }
          if(op2==15) // MULS.W
          {
            rs1[i]=(source[i]>>4)&0xf;
            rs2[i]=(source[i]>>8)&0xf;
            rt1[i]=MACL;
          }
        }
        if(op==3) {
          if(op2==5) // DMULU.L
          {
            rs1[i]=(source[i]>>4)&0xf;
            rs2[i]=(source[i]>>8)&0xf;
            rt1[i]=MACH;
            rt2[i]=MACL;
            cycles[i]=2;
          }
          if(op2==13) // DMULS.L
          {
            rs1[i]=(source[i]>>4)&0xf;
            rs2[i]=(source[i]>>8)&0xf;
            rt1[i]=MACH;
            rt2[i]=MACL;
            cycles[i]=2;
          }
        }
        break;
      case SHIFTIMM:
        rs1[i]=(source[i]>>8)&0xf;
        rt1[i]=(source[i]>>8)&0xf;
        if(op==4) {
          if(op2<6) rt2[i]=TBIT;
          if(op2==4||op2==5) {if(op3==2) rs2[i]=TBIT;} // ROTCL/ROTCR
        }
        if(op==2&&op2==13) { // XTRCT
          rs1[i]=(source[i]>>4)&0xf;
          rs2[i]=(source[i]>>8)&0xf;
        }
        break;
      case UJUMP:
        rs2[i]=CCREG;
        if(op==11) rt1[i]=PR; // BSR
        cycles[i]=2;
        break;
      case RJUMP:
        rs1[i]=(source[i]>>8)&0xf;
        if (op==0&&op2==11&&op3==0) rs1[i]=PR; // RTS
        if ((op==0&&op2==3)||(op==4&&op2==11)) { // BSRF/JSR
          if(op3==0) rt1[i]=PR;
        }
        rs2[i]=CCREG;
        cycles[i]=2;
        if(op==0&&op2==11&&op3==2) { // RTE
          rs1[i]=15; // Stack pointer
          rs2[i]=CCREG;
          rt1[i]=SR;
          rt2[i]=15;
          cycles[i]=4;
        }
        break;
      case CJUMP:
        rs1[i]=TBIT;
        rs2[i]=CCREG;
        break;
      case SJUMP:
        rs1[i]=TBIT;
        rs2[i]=CCREG;
        break;
      case SYSTEM:
        if(op2==11&&op3==2) { // RTE
          rs1[i]=15; // Stack pointer
          rs2[i]=CCREG;
          rt1[i]=SR;
          rt2[i]=TBIT;
          cycles[i]=4;
        }
        else if(op==12) { // TRAPA
          rs1[i]=SR; // Status/flags
          rs2[i]=VBR;
          rs3[i]=15; // Stack pointer
          imm[i]=illegal?4:(unsigned int)((unsigned char)source[i]);
          cycles[i]=8;
        }
        else { // SLEEP
          rs2[i]=CCREG;
          cycles[i]=8;
        }
        break;
      case COMPLEX:
        if(op==3&&op2==4) { // DIV1
          rs1[i]=(source[i]>>4)&0xf;
          rs2[i]=(source[i]>>8)&0xf;
          rs3[i]=SR;
          rt1[i]=(source[i]>>8)&0xf;
          rt2[i]=SR;
        }
        if(op==0&&op2==15) { // MAC.L
          rs1[i]=(source[i]>>4)&0xf;
          rs2[i]=(source[i]>>8)&0xf;
          rs3[i]=SR;
          rt1[i]=(source[i]>>4)&0xf;
          rt2[i]=(source[i]>>8)&0xf;
          cycles[i]=3;
        }
        if(op==4&&op2==15) { // MAC.W
          rs1[i]=(source[i]>>4)&0xf;
          rs2[i]=(source[i]>>8)&0xf;
          rs3[i]=SR;
          rt1[i]=(source[i]>>4)&0xf;
          rt2[i]=(source[i]>>8)&0xf;
          cycles[i]=3;
        }
        break;
    }
    // Do preliminary constant propagation
    do_consts(i,&p_isconst,p_constmap);
    /* Calculate branch target addresses */
    if(type==UJUMP)
      ba[i]=start+i*2+4+((s32)((u32)source[i]<<20)>>19);
    else if(type==CJUMP||type==SJUMP)
      ba[i]=start+i*2+4+((s32)((u32)source[i]<<24)>>23);
    else 
    {
      ba[i]=-1;
      if(type==RJUMP) {
        if(op!=0||op2!=11||op3!=2) { // !RTE
          if((p_isconst>>rs1[i])&1)
          {
            u32 constaddr=p_constmap[rs1[i]];
            if(op==0&&op2==3) {
              // PC-relative branch, add PC+4
              constaddr+=start+i*2+4;
            }
            ba[i]=constaddr;
          }
        }
      }
    }

    // If the branch target was previously identified as data, back up.
    // Decoding from the target can mark it as data again (a constant pool
    // skipped after an unconditional branch ends before the next branch
    // target, and this branch is past it), and the next pass over this branch
    // backs up again, forever (King of Fighters '95 hung in the recompiler).
    // Past MAX_BACKUPS in one block, the constant pool skip stops at every
    // target backed up to and the instruction after it (keep_as_code), so
    // they stay code and the decoding ends.
    if(ba[i]>start&&ba[i]<start+i*2) {
      if(itype[(ba[i]-start)>>1]==DATA||itype[(ba[i]+2-start)>>1]==DATA) {
        int k;
        n_backups++;
        for(k=0;k<n_backed&&backed[k]!=ba[i];k++);
        if(k==n_backed&&n_backed<MAX_BACKED) backed[n_backed++]=ba[i];
        i=(ba[i]-2-start)>>1;
        continue;
      }
    }
    /* Is this the end of the block? */
    if(i>0&&(itype[i-1]==UJUMP||itype[i-1]==RJUMP)) {
      if(rt1[i-1]!=PR) { // Continue past subroutine call (BSR/JSR)
        unsigned int firstbt=0xFFFFFFFF;
        done=1;
        // Find next branch target (if any)
        for(j=i-1;j>=0;j--)
        {
          if(ba[j]>start+i*2-2&&ba[j]<firstbt) firstbt=ba[j];
        }
        // See if there are any backward branches following that one
        if(firstbt-(start+i*2)<(unsigned)4096) {
          u32 branch_addr;
          for(j=(firstbt-start)>>1;j<MAXBLOCK;j++) {
            if((source[j]&0xF900)==0x8900) { //BT(S)/BF(S)
              branch_addr=start+j*2+4+((s32)((u32)source[j]<<24)>>23);
              if(branch_addr>start+i*2&&branch_addr<firstbt) firstbt=branch_addr;
            }
            if((source[j]&0xE000)==0xA000) { //BRA/BSR
              branch_addr=start+j*2+4+((s32)((u32)source[j]<<20)>>19);
              if(branch_addr>start+i*2&&branch_addr<firstbt) firstbt=branch_addr;
              if((source[j]&0xF000)==0xA000) break; //BRA (stop after unconditional branch)
            }
            if((source[j]&0xF007)==0x0003) break; //BRAF/BSRF/RTS/RTE (stop after unconditional branch)
          }
        }
        // Skip constant pool
        // FIXME: check pagelimit
        while(start+i*2+2<=lastconst&&start+i*2+2<firstbt&&start+i*2+1024<writelimit&&i<MAXBLOCK-1&&
              !keep_as_code(start+i*2+2)) {
          i++;
          rs1[i]=-1;
          rs2[i]=-1;
          rs3[i]=-1;
          rt1[i]=-1;
          rt2[i]=-1;
          lt1[i]=-1;
          itype[i]=DATA;
          bt[i]=0;ba[i]=-1;
          ooo[i]=0;cycles[i]=0;is_ds[i]=0;
        }
        // Does the block continue due to a branch?
        if(firstbt==start+i*2) done=j=0; // Branch into delay slot
        if(firstbt==start+i*2+2) done=j=0;
        if(firstbt==start+i*2+4) done=j=0; // CHECK: Is this useful?
      }
      else {
        if(stop_after_jal) done=1;
      }
      // Don't recompile stuff that's already compiled
      if(check_addr(start+i*2+2+slave)) done=1;
      // Don't get too close to the limit
      if(i>MAXBLOCK/2) done=1;
    }
    // A write to SR ends the block, whose exit then takes an interrupt the
    // new mask allows (sr_write_exit)
    if(writes_sr(source[i])&&!(i>0&&(itype[i-1]==UJUMP||itype[i-1]==RJUMP||itype[i-1]==SJUMP))) done=1;
    if(trapa_ends_block(i)) done=1;
    if(yabsys.emulatebios) {
      if(start+i*2>=0x200&&start+i*2<0x600) {
        strcpy(insn[i],"(BIOS)");
        itype[i]=BIOS;
        done=1;
      }
    }
    /* PERFDIAG diag36: strict RAM sync / semantics guard block cuts.
       Nominal slice caps (tiny 8 / lead 64) never bounded the actual
       lead: cc checks only run at branches/calls/block ends, and
       d20ovm shows ~400-cycle overshoot, so either CPU can write
       direct-mapped WorkRAM hundreds of cycles into the other's guest
       future and the peer reads it early. Cap compiled blocks at 32
       instructions so a cc check lands at least that often. The
       semantics guard ends the block before COMPLEX (DIV1/MAC),
       SYSTEM (TRAPA/SLEEP) and MULTDIV instructions; the glue then
       interpreter-Steps them at slice entry (Diag36SuspectOpcode).
       Never cut a delay slot (previous insn is a delayed jump). */
    if(i>0 && !(itype[i-1]==UJUMP||itype[i-1]==SJUMP||itype[i-1]==RJUMP)) {
      if(diag36_strict_ram_sync && diag74_strict_cap>0 && i>=diag74_strict_cap) { done=1; i--; } /* diag75: cap value from menu, 0 = Off */
      else if(diag36_semantics_guard && (type==COMPLEX||type==SYSTEM||type==MULTDIV)) { done=1; i--; }
    }
    if(start+i*2==pagelimit-2) done=1;
    assert(start+i*2<pagelimit);
    if (i==MAXBLOCK-1) done=1;
    // Stop if we're compiling junk
    if(itype[i]==NI&&opcode[i]==0x11) {
      done=stop_after_jal=1;
      printf("Disabled speculative precompilation\n");
    }
    if(!done&&i<MAXBLOCK-1) {
      // Constant propagation
      if(i>0&&(itype[i-1]==UJUMP||itype[i-1]==RJUMP)) p_isconst=0;
    }
  }
  slen=i;
  assert(slen>0);
  /* PERFDIAG diag26: charge the average cache-miss/wait cost per memory
     instruction (see diag26_memwait above) before ccadj is computed from
     cycles[] in the later pass, so every cycle check, idle-loop pass
     length and slice budget sees the inflated count. */
  if(diag26_memwait) {
    int diag26_i;
    for(diag26_i=0;diag26_i<slen;diag26_i++)
      if(itype[diag26_i]==LOAD||itype[diag26_i]==STORE||itype[diag26_i]==RMW||itype[diag26_i]==PCREL)
        cycles[diag26_i]+=diag26_memwait;
  }
  // A branch in the delay slot that ends the block (illegal on the SH-2: only
  // junk does this, e.g. a CPU running through memory being overwritten) has no
  // slot of its own; compile it as an invalid opcode instead of failing below.
  if(slen>1&&(itype[slen-1]==UJUMP||itype[slen-1]==SJUMP||itype[slen-1]==RJUMP)
           &&(itype[slen-2]==UJUMP||itype[slen-2]==SJUMP||itype[slen-2]==RJUMP)) {
    itype[slen-1]=NI;
    rs1[slen-1]=rs2[slen-1]=rs3[slen-1]=rt1[slen-1]=rt2[slen-1]=-1;
    ba[slen-1]=-1;
  }

  // A delayed branch whose slot holds TRAPA, SLEEP, an illegal opcode or
  // another branch is data the decoder ran into (on the SH-2 a branch in a
  // slot is an illegal slot instruction). Branches in slots inside a block
  // come from speculative compilation past an unconditional branch into the
  // data after it: register allocation across them failed its own check
  // ("fail:" in the log) and the code compiled before them went wrong
  // (Marvel Super Heroes vs. Street Fighter and X-Men vs. Street Fighter
  // fell into the BIOS on a special move, the code loaded for it). Also:
  // X-Men vs. Street Fighter and Marvel Super Heroes vs. Street Fighter put a
  // call's target address after their TRAPA #0x3E, where it decodes as BT/S
  // with the next TRAPA #0x3F in its slot. Compiled as a slot, that TRAPA
  // lost its stack store and the game's task scheduler found r15 8 bytes
  // high. The block ends before such a branch, so the instruction after it
  // starts a block of its own.
  for(i=1;i<slen;i++) {
    if((itype[i-1]==UJUMP||itype[i-1]==RJUMP||itype[i-1]==SJUMP)&&
       (itype[i]==SYSTEM||itype[i]==SYSCALL||itype[i]==UJUMP||itype[i]==RJUMP||
        itype[i]==CJUMP||itype[i]==SJUMP)) {
      if(i-1>0) slen=i-1;
      else {
        itype[0]=NI;
        rs1[0]=rs2[0]=rs3[0]=rt1[0]=rt2[0]=-1;
        ba[0]=-1;
        slen=1;
      }
      break;
    }
  }

  /* Pass 2 - Register dependencies and branch targets */

  // Flag branch targets
  for(i=0;i<slen;i++)
  {
    if(itype[i]==RJUMP||itype[i]==UJUMP||itype[i]==CJUMP||itype[i]==SJUMP)
    {
      // If subroutine call, flag return address as a possible branch target
      if(rt1[i]==PR && i<slen-2) bt[i+2]=1;
      
      if(ba[i]>=start && ba[i]<(start+slen*2) ) {
        // Possibly internal branch, flag target
        bt[(ba[i]-start)>>1]=1;
      }
    }
  }

  // Do constant propagation
  p_isconst=0;
  for(i=0;i<slen;i++)
  {
    if(bt[i])
    {
      // Can't do constant propagation if a branch target intervenes
      p_isconst=0;
    }
    if(i>1&&(itype[i-2]==UJUMP||itype[i-2]==RJUMP)) p_isconst=0;
    if(i>0&&(itype[i-1]==UJUMP||itype[i-1]==RJUMP)) p_isconst=0;
    if(i>0&&(itype[i-1]==CJUMP||itype[i-1]==SJUMP)) p_isconst=0;
    do_consts(i,&p_isconst,p_constmap);
    if(itype[i]==RJUMP) {
      if(opcode[i]!=0||opcode2[i]!=11||opcode3[i]!=2) { // Not RTE
        if((p_isconst>>rs1[i])&1) {
          // Do constant propagation, branch to fixed address
          u32 constaddr=p_constmap[rs1[i]];
          if(opcode[i]==0&&opcode2[i]==3) {
            // PC-relative branch, add PC+4
            constaddr+=start+i*2+4;
          }
          ba[i]=constaddr;
        }
        // The first pass keeps its constants across a skipped constant pool
        // and across branch targets. Where this pass finds none, the jump is
        // assembled as one to an unknown address, and the liveness passes do
        // not go by the first pass's target either: what a subroutine writes
        // would count as dead.
        else ba[i]=-1;
      }
    }
    // No stack-based addressing modes in the delay slot,
    // to avoid incorrect constants due to pre-incrementing.
    // TODO: This really should only drop the address register
    if(itype[i]==UJUMP||itype[i]==RJUMP||itype[i]==SJUMP) {
      if((source[i+1]&0xF00A)==0x4002) p_isconst=0;
      if((source[i+1]&0xB00E)==0x2004) p_isconst=0;
      if((source[i+1]&0xB00F)==0x2006) p_isconst=0;
    }
    memcpy(regs[i].constmap,p_constmap,sizeof(u32)*SH2_REGS);
    regs[i].isconst=p_isconst;
  }
  unneeded_registers(0,slen-1,0);
  
  /* Pass 3 - Register allocation */

  {
  struct regstat current; // Current register allocations/status
  int cc=0;
  current.dirty=0;
  current.u=unneeded_reg[0];
  clear_all_regs(current.regmap);
  alloc_reg(&current,0,CCREG);
  dirty_reg(&current,CCREG);
  current.isdoingcp=0;
  current.wasdoingcp=0;
  
  for(i=0;i<slen;i++)
  {
    if(bt[i])
    {
      // Can't do constant propagation if a branch target intervenes
      current.isdoingcp=0;
    }
    memcpy(regmap_pre[i],current.regmap,sizeof(current.regmap));
    regs[i].wasdoingcp=current.isdoingcp;
    regs[i].wasdirty=current.dirty;
    if(itype[i]==UJUMP||itype[i]==SJUMP||itype[i]==RJUMP) {
      if(i+1<slen) {
        current.u=branch_unneeded_reg[i];
        if(rs1[i+1]>=0) current.u&=~(1LL<<rs1[i+1]);
        if(rs2[i+1]>=0) current.u&=~(1LL<<rs2[i+1]);
        if(rs3[i+1]>=0) current.u&=~(1LL<<rs3[i+1]);
        current.u=unneeded_mac(current.u,i+1);
        if(rs1[i+1]==TBIT||rs2[i+1]==TBIT) current.u&=~(1LL<<SR);
        if(rt1[i+1]==TBIT||rt2[i+1]==TBIT) current.u&=~(1LL<<SR);
        if(rs1[i]>=0) current.u&=~(1LL<<rs1[i]);
        if(rs2[i]>=0) current.u&=~(1LL<<rs2[i]); // CCREG
        if(rs1[i]==TBIT||rs2[i]==TBIT) current.u&=~(1LL<<SR); // BT/S BF/S
        regs[i].u=current.u;
      } else drc_fatal("branch at the end of a block with no delay slot");
    }else if(itype[i]==CJUMP) {
      current.u=branch_unneeded_reg[i];
      regs[i].u=current.u;
      if(rs1[i]>=0) current.u&=~(1LL<<rs1[i]);
      if(rs2[i]>=0) current.u&=~(1LL<<rs2[i]); // CCREG
      if(rs1[i]==TBIT||rs2[i]==TBIT) current.u&=~(1LL<<SR); // BT BF
    } else {
      if(i+1<slen) {
        regs[i].u=unneeded_reg[i+1];
        current.u=unneeded_reg[i+1];
        if(rs1[i]>=0) current.u&=~(1LL<<rs1[i]);
        if(rs2[i]>=0) current.u&=~(1LL<<rs2[i]);
        if(rs3[i]>=0) current.u&=~(1LL<<rs3[i]);
        current.u=unneeded_mac(current.u,i);
        if(rs1[i]==TBIT||rs2[i]==TBIT) current.u&=~(1LL<<SR);
        if(rt1[i]==TBIT||rt2[i]==TBIT) current.u&=~(1LL<<SR);
      } else {
        // The block's last instruction: what runs next is unknown, so every
        // register is needed after it. regs[] is reused from block to block,
        // so regs[i].u is set here as well, not left from another block.
        current.u=0;
        regs[i].u=0;
      }
    }
    is_ds[i]=ds;
    if(ds) {
      struct regstat temp;
      ds=0; // Skip delay slot, already allocated as part of branch
      // ...but we need to alloc it in case something jumps here
      if(i+1<slen) {
        current.u=branch_unneeded_reg[i-1]&unneeded_reg[i+1];
      }else{
        current.u=branch_unneeded_reg[i-1];
      }
      current.u=slot_needs(current.u,i);
      memcpy(&temp,&current,sizeof(current));
      temp.wasdirty=temp.dirty;
      // TODO: Take into account unconditional branches, as below
      delayslot_alloc(&temp,i);
      memcpy(regs[i].regmap,temp.regmap,sizeof(temp.regmap));
      regs[i].wasdirty=temp.wasdirty;
      regs[i].dirty=temp.dirty;
      regs[i].isdoingcp=0;
      regs[i].wasdoingcp=0;
      current.isdoingcp=0;
      // Create entry (branch target) regmap
      for(hr=0;hr<HOST_REGS;hr++)
      {
        int r=temp.regmap[hr];
        if(r>=0) {
          if(r!=regmap_pre[i][hr]) {
            regs[i].regmap_entry[hr]=-1;
          }
          else
          {
            if((current.u>>r)&1) {
              regs[i].regmap_entry[hr]=-1;
              regs[i].regmap[hr]=-1;
              // current.regmap keeps it: the branch in the delay slot might need it
            }else
              regs[i].regmap_entry[hr]=r;
          }
        } else {
          // First instruction expects CCREG to be allocated
          if(i==0&&hr==HOST_CCREG) 
            regs[i].regmap_entry[hr]=CCREG;
          else
            regs[i].regmap_entry[hr]=-1;
        }
      }
    }
    else { // Not delay slot
      switch(itype[i]) {
        case UJUMP:
          clear_const(&current,rt1[i]);
          alloc_cc(&current,i);
          dirty_reg(&current,CCREG);
          if (rt1[i]==PR) {
            alloc_reg(&current,i,PR);
            dirty_reg(&current,PR);
            #ifdef REG_PREFETCH
            alloc_reg(&current,i,PTEMP);
            #endif
          }
          ooo[i]=1;
          delayslot_alloc(&current,i+1);
          ds=1;
          break;
        case RJUMP:
          clear_const(&current,rs1[i]);
          clear_const(&current,rt1[i]);
          alloc_cc(&current,i);
          dirty_reg(&current,CCREG);
          if(opcode[i]==0&&opcode2[i]==11&&opcode3[i]==2) { // RTE
            alloc_reg(&current,i,15); // Stack reg
            dirty_reg(&current,15);
            alloc_reg(&current,i,SR); // SR will be loaded from stack
            dirty_reg(&current,SR);
            // The pop changes the stack pointer before the slot: no constant
            // of before holds in it
            current.isdoingcp=0;
            current.wasdoingcp=0;
            regs[i].wasdoingcp=0;
            delayslot_alloc(&current,i+1);
            current.isdoingcp=0;
          }
          else
          if(rs1[i]!=rt1[i+1]&&rs1[i]!=rt2[i+1]) {
            alloc_reg(&current,i,rs1[i]);
            if (rt1[i]==PR) {
              alloc_reg(&current,i,rt1[i]);
              dirty_reg(&current,rt1[i]);
              #ifdef REG_PREFETCH
              alloc_reg(&current,i,PTEMP);
              #endif
            }
            #ifdef USE_MINI_HT
            if(rs1[i]==PR) { // BSRF/JSR
              alloc_reg(&current,i,RHASH);
              #ifndef HOST_IMM_ADDR32
              alloc_reg(&current,i,RHTBL);
              #endif
            }
            #endif
            // PC-relative branch needs a temporary register to add PC
            if(opcode[i]==0&&opcode2[i]==3) alloc_reg(&current,i,RTEMP);
            delayslot_alloc(&current,i+1);
          } else {
            // The delay slot overwrites our source register,
            // allocate a temporary register to hold the old value.
            current.isdoingcp=0;
            current.wasdoingcp=0;
            regs[i].wasdoingcp=0;
            if(rt1[i]==PR) {
              // JSR and BSRF set PR before the slot runs: a slot that reads
              // it ("jsr @r0" with "sts pr,r0") finds it in this register
              // (rjump_assemble).
              alloc_reg(&current,i,PR);
              dirty_reg(&current,PR);
            }
            // RTEMP before the slot, as on the other path, so that it does not
            // take the free register a load in the slot needs for its map; and
            // after it again, as DIV1 and MAC free every register.
            alloc_reg(&current,i,RTEMP);
            delayslot_alloc(&current,i+1);
            current.isdoingcp=0;
            alloc_reg(&current,i,RTEMP);
          }
          ooo[i]=1;
          ds=1;
          break;
        case CJUMP:
          clear_const(&current,rs1[i]);
          clear_const(&current,rs2[i]);
          alloc_cc(&current,i);
          dirty_reg(&current,CCREG);
          alloc_reg(&current,i,SR);
          // No delay slot, don't do constant propagation
          current.isdoingcp=0;
          current.wasdoingcp=0;
          regs[i].wasdoingcp=0;
          // BT/BF have no delay slot: ds stays 0
          break;
        case SJUMP:
          clear_const(&current,rs1[i]);
          clear_const(&current,rt1[i]);
          alloc_cc(&current,i);
          dirty_reg(&current,CCREG);
          alloc_reg(&current,i,SR);
          if(rt1[i+1]==TBIT||rt2[i+1]==TBIT||rt1[i+1]==SR||rt2[i+1]==SR) {
            // The delay slot overwrites the branch condition.
            // Allocate the branch condition registers instead.
            current.isdoingcp=0;
            current.wasdoingcp=0;
            regs[i].wasdoingcp=0;
          }
          else
          if(itype[i+1]==COMPLEX||itype[i+1]==PCREL) {
            // The MAC and DIV instructions make function calls which
            // do not save registers.  Do the branch and update the
            // cycle count first. A PC-relative slot addresses from the
            // target when the branch is taken (pcrel_pc): each path
            // gets its own copy.
            current.isdoingcp=0;
            current.wasdoingcp=0;
            regs[i].wasdoingcp=0;
          }
          else
          {
            ooo[i]=1;
            delayslot_alloc(&current,i+1);
          }
          ds=1;
          break;
        case IMM8:
          imm8_alloc(&current,i);
          break;
        case LOAD:
          load_alloc(&current,i);
          break;
        case STORE:
          store_alloc(&current,i);
          break;
        case RMW:
          rmw_alloc(&current,i);
          break;
        case PCREL:
          pcrel_alloc(&current,i);
          break;
        case ALU:
          alu_alloc(&current,i);
          break;
        case MULTDIV:
          multdiv_alloc(&current,i);
          break;
        case SHIFTIMM:
          shiftimm_alloc(&current,i);
          break;
        case MOV:
          mov_alloc(&current,i);
          break;
        case EXT:
          ext_alloc(&current,i);
          break;
        case FLAGS:
          flags_alloc(&current,i);
          break;
        case COMPLEX:
          complex_alloc(&current,i);
          break;
        case SYSTEM:
          system_alloc(&current,i);
          break;
      }
      
      // Create entry (branch target) regmap
      for(hr=0;hr<HOST_REGS;hr++)
      {
        int r,or;
        r=current.regmap[hr];
        if(r>=0) {
          if(r!=regmap_pre[i][hr]) {
            // TODO: delay slot (?)
            or=get_reg(regmap_pre[i],r); // Get old mapping for this register
            if(or<0||(r&63)>=TEMPREG){
              regs[i].regmap_entry[hr]=-1;
            }
            else
            {
              // Just move it to a different register
              regs[i].regmap_entry[hr]=r;
              // If it was dirty before, it's still dirty
              if((regs[i].wasdirty>>or)&1) dirty_reg(&current,r&63);
            }
          }
          else
          {
            if(r<64){
              if((current.u>>r)&1) {
                regs[i].regmap_entry[hr]=-1;
                current.regmap[hr]=-1;
              }else
                regs[i].regmap_entry[hr]=r;
            }
          }
        } else {
          // Branches expect CCREG to be allocated at the target
          if(regmap_pre[i][hr]==CCREG) 
            regs[i].regmap_entry[hr]=CCREG;
          else
            regs[i].regmap_entry[hr]=-1;
        }
      }
      memcpy(regs[i].regmap,current.regmap,sizeof(current.regmap));
    }
    /* Branch post-alloc */
    if(i>0)
    {
      current.wasdirty=current.dirty;
      switch(itype[i-1]) {
        case UJUMP:
          memcpy(&branch_regs[i-1],&current,sizeof(current));
          branch_regs[i-1].isdoingcp=0;
          branch_regs[i-1].wasdoingcp=0;
          branch_regs[i-1].isconst=0;
          branch_regs[i-1].u=branch_unneeded_reg[i-1]&~(regbit(rs1[i-1])|regbit(rs2[i-1]));
          alloc_cc(&branch_regs[i-1],i-1);
          dirty_reg(&branch_regs[i-1],CCREG);
          if(rt1[i-1]==PR) { // BSR
            alloc_reg(&branch_regs[i-1],i-1,PR);
            dirty_reg(&branch_regs[i-1],PR);
          }
          memcpy(&branch_regs[i-1].regmap_entry,&branch_regs[i-1].regmap,sizeof(current.regmap));
          memcpy(cpmap[i],cpmap[i-1],sizeof(current.cpmap));
          break;
        case RJUMP:
          memcpy(&branch_regs[i-1],&current,sizeof(current));
          branch_regs[i-1].isdoingcp=0;
          branch_regs[i-1].wasdoingcp=0;
          branch_regs[i-1].isconst=0;
          branch_regs[i-1].u=branch_unneeded_reg[i-1]&~(regbit(rs1[i-1])|regbit(rs2[i-1]));
          alloc_cc(&branch_regs[i-1],i-1);
          dirty_reg(&branch_regs[i-1],CCREG);
          alloc_reg(&branch_regs[i-1],i-1,rs1[i-1]);
          if(rt1[i-1]==PR) { // BSRF/JSR
            alloc_reg(&branch_regs[i-1],i-1,rt1[i-1]);
            dirty_reg(&branch_regs[i-1],rt1[i-1]);
          }
          #ifdef USE_MINI_HT
          if(rs1[i-1]==PR) { // RTS
            alloc_reg(&branch_regs[i-1],i-1,RHASH);
            #ifndef HOST_IMM_ADDR32
            alloc_reg(&branch_regs[i-1],i-1,RHTBL);
            #endif
          }
          #endif
          // BRAF/BSRF: PC + Rm (a COMPLEX delay slot has freed RTEMP)
          if(opcode[i-1]==0&&opcode2[i-1]==3) alloc_reg(&branch_regs[i-1],i-1,RTEMP);
          if(opcode[i-1]==0&&opcode2[i-1]==11&&opcode3[i-1]==2) { // RTE
            alloc_reg(&branch_regs[i-1],i-1,SR); // SR will be loaded from stack
            dirty_reg(&branch_regs[i-1],SR);
            alloc_reg(&branch_regs[i-1],i-1,RTEMP);
            alloc_reg(&branch_regs[i-1],i-1,MOREG);
          }
          memcpy(&branch_regs[i-1].regmap_entry,&branch_regs[i-1].regmap,sizeof(current.regmap));
          memcpy(cpmap[i],cpmap[i-1],sizeof(current.cpmap));
          break;
        case SJUMP:
          alloc_cc(&current,i-1);
          dirty_reg(&current,CCREG);
          if(rt1[i]==TBIT||rt2[i]==TBIT||rt1[i]==SR||rt2[i]==SR||itype[i]==COMPLEX||itype[i]==PCREL) {
            // The delay slot overwrote the branch condition
            // Delay slot goes after the test (in order)
            current.u=slot_needs(branch_unneeded_reg[i-1],i);
            delayslot_alloc(&current,i);
            current.isdoingcp=0;
          }
          else
          {
            current.u=branch_unneeded_reg[i-1]&~(1LL<<rs1[i-1]);
            // Alloc the branch condition register
            alloc_reg(&current,i-1,SR);
          }
          memcpy(&branch_regs[i-1],&current,sizeof(current));
          branch_regs[i-1].isdoingcp=0;
          branch_regs[i-1].wasdoingcp=0;
          branch_regs[i-1].isconst=0;
          memcpy(&branch_regs[i-1].regmap_entry,&current.regmap,sizeof(current.regmap));
          memcpy(cpmap[i],cpmap[i-1],sizeof(current.cpmap));
          break;
      }

      if(itype[i-1]==UJUMP||itype[i-1]==RJUMP||itype[i]==DATA)
      {
        if(rt1[i-1]==PR&&itype[i]!=DATA) // BSR/JSR
        {
          // Subroutine call will return here, don't alloc any registers
          current.dirty=0;
          clear_all_regs(current.regmap);
          alloc_reg(&current,i,CCREG);
          dirty_reg(&current,CCREG);
        }
        else if(i+1<slen)
        {
          // Internal branch will jump here, match registers to caller
          current.dirty=0;
          clear_all_regs(current.regmap);
          alloc_reg(&current,i,CCREG);
          dirty_reg(&current,CCREG);
          for(j=i-1;j>=0;j--)
          {
            if(ba[j]==start+i*2+2) {
              if(itype[j]==CJUMP) {
                memcpy(current.regmap,regs[j].regmap,sizeof(current.regmap));
                current.dirty=regs[j].dirty;
              }else{
                memcpy(current.regmap,branch_regs[j].regmap,sizeof(current.regmap));
                current.dirty=branch_regs[j].dirty;
              }
              break;
            }
          }
          while(j>=0) {
            if(ba[j]==start+i*2+2) {
              for(hr=0;hr<HOST_REGS;hr++) {
                if(itype[j]==CJUMP) {
                  if(current.regmap[hr]!=regs[j].regmap[hr]) {
                    current.regmap[hr]=-1;
                  }
                  current.dirty&=regs[j].dirty;
                }else{
                  if(current.regmap[hr]!=branch_regs[j].regmap[hr]) {
                    current.regmap[hr]=-1;
                  }
                  current.dirty&=branch_regs[j].dirty;
                }
              }
            }
            j--;
          }
        }
      }
    }

    // Count cycles in between branches
    ccadj[i]=cc;
    if(i>0&&(itype[i-1]==RJUMP||itype[i-1]==UJUMP))
    {
      cc=0;
    }
    else
    if(itype[i]==CJUMP||itype[i]==SJUMP)
    {
      cc=1;
    }
    else
    {
      cc+=cycles[i];
    }

    if(!is_ds[i]) {
      regs[i].dirty=current.dirty;
      regs[i].isdoingcp=current.isdoingcp;
      memcpy(cpmap[i],current.cpmap,sizeof(current.cpmap));
    }
    for(hr=0;hr<HOST_REGS;hr++) {
      if(hr!=EXCLUDE_REG&&regs[i].regmap[hr]>=0) {
        if(regmap_pre[i][hr]!=regs[i].regmap[hr]) {
          regs[i].wasdoingcp&=~(1<<hr);
        }
      }
    }
  }
  }
  
  /* Pass 4 - Cull unused host registers */
  
  cull_unused_regs();
  
  /* Pass 5 - Pre-allocate registers */
  
  // If a register is allocated during a loop, try to allocate it for the
  // entire loop, if possible.  This avoids loading/storing registers
  // inside of the loop.
  {
  signed char f_regmap[HOST_REGS];
  clear_all_regs(f_regmap);
  for(i=0;i<slen-1;i++)
  {
    if(itype[i]==UJUMP||itype[i]==SJUMP||itype[i]==CJUMP)
    {
      if(ba[i]>=start && ba[i]<(start+i*2)) 
      if(itype[i]==CJUMP||itype[i+1]==NOP||itype[i+1]==MOV||itype[i+1]==ALU
      ||itype[i+1]==SHIFTIMM||itype[i+1]==IMM8||itype[i+1]==LOAD
      ||itype[i+1]==STORE||itype[i+1]==RMW||itype[i+1]==PCREL||itype[i+1]==EXT||itype[i+1]==FLAGS)
      {
        // Track register allocation
        int t=(ba[i]-start)>>1;
        if(t>0&&(itype[t-1]!=UJUMP&&itype[t-1]!=RJUMP&&itype[t-1]!=SJUMP)) // loop_preload can't handle jumps into delay slots
        if(t<2||(itype[t-2]!=UJUMP&&itype[t-2]!=RJUMP)||rt1[t-2]!=PR) // call/ret assumes no registers allocated
        for(hr=0;hr<HOST_REGS;hr++)
        {
          if(regs[i].regmap[hr]>=0) {
            if(f_regmap[hr]!=regs[i].regmap[hr]) {
              // dealloc old register
              int n;
              for(n=0;n<HOST_REGS;n++)
              {
                if(f_regmap[n]==regs[i].regmap[hr]) {f_regmap[n]=-1;}
              }
              // and alloc new one
              f_regmap[hr]=regs[i].regmap[hr];
            }
          }
          if(branch_regs[i].regmap[hr]>=0) {
            if(f_regmap[hr]!=branch_regs[i].regmap[hr]) {
              // dealloc old register
              int n;
              for(n=0;n<HOST_REGS;n++)
              {
                if(f_regmap[n]==branch_regs[i].regmap[hr]) {f_regmap[n]=-1;}
              }
              // and alloc new one
              f_regmap[hr]=branch_regs[i].regmap[hr];
            }
          }
          if(ooo[i]) {
            if(count_free_regs(regs[i].regmap)<=minimum_free_regs[i+1]) 
              f_regmap[hr]=branch_regs[i].regmap[hr];
          }else{
            if(count_free_regs(branch_regs[i].regmap)<=minimum_free_regs[i+1]) 
              f_regmap[hr]=branch_regs[i].regmap[hr];
          }
          // This check isn't required, but it's a good idea.  We can't hoist
          // the load if the register was already allocated, so there's no
          // point wasting time analyzing most of these cases.  It only
          // "succeeds" when the mapping was different and the load can be
          // replaced with a mov, which is of negligible benefit.  So such
          // cases are skipped below.
          if(f_regmap[hr]>=0) {
            if(regs[t].regmap[hr]==f_regmap[hr]||(regs[t].regmap_entry[hr]<0&&get_reg(regmap_pre[t],f_regmap[hr])<0)) {
              int r=f_regmap[hr];
              for(j=t;j<=i;j++)
              {
                if(r<TBIT&&((unneeded_reg[j]>>r)&1)) break;
                if(regs[j].regmap[hr]==f_regmap[hr]&&(f_regmap[hr]&63)<TEMPREG) {
                  int k;
                  if(regs[i].regmap[hr]==-1&&branch_regs[i].regmap[hr]==-1) {
                    if(get_reg(regs[i+2].regmap,f_regmap[hr])>=0) break;
                    k=i;
                    while(k>1&&regs[k-1].regmap[hr]==-1) {
                      if(count_free_regs(regs[k-1].regmap)<=minimum_free_regs[k-1]) {
                        break;
                      }
                      if(get_reg(regs[k-1].regmap,f_regmap[hr])>=0) {
                        break;
                      }
                      if(itype[k-2]==UJUMP||itype[k-2]==RJUMP||itype[k-2]==CJUMP||itype[k-2]==SJUMP) {
                        break;
                      }
                      // call/ret fast path assumes no registers allocated
                      if(k>2&&(itype[k-3]==UJUMP||itype[k-3]==RJUMP)&&rt1[k-3]==PR) {
                        break;
                      }
                      k--;
                    }
                    if(regs[k-1].regmap[hr]==f_regmap[hr]&&regmap_pre[k][hr]==f_regmap[hr]) {
                      while(k<i) {
                        regs[k].regmap_entry[hr]=f_regmap[hr];
                        regs[k].regmap[hr]=f_regmap[hr];
                        regmap_pre[k+1][hr]=f_regmap[hr];
                        regs[k].wasdirty&=~(1<<hr);
                        regs[k].dirty&=~(1<<hr);
                        regs[k].wasdirty|=(1<<hr)&regs[k-1].dirty;
                        regs[k].dirty|=(1<<hr)&regs[k].wasdirty;
                        regs[k].wasdoingcp&=~(1<<hr);
                        regs[k].isdoingcp&=~(1<<hr);
                        k++;
                      }
                    }
                    else {
                      break;
                    }
                    assert(regs[i-1].regmap[hr]==f_regmap[hr]);
                    if(regs[i-1].regmap[hr]==f_regmap[hr]&&regmap_pre[i][hr]==f_regmap[hr]) {
                      regs[i].regmap_entry[hr]=f_regmap[hr];
                      regs[i].regmap[hr]=f_regmap[hr];
                      regs[i].wasdirty&=~(1<<hr);
                      regs[i].dirty&=~(1<<hr);
                      regs[i].wasdirty|=(1<<hr)&regs[i-1].dirty;
                      regs[i].dirty|=(1<<hr)&regs[i-1].dirty;
                      regs[i].wasdoingcp&=~(1<<hr);
                      regs[i].isdoingcp&=~(1<<hr);
                      branch_regs[i].regmap_entry[hr]=f_regmap[hr];
                      branch_regs[i].wasdirty&=~(1<<hr);
                      branch_regs[i].wasdirty|=(1<<hr)&regs[i].dirty;
                      branch_regs[i].regmap[hr]=f_regmap[hr];
                      branch_regs[i].dirty&=~(1<<hr);
                      branch_regs[i].dirty|=(1<<hr)&regs[i].dirty;
                      branch_regs[i].wasdoingcp&=~(1<<hr);
                      branch_regs[i].isdoingcp&=~(1<<hr);
                      if(itype[i]==CJUMP) {
                        regmap_pre[i+1][hr]=f_regmap[hr];
                        regs[i+1].wasdirty&=~(1<<hr);
                        regs[i+1].wasdirty|=(1<<hr)&regs[i].dirty;
                      }
                      else if(itype[i]!=RJUMP&&itype[i]!=UJUMP) {
                        regmap_pre[i+2][hr]=f_regmap[hr];
                        regs[i+2].wasdirty&=~(1<<hr);
                        regs[i+2].wasdirty|=(1<<hr)&regs[i].dirty;
                      }
                    }
                  }
                  for(k=t;k<j;k++) {
                    // Alloc register clean at beginning of loop,
                    // but may dirty it in pass 6
                    regs[k].regmap_entry[hr]=f_regmap[hr];
                    regs[k].regmap[hr]=f_regmap[hr];
                    regs[k].dirty&=~(1<<hr);
                    regs[k].wasdoingcp&=~(1<<hr);
                    regs[k].isdoingcp&=~(1<<hr);
                    if(itype[k]==UJUMP||itype[k]==RJUMP||itype[k]==SJUMP) {
                      branch_regs[k].regmap_entry[hr]=f_regmap[hr];
                      branch_regs[k].regmap[hr]=f_regmap[hr];
                      branch_regs[k].dirty&=~(1<<hr);
                      branch_regs[k].wasdoingcp&=~(1<<hr);
                      branch_regs[k].isdoingcp&=~(1<<hr);
                      if(itype[k]!=RJUMP&&itype[k]!=UJUMP) {
                        regmap_pre[k+2][hr]=f_regmap[hr];
                        regs[k+2].wasdirty&=~(1<<hr);
                      }
                    }
                    else
                    {
                      regmap_pre[k+1][hr]=f_regmap[hr];
                      regs[k+1].wasdirty&=~(1<<hr);
                    }
                  }
                  if(regs[j].regmap[hr]==f_regmap[hr])
                    regs[j].regmap_entry[hr]=f_regmap[hr];
                  break;
                }
                if(j==i) break;
                if(regs[j].regmap[hr]>=0)
                  break;
                if(get_reg(regs[j].regmap,f_regmap[hr])>=0) {
                  break;
                }
                if(itype[j]==UJUMP||itype[j]==RJUMP)
                {
                  // Stop on unconditional branch
                  break;
                }
                if(itype[j]==SJUMP)
                {
                  if(ooo[j]) {
                    if(count_free_regs(regs[j].regmap)<=minimum_free_regs[j+1]) 
                      break;
                  }else{
                    if(count_free_regs(branch_regs[j].regmap)<=minimum_free_regs[j+1]) 
                      break;
                  }
                  if(get_reg(branch_regs[j].regmap,f_regmap[hr])>=0) {
                    break;
                  }
                }
                if(count_free_regs(regs[j].regmap)<=minimum_free_regs[j]) {
                  break;
                }
              }
            }
          }
        }
      }
    }else{
      // Non branch or undetermined branch target
      for(hr=0;hr<HOST_REGS;hr++)
      {
        if(hr!=EXCLUDE_REG) {
          if(regs[i].regmap[hr]>=0) {
            if(f_regmap[hr]!=regs[i].regmap[hr]) {
              // dealloc old register
              int n;
              for(n=0;n<HOST_REGS;n++)
              {
                if(f_regmap[n]==regs[i].regmap[hr]) {f_regmap[n]=-1;}
              }
              // and alloc new one
              f_regmap[hr]=regs[i].regmap[hr];
            }
          }
        }
      }
      // Try to restore cycle count at branch targets
      if(bt[i]) {
        for(j=i;j<slen-1;j++) {
          if(regs[j].regmap[HOST_CCREG]!=-1) break;
          if(count_free_regs(regs[j].regmap)<=minimum_free_regs[j]) {
            break;
          }
        }
        if(regs[j].regmap[HOST_CCREG]==CCREG) {
          int k=i;
          while(k<j) {
            regs[k].regmap_entry[HOST_CCREG]=CCREG;
            regs[k].regmap[HOST_CCREG]=CCREG;
            regmap_pre[k+1][HOST_CCREG]=CCREG;
            regs[k+1].wasdirty|=1<<HOST_CCREG;
            regs[k].dirty|=1<<HOST_CCREG;
            regs[k].wasdoingcp&=~(1<<HOST_CCREG);
            regs[k].isdoingcp&=~(1<<HOST_CCREG);
            k++;
          }
          regs[j].regmap_entry[HOST_CCREG]=CCREG;          
        }
        // Work backwards from the branch target
        if(j>i&&f_regmap[HOST_CCREG]==CCREG)
        {
          int k;
          k=i;
          while(regs[k-1].regmap[HOST_CCREG]==-1) {
            if(count_free_regs(regs[k-1].regmap)<=minimum_free_regs[k-1]) {
              break;
            }
            k--;
          }
          if(regs[k-1].regmap[HOST_CCREG]==CCREG) {
            while(k<=i) {
              regs[k].regmap_entry[HOST_CCREG]=CCREG;
              regs[k].regmap[HOST_CCREG]=CCREG;
              regmap_pre[k+1][HOST_CCREG]=CCREG;
              regs[k+1].wasdirty|=1<<HOST_CCREG;
              regs[k].dirty|=1<<HOST_CCREG;
              regs[k].wasdoingcp&=~(1<<HOST_CCREG);
              regs[k].isdoingcp&=~(1<<HOST_CCREG);
              k++;
            }
          }
        }
      }
      // Don't try to add registers to complex instructions like MAC, division, etc.
      if(itype[i]!=STORE&&itype[i]!=RMW&&itype[i]!=PCREL&&
         itype[i]!=NOP&&itype[i]!=MOV&&itype[i]!=ALU&&itype[i]!=SHIFTIMM&&
         itype[i]!=IMM8&&itype[i]!=LOAD&&itype[i]!=EXT&&itype[i]!=FLAGS)
      {
        memcpy(f_regmap,regs[i].regmap,sizeof(f_regmap));
      }
    }
  }
  
  // Cache memory_map pointer if a register is available
  #ifndef HOST_IMM_ADDR32
  {
    int earliest_available[HOST_REGS];
    int loop_start[HOST_REGS];
    int score[HOST_REGS];
    int end[HOST_REGS];
    int reg=MMREG;

    // Init
    for(hr=0;hr<HOST_REGS;hr++) {
      score[hr]=0;earliest_available[hr]=0;
      loop_start[hr]=MAXBLOCK;
    }
    for(i=0;i<slen-1;i++)
    {
      // Can't do anything if no registers are available
      if(count_free_regs(regs[i].regmap)<=minimum_free_regs[i]) {
        for(hr=0;hr<HOST_REGS;hr++) {
          score[hr]=0;earliest_available[hr]=i+1;
          loop_start[hr]=MAXBLOCK;
        }
      }
      if(itype[i]==UJUMP||itype[i]==RJUMP||itype[i]==SJUMP) {
        if(!ooo[i]) {
          if(count_free_regs(branch_regs[i].regmap)<=minimum_free_regs[i+1]) {
            for(hr=0;hr<HOST_REGS;hr++) {
              score[hr]=0;earliest_available[hr]=i+1;
              loop_start[hr]=MAXBLOCK;
            }
          }
        }else{
          if(count_free_regs(regs[i].regmap)<=minimum_free_regs[i+1]) {
            for(hr=0;hr<HOST_REGS;hr++) {
              score[hr]=0;earliest_available[hr]=i+1;
              loop_start[hr]=MAXBLOCK;
            }
          }
        }
      }
      // Mark unavailable registers
      for(hr=0;hr<HOST_REGS;hr++) {
        if(regs[i].regmap[hr]>=0) {
          score[hr]=0;earliest_available[hr]=i+1;
          loop_start[hr]=MAXBLOCK;
        }
        if(itype[i]==UJUMP||itype[i]==RJUMP||itype[i]==SJUMP) {
          if(branch_regs[i].regmap[hr]>=0) {
            score[hr]=0;earliest_available[hr]=i+2;
            loop_start[hr]=MAXBLOCK;
          }
        }
      }
      // No register allocations after unconditional jumps
      if(itype[i]==UJUMP||itype[i]==RJUMP)
      {
        for(hr=0;hr<HOST_REGS;hr++) {
          score[hr]=0;earliest_available[hr]=i+2;
          loop_start[hr]=MAXBLOCK;
        }
        i++; // Skip delay slot too
      }
      else
      // Possible match
      if(itype[i]==LOAD||itype[i]==STORE||itype[i]==RMW) {
        for(hr=0;hr<HOST_REGS;hr++) {
          if(hr!=EXCLUDE_REG) {
            end[hr]=i-1;
            for(j=i;j<slen-1;j++) {
              if(regs[j].regmap[hr]>=0) break;
              if(itype[j]==UJUMP||itype[j]==RJUMP||itype[j]==SJUMP) {
                if(branch_regs[j].regmap[hr]>=0) break;
                if(ooo[j]) {
                  if(count_free_regs(regs[j].regmap)<=minimum_free_regs[j+1]) break;
                }else{
                  if(count_free_regs(branch_regs[j].regmap)<=minimum_free_regs[j+1]) break;
                }
              }
              else if(count_free_regs(regs[j].regmap)<=minimum_free_regs[j]) break;
              if(itype[j]==UJUMP||itype[j]==RJUMP||itype[j]==CJUMP||itype[j]==SJUMP) {
                int t=(ba[j]-start)>>1;
                if(t<j&&t>=earliest_available[hr]) {
                  if(t==1||(t>1&&itype[t-2]!=UJUMP&&itype[t-2]!=RJUMP)||(t>1&&rt1[t-2]!=PR)) { // call/ret assumes no registers allocated
                    // Score a point for hoisting loop invariant
                    if(t<loop_start[hr]) loop_start[hr]=t;
                    score[hr]++;
                    end[hr]=j;
                  }
                }
                else if(t<j) {
                  if(regs[t].regmap[hr]==reg) {
                    // Score a point if the branch target matches this register
                    score[hr]++;
                    end[hr]=j;
                  }
                }
                if(itype[j+1]==LOAD||itype[j+1]==STORE||itype[j+1]==RMW) {
                  score[hr]++;
                  end[hr]=j;
                }
              }
              if(itype[j]==UJUMP||itype[j]==RJUMP)
              {
                // Stop on unconditional branch
                break;
              }
              else
              if(itype[j]==LOAD||itype[j]==STORE||itype[j]==RMW) {
                score[hr]++;
                end[hr]=j;
              }
            }
          }
        }
        // Find highest score and allocate that register
        int maxscore=0;
        for(hr=0;hr<HOST_REGS;hr++) {
          if(hr!=EXCLUDE_REG) {
            if(score[hr]>score[maxscore]) {
              maxscore=hr;
            }
          }
        }
        if(score[maxscore]>1)
        {
          if(i<loop_start[maxscore]) loop_start[maxscore]=i;
          for(j=loop_start[maxscore];j<slen&&j<=end[maxscore];j++) {
            assert(regs[j].regmap[maxscore]<0);
            if(j>loop_start[maxscore]) regs[j].regmap_entry[maxscore]=reg;
            regs[j].regmap[maxscore]=reg;
            regs[j].dirty&=~(1<<maxscore);
            regs[j].wasdoingcp&=~(1<<maxscore);
            regs[j].isdoingcp&=~(1<<maxscore);
            if(itype[j]==UJUMP||itype[j]==RJUMP||itype[j]==CJUMP||itype[j]==SJUMP) {
              if(itype[j]!=CJUMP) {
                branch_regs[j].regmap[maxscore]=reg;
                branch_regs[j].wasdirty&=~(1<<maxscore);
                branch_regs[j].dirty&=~(1<<maxscore);
                branch_regs[j].wasdoingcp&=~(1<<maxscore);
                branch_regs[j].isdoingcp&=~(1<<maxscore);
                if(itype[j]==SJUMP) {
                  regmap_pre[j+2][maxscore]=reg;
                  regs[j+2].wasdirty&=~(1<<maxscore);
                }
              }
              else { // if(itype[j]==CJUMP)
                regmap_pre[j+1][maxscore]=reg;
                regs[j+1].wasdirty&=~(1<<maxscore);
              }
              // loop optimization (loop_preload)
              int t=(ba[j]-start)>>1;
              if(t==loop_start[maxscore]) {
                if(t==1||(t>1&&itype[t-2]!=UJUMP&&itype[t-2]!=RJUMP)||(t>1&&rt1[t-2]!=PR)) // call/ret assumes no registers allocated
                  regs[t].regmap_entry[maxscore]=reg;
              }
            }
            else
            {
              if(j<1||(itype[j-1]!=RJUMP&&itype[j-1]!=UJUMP&&itype[j-1]!=SJUMP)) {
                regmap_pre[j+1][maxscore]=reg;
                regs[j+1].wasdirty&=~(1<<maxscore);
              }
            }
          }
          i=j-1;
          if(itype[j-1]==RJUMP||itype[j-1]==UJUMP||itype[j-1]==SJUMP) i++; // skip delay slot
          for(hr=0;hr<HOST_REGS;hr++) {
            score[hr]=0;earliest_available[hr]=i+i;
            loop_start[hr]=MAXBLOCK;
          }
        }
      }
    }
  }
  #endif
  
  // This allocates registers (if possible) one instruction prior
  // to use, which can avoid a load-use penalty on certain CPUs.
  for(i=0;i<slen-1;i++)
  {
    if(!i||(itype[i-1]!=UJUMP&&itype[i-1]!=CJUMP&&itype[i-1]!=SJUMP&&itype[i-1]!=RJUMP))
    {
      if(!bt[i+1])
      {
        if(itype[i]==LOAD||itype[i]==PCREL||itype[i]==MOV||itype[i]==ALU||itype[i]==SHIFTIMM||itype[i]==IMM8||itype[i]==EXT||itype[i]==FLAGS)
        {
          if(rs1[i+1]>=0) {
            if((hr=get_reg(regs[i+1].regmap,rs1[i+1]==TBIT?SR:rs1[i+1]))>=0)
            {
              if(regs[i].regmap[hr]<0&&regs[i+1].regmap_entry[hr]<0
                 &&count_free_regs(regs[i].regmap)>minimum_free_regs[i]) 
              {
                regs[i].regmap[hr]=regs[i+1].regmap[hr];
                regmap_pre[i+1][hr]=regs[i+1].regmap[hr];
                regs[i+1].regmap_entry[hr]=regs[i+1].regmap[hr];
                regs[i].isdoingcp&=~(1<<hr);
                regs[i].isdoingcp|=regs[i+1].isdoingcp&(1<<hr);
                cpmap[i][hr]=cpmap[i+1][hr];
                regs[i+1].wasdirty&=~(1<<hr);
                regs[i].dirty&=~(1<<hr);
              }
            }
          }
          if(rs2[i+1]>=0) {
            if((hr=get_reg(regs[i+1].regmap,rs2[i+1]==TBIT?SR:rs2[i+1]))>=0)
            {
              if(regs[i].regmap[hr]<0&&regs[i+1].regmap_entry[hr]<0
                 &&count_free_regs(regs[i].regmap)>minimum_free_regs[i]) 
              {
                regs[i].regmap[hr]=regs[i+1].regmap[hr];
                regmap_pre[i+1][hr]=regs[i+1].regmap[hr];
                regs[i+1].regmap_entry[hr]=regs[i+1].regmap[hr];
                regs[i].isdoingcp&=~(1<<hr);
                regs[i].isdoingcp|=regs[i+1].isdoingcp&(1<<hr);
                cpmap[i][hr]=cpmap[i+1][hr];
                regs[i+1].wasdirty&=~(1<<hr);
                regs[i].dirty&=~(1<<hr);
              }
            }
          }
          if(rs3[i+1]>=0) {
            if((hr=get_reg(regs[i+1].regmap,rs3[i+1]==TBIT?SR:rs3[i+1]))>=0)
            {
              if(regs[i].regmap[hr]<0&&regs[i+1].regmap_entry[hr]<0
                 &&count_free_regs(regs[i].regmap)>minimum_free_regs[i]) 
              {
                regs[i].regmap[hr]=regs[i+1].regmap[hr];
                regmap_pre[i+1][hr]=regs[i+1].regmap[hr];
                regs[i+1].regmap_entry[hr]=regs[i+1].regmap[hr];
                regs[i].isdoingcp&=~(1<<hr);
                regs[i].isdoingcp|=regs[i+1].isdoingcp&(1<<hr);
                cpmap[i][hr]=cpmap[i+1][hr];
                regs[i+1].wasdirty&=~(1<<hr);
                regs[i].dirty&=~(1<<hr);
              }
            }
          }
          if(rt1[i+1]==TBIT||rt2[i+1]==TBIT) {
            if(rt1[i+1]!=SR&&rt2[i+1]!=SR)
            if((hr=get_reg(regs[i+1].regmap,SR))>=0)
            {
              if(regs[i].regmap[hr]<0&&regs[i+1].regmap_entry[hr]<0
                 &&count_free_regs(regs[i].regmap)>minimum_free_regs[i]) 
              {
                regs[i].regmap[hr]=regs[i+1].regmap[hr];
                regmap_pre[i+1][hr]=regs[i+1].regmap[hr];
                regs[i+1].regmap_entry[hr]=regs[i+1].regmap[hr];
                regs[i].isdoingcp&=~(1<<hr);
                regs[i].isdoingcp|=regs[i+1].isdoingcp&(1<<hr);
                cpmap[i][hr]=cpmap[i+1][hr];
                regs[i+1].wasdirty&=~(1<<hr);
                regs[i].dirty&=~(1<<hr);
              }
            }
          }
          // Preload target address for load instruction (non-constant)
          if(itype[i+1]==LOAD&&rs1[i+1]>=0&&get_reg(regs[i+1].regmap,rs1[i+1])<0) {
            if((hr=get_reg(regs[i+1].regmap,rt1[i+1]))>=0)
            {
              if(regs[i].regmap[hr]<0&&regs[i+1].regmap_entry[hr]<0
                 &&count_free_regs(regs[i].regmap)>minimum_free_regs[i]) 
              {
                regs[i].regmap[hr]=rs1[i+1];
                regmap_pre[i+1][hr]=rs1[i+1];
                regs[i+1].regmap_entry[hr]=rs1[i+1];
                regs[i].isdoingcp&=~(1<<hr);
                regs[i].isdoingcp|=regs[i+1].isdoingcp&(1<<hr);
                cpmap[i][hr]=cpmap[i+1][hr];
                regs[i+1].wasdirty&=~(1<<hr);
                regs[i].dirty&=~(1<<hr);
              }
            }
          }
          #ifndef HOST_IMM_ADDR32
          // Preload map address
          if(itype[i+1]==LOAD||itype[i+1]==STORE) {
            hr=get_reg(regs[i+1].regmap,MOREG);
            if(hr>=0) {
              int sr=get_reg(regs[i+1].regmap,rs1[i+1]);
              if(sr>=0&&((regs[i+1].wasdoingcp>>sr)&1)
                 &&count_free_regs(regs[i].regmap)>minimum_free_regs[i]) {
                int nr;
                if(regs[i].regmap[hr]<0&&regs[i+1].regmap_entry[hr]<0)
                {
                  regs[i].regmap[hr]=MGEN1+((i+1)&1);
                  regmap_pre[i+1][hr]=MGEN1+((i+1)&1);
                  regs[i+1].regmap_entry[hr]=MGEN1+((i+1)&1);
                  regs[i].isdoingcp&=~(1<<hr);
                  regs[i].isdoingcp|=regs[i+1].isdoingcp&(1<<hr);
                  cpmap[i][hr]=cpmap[i+1][hr];
                  regs[i+1].wasdirty&=~(1<<hr);
                  regs[i].dirty&=~(1<<hr);
                }
                else if((nr=get_reg2(regs[i].regmap,regs[i+1].regmap,-1))>=0)
                {
                  // move it to another register
                  regs[i+1].regmap[hr]=-1;
                  regmap_pre[i+2][hr]=-1;
                  regs[i+1].regmap[nr]=MOREG;
                  regmap_pre[i+2][nr]=MOREG;
                  regs[i].regmap[nr]=MGEN1+((i+1)&1);
                  regmap_pre[i+1][nr]=MGEN1+((i+1)&1);
                  regs[i+1].regmap_entry[nr]=MGEN1+((i+1)&1);
                  regs[i].isdoingcp&=~(1<<nr);
                  regs[i+1].isdoingcp&=~(1<<nr);
                  regs[i].dirty&=~(1<<nr);
                  regs[i+1].wasdirty&=~(1<<nr);
                  regs[i+1].dirty&=~(1<<nr);
                  regs[i+2].wasdirty&=~(1<<nr);
                }
              }
            }
          }
          #endif
          // Address for store instruction (non-constant)
          if(itype[i+1]==STORE) {
            if(get_reg(regs[i+1].regmap,rs1[i+1])<0) {
              hr=get_reg2(regs[i].regmap,regs[i+1].regmap,-1);
              if(hr<0) hr=get_reg(regs[i+1].regmap,-1);
              else {regs[i+1].regmap[hr]=AGEN1+((i+1)&1);regs[i+1].isdoingcp&=~(1<<hr);}
              assert(hr>=0);
              if(regs[i].regmap[hr]<0&&regs[i+1].regmap_entry[hr]<0
                 &&count_free_regs(regs[i].regmap)>minimum_free_regs[i]) 
              {
                regs[i].regmap[hr]=rs1[i+1];
                regmap_pre[i+1][hr]=rs1[i+1];
                regs[i+1].regmap_entry[hr]=rs1[i+1];
                regs[i].isdoingcp&=~(1<<hr);
                regs[i].isdoingcp|=regs[i+1].isdoingcp&(1<<hr);
                cpmap[i][hr]=cpmap[i+1][hr];
                regs[i+1].wasdirty&=~(1<<hr);
                regs[i].dirty&=~(1<<hr);
              }
            }
          }
          // Load/store address (constant)
          if(itype[i+1]==LOAD||itype[i+1]==STORE) {
            if(itype[i+1]==LOAD) 
              hr=get_reg(regs[i+1].regmap,rt1[i+1]);
            if(itype[i+1]==STORE) {
              hr=get_reg(regs[i+1].regmap,AGEN1+((i+1)&1));
              if(hr<0) hr=get_reg(regs[i+1].regmap,-1);
            }
            if(hr>=0&&regs[i].regmap[hr]<0
               &&count_free_regs(regs[i].regmap)>minimum_free_regs[i]) 
            {
              int rs=get_reg(regs[i+1].regmap,rs1[i+1]);
              if(rs>=0&&((regs[i+1].wasdoingcp>>rs)&1)) {
                regs[i].regmap[hr]=AGEN1+((i+1)&1);
                regmap_pre[i+1][hr]=AGEN1+((i+1)&1);
                regs[i+1].regmap_entry[hr]=AGEN1+((i+1)&1);
                regs[i].isdoingcp&=~(1<<hr);
                regs[i+1].wasdirty&=~(1<<hr);
                regs[i].dirty&=~(1<<hr);
              }
            }
          }
        }
      }
    }
  }
  }
  
  /* Pass 6 - Optimize clean/dirty state */
  clean_registers(0,slen-1,1);

  /* Pass 7 - Identify interrupt return locations */
  
  for (i=slen-1;i>=0;i--)
  {
    if(itype[i]==CJUMP||itype[i]==SJUMP)
    {
      // Avoid unnecessary constant propagation
      int hr;
      u32 sregs;
      for(hr=0;hr<HOST_REGS;hr++) {
        if(hr!=EXCLUDE_REG) {
          if(regs[i].regmap_entry[hr]>=0) {
            if(itype[i]==SJUMP) {
              if(regs[i].regmap_entry[hr]==rs1[i+1]) continue;
              if(regs[i].regmap_entry[hr]==rs2[i+1]) continue;
              if(regs[i].regmap_entry[hr]==rs3[i+1]) continue;
              if(regs[i].regmap_entry[hr]==rt1[i+1]) continue;
              if(regs[i].regmap_entry[hr]==rt2[i+1]) continue;
            }
            if(i>0) {
              if(regs[i].regmap_entry[hr]==rs1[i-1]) continue;
              if(regs[i].regmap_entry[hr]==rs2[i-1]) continue;
              if(regs[i].regmap_entry[hr]==rs3[i-1]) continue;
              if(regs[i].regmap_entry[hr]==rt1[i-1]) continue;
              if(regs[i].regmap_entry[hr]==rt2[i-1]) continue;
            }
            regs[i].wasdoingcp&=~(1<<hr);
            regs[i].isdoingcp&=~(1<<hr);
          }
        }
      }
      sregs=0;
      if(itype[i]==SJUMP)
      {
        // Don't intervene if constant propagation is being performed
        // on a register used by an instruction in the delay slot
        if(itype[i+1]==LOAD) {
          if(rs1[i+1]>=0) sregs|=1<<rs1[i+1];
          if(rs2[i+1]>=0) sregs|=1<<rs2[i+1];
        }
        if(itype[i+1]==STORE) {
          if(rs2[i+1]>=0) sregs|=1<<rs2[i+1];
          if(rs3[i+1]>=0) sregs|=1<<rs3[i+1];
        }
      }
      // If no constant propagation is being done, mark this address as a
      // branch target since it may be called upon return from interrupt
      if(!regs[i].wasdoingcp&&!(regs[i].isconst&sregs))
        bt[i]=1;
    }    
  }

  /* Debug/disassembly */
  if((void*)assem_debug==(void*)printf) 
  for(i=0;i<slen;i++)
  {
    int r;
    printf("U:");
    for(r=0;r<=CCREG;r++) {
      if((unneeded_reg[i]>>r)&1) {
        if(r==SR) printf(" SR(16)");
        else if(r==GBR) printf(" GBR(17)");
        else if(r==VBR) printf(" VBR(18)");
        else if(r==MACH) printf(" MACH(19)");
        else if(r==MACL) printf(" MACL(20)");
        else if(r==PR) printf(" PR(21)");
        else if(r==TBIT) printf(" T(22)");
        else printf(" r%d",r);
      }
    }
    printf("\n");
    #if defined(__i386__)
    printf("pre: eax=%d ecx=%d edx=%d ebx=%d ebp=%d esi=%d edi=%d\n",regmap_pre[i][0],regmap_pre[i][1],regmap_pre[i][2],regmap_pre[i][3],regmap_pre[i][5],regmap_pre[i][6],regmap_pre[i][7]);
    #endif
    #if defined(__arm__) || defined(DRC_64)
    printf("pre: r0=%d r1=%d r2=%d r3=%d r4=%d r5=%d r6=%d r7=%d r8=%d r9=%d r10=%d r12=%d\n",regmap_pre[i][0],regmap_pre[i][1],regmap_pre[i][2],regmap_pre[i][3],regmap_pre[i][4],regmap_pre[i][5],regmap_pre[i][6],regmap_pre[i][7],regmap_pre[i][8],regmap_pre[i][9],regmap_pre[i][10],regmap_pre[i][12]);
    #endif
    printf("needs: ");
    if(needed_reg[i]&1) printf("eax ");
    if((needed_reg[i]>>1)&1) printf("ecx ");
    if((needed_reg[i]>>2)&1) printf("edx ");
    if((needed_reg[i]>>3)&1) printf("ebx ");
    if((needed_reg[i]>>5)&1) printf("ebp ");
    if((needed_reg[i]>>6)&1) printf("esi ");
    if((needed_reg[i]>>7)&1) printf("edi ");
    printf("\n");
    #if defined(__i386__)
    printf("entry: eax=%d ecx=%d edx=%d ebx=%d ebp=%d esi=%d edi=%d\n",regs[i].regmap_entry[0],regs[i].regmap_entry[1],regs[i].regmap_entry[2],regs[i].regmap_entry[3],regs[i].regmap_entry[5],regs[i].regmap_entry[6],regs[i].regmap_entry[7]);
    printf("dirty: ");
    if(regs[i].wasdirty&1) printf("eax ");
    if((regs[i].wasdirty>>1)&1) printf("ecx ");
    if((regs[i].wasdirty>>2)&1) printf("edx ");
    if((regs[i].wasdirty>>3)&1) printf("ebx ");
    if((regs[i].wasdirty>>5)&1) printf("ebp ");
    if((regs[i].wasdirty>>6)&1) printf("esi ");
    if((regs[i].wasdirty>>7)&1) printf("edi ");
    #endif
    #if defined(__arm__) || defined(DRC_64)
    printf("entry: r0=%d r1=%d r2=%d r3=%d r4=%d r5=%d r6=%d r7=%d r8=%d r9=%d r10=%d r12=%d\n",regs[i].regmap_entry[0],regs[i].regmap_entry[1],regs[i].regmap_entry[2],regs[i].regmap_entry[3],regs[i].regmap_entry[4],regs[i].regmap_entry[5],regs[i].regmap_entry[6],regs[i].regmap_entry[7],regs[i].regmap_entry[8],regs[i].regmap_entry[9],regs[i].regmap_entry[10],regs[i].regmap_entry[12]);
    printf("dirty: ");
    if(regs[i].wasdirty&1) printf("r0 ");
    if((regs[i].wasdirty>>1)&1) printf("r1 ");
    if((regs[i].wasdirty>>2)&1) printf("r2 ");
    if((regs[i].wasdirty>>3)&1) printf("r3 ");
    if((regs[i].wasdirty>>4)&1) printf("r4 ");
    if((regs[i].wasdirty>>5)&1) printf("r5 ");
    if((regs[i].wasdirty>>6)&1) printf("r6 ");
    if((regs[i].wasdirty>>7)&1) printf("r7 ");
    if((regs[i].wasdirty>>8)&1) printf("r8 ");
    if((regs[i].wasdirty>>9)&1) printf("r9 ");
    if((regs[i].wasdirty>>10)&1) printf("r10 ");
    if((regs[i].wasdirty>>12)&1) printf("r12 ");
    #endif
    printf("ccadj=%d",ccadj[i]);
    printf("\n");
    disassemble_inst(i);
    #if defined(__i386__)
    printf("eax=%d ecx=%d edx=%d ebx=%d ebp=%d esi=%d edi=%d dirty: ",regs[i].regmap[0],regs[i].regmap[1],regs[i].regmap[2],regs[i].regmap[3],regs[i].regmap[5],regs[i].regmap[6],regs[i].regmap[7]);
    if(regs[i].dirty&1) printf("eax ");
    if((regs[i].dirty>>1)&1) printf("ecx ");
    if((regs[i].dirty>>2)&1) printf("edx ");
    if((regs[i].dirty>>3)&1) printf("ebx ");
    if((regs[i].dirty>>5)&1) printf("ebp ");
    if((regs[i].dirty>>6)&1) printf("esi ");
    if((regs[i].dirty>>7)&1) printf("edi ");
    #endif
    #if defined(__arm__) || defined(DRC_64)
    printf("r0=%d r1=%d r2=%d r3=%d r4=%d r5=%d r6=%d r7=%d r8=%d r9=%d r10=%d r12=%d dirty: ",regs[i].regmap[0],regs[i].regmap[1],regs[i].regmap[2],regs[i].regmap[3],regs[i].regmap[4],regs[i].regmap[5],regs[i].regmap[6],regs[i].regmap[7],regs[i].regmap[8],regs[i].regmap[9],regs[i].regmap[10],regs[i].regmap[12]);
    if(regs[i].dirty&1) printf("r0 ");
    if((regs[i].dirty>>1)&1) printf("r1 ");
    if((regs[i].dirty>>2)&1) printf("r2 ");
    if((regs[i].dirty>>3)&1) printf("r3 ");
    if((regs[i].dirty>>4)&1) printf("r4 ");
    if((regs[i].dirty>>5)&1) printf("r5 ");
    if((regs[i].dirty>>6)&1) printf("r6 ");
    if((regs[i].dirty>>7)&1) printf("r7 ");
    if((regs[i].dirty>>8)&1) printf("r8 ");
    if((regs[i].dirty>>9)&1) printf("r9 ");
    if((regs[i].dirty>>10)&1) printf("r10 ");
    if((regs[i].dirty>>12)&1) printf("r12 ");
    #endif
    printf("\n");
    if(regs[i].isdoingcp) {
      printf("constants: ");
      #if defined(__i386__)
      if(regs[i].isdoingcp&1) printf("eax=%x ",(int)cpmap[i][0]);
      if((regs[i].isdoingcp>>1)&1) printf("ecx=%x ",(int)cpmap[i][1]);
      if((regs[i].isdoingcp>>2)&1) printf("edx=%x ",(int)cpmap[i][2]);
      if((regs[i].isdoingcp>>3)&1) printf("ebx=%x ",(int)cpmap[i][3]);
      if((regs[i].isdoingcp>>5)&1) printf("ebp=%x ",(int)cpmap[i][5]);
      if((regs[i].isdoingcp>>6)&1) printf("esi=%x ",(int)cpmap[i][6]);
      if((regs[i].isdoingcp>>7)&1) printf("edi=%x ",(int)cpmap[i][7]);
      #endif
      #if defined(__arm__) || defined(DRC_64)
      if(regs[i].isdoingcp&1) printf("r0=%x ",(int)cpmap[i][0]);
      if((regs[i].isdoingcp>>1)&1) printf("r1=%x ",(int)cpmap[i][1]);
      if((regs[i].isdoingcp>>2)&1) printf("r2=%x ",(int)cpmap[i][2]);
      if((regs[i].isdoingcp>>3)&1) printf("r3=%x ",(int)cpmap[i][3]);
      if((regs[i].isdoingcp>>4)&1) printf("r4=%x ",(int)cpmap[i][4]);
      if((regs[i].isdoingcp>>5)&1) printf("r5=%x ",(int)cpmap[i][5]);
      if((regs[i].isdoingcp>>6)&1) printf("r6=%x ",(int)cpmap[i][6]);
      if((regs[i].isdoingcp>>7)&1) printf("r7=%x ",(int)cpmap[i][7]);
      if((regs[i].isdoingcp>>8)&1) printf("r8=%x ",(int)cpmap[i][8]);
      if((regs[i].isdoingcp>>9)&1) printf("r9=%x ",(int)cpmap[i][9]);
      if((regs[i].isdoingcp>>10)&1) printf("r10=%x ",(int)cpmap[i][10]);
      if((regs[i].isdoingcp>>12)&1) printf("r12=%x ",(int)cpmap[i][12]);
      #endif
      printf("\n");
    }
    if(itype[i]==RJUMP||itype[i]==UJUMP||itype[i]==CJUMP||itype[i]==SJUMP) {
      #if defined(__i386__)
      printf("branch(%d): eax=%d ecx=%d edx=%d ebx=%d ebp=%d esi=%d edi=%d dirty: ",i,branch_regs[i].regmap[0],branch_regs[i].regmap[1],branch_regs[i].regmap[2],branch_regs[i].regmap[3],branch_regs[i].regmap[5],branch_regs[i].regmap[6],branch_regs[i].regmap[7]);
      if(branch_regs[i].dirty&1) printf("eax ");
      if((branch_regs[i].dirty>>1)&1) printf("ecx ");
      if((branch_regs[i].dirty>>2)&1) printf("edx ");
      if((branch_regs[i].dirty>>3)&1) printf("ebx ");
      if((branch_regs[i].dirty>>5)&1) printf("ebp ");
      if((branch_regs[i].dirty>>6)&1) printf("esi ");
      if((branch_regs[i].dirty>>7)&1) printf("edi ");
      #endif
      #if defined(__arm__) || defined(DRC_64)
      printf("branch(%d): r0=%d r1=%d r2=%d r3=%d r4=%d r5=%d r6=%d r7=%d r8=%d r9=%d r10=%d r12=%d dirty: ",i,branch_regs[i].regmap[0],branch_regs[i].regmap[1],branch_regs[i].regmap[2],branch_regs[i].regmap[3],branch_regs[i].regmap[4],branch_regs[i].regmap[5],branch_regs[i].regmap[6],branch_regs[i].regmap[7],branch_regs[i].regmap[8],branch_regs[i].regmap[9],branch_regs[i].regmap[10],branch_regs[i].regmap[12]);
      if(branch_regs[i].dirty&1) printf("r0 ");
      if((branch_regs[i].dirty>>1)&1) printf("r1 ");
      if((branch_regs[i].dirty>>2)&1) printf("r2 ");
      if((branch_regs[i].dirty>>3)&1) printf("r3 ");
      if((branch_regs[i].dirty>>4)&1) printf("r4 ");
      if((branch_regs[i].dirty>>5)&1) printf("r5 ");
      if((branch_regs[i].dirty>>6)&1) printf("r6 ");
      if((branch_regs[i].dirty>>7)&1) printf("r7 ");
      if((branch_regs[i].dirty>>8)&1) printf("r8 ");
      if((branch_regs[i].dirty>>9)&1) printf("r9 ");
      if((branch_regs[i].dirty>>10)&1) printf("r10 ");
      if((branch_regs[i].dirty>>12)&1) printf("r12 ");
      #endif
      printf("\n");
    }
  }

  /* Pass 8 - Assembly */
  {
  u32 dirty_pre=0;
  linkcount=0;stubcount=0;
  ds=0;is_delayslot=0;
  beginning=(pointer)out;
  (void)beginning; /* read by the assert and the ARM cache flush */
  for(i=0;i<slen;i++)
  {
    if((void*)assem_debug==(void*)printf) disassemble_inst(i);
    if(ds) {
      ds=0; // Skip delay slot
      if(bt[i]) assem_debug("OOPS - branch into delay slot\n");
      instr_addr[i]=0;
    } else {
      int srloaded;

      if(i<2||(itype[i-2]!=UJUMP&&itype[i-2]!=RJUMP&&itype[i-1]!=DATA))
      {
        wb_valid(regmap_pre[i],regs[i].regmap_entry,dirty_pre,regs[i].wasdirty,
              unneeded_reg[i]);
      }
      if(itype[i]==SJUMP) dirty_pre=branch_regs[i].dirty;
      else dirty_pre=regs[i].dirty;
      // write back
      if(i<2||(itype[i-2]!=UJUMP&&itype[i-2]!=RJUMP&&itype[i-1]!=DATA))
      {
        wb_invalidate(regmap_pre[i],regs[i].regmap_entry,regs[i].wasdirty,
                      unneeded_reg[i]);
        loop_preload(regmap_pre[i],regs[i].regmap_entry);
      }
      // branch target entry point
      instr_addr[i]=(pointer)out;
      assem_debug("<->\n");
      // load regs
      if(regs[i].regmap_entry[HOST_CCREG]==CCREG&&regs[i].regmap[HOST_CCREG]!=CCREG)
        wb_register(CCREG,regs[i].regmap_entry,regs[i].wasdirty);
      load_regs(regs[i].regmap_entry,regs[i].regmap,rs1[i],rs2[i],rs3[i]);
      srloaded=(rs1[i]==TBIT||rs2[i]==TBIT||rs3[i]==TBIT||rs1[i]==SR||rs2[i]==SR||rs3[i]==SR);
      if(rt1[i]==TBIT||rt2[i]==TBIT)
        if(!srloaded&&rt1[i]!=SR&&rt2[i]!=SR)
          {srloaded=1;load_regs(regs[i].regmap_entry,regs[i].regmap,SR,SR,SR);}
      // A delayed conditional branch runs a MAC.L or MAC.W in its delay slot after the test, with
      // MACL and MACH where the branch's map puts them (load_regs_moved finds them there and loads
      // nothing). The MAC reads them without naming them as sources, so they are loaded here as
      // complex_assemble loads them. Every way in passes here: the fall-through, a branch to the
      // branch, and the return from its cycle-count stub, after which the host registers hold
      // what the C code left.
      if(itype[i]==SJUMP&&itype[i+1]==COMPLEX&&(opcode[i+1]|4)==4&&opcode2[i+1]==15)
        load_regs(regs[i].regmap_entry,regs[i].regmap,MACL,MACH,MACH);
      address_generation(i,&regs[i],regs[i].regmap_entry);
      load_consts(regmap_pre[i],regs[i].regmap,i);
      if(itype[i]==RJUMP||itype[i]==UJUMP||itype[i]==SJUMP)
      {
        // Load the delay slot registers if necessary
        if(!srloaded&&rt1[i+1]!=SR&&rt2[i+1]!=SR&&(rt1[i+1]==TBIT||rt2[i+1]==TBIT))
          {srloaded=1;load_regs(regs[i].regmap_entry,regs[i].regmap,SR,SR,SR);}

        if(rs1[i+1]!=rs1[i]&&rs1[i+1]!=rs2[i]&&rs1[i+1]!=rs3[i])
          if(!srloaded||(rs1[i+1]!=TBIT&&rs1[i+1]!=SR))
            load_regs(regs[i].regmap_entry,regs[i].regmap,rs1[i+1],rs1[i+1],rs1[i+1]);

        if(rs2[i+1]!=rs1[i+1]&&rs2[i+1]!=rs1[i]&&rs2[i+1]!=rs2[i]&&rs2[i+1]!=rs3[i])
          if(!srloaded||(rs2[i+1]!=TBIT&&rs2[i+1]!=SR))
            load_regs(regs[i].regmap_entry,regs[i].regmap,rs2[i+1],rs2[i+1],rs2[i+1]);

        if(rs3[i+1]!=rs1[i+1]&&rs3[i+1]!=rs2[i+1]&&rs3[i+1]!=rs1[i]&&rs3[i+1]!=rs2[i]&&rs3[i+1]!=rs3[i])
          if(!srloaded||(rs3[i+1]!=TBIT&&rs3[i+1]!=SR))
            load_regs(regs[i].regmap_entry,regs[i].regmap,rs3[i+1],rs3[i+1],rs3[i+1]);
      }
      else if(i+1<slen)
      {
        signed char preload1, preload2, preload3;
        // Preload registers for following instruction
        preload1=rs1[i+1];
        if(preload1==TBIT||preload1==SR) {
          if(!srloaded) {preload1=SR;srloaded=1;}
          else preload1=-1;
        }
        if(preload1!=rs1[i]&&preload1!=rs2[i]&&preload1!=rs3[i])
          if(preload1!=rt1[i]&&preload1!=rt2[i])
            load_regs(regs[i].regmap_entry,regs[i].regmap,preload1,preload1,preload1);
        preload2=rs2[i+1];
        if(preload2==TBIT||preload2==SR) {
          if(!srloaded) {preload2=SR;srloaded=1;}
          else preload2=-1;
        }
        if(preload2!=rs1[i+1]&&preload2!=rs1[i]&&preload2!=rs2[i]&&preload2!=rs3[i])
          if(preload2!=rt1[i]&&preload2!=rt2[i])
            load_regs(regs[i].regmap_entry,regs[i].regmap,preload2,preload2,preload2);
        preload3=rs3[i+1];
        if(preload3==TBIT||preload3==SR) {
          if(!srloaded) {preload3=SR;srloaded=1;}
          else preload3=-1;
        }
        if(preload3!=rs1[i+1]&&preload3!=rs2[i+1]&&preload3!=rs1[i]&&preload3!=rs2[i]&&preload3!=rs3[i])
          if(preload3!=rt1[i]&&preload3!=rt2[i])
            load_regs(regs[i].regmap_entry,regs[i].regmap,preload3,preload3,preload3);
        if(rt1[i+1]==TBIT||rt2[i+1]==TBIT)
          if(!srloaded&&rt1[i]!=SR&&rt2[i]!=SR&&rt1[i+1]!=SR&&rt2[i+1]!=SR)
            {srloaded=1;load_regs(regs[i].regmap_entry,regs[i].regmap,SR,SR,SR);}
      }
      // TODO: if(is_ooo(i)) address_generation(i+1);
      if(itype[i]==LOAD||itype[i]==STORE||itype[i]==RMW) 
        load_regs(regs[i].regmap_entry,regs[i].regmap,MMREG,MMREG,MMREG);
      // assemble
      switch(itype[i]) {
        case ALU:
          alu_assemble(i,&regs[i]);break;
        case IMM8:
          imm8_assemble(i,&regs[i]);break;
        case SHIFTIMM:
          shiftimm_assemble(i,&regs[i]);break;
        case LOAD:
          load_assemble(i,&regs[i]);break;
        case STORE:
          store_assemble(i,&regs[i]);break;
        case RMW:
          rmw_assemble(i,&regs[i]);break;
        case PCREL:
          pcrel_assemble(i,&regs[i]);break;
        case MULTDIV:
          multdiv_assemble(i,&regs[i]);break;
        case MOV:
          mov_assemble(i,&regs[i]);break;
        case EXT:
          ext_assemble(i,&regs[i]);break;
        case FLAGS:
          flags_assemble(i,&regs[i]);break;
        case COMPLEX:
          complex_assemble(i,&regs[i]);break;
        case SYSTEM:
          system_assemble(i,&regs[i]);break;
        case BIOS:
          bios_assemble(i,&regs[i]);break;
        case UJUMP:
          ujump_assemble(i,&regs[i]);ds=1;break;
        case RJUMP:
          rjump_assemble(i,&regs[i]);ds=1;break;
        case CJUMP:
          cjump_assemble(i,&regs[i]);break;
        case SJUMP:
          sjump_assemble(i,&regs[i]);ds=1;break;
      }
      if(itype[i]==UJUMP||itype[i]==RJUMP||(source[i]>>16)==0x1000)
        literal_pool(1024);
      else
        literal_pool_jumpover(256);
    }
  }
  // If the block did not end with an unconditional branch,
  // add a jump to the next instruction.
  if(writes_sr(source[i-1])&&!(i>1&&(itype[i-2]==UJUMP||itype[i-2]==RJUMP||itype[i-2]==SJUMP))) {
    sr_write_exit(i);
  }
  else if(i>1) {
    if(itype[i-2]!=UJUMP&&itype[i-2]!=RJUMP&&itype[i-1]!=DATA) {
      assert(i==slen);
      if(itype[i-2]!=SJUMP) {
        store_regs_bt(regs[i-1].regmap,regs[i-1].dirty,start+i*2);
        if(regs[i-1].regmap[HOST_CCREG]!=CCREG)
          emit_loadreg(CCREG,HOST_CCREG);
        emit_addimm(HOST_CCREG,CLOCK_DIVIDER*(ccadj[i-1]+1),HOST_CCREG);
      }
      else
      {
        store_regs_bt(regs[i-2].regmap,regs[i-2].dirty,start+i*2);
        assert(regs[i-2].regmap[HOST_CCREG]==CCREG);
      }
      diag20_fallthrough_cc_check(start+i*2); /* PERFDIAG diag20 */
      add_to_linker((pointer)out,start+i*2,0);
      emit_jmp(0);
    }
  }
  else
  {
    assert(i>0);
    store_regs_bt(regs[i-1].regmap,regs[i-1].dirty,start+i*2);
    if(regs[i-1].regmap[HOST_CCREG]!=CCREG)
      emit_loadreg(CCREG,HOST_CCREG);
    emit_addimm(HOST_CCREG,CLOCK_DIVIDER*(ccadj[i-1]+1),HOST_CCREG);
    diag20_fallthrough_cc_check(start+i*2); /* PERFDIAG diag20 */
    add_to_linker((pointer)out,start+i*2,0);
    emit_jmp(0);
  }

  // Stubs
  for(i=0;i<stubcount;i++)
  {
    switch(stubs[i][0])
    {
      case LOADB_STUB:
      case LOADW_STUB:
      case LOADL_STUB:
      case LOADS_STUB:
        do_readstub(i);break;
      case STOREB_STUB:
      case STOREW_STUB:
      case STOREL_STUB:
        do_writestub(i);break;
      case RMWT_STUB:
      case RMWA_STUB:
      case RMWX_STUB:
      case RMWO_STUB:
        do_rmwstub(i);break;
      case CC_STUB:
        do_ccstub(i);break;
    }
  }
  }

  /* Pass 9 - Linker */
  {
  pointer *ht_bin;
  pointer entry_point;
  u32 alignedlen;
  u32 alignedstart;
  u32 index;
  for(i=0;i<linkcount;i++)
  {
    assem_debug("%8x -> %8x\n",link_addr[i][0],link_addr[i][1]);
    literal_pool(64);
    if(!link_addr[i][2])
    {
      void *stub=out;
      void *addr=check_addr(link_addr[i][1]);
      emit_extjump(link_addr[i][0],link_addr[i][1]);
      if(addr) {
        set_jump_target(link_addr[i][0],(pointer)addr);
        add_link(link_addr[i][1],stub);
      }
      else set_jump_target(link_addr[i][0],(pointer)stub);
    }
    else
    {
      // Internal branch
      int target=(link_addr[i][1]-start)>>1;
      assert(target>=0&&target<slen);
      assert(instr_addr[target]);
      set_jump_target(link_addr[i][0],instr_addr[target]);
    }
  }
  // External Branch Targets (jump_in)
  if(copy+slen*2+4>shadow+sizeof(shadow)) copy=shadow;
  for(i=0;i<slen;i++)
  {
    if(bt[i]||i==0)
    {
      if(itype[i]==CJUMP||itype[i]==SJUMP) assert(instr_addr[i]);
      if(instr_addr[i]) // TODO - delay slots (=null)
      {
        u32 vaddr=start+i*2+slave;
        u32 page=(vaddr&0xDFFFFFFF)>>12;
        if(page>1024) page=1024+(page&1023);
        literal_pool(256);
        assem_debug("%8x (%d) <- %8x\n",instr_addr[i],i,start+i*2);
        assem_debug("jump_in: %x\n",start+i*2);
        // the range do_dirty_stub's stub checks: the source's words, whole
        ll_add_dirty(jump_dirty+page,vaddr,(void *)out,(pointer)source&~3,((pointer)source+slen*2+2)&~3);
        entry_point=do_dirty_stub(i);
        ll_add_nodup_bounds(jump_in+page,vaddr,(void *)entry_point,(pointer)source&~3,((pointer)source+slen*2+2)&~3);
        if((itype[i]==CJUMP||itype[i]==SJUMP)&&ccstub_return[i]) set_jump_target(ccstub_return[i],entry_point);

        // If there was an existing entry in the hash table,
        // replace it with the new address.
        // Don't add new entries.  We'll insert the
        // ones that actually get used in check_addr().
        ht_bin=hash_table[ht_index(vaddr)];
        if(ht_bin[0]==vaddr) {
          ht_bin[1]=entry_point;
        }
        if(ht_bin[2]==vaddr) {
          ht_bin[3]=entry_point;
        }
      }
    }
  }
  // Write out the literal pool if necessary
  literal_pool(0);
  #ifdef CORTEX_A8_BRANCH_PREDICTION_HACK
  // Align code
  if(((u32)(pointer)out)&7) emit_addnop(13);
  #endif
  assert((pointer)out-beginning<MAX_OUTPUT_BLOCK_SIZE);
  alignedlen=((((pointer)source)+slen*2+2)&~2)-(pointer)alignedsource;
  memcpy(copy,alignedsource,alignedlen);
  copy+=alignedlen;
  
  #if defined(__arm__) || defined(__aarch64__)
  __clear_cache((void *)beginning,out);
  #endif
  
  // If we're within 256K of the end of the buffer,
  // start over from the beginning. (Is 256K enough?)
  diag19_dynarec_gen++; /* PERFDIAG diag19: new block compiled (buffer may wrap over live blocks) */
  if((pointer)out>BASE_ADDR+(1<<TARGET_SIZE_2)-MAX_OUTPUT_BLOCK_SIZE-JUMP_TABLE_SIZE) out=(u8 *)BASE_ADDR;
  
  // Trap writes to any of the pages we compiled
  for(i=start>>12;i<=(start+slen*2)>>12;i++) {
    cached_code[i>>3]|=1<<(i&7);
    cached_code[(i^0x20000)>>3]|=1<<(i&7);
    #ifdef POINTERS_64BIT
    memory_map[i]|=0x4000000000000000LL;
    memory_map[i^0x20000]|=0x4000000000000000LL;
    #else
    memory_map[i]|=0x40000000;
    memory_map[i^0x20000]|=0x40000000;
    #endif
  }
  alignedstart=start&~3;
  index=alignedstart&0xDFFFFFFF;
  if(index>4194304) index=(addr|0x400000)&0x7fffff;
  for(i=0;i<alignedlen;i+=4) {
    cached_code_words[(index+i)>>5]|=1<<(((index+i)>>2)&7);
  }
  }
  
  /* Pass 10 - Free memory by expiring oldest blocks */
  
  {
  int end=((((pointer)out-BASE_ADDR)>>(TARGET_SIZE_2-16))+16384)&65535;
  while(expirep!=end)
  {
    int shift=TARGET_SIZE_2-3; // Divide into 8 blocks
    pointer base=BASE_ADDR+((pointer)(expirep>>13)<<shift); // Base address of this block
    inv_debug("EXP: Phase %d\n",expirep);
    switch((expirep>>11)&3)
    {
      case 0:
        // Clear jump_in and jump_dirty
        ll_remove_matching_addrs(jump_in+(expirep&2047),base,shift);
        ll_remove_matching_addrs(jump_dirty+(expirep&2047),base,shift);
        break;
      case 1:
        // Clear pointers
        ll_kill_pointers(jump_out[expirep&2047],base,shift);
        break;
      case 2:
        // Clear hash table
        for(i=0;i<32;i++) {
          pointer *ht_bin=hash_table[((expirep&2047)<<5)+i];
          if(same_region(ht_bin[3],base,shift) ||
             same_region(ht_bin[3]-MAX_OUTPUT_BLOCK_SIZE,base,shift)) {
            inv_debug("EXP: Remove hash %x -> %x\n",ht_bin[2],ht_bin[3]);
            ht_bin[2]=ht_bin[3]=-1;
          }
          if(same_region(ht_bin[1],base,shift) ||
             same_region(ht_bin[1]-MAX_OUTPUT_BLOCK_SIZE,base,shift)) {
            inv_debug("EXP: Remove hash %x -> %x\n",ht_bin[0],ht_bin[1]);
            ht_bin[0]=ht_bin[2];
            ht_bin[1]=ht_bin[3];
            ht_bin[2]=ht_bin[3]=-1;
          }
        }
        break;
      case 3:
        // Clear jump_out
        if((expirep&2047)==0) {
          #if defined(__arm__) || defined(__aarch64__)
          do_clear_cache();
          #endif
          #ifdef USE_MINI_HT
          memset(mini_ht_master,-1,sizeof(mini_ht_master));
          memset(mini_ht_slave,-1,sizeof(mini_ht_slave));
          #endif
        }
        ll_remove_matching_addrs(jump_out+(expirep&2047),base,shift);
        break;
    }
    expirep=(expirep+1)&65535;
  }
  }
  return 0;
}

#include "shim.h" /* PERFDIAG diag9: was ../sh2core.h */

// After RTE: take a pending interrupt that the handler had masked (as the
// interpreter does) and return the PC to continue at: pc, or the handler.
// Unlike Dynarec*HandleInterrupts this does not look up the handler's block:
// that can compile, and compiling can expire the block this is called from.
// The RTE code jumps to the returned PC through jump_vaddr, which looks it up.
static u32 rte_interrupts(SH2_struct *sh, int *reg, u32 pc)
{
  if (sh->NumberOfInterrupts != 0 &&
      sh->interrupts[sh->NumberOfInterrupts-1].level > ((reg[SR]>>4)&0xF))
  {
    reg[15] -= 4;
    MappedMemoryWriteLongNocache(sh, reg[15], reg[SR]);
    reg[15] -= 4;
    MappedMemoryWriteLongNocache(sh, reg[15], pc);
    reg[SR] &= 0xFFFFFF0F;
    reg[SR] |= (sh->interrupts[sh->NumberOfInterrupts-1].level)<<4;
    pc = MappedMemoryReadLongNocache(sh, reg[VBR] + (sh->interrupts[sh->NumberOfInterrupts-1].vector << 2));
    if (sh == MSH2)
      ScuMasterTookInterrupt(sh->interrupts[sh->NumberOfInterrupts-1].vector, sh->interrupts[sh->NumberOfInterrupts-1].level);
    sh->NumberOfInterrupts--;
    sh->isIdle = 0;
    sh->isSleeping = 0;
  }
  return pc;
}

// RTE's two pops, before its delay slot (rjump_assemble): SR and the stack
// pointer change in memory, PC is returned
static u32 rte_pop(SH2_struct *sh, int *reg)
{
  u32 pc = MappedMemoryReadLongNocache(sh, reg[15]);
  reg[SR] = MappedMemoryReadLongNocache(sh, reg[15] + 4) & SR_MASK;
  reg[15] += 8;
  return pc;
}
void DynarecMasterRtePop(void) { master_pc = rte_pop(MSH2, master_reg); }
void DynarecSlaveRtePop(void) { slave_pc = rte_pop(SSH2, slave_reg); }

u32 FASTCALL DynarecMasterRteInterrupts(u32 pc) { return rte_interrupts(MSH2, master_reg, pc); }
u32 FASTCALL DynarecSlaveRteInterrupts(u32 pc) { return rte_interrupts(SSH2, slave_reg, pc); }

int DynarecRunSlice(int slave, u32 cycles);   /* linkage_*.s */
void DynarecFRTExec(u32 cycles);
#if 0 /* PERFDIAG diag9: YabauseDynarecOneFrameExecC (whole-frame loop) is not
         used; the glue runs DynarecRunSlice slices from Mednafen's RunLoop. */
void ScuDecilineTick(u32 cycles);
void ScuExec(u32 timing);
void Vdp2HBlankIN(void);
void Vdp2HBlankOUT(void);
void Vdp2VBlankIN(void);
void Vdp2VBlankOUT(void);
void ScspExec(void);
void SmpcINTBACKEnd(void);
void SmpcExec(s32 t);
void Cs2Exec(u32 timing);
void CheatDoPatches(void);
void M68KExecLastDeciline(void);
extern u32 m68k_owed_decilines, m68k_line_cycles[2];
extern u32 rccount;

/* The frame loop: a line in tenths, run in turns of drc_slice_tenths, the master then the slave each to
   the turn's end, and no turn across the start of the last tenth, where HBlank-IN comes; at a turn's
   end, for each of its tenths, the SCU's DMA ends and, for the first nine, the 68K owed; the line's
   end; the frame's end, with one of the 64 groups of pages whose blocks may be restored cleaned. */
void YabauseDynarecOneFrameExecC(int m68kcycles, int m68kcenticycles)
{
   m68k_line_cycles[0] = m68kcycles;
   m68k_line_cycles[1] = m68kcenticycles;
   for (;;)
   {
      const u32 decilinecycles = yabsys.DecilineStop >> YABSYS_TIMING_BITS;
      const u32 inc = yabsys.DecilineStop * 10 + yabsys.SH2CycleFrac;
      const u32 scucycles = inc >> (YABSYS_TIMING_BITS + 1);
      u32 part = scucycles * 2 - decilinecycles * 9;
      int d, line, maxl;
      yabsys.SH2CycleFrac = inc & ((YABSYS_TIMING_MASK << 1) | 1);
      for (d = 0; d < 10; )
      {
         /* tenths [d, e) */
         int e = d + drc_slice_tenths, k;
         u32 cycles;
         if (d < 9 && e > 9)
            e = 9;
         if (e > 10)
            e = 10;
         cycles = part + (e - d - 1) * decilinecycles;
         DynarecRunSlice(0, cycles);
         DynarecFRTExec(cycles);
         if (slave_ip)
         {
            DynarecRunSlice(1, cycles);
            DynarecFRTExec(cycles);
         }
         for (k = d; k < e; k++)
         {
            ScuDecilineTick(decilinecycles);
            if (k <= 8)
               m68k_owed_decilines++;
         }
         if (e == 9)
            Vdp2HBlankIN();
         part = decilinecycles;   /* the first tenth's part is the line's remainder */
         d = e;
      }
      ScuExec(scucycles * 2);
      Vdp2HBlankOUT();
      ScspExec();
      /* the counts as they are now: the frame's end is tested against them after the line's end */
      line = yabsys.LineCount + 1;
      maxl = yabsys.MaxLineCount;
      if (line == (int)yabsys.VBlankLineCount)
      {
         yabsys.LineCount = line;
         SmpcINTBACKEnd();
         Vdp2VBlankIN();
         CheatDoPatches();
      }
      else if (line == maxl)
         Vdp2VBlankOUT();
      else
         yabsys.LineCount = line;
      {
         u32 u;
         yabsys.UsecFrac += yabsys.DecilineUsec * 10;
         SmpcExec(yabsys.UsecFrac >> YABSYS_TIMING_BITS);
         u = yabsys.UsecFrac;   /* SmpcExec may change it */
         Cs2Exec(u >> YABSYS_TIMING_BITS);
         yabsys.UsecFrac = u & YABSYS_TIMING_MASK;
      }
      M68KExecLastDeciline();
      if (line == maxl)
         break;
   }
   yabsys.LineCount = 0;
   {
      u32 *const words = (u32 *)restore_candidate;
      u32 w, page;
      rccount = (rccount + 1) & 0x3f;
      w = words[rccount];
      invalidate_count = 0;
      if (w)
      {
         words[rccount] = 0;
         for (page = rccount << 5; ; page++, w >>= 1)
         {
            if (w & 1)
               clean_blocks(page);
            if (((page + 1) & 31) == 0)
               break;
         }
      }
   }
}

#endif /* PERFDIAG diag9 */

/* PERFDIAG diag10: per-frame maintenance the diag9 glue never ran (the
   upstream frame loop above is #if 0). Without it invalidate_frame never
   advances (invalidation quota/write-hot never reset) and dirty blocks
   are never cleaned back to the clean list, so the code cache only
   degrades until it wraps. Call once per frame. */
void DynarecFrameTick(void)
{
  extern u32 rccount;
  u32 *const words = (u32 *)restore_candidate;
  u32 w, page;
  DynarecMapDataArrays(); /* invalidate_frame++ */
  DynarecCacheTick();
  rccount = (rccount + 1) & 0x3f;
  w = words[rccount];
  invalidate_count = 0;
  if (w)
  {
    words[rccount] = 0;
    for (page = rccount << 5; ; page++, w >>= 1)
    {
      if (w & 1)
        clean_blocks(page);
      if (((page + 1) & 31) == 0)
        break;
    }
  }
}

void DynarecMasterHandleInterrupts()
{
  if (MSH2->interrupts[MSH2->NumberOfInterrupts-1].level > ((master_reg[SR]>>4)&0xF))
  {
    master_reg[15] -= 4;
    MappedMemoryWriteLongNocache(MSH2, master_reg[15], master_reg[SR]);
    master_reg[15] -= 4;
    MappedMemoryWriteLongNocache(MSH2, master_reg[15], master_pc);
    master_reg[SR] &= 0xFFFFFF0F;
    master_reg[SR] |= (MSH2->interrupts[MSH2->NumberOfInterrupts-1].level)<<4;
    master_pc = MappedMemoryReadLongNocache(MSH2, master_reg[VBR] + (MSH2->interrupts[MSH2->NumberOfInterrupts-1].vector << 2));
    ScuMasterTookInterrupt(MSH2->interrupts[MSH2->NumberOfInterrupts-1].vector, MSH2->interrupts[MSH2->NumberOfInterrupts-1].level);
    master_ip = get_addr_ht(master_pc);
    MSH2->NumberOfInterrupts--;
    MSH2->isIdle = 0;
    MSH2->isSleeping = 0;
  }
}

void DynarecSlaveHandleInterrupts()
{
  if (SSH2->interrupts[SSH2->NumberOfInterrupts-1].level > ((slave_reg[SR]>>4)&0xF))
  {
    slave_reg[15] -= 4;
    MappedMemoryWriteLongNocache(SSH2, slave_reg[15], slave_reg[SR]);
    slave_reg[15] -= 4;
    MappedMemoryWriteLongNocache(SSH2, slave_reg[15], slave_pc);
    slave_reg[SR] &= 0xFFFFFF0F;
    slave_reg[SR] |= (SSH2->interrupts[SSH2->NumberOfInterrupts-1].level)<<4;
    slave_pc = MappedMemoryReadLongNocache(SSH2, slave_reg[VBR] + (SSH2->interrupts[SSH2->NumberOfInterrupts-1].vector << 2));
    slave_ip = get_addr_ht(slave_pc|1);
    SSH2->NumberOfInterrupts--;
    SSH2->isIdle = 0;
    SSH2->isSleeping = 0;
  }
}

int SH2DynarecInit(enum SHMODELTYPE model, SH2_struct *msh, SH2_struct *ssh) {return 0;}

void SH2DynarecDeInit() {
  sh2_dynarec_cleanup();
}
   
void FASTCALL SH2DynarecExec(SH2_struct *context, u32 cycles) {
  /* The frame loop runs the recompiler; this entry is never called */
  (void)context; (void)cycles;
  abort();
}

u32 SH2DynarecGetSR(SH2_struct *context)
{
  if(context==MSH2) 
    return master_reg[SR];
  else
    return slave_reg[SR];
}
u32 SH2DynarecGetGBR(SH2_struct *context)
{
  if(context==MSH2) 
    return master_reg[GBR];
  else
    return slave_reg[GBR];
}
u32 SH2DynarecGetVBR(SH2_struct *context)
{
  if(context==MSH2) 
    return master_reg[VBR];
  else
    return slave_reg[VBR];
}
u32 SH2DynarecGetMACH(SH2_struct *context)
{
  if(context==MSH2) 
    return master_reg[MACH];
  else
    return slave_reg[MACH];
}
u32 SH2DynarecGetMACL(SH2_struct *context)
{
  if(context==MSH2) 
    return master_reg[MACL];
  else
    return slave_reg[MACL];
}
u32 SH2DynarecGetPR(SH2_struct *context)
{
  if(context==MSH2) 
    return master_reg[PR];
  else
    return slave_reg[PR];
}

u32 SH2DynarecGetPC(SH2_struct *context)
{
  if(context==MSH2) 
    return master_pc;
  else
    return slave_pc;
}

void SH2DynarecSetSR(SH2_struct *context, u32 value) {
  if(context==MSH2) 
    master_reg[SR]=value;
  else 
    slave_reg[SR]=value;
}
void SH2DynarecSetGBR(SH2_struct *context, u32 value) {
  if(context==MSH2) 
    master_reg[GBR]=value;
  else 
    slave_reg[GBR]=value;
}
void SH2DynarecSetVBR(SH2_struct *context, u32 value) {
  if(context==MSH2) 
    master_reg[VBR]=value;
  else 
    slave_reg[VBR]=value;
}
void SH2DynarecSetMACH(SH2_struct *context, u32 value) {
  if(context==MSH2) 
    master_reg[MACH]=value;
  else 
    slave_reg[MACH]=value;
}
void SH2DynarecSetMACL(SH2_struct *context, u32 value) {
  if(context==MSH2) 
    master_reg[MACL]=value;
  else 
    slave_reg[MACL]=value;
}
void SH2DynarecSetPR(SH2_struct *context, u32 value) {
  if(context==MSH2) 
    master_reg[PR]=value;
  else 
    slave_reg[PR]=value;
}
void SH2DynarecSetGPR(SH2_struct *context, int num, u32 value) {
  if(context==MSH2) 
    master_reg[num]=value;
  else 
    slave_reg[num]=value;
}

void SH2DynarecSetPC(SH2_struct *context, u32 value) {
  if(context==MSH2) {
    master_pc=value;
    master_ip=get_addr_ht(value);
  }
  else {
    slave_pc=value;
    slave_ip=get_addr_ht(value+1);
  }
}

#undef SR
#undef GBR
#undef VBR
#undef MACH
#undef MACL
#undef PR

void SH2DynarecGetRegisters(SH2_struct *context, sh2regs_struct *regs)
{
  if(context==MSH2) 
    memcpy(&(regs->R), master_reg, 16*sizeof(int));
  else 
    memcpy(&(regs->R), slave_reg, 16*sizeof(int));
  regs->SR.all=SH2DynarecGetSR(context);
  regs->GBR=SH2DynarecGetGBR(context);
  regs->VBR=SH2DynarecGetVBR(context);
  regs->MACH=SH2DynarecGetMACH(context);
  regs->MACL=SH2DynarecGetMACL(context);
  regs->PR=SH2DynarecGetPR(context);
  regs->PC=SH2DynarecGetPC(context);
}

void SH2DynarecSetRegisters(SH2_struct *context, const sh2regs_struct *regs)
{
  if(context==MSH2) 
    memcpy(master_reg, &(regs->R), 16*sizeof(int));
  else 
    memcpy(slave_reg, &(regs->R), 16*sizeof(int));
  SH2DynarecSetSR(context, regs->SR.all);
  SH2DynarecSetGBR(context, regs->GBR);
  SH2DynarecSetVBR(context, regs->VBR);
  SH2DynarecSetMACH(context, regs->MACH);
  SH2DynarecSetMACL(context, regs->MACL);
  SH2DynarecSetPR(context, regs->PR);
  SH2DynarecSetPC(context, regs->PC);
}

void SH2DynarecWriteNotify(u32 start, u32 length) {
  int block,wp=0;
  // Ignore non-RAM regions
  if((start&0xDFF00000)!=0x200000&&(start&0xDE000000)!=0x6000000) return;
  /* PERFDIAG diag12: HighWram is mirrored at 0x060/0x070/0x260/0x270xxxxx
     and blocks may be compiled under any mirror; a notify normalized to
     0x060xxxxx must check and invalidate every mirror page, or stale
     blocks compiled under an upper mirror survive overlay loads. */
  if((start&0xDE000000)==0x6000000) {
    static const u32 mirrors[4]={0x06000000,0x07000000,0x26000000,0x27000000};
    int m;
    for(m=0;m<4;m++) {
      u32 ms=mirrors[m]|(start&0xFFFFF);
      for(block=ms>>12;block<=(ms+length-1)>>12;block++)
        wp|=((cached_code[block>>3]>>(block&7))&1);
    }
    if(!wp) return;
    DynarecCacheDma(start,length);
    for(m=0;m<4;m++) {
      u32 ms=mirrors[m]|(start&0xFFFFF);
      invalidate_blocks(ms>>12,(ms+length-1)>>12);
    }
    return;
  }
  // Check if any pages contain compiled code
  for(block=start>>12;block<=(start+length-1)>>12;block++)
    wp|=((cached_code[block>>3]>>(block&7))&1);
  if(!wp) return;
  DynarecCacheDma(start,length);
  invalidate_blocks(start>>12,(start+length-1)>>12);
}

SH2Interface_struct SH2Dynarec = {
   .Init         = SH2DynarecInit,
   .DeInit       = SH2DynarecDeInit,
   .Reset        = SH2DynarecReset,
   .Exec         = SH2DynarecExec,
   .GetRegisters = SH2DynarecGetRegisters,
   .GetVBR       = SH2DynarecGetVBR,
   .GetPC        = SH2DynarecGetPC,
   .SetRegisters = SH2DynarecSetRegisters,
   .SetGPR       = SH2DynarecSetGPR,
   .SetSR        = SH2DynarecSetSR,
   .SetGBR       = SH2DynarecSetGBR,
   .SetVBR       = SH2DynarecSetVBR,
   .SetMACH      = SH2DynarecSetMACH,
   .SetMACL      = SH2DynarecSetMACL,
   .SetPR        = SH2DynarecSetPR,
   .SetPC        = SH2DynarecSetPC,
   .WriteNotify  = SH2DynarecWriteNotify,
};

u32 * decilinestop_p = &yabsys.DecilineStop;
u32 * decilineusec_p = &yabsys.DecilineUsec;
u32 * SH2CycleFrac_p = &yabsys.SH2CycleFrac;
u32 * UsecFrac_p = &yabsys.UsecFrac;
u32 yabsys_timing_bits = YABSYS_TIMING_BITS;
u32 yabsys_timing_mask = YABSYS_TIMING_MASK;
int * linecount_p = &yabsys.LineCount;
int * vblanklinecount_p = &yabsys.VBlankLineCount;
int * maxlinecount_p = &yabsys.MaxLineCount;

void * NumberOfInterruptsOffset = &((SH2_struct *)0)->NumberOfInterrupts;
