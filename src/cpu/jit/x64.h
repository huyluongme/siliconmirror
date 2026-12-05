/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Huy Luong Duc */

#ifndef SMIRROR_CPU_JIT_X64_H
#define SMIRROR_CPU_JIT_X64_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * An emitter of x86-64 machine code, for the JIT (docs/architecture.md,
 * "The JIT"). It knows nothing of the guest: it writes the bytes of host
 * instructions into a buffer, encoded as the Intel SDM volume 2 gives
 * them (chapter 2: REX, ModR/M, SIB, displacement, immediate; chapter 3
 * onwards: the opcodes). Where an instruction has several encodings, it
 * picks the one GNU as picks, so the unit tests can check every byte
 * against the assembler.
 *
 * The buffer may be written through one address and run at another (the
 * two views of ExecMem): `run_base` is where buf[0] runs, which relative
 * calls need.
 *
 * Code that would pass the end of the buffer is dropped and `full` set;
 * the caller then throws the whole translation away. Positions keep
 * counting only up to the end, so they stay inside the buffer.
 */

/* The general registers, by their number in the encodings. */
typedef enum X64Reg {
	X64_RAX,
	X64_RCX,
	X64_RDX,
	X64_RBX,
	X64_RSP,
	X64_RBP,
	X64_RSI,
	X64_RDI,
	X64_R8,
	X64_R9,
	X64_R10,
	X64_R11,
	X64_R12,
	X64_R13,
	X64_R14,
	X64_R15,
} X64Reg;

/* The operand size: 32 bits (the upper half of the register cleared) or
 * 64 bits (REX.W). */
typedef enum X64Width {
	X64_32,
	X64_64,
} X64Width;

/* The eight arithmetic and logic operations of the opcodes 00-3F and of
 * 80/81/83, by their number in the ModR/M reg field. */
typedef enum X64Alu {
	X64_ADD,
	X64_OR,
	X64_ADC,
	X64_SBB,
	X64_AND,
	X64_SUB,
	X64_XOR,
	X64_CMP,
} X64Alu;

/* The conditions of Jcc (SDM vol. 1, appendix B), by their number. */
/* The shifts and rotations of C1 /digit, D1 /digit, by their digit. */
typedef enum X64Shift {
	X64_ROR = 1,
	X64_SHL = 4,
	X64_SHR = 5,
	X64_SAR = 7,
} X64Shift;

typedef enum X64Cond {
	X64_O, /* overflow */
	X64_NO,
	X64_B,  /* below: carry */
	X64_AE, /* above or equal: no carry */
	X64_E,  /* equal: zero */
	X64_NE,
	X64_BE, /* below or equal: carry or zero */
	X64_A,
	X64_S, /* sign */
	X64_NS,
	X64_P, /* parity */
	X64_NP,
	X64_L, /* less: sign != overflow */
	X64_GE,
	X64_LE, /* less or equal: zero, or sign != overflow */
	X64_G,
} X64Cond;

typedef struct X64Emitter {
	uint8_t *buf;       /* where the bytes are written */
	uintptr_t run_base; /* the address buf[0] runs at */
	size_t size;        /* the bytes of buf */
	size_t pos;         /* the next byte */
	bool full;          /* code past the end was dropped */
} X64Emitter;

/* The position of a jump's 32-bit displacement, to bind later. */
typedef size_t X64Label;

void x64_init(X64Emitter *e, uint8_t *buf, uintptr_t run_base, size_t size);

/* The address the next instruction will run at. */
uintptr_t x64_here(const X64Emitter *e);

/* PUSH r64, POP r64, RET. */
void x64_push(X64Emitter *e, X64Reg reg);
void x64_pop(X64Emitter *e, X64Reg reg);
void x64_ret(X64Emitter *e);

/* MOV dst, src. */
void x64_mov_rr(X64Emitter *e, X64Width w, X64Reg dst, X64Reg src);

/* dst = imm, all 64 bits, in the shortest form: MOV r32, imm32 (zero
 * extended), MOV r/m64, imm32 (sign extended) or MOV r64, imm64. Flags
 * are kept. */
