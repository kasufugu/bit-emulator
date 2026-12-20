/* PERFDIAG diag9 (diagnostic-only): copied from Yabanjin (a Yabause fork),
   yabause/src/sh2_dynarec/, for the BitSaturn SH2 dynarec spike.
   GPL-2.0-or-later; original license header below is retained. */
/* Changed for Yabanjin in 2026; the git history records each change and its date. */
/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Yabause - linkage_arm64.s                                             *
 *   AArch64 linkage for the SH2 recompiler, after linkage_arm.s           *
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

/* Registers in generated code (see assem_arm64.h): x25 cycle count, x28
   &dynarec_local, x30 the master's return address into generated code
   (after bl slice_exit_master), x23 the slave's (before b slice_exit_slave). Nothing
   else is live when generated code enters this file, so x19-x24 hold values
   across calls here as r4-r9 do in linkage_arm.s. */

	.file	"linkage_arm64.s"

/* Offsets in dynarec_local (also listed in assem_arm64.c) */
DL_MASTER_REG = 64
DL_MASTER_CC = 152
DL_MASTER_PC = 156
DL_MASTER_IP = 160
DL_SLAVE_REG = 168
DL_SLAVE_CC = 256
DL_SLAVE_PC = 260
DL_SLAVE_IP = 264
DL_M68KCENTICYCLES = 272
DL_M68KCYCLES = 276
DL_DECILINECOUNT = 280
DL_DECILINECYCLES = 284
DL_SH2CYCLES = 288
DL_SCUCYCLES = 292
DL_RCCOUNT = 296
DL_MINI_HT_MASTER = 304
DL_MINI_HT_SLAVE = 816
DL_RESTORE_CANDIDATE = 1328
DL_MEMORY_MAP = 1840
DL_SIZE = DL_MEMORY_MAP + 8388608

/* Address of a symbol, through the GOT (position-independent) */
/* hash_table is addressed directly (jump_vaddr runs on every indirect jump): hidden, so the
   linker places it in the core itself in every build, with or without link.T */
	.hidden	hash_table

