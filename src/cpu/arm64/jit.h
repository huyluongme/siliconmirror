/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Huy Luong Duc */

#ifndef SMIRROR_CPU_ARM64_JIT_H
#define SMIRROR_CPU_ARM64_JIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cpu/arm64/internal.h"
#include "cpu/jit/cache.h"
#include "cpu/jit/x64.h"

/*
 * What jit.c, which makes blocks, and jit_insn.c, which gives single
 * instructions code of their own, share (docs/architecture.md, "The
 * JIT").
 *
 * The code of a block runs with RBX holding the core. Between two calls
 * the code of an instruction may use RAX, RCX, RDX, RSI, RDI and R8 to
 * R11 as it likes; it keeps RBX, R12 and the stack. The guest's
 * registers stay in Arm64Cpu: an instruction reads its operands from
 * there and writes its results back.
 *
 * Arm64Cpu.pc and Cpu.executed are written only where they are read: an
 * instruction with code of its own leaves them to the block, which
 * stores the PC and counts the instructions before it calls the
 * interpreter and at its end. A branch to a register stores the PC it
 * goes to itself, and leaves it in RAX for the block's indirect exit; a branch
 * to an address of its own leaves it to the block's exits (phase 3e.2), which
 * store it.
 */

/* A field of Arm64Cpu, as a displacement from RBX. */
#define ARM64_JIT_OFF(field) ((int32_t)offsetof(Arm64Cpu, field))

/*
 * The most instructions in a block. A block runs only when the turn has
 * room for all of it, and a turn is at most MACHINE_SLICE_NS (1000
 * instructions), less when an event is near; longer blocks would leave
 * more of each turn to the interpreter. Guest code branches every few
 * instructions (Phase 3.0 of the performance notes: 20 % branches), so
 * few blocks reach it. A choice of this model.
 */
#define ARM64_JIT_BLOCK_MAX 64

/* The most jumps that the code of one instruction makes to its slow path. */
#define ARM64_JIT_SLOW_JUMPS 8

/*
 * The slow path of an instruction with code of its own (a load or a
 * store): where its code cannot finish it, before it has changed
 * anything, it jumps out of line to a call of the interpreter, which
 * executes the whole instruction, and then comes back after the code, or
 * leaves the block. jit.c writes these calls after the block's return.
 */
typedef struct Arm64JitSlow {
	X64Label from[ARM64_JIT_SLOW_JUMPS]; /* the jumps to it */
	unsigned jumps;
	size_t back;   /* the position after the instruction's code */
	uint32_t insn; /* the instruction */
	uint64_t pc;   /* its address */
	unsigned
		pending; /* instructions before it that the block has not counted */
} Arm64JitSlow;

/* The translation of one block, as it goes. */
typedef struct Arm64Jit {
	X64Emitter *e;
	/*
	 * What the code of the block may take as fixed: the cache keeps a
	 * block for its Exception level and PSTATE.SP, so the stack pointer
	 * is always the same one.
	 */
	unsigned el;
	bool sp_sel;      /* PSTATE.SP */
	int32_t sp;       /* the stack pointer's displacement from RBX */
	uint64_t pc;      /* the address of the instruction being translated */
	bool pc_set;      /* a branch to a register stored the PC */
	unsigned pending; /* instructions before this one not counted yet */
	/*
	 * Whether EFLAGS hold PSTATE.NZCV (CF = C) when this instruction's
	 * code starts, and after it: the code of a flag-setting instruction
	 * leaves them so, any other code may not (phase 3d).
	 */
	bool flags_in;
	bool flags_live;
	/*
	 * A branch to an address of its own: after its code, the PC goes to
	 * exit_va[0]; for a conditional branch (num_exits 2), to exit_va[1],
	 * the next instruction, when the x86 condition exit_skip holds. 0
	 * exits before.
	 */
	unsigned num_exits;
	uint64_t exit_va[JIT_EXITS];
	X64Cond exit_skip;
	Arm64JitSlow slow[ARM64_JIT_BLOCK_MAX]; /* the slow paths, in order */
	unsigned num_slow;
} Arm64Jit;

/*
 * From jit_insn.c: write the code of insn, the instruction at j->pc,
 * after which the block has nothing to do but count it; the code of a
 * branch to a register also stores the PC, and sets j->pc_set; that of a
 * branch to an address of its own sets j's exits instead; the code of a
 * load or a store adds its slow path to j->slow. Returns false, having
 * written nothing, when the interpreter has to execute insn: an
 * instruction that jit_insn.c does not translate, or an encoding that is
 * UNDEFINED.
 */
/*
 * PSTATE.NZCV inside block code (performance phase 3d): Arm64Cpu.jit_nzcv
 * holds it as AX holds the x86 flags after LAHF and SETO AL (x64.h): N in
 * bit 15 (SF), Z in bit 14 (ZF), C in bit 8 (CF), V in bit 0 (OF, 0 or 1);
 * AH's other bits are LAHF's AF, PF and 1, which nothing reads. CF is
 * always Arm's C: the code complements it after a subtraction, where x86
 * gives the borrow. The dispatcher converts nzcv to this image before it
 * calls a block and back after; block_step() back before the interpreter
 * and to the image after.
 */
#define ARM64_JIT_NZCV_N 0x8000u
#define ARM64_JIT_NZCV_Z 0x4000u
#define ARM64_JIT_NZCV_C 0x0100u
#define ARM64_JIT_NZCV_V 0x0001u

/* The image of nzcv, PSTATE.NZCV in bits 31:28. */
static inline uint32_t arm64_jit_image(uint32_t nzcv)
{
	return (nzcv >> 16 & (ARM64_JIT_NZCV_N | ARM64_JIT_NZCV_Z)) |
	       (nzcv >> 21 & ARM64_JIT_NZCV_C) | (nzcv >> 28 & ARM64_JIT_NZCV_V);
}

/* PSTATE.NZCV in bits 31:28 from an image. */
static inline uint32_t arm64_jit_nzcv(uint32_t image)
{
	return (image & (ARM64_JIT_NZCV_N | ARM64_JIT_NZCV_Z)) << 16 |
	       (image & ARM64_JIT_NZCV_C) << 21 | (image & ARM64_JIT_NZCV_V) << 28;
}

bool arm64_jit_insn(Arm64Jit *j, uint32_t insn);

/*
 * From jit.c, for the code of MRS of CNTPCT_EL0 or CNTVCT_EL0, insn, with
 * pending instructions before it that the block has not counted: 0 when
 * the MRS traps, which its slow path then takes; else Xt = the count at
 * that instruction, and 1.
 */
int arm64_jit_count(Arm64Cpu *c, uint32_t insn, uint64_t pending);

#endif /* SMIRROR_CPU_ARM64_JIT_H */