void x64_mov_ri(X64Emitter *e, X64Reg dst, uint64_t imm);

/* MOV dst, [base + disp]; MOV [base + disp], src; MOV [base + disp],
 * imm32 (sign extended at 64 bits). */
void x64_load(X64Emitter *e, X64Width w, X64Reg dst, X64Reg base, int32_t disp);
void x64_store(X64Emitter *e, X64Width w, X64Reg base, int32_t disp,
               X64Reg src);
void x64_store_imm(X64Emitter *e, X64Width w, X64Reg base, int32_t disp,
                   int32_t imm);

/*
 * Loads and stores of fewer bits than the register: dst = the bits-bit
 * value at [base + disp] zero-extended (MOVZX, bits 8 or 16, to all 64
 * bits), or sign-extended to w (MOVSX, bits 8 or 16; MOVSXD, bits 32, at
 * 64 only), which a 32-bit w then zero-extends to 64; and [base + disp]
 * = the low bits bits of src (MOV, bits 8 or 16).
 */
void x64_load_zx(X64Emitter *e, unsigned bits, X64Reg dst, X64Reg base,
                 int32_t disp);
void x64_load_sx(X64Emitter *e, X64Width w, unsigned bits, X64Reg dst,
                 X64Reg base, int32_t disp);
void x64_store_narrow(X64Emitter *e, unsigned bits, X64Reg base, int32_t disp,
                      X64Reg src);

/* LEA dst, [base + disp] (64 bits). */
void x64_lea(X64Emitter *e, X64Reg dst, X64Reg base, int32_t disp);

/* op dst, src; op dst, imm (sign extended); op dst, [base + disp];
 * op [base + disp], imm. */
void x64_alu_rr(X64Emitter *e, X64Alu op, X64Width w, X64Reg dst, X64Reg src);
void x64_alu_ri(X64Emitter *e, X64Alu op, X64Width w, X64Reg dst, int32_t imm);
void x64_alu_rm(X64Emitter *e, X64Alu op, X64Width w, X64Reg dst, X64Reg base,
                int32_t disp);
void x64_alu_mi(X64Emitter *e, X64Alu op, X64Width w, X64Reg base, int32_t disp,
                int32_t imm);

/* TEST a, b; TEST reg, imm (sign extended at 64 bits). */
void x64_test_rr(X64Emitter *e, X64Width w, X64Reg a, X64Reg b);
void x64_test_ri(X64Emitter *e, X64Width w, X64Reg reg, int32_t imm);

/*
 * op reg, count: a shift or a rotation by count, which the processor
 * masks to 5 bits (32) or 6 bits (64). A count of 1 takes the short form
 * D1, as GNU as does. Flags as the SDM gives for each.
 */
void x64_shift_ri(X64Emitter *e, X64Shift op, X64Width w, X64Reg reg,
                  uint8_t count);

/* op reg, CL: the same, by the count in CL. */
void x64_shift_cl(X64Emitter *e, X64Shift op, X64Width w, X64Reg reg);

/* NOT reg: each bit inverted; flags are kept. */
void x64_not(X64Emitter *e, X64Width w, X64Reg reg);

/* NEG reg: 0 - reg, with the flags of that subtraction. */
void x64_neg(X64Emitter *e, X64Width w, X64Reg reg);

/*
 * MUL reg and IMUL reg: RDX:RAX (EDX:EAX at 32 bits) = RAX * reg,
 * unsigned or signed. IMUL dst, src: dst = the low half of dst * src.
 * The flags are left as the SDM says, CF and OF set by an overflow.
 */
void x64_mul(X64Emitter *e, X64Width w, X64Reg reg);
void x64_imul(X64Emitter *e, X64Width w, X64Reg reg);
void x64_imul_rr(X64Emitter *e, X64Width w, X64Reg dst, X64Reg src);