.macro ldaddr reg, sym
	adrp	\reg, :got:\sym
	ldr	\reg, [\reg, #:got_lo12:\sym]
.endm

/* memory_map[0xC0000] (the data array) = dataarray_map[\n] */
.macro map_dataarray n
	ldaddr	x10, dataarray_map
	add	x11, x28, #DL_MEMORY_MAP
	ldr	x10, [x10, #\n*8]
	add	x11, x11, #0x600, lsl #12
	str	x10, [x11]
.endm

	.global	sh2_dynarec_target
	.global	dynarec_local
	.global	master_reg
	.global	master_cc
	.global	master_pc
	.global	master_ip
	.global	slave_reg
	.global	slave_cc
	.global	slave_pc
	.global	slave_ip
	.global	mini_ht_master
	.global	mini_ht_slave
	.global	restore_candidate
	.global	memory_map
	.global	rccount

	.bss
	.align	14	/* PERFDIAG diag9: 16 KB alignment so mprotect works on 16 KB-page devices */
	.type	sh2_dynarec_target, %object
	.size	sh2_dynarec_target, 16777216
sh2_dynarec_target:
	.space	16777216
	.align	4
	.type	dynarec_local, %object
	.size	dynarec_local, DL_SIZE
dynarec_local:
	.space	DL_SIZE
master_reg = dynarec_local + DL_MASTER_REG
	.type	master_reg, %object
	.size	master_reg, 88
master_cc = dynarec_local + DL_MASTER_CC
	.type	master_cc, %object
	.size	master_cc, 4
master_pc = dynarec_local + DL_MASTER_PC
	.type	master_pc, %object
	.size	master_pc, 4
master_ip = dynarec_local + DL_MASTER_IP
	.type	master_ip, %object
	.size	master_ip, 8
slave_reg = dynarec_local + DL_SLAVE_REG
	.type	slave_reg, %object
	.size	slave_reg, 88
slave_cc = dynarec_local + DL_SLAVE_CC
	.type	slave_cc, %object
	.size	slave_cc, 4
slave_pc = dynarec_local + DL_SLAVE_PC
	.type	slave_pc, %object
	.size	slave_pc, 4
slave_ip = dynarec_local + DL_SLAVE_IP
	.type	slave_ip, %object
	.size	slave_ip, 8
rccount = dynarec_local + DL_RCCOUNT
	.type	rccount, %object
	.size	rccount, 4
mini_ht_master = dynarec_local + DL_MINI_HT_MASTER
	.type	mini_ht_master, %object
	.size	mini_ht_master, 512
mini_ht_slave = dynarec_local + DL_MINI_HT_SLAVE
	.type	mini_ht_slave, %object
	.size	mini_ht_slave, 512
restore_candidate = dynarec_local + DL_RESTORE_CANDIDATE
	.type	restore_candidate, %object
	.size	restore_candidate, 512
memory_map = dynarec_local + DL_MEMORY_MAP
	.type	memory_map, %object
	.size	memory_map, 8388608

	.text
	.align	2

/* int DynarecRunSlice(int slave, u32 cycles): one SH-2's slice for the frame loop in C
   (YabauseDynarecOneFrameExecC). Generated code ends the slice in slice_exit_master or
   slice_exit_slave, which return to the caller from here: generated code keeps sp. */
	.global	DynarecRunSlice
	.type	DynarecRunSlice, %function
DynarecRunSlice:
	stp	x29, x30, [sp, #-96]!
	mov	x29, sp
	stp	x19, x20, [sp, #16]
	stp	x21, x22, [sp, #32]
	stp	x23, x24, [sp, #48]
	stp	x25, x26, [sp, #64]
	stp	x27, x28, [sp, #80]
	ldaddr	x28, dynarec_local
	mov	w19, w1 /* cycles of this slice */
	ldaddr	x8, NumberOfInterruptsOffset
	ldaddr	x9, CurrentSH2
	ldr	x8, [x8]
	cbnz	w0, 2f
	ldaddr	x7, MSH2
	ldr	x7, [x7]
	str	x7, [x9] /* CurrentSH2 */
	map_dataarray 0
	ldr	w12, [x7, x8]
	cbnz	w12, 1f
	ldr	w25, [x28, #DL_MASTER_CC]
	ldr	x30, [x28, #DL_MASTER_IP]
	sub	w25, w25, w19
	br	x30
1:	bl	DynarecMasterHandleInterrupts
	ldr	w25, [x28, #DL_MASTER_CC]
	ldr	x30, [x28, #DL_MASTER_IP]
	sub	w25, w25, w19
	br	x30
2:	ldaddr	x7, SSH2
	ldr	x7, [x7]
	str	x7, [x9] /* CurrentSH2 */
	map_dataarray 1
	ldr	w12, [x7, x8]
	cbnz	w12, 3f
	ldr	w25, [x28, #DL_SLAVE_CC]
	ldr	x0, [x28, #DL_SLAVE_IP]
	sub	w25, w25, w19
	br	x0
3:	bl	DynarecSlaveHandleInterrupts
	ldr	w25, [x28, #DL_SLAVE_CC]
	ldr	x0, [x28, #DL_SLAVE_IP]
	sub	w25, w25, w19
	br	x0
	.size	DynarecRunSlice, .-DynarecRunSlice

/* The master's slice ends (bl from generated code: its resume address in x30) */
	.global	slice_exit_master
	.type	slice_exit_master, %function
slice_exit_master:
	str	w25, [x28, #DL_MASTER_CC]
	str	x30, [x28, #DL_MASTER_IP]
	b	slice_return
	.size	slice_exit_master, .-slice_exit_master

/* The slave's slice ends (b from generated code: its resume address in x23) */
	.global	slice_exit_slave
	.type	slice_exit_slave, %function
slice_exit_slave:
	str	w25, [x28, #DL_SLAVE_CC]
	str	x23, [x28, #DL_SLAVE_IP]
slice_return:
	ldp	x19, x20, [sp, #16]
	ldp	x21, x22, [sp, #32]
	ldp	x23, x24, [sp, #48]
	ldp	x25, x26, [sp, #64]
	ldp	x27, x28, [sp, #80]
	ldp	x29, x30, [sp], #96
	ret
	.size	slice_exit_slave, .-slice_exit_slave

/* First time through an external branch: w0 = virtual target address,
   x1 = the branch instruction to link */
	.align	2
	.global	dyna_linker
	.type	dyna_linker, %function
dyna_linker:
	bl	DynarecLink
	br	x0
	.size	dyna_linker, .-dyna_linker

/* Jump to the virtual address in a register (jump_vaddr_reg in
   assem_arm64.c): w0 = address (+1 for the slave), looked up in hash_table
   (four 8-byte words per bin: vaddr, address, vaddr, address) */
.macro jump_vaddr_reg n, r
	.global	jump_vaddr_r\n\()_master
	.type	jump_vaddr_r\n\()_master, %function
jump_vaddr_r\n\()_master:
	mov	w0, \r
	b	jump_vaddr
	.size	jump_vaddr_r\n\()_master, .-jump_vaddr_r\n\()_master
	.global	jump_vaddr_r\n\()_slave
	.type	jump_vaddr_r\n\()_slave, %function
jump_vaddr_r\n\()_slave:
	mov	w0, \r
	b	jump_vaddr_slave
	.size	jump_vaddr_r\n\()_slave, .-jump_vaddr_r\n\()_slave
.endm
	jump_vaddr_reg 0, w0
	jump_vaddr_reg 1, w1
	jump_vaddr_reg 2, w2
	jump_vaddr_reg 3, w3
	jump_vaddr_reg 4, w19
	jump_vaddr_reg 5, w20
	jump_vaddr_reg 6, w21
	jump_vaddr_reg 7, w22
	jump_vaddr_reg 8, w23
	jump_vaddr_reg 9, w24
	jump_vaddr_reg 12, w26

	.global	jump_vaddr_slave
	.type	jump_vaddr_slave, %function
jump_vaddr_slave:
	add	w0, w0, #1
	.size	jump_vaddr_slave, .-jump_vaddr_slave
	.global	jump_vaddr
	.type	jump_vaddr, %function
jump_vaddr:
	adrp	x1, hash_table
	add	x1, x1, #:lo12:hash_table
	eor	w2, w0, w0, lsr #16
	and	w2, w2, #0xffff
	add	x1, x1, x2, lsl #5
	ldp	x2, x3, [x1]
	cmp	x2, x0
	b.ne	1f
	br	x3
1:
	ldp	x2, x3, [x1, #16]
	cmp	x2, x0
	b.ne	2f
	br	x3
2:
	bl	get_addr
	br	x0
	.size	jump_vaddr, .-jump_vaddr

/* Called (bl) from a dirty entry stub: w0 = virtual address, x1 = source,
   x2 = copy, w3 = length. Returns if the code is unchanged, else goes to
   the address's current block. */
	.align	2
	.global	verify_code
	.type	verify_code, %function
verify_code:
	mov	w19, w0
	mov	x20, x30
	mov	x0, x1
	mov	x1, x2
	mov	w2, w3
	bl	memcmp
	cbnz	w0, 1f
	mov	x30, x20
	ret
1:
	mov	w0, w19
	bl	get_addr
	br	x0
	.size	verify_code, .-verify_code

/* Called (bl) from a store stub with a store that changes memory in a page
   holding compiled code: w14 = the address. Returns w14 = 0 when the word is
   work RAM that no block was compiled from, which the stub then stores
   itself; non-zero for a word of code (cached_code_words, indexed as
   invalidate_addr does) and for the BIOS ROM. Uses x12 and x13. */
	.hidden	cached_code_words
	.align	2
	.global	store_code_test
	.type	store_code_test, %function
store_code_test:
	tst	w14, #0x0FF00000
	b.eq	1f			/* the BIOS ROM */
	ubfx	w13, w14, #5, #18
	ubfx	w12, w14, #26, #1	/* high work RAM: 0x400000 up */
	orr	w13, w13, w12, lsl #17
	adrp	x12, cached_code_words
	add	x12, x12, #:lo12:cached_code_words
	ldrb	w13, [x12, x13]
	ubfx	w14, w14, #2, #3
	lsr	w14, w13, w14
	and	w14, w14, #1
	ret
1:
	mov	w14, #1
	ret
	.size	store_code_test, .-store_code_test

/* DIV1: w0 = Rn, w1 = Rm, w2 = SR; returns Rn in w0 and SR in w2, keeps w1 */
	.align	2
	.global	div1
	.type	div1, %function
div1:
	stp	x1, x30, [sp, #-16]!
	bl	DynarecDiv1
	ldp	x1, x30, [sp], #16
	lsr	x2, x0, #32
	mov	w0, w0
	ret
	.size	div1, .-div1

/* MAC.L/MAC.W: w0 = MACL, w1 = MACH, w19 = SR, x20 = @Rm, x21 = @Rn;
   returns MACL in w0 and MACH in w1, x20 and x21 incremented */
.macro mac name, func
	.align	2
	.global	\name
	.type	\name, %function
\name:
	sub	sp, sp, #32
	stp	w20, w21, [sp] /* addr[0]=Rm, addr[1]=Rn (u32) */
	stp	x19, x30, [sp, #16]
	mov	w2, w19
	mov	x3, sp
	bl	\func
	ldp	x19, x30, [sp, #16]
	ldp	w20, w21, [sp]
	add	sp, sp, #32
	lsr	x1, x0, #32
	mov	w0, w0
	ret
	.size	\name, .-\name
.endm
	mac	macl, DynarecMacL
	mac	macw_c, DynarecMacW

/* MAC.W without S, both operands in memory memory_map maps (work RAM): the
   two halfwords read straight from the page, as mac_read_word does, the
   product added to MACH:MACL. Anything else (S set, an operand behind a
   handler) goes through DynarecMacW. Uses only registers the C call
   clobbers. */
	.align	2
	.global	macw
	.type	macw, %function
macw:
	tbnz	w19, #1, macw_c		/* S: saturating, in C */
	add	x9, x28, #DL_MEMORY_MAP
	mov	w10, w21		/* @Rn */
	lsr	w11, w10, #12
	ldr	x12, [x9, x11, lsl #3]
	tbnz	x12, #63, macw_c	/* a handler */
	mov	w13, w20		/* @Rm */
	lsr	w14, w13, #12
	ldr	x15, [x9, x14, lsl #3]
	tbnz	x15, #63, macw_c
	add	x12, x10, x12, lsl #2
	add	x15, x13, x15, lsl #2
	ldrsh	w12, [x12]
	ldrsh	w15, [x15]
	smull	x12, w12, w15
	mov	w0, w0
	orr	x16, x0, x1, lsl #32
	add	x16, x16, x12
	mov	w0, w16
	lsr	x1, x16, #32
	add	w20, w20, #2
	add	w21, w21, #2
	ret
	.size	macw, .-macw

/* BIOS functions (emulated BIOS): w0 = PC */
	.align	2
	.global	master_handle_bios
	.type	master_handle_bios, %function
master_handle_bios:
	str	w0, [x28, #DL_MASTER_PC]
	ldaddr	x1, MSH2
	str	w25, [x28, #DL_MASTER_CC]
	str	x30, [x28, #DL_MASTER_IP]
	ldr	x0, [x1] /* MSH2 */
	bl	BiosHandleFunc
	ldr	x30, [x28, #DL_MASTER_IP]
	ldr	w25, [x28, #DL_MASTER_CC]
	ret
	.size	master_handle_bios, .-master_handle_bios

	.align	2
	.global	slave_handle_bios
	.type	slave_handle_bios, %function
slave_handle_bios:
	str	w0, [x28, #DL_SLAVE_PC]
	ldaddr	x1, SSH2
	str	w25, [x28, #DL_SLAVE_CC]
	str	x30, [x28, #DL_SLAVE_IP]
	ldr	x0, [x1] /* SSH2 */
	bl	BiosHandleFunc
	ldr	x30, [x28, #DL_SLAVE_IP]
	ldr	w25, [x28, #DL_SLAVE_CC]
	ret
	.size	slave_handle_bios, .-slave_handle_bios

	.section	.note.GNU-stack,"",%progbits