/*
 * DIV reg and IDIV reg: RAX = RDX:RAX / reg and RDX = the remainder,
 * unsigned or signed, rounding towards zero. A divisor of 0, or a
 * quotient too wide for RAX, raises #DE: the caller must rule them out.
 * CDQ (CQO at 64 bits): RDX = copies of the sign bit of RAX, for IDIV.
 */
void x64_div(X64Emitter *e, X64Width w, X64Reg reg);
void x64_idiv(X64Emitter *e, X64Width w, X64Reg reg);
void x64_cdq(X64Emitter *e, X64Width w);

/*
 * CMOVcc dst, src: dst = src when cond holds. At 32 bits the top half of
 * dst is cleared even when cond does not hold. Flags are kept.
 */
void x64_cmov(X64Emitter *e, X64Cond cond, X64Width w, X64Reg dst, X64Reg src);

/*
 * BSR dst, src: dst = the number of the highest set bit of src, and ZF
 * clear; when src is 0, ZF is set and dst undefined (Intel) or kept
 * (AMD), so a caller must not use it.
 */
void x64_bsr(X64Emitter *e, X64Width w, X64Reg dst, X64Reg src);

/* BSWAP reg: the order of its 4 or 8 bytes reversed. Flags are kept. */
void x64_bswap(X64Emitter *e, X64Width w, X64Reg reg);

/*
 * SETcc reg: the low byte of reg is 1 when cond holds, else 0; the rest
 * of reg is kept. A REX prefix makes 4-7 SPL, BPL, SIL and DIL rather
 * than AH, CH, DH and BH. Flags are kept.
 */
void x64_setcc(X64Emitter *e, X64Cond cond, X64Reg reg);

/*
 * The status flags through AH (SDM vol. 2A LAHF, vol. 2B SAHF), which
 * 64-bit mode has only when x64_host_has_lahf():
 * LAHF: AH = SF:ZF:0:AF:0:PF:1:CF, the flags kept; SAHF: SF, ZF, AF, PF
 * and CF = bits 7, 6, 4, 2 and 0 of AH, OF kept.
 * CMC: CF = NOT CF, the other flags kept (vol. 2A CMC).
 * ADD AL, imm: the 8-bit sum in AL, the status flags as ADD sets them.
 */
void x64_lahf(X64Emitter *e);
void x64_sahf(X64Emitter *e);
void x64_cmc(X64Emitter *e);
void x64_add_al(X64Emitter *e, uint8_t imm);

/* Whether the host has LAHF and SAHF in 64-bit mode: CPUID.80000001H:ECX[0]. */
bool x64_host_has_lahf(void);

/*
 * BT reg, bit: CF is bit number bit of reg, where the processor masks a
 * bit number to 5 bits (32) or 6 bits (64); BT reg, imm8 takes it from an
 * immediate. The other status flags are undefined afterwards.
 */
void x64_bt_rr(X64Emitter *e, X64Width w, X64Reg reg, X64Reg bit);
void x64_bt_ri(X64Emitter *e, X64Width w, X64Reg reg, uint8_t bit);

/* CALL target: relative when it is within reach, else through RAX,
 * which it then overwrites (RAX is not kept across a call anyway). */
void x64_call(X64Emitter *e, uintptr_t target);

/* CALL reg. */
void x64_call_r(X64Emitter *e, X64Reg reg);

/* JMP reg: to the address that reg holds. */
void x64_jmp_r(X64Emitter *e, X64Reg reg);

/* A forward JMP or Jcc with a 32-bit displacement, bound later to the
 * position x64_bind() is called at. */
X64Label x64_jmp(X64Emitter *e);
X64Label x64_jcc(X64Emitter *e, X64Cond cond);
void x64_bind(X64Emitter *e, X64Label label);

/*
 * A JMP or Jcc back to target, the position (X64Emitter.pos) of code
 * already emitted: an 8-bit displacement when it fits, else 32 bits.
 */
void x64_jmp_back(X64Emitter *e, size_t target);
void x64_jcc_back(X64Emitter *e, X64Cond cond, size_t target);

#endif
