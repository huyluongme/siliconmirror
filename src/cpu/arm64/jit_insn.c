/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Huy Luong Duc */

/*
 * Code of their own for single A64 instructions, in the blocks of jit.c
 * (performance phase 3b). Each function here is the interpreter's
 * function of the same name written in x86-64: dp_imm.c, dp_reg.c and
 * branch_sys.c hold the specification, with their references to C6.2.
 * The decode follows theirs, field for field; an encoding that they
 * would not execute (UNDEFINED) or that this file does not cover is left
 * to the interpreter, which the block then calls.
 *
 * Phase 3b.1 covers ADR and ADRP, ADD and SUB (immediate and shifted
 * register) with or without flags, MOVN, MOVZ and MOVK, the logical
 * instructions (shifted register), and the branches: B, BL, B.cond,
 * CBZ, CBNZ, TBZ, TBNZ, BR, BLR and RET.
 *
 * Flags. x86-64's ADD, SUB and AND set SF, ZF, CF and OF from the result
 * as AddWithCarry() (J1.4.3.218) and the logical instructions set N, Z, C
 * and V, at 32 or 64 bits alike, but for C after a subtraction: AArch64
 * subtracts y by adding NOT(y) + 1, whose carry out is 1 when there is no
 * borrow, and CF is the borrow (Intel SDM vol. 1, 3.4.3.1; vol. 2, SUB).
 * AND clears CF and OF, as ANDS and BICS clear C and V (SDM vol. 2, AND).
 *
 * Conditions. Whether a condition holds depends only on the four bits of
 * NZCV, so the translation asks the interpreter's nzcv_holds() about all
 * 16 values, and the code takes the bit of that mask that PSTATE.NZCV
 * selects.
 *
 * Branches. AArch64_BranchAddr() removes a tag from the target as
 * TCR_ELx.TBI says, which may change while a block is kept. A branch to
 * an address of its own (PC-relative) has code of its own when the tag
 * would not change the target, whatever TBI is; the others are left to
 * the interpreter. A branch to a register calls arm64_branch_addr().
 */

#include "cpu/arm64/jit.h"
#include "util/bits.h"

#define OFF ARM64_JIT_OFF

/* The shift types of DecodeShift(): LSL, LSR, ASR, ROR. */
static const X64Shift shifts[4] = {X64_SHL, X64_SHR, X64_SAR, X64_ROR};

/* The width of an instruction with sf in bit 31. */
static X64Width width(uint32_t insn)
{
	return bit32(insn, 31) ? X64_64 : X64_32;
}

/* The bits of imm as an x86 immediate (two's complement). */
static int32_t imm32(uint64_t imm)
{
	return (int32_t)(uint32_t)imm;
}

/* Whether imm is a 32-bit immediate that x86 sign-extends to it. */
static bool fits_s32(uint64_t imm)
{
	return (int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX;
}

/* The displacement of Xn, for n below 31. */
static int32_t x_off(unsigned n)
{
	return OFF(x) + 8 * (int32_t)n;
}

/* host = the low w bits of Xn, zero-extended; register 31 is zero. */
static void load_x(Arm64Jit *j, X64Width w, X64Reg host, unsigned n)
{
	if (n == 31)
		x64_mov_ri(j->e, host, 0);
	else
		x64_load(j->e, w, host, X64_RBX, x_off(n));
}

/* The same, where register 31 is the stack pointer. */
static void load_xsp(Arm64Jit *j, X64Width w, X64Reg host, unsigned n)
{
	x64_load(j->e, w, host, X64_RBX, n == 31 ? j->sp : x_off(n));
}

/*
 * Xd = host, all 64 bits, which a 32-bit result has zero above bit 31;
 * register 31 is the zero register, and the write is discarded.
 */
static void store_x(Arm64Jit *j, unsigned d, X64Reg host)
{
	if (d != 31)
		x64_store(j->e, X64_64, X64_RBX, x_off(d), host);
}

/* The same, where register 31 is the stack pointer. */
static void store_xsp(Arm64Jit *j, unsigned d, X64Reg host)
{
	x64_store(j->e, X64_64, X64_RBX, d == 31 ? j->sp : x_off(d), host);
}

/* [RBX + off] = value, 64 bits, through RAX if it must. Flags are kept. */
static void store_const(Arm64Jit *j, int32_t off, uint64_t value)
{
	if (fits_s32(value)) {
		x64_store_imm(j->e, X64_64, X64_RBX, off, imm32(value));
	} else {
		x64_mov_ri(j->e, X64_RAX, value);
		x64_store(j->e, X64_64, X64_RBX, off, X64_RAX);
	}
}

/* op reg, imm at w bits, through tmp for a 64-bit imm that must. */
static void alu_imm(Arm64Jit *j, X64Alu op, X64Width w, X64Reg reg,
                    uint64_t imm, X64Reg tmp)
{
	if (w == X64_32 || fits_s32(imm)) {
		x64_alu_ri(j->e, op, w, reg, imm32(imm));
	} else {
		x64_mov_ri(j->e, tmp, imm);
		x64_alu_rr(j->e, op, w, reg, tmp);
	}
}

/*
 * PSTATE.NZCV = the flags of the last ADD, SUB or AND: N, Z, C and V are
 * SF, ZF, CF and OF, but C is NOT CF after a subtraction (sub). SETcc
 * makes the low byte of a register 0 or 1; a 32-bit shift left by 31 to
 * 28 takes its bit 0 to the flag's bit and pushes out the rest. Uses
 * RAX, RCX, RDX and RDI.
 */
static void set_nzcv(Arm64Jit *j, bool sub)
{
	static const X64Reg bits[4] = {X64_RAX, X64_RCX, X64_RDX, X64_RDI};
	X64Emitter *e = j->e;

	x64_setcc(e, X64_S, X64_RAX);
	x64_setcc(e, X64_E, X64_RCX);
	x64_setcc(e, sub ? X64_AE : X64_B, X64_RDX);
	x64_setcc(e, X64_O, X64_RDI);
	for (unsigned i = 0; i < 4; i++)
		x64_shift_ri(e, X64_SHL, X64_32, bits[i], (uint8_t)(31 - i));
	for (unsigned i = 1; i < 4; i++)
		x64_alu_rr(e, X64_OR, X64_32, X64_RAX, bits[i]);
	x64_store(e, X64_32, X64_RBX, OFF(nzcv), X64_RAX);
}

/* CF = whether cond holds for PSTATE.NZCV. Uses RDX and RSI. */
static void test_cond(Arm64Jit *j, unsigned cond)
{
	uint32_t mask = 0;

	for (uint32_t nzcv = 0; nzcv < 16; nzcv++)
		if (nzcv_holds(nzcv << 28, cond))
			mask |= UINT32_C(1) << nzcv;
	x64_load(j->e, X64_32, X64_RDX, X64_RBX, OFF(nzcv));
	x64_shift_ri(j->e, X64_SHR, X64_32, X64_RDX, 28);
	x64_mov_ri(j->e, X64_RSI, mask);
	x64_bt_rr(j->e, X64_32, X64_RSI, X64_RDX);
}

/* host = ShiftReg(m, type, amount) at w bits, amount below w. */
static void shift_reg(Arm64Jit *j, X64Width w, X64Reg host, unsigned m,
                      unsigned type, unsigned amount)
{
	load_x(j, w, host, m);
	if (amount != 0)
		x64_shift_ri(j->e, shifts[type], w, host, (uint8_t)amount);
}

/* ADR and ADRP: the address is known when the block is translated. */
static bool pc_rel_addressing(Arm64Jit *j, uint32_t insn)
{
	unsigned d = field32(insn, 4, 0);
	uint64_t imm =
		sign_extend64(field32(insn, 23, 5) << 2 | field32(insn, 30, 29), 21);

	if (d != 31)
		store_const(j, x_off(d),
		            bit32(insn, 31) ? (j->pc & ~(uint64_t)0xfff) + (imm << 12)
		                            : j->pc + imm);
	return true;
}

/* ADD, ADDS, SUB and SUBS (immediate). */
static bool add_sub_imm(Arm64Jit *j, uint32_t insn)
{
	X64Width w = width(insn);
	bool sub = bit32(insn, 30);
	bool setflags = bit32(insn, 29);
	uint32_t imm = field32(insn, 21, 10) << (bit32(insn, 22) ? 12 : 0);
	unsigned d = field32(insn, 4, 0);

	load_xsp(j, w, X64_RAX, field32(insn, 9, 5));
	/* MOV (to or from SP) adds 0: the 32-bit load cleared the top. */
	if (imm != 0 || setflags)
		x64_alu_ri(j->e, sub ? X64_SUB : X64_ADD, w, X64_RAX, (int32_t)imm);
	if (setflags) {
		store_x(j, d, X64_RAX);
		set_nzcv(j, sub);
	} else {
		store_xsp(j, d, X64_RAX);
	}
	return true;
}

/* MOVN, MOVZ and MOVK. */
static bool move_wide(Arm64Jit *j, uint32_t insn)
{
	X64Width w = width(insn);
	unsigned opc = field32(insn, 30, 29);
	unsigned hw = field32(insn, 22, 21);
	unsigned d = field32(insn, 4, 0);
	uint64_t mask = w == X64_64 ? UINT64_MAX : UINT32_MAX;
	uint64_t imm = (uint64_t)field32(insn, 20, 5) << (hw * 16);

	if (opc == 1 || (w == X64_32 && hw >= 2))
		return false; /* UNDEFINED */
	if (d == 31)
		return true; /* the zero register: nothing to write */
	if (opc != 3) {
		store_const(j, x_off(d), (opc == 0 ? ~imm : imm) & mask);
		return true;
	}

	/* MOVK: the 16 bits at hw * 16 replaced; at 32 bits, the top cleared. */
	x64_load(j->e, w, X64_RAX, X64_RBX, x_off(d));
	alu_imm(j, X64_AND, w, X64_RAX, ~((uint64_t)0xffff << (hw * 16)), X64_RCX);
	if (imm != 0)
		alu_imm(j, X64_OR, w, X64_RAX, imm, X64_RCX);
	store_x(j, d, X64_RAX);
	return true;
}

/* AND, BIC, ORR, ORN, EOR, EON, ANDS and BICS (shifted register). */
static bool logical_shifted(Arm64Jit *j, uint32_t insn)
{
	/* opc: AND, ORR, EOR, ANDS. */
	static const X64Alu ops[4] = {X64_AND, X64_OR, X64_XOR, X64_AND};
	X64Width w = width(insn);
	unsigned opc = field32(insn, 30, 29);
	unsigned amount = field32(insn, 15, 10);
	unsigned n = field32(insn, 9, 5);
	unsigned d = field32(insn, 4, 0);

	if (w == X64_32 && amount >= 32)
		return false; /* UNDEFINED */
	shift_reg(j, w, X64_RCX, field32(insn, 20, 16), field32(insn, 23, 22),
	          amount);
	if (bit32(insn, 21)) /* N: BIC, ORN, EON, BICS */
		x64_not(j->e, w, X64_RCX);
	if (opc == 1 && n == 31) {
		/* MOV and MVN (register), ORR and ORN with the zero register. */
		store_x(j, d, X64_RCX);
		return true;
	}
	load_x(j, w, X64_RAX, n);
	x64_alu_rr(j->e, ops[opc], w, X64_RAX, X64_RCX);
	store_x(j, d, X64_RAX);
	if (opc == 3)
		set_nzcv(j, false);
	return true;
}

/* ADD, ADDS, SUB and SUBS (shifted register). */
static bool add_sub_shifted(Arm64Jit *j, uint32_t insn)
{
	X64Width w = width(insn);
	bool sub = bit32(insn, 30);
	unsigned type = field32(insn, 23, 22);
	unsigned amount = field32(insn, 15, 10);

	if (type == 3 || (w == X64_32 && amount >= 32))
		return false; /* UNDEFINED */
	shift_reg(j, w, X64_RCX, field32(insn, 20, 16), type, amount);
	load_x(j, w, X64_RAX, field32(insn, 9, 5));
	x64_alu_rr(j->e, sub ? X64_SUB : X64_ADD, w, X64_RAX, X64_RCX);
	store_x(j, field32(insn, 4, 0), X64_RAX);
	if (bit32(insn, 29))
		set_nzcv(j, sub);
	return true;
}

/* Arm64Cpu.pc = value. Flags are kept. */
static void store_pc(Arm64Jit *j, uint64_t value)
{
	store_const(j, OFF(pc), value);
	j->pc_set = true;
}

/*
 * The end of a conditional branch to target, whose condition the x86
 * flags hold: the PC is the next instruction's when skip holds, else
 * target.
 */
static void branch_unless(Arm64Jit *j, X64Cond skip, uint64_t target)
{
	X64Label next;

	store_pc(j, j->pc + 4);
	next = x64_jcc(j->e, skip);
	store_pc(j, target);
	x64_bind(j->e, next);
}

/*
 * *target = the target of a branch at the PC whose offset, in units of 4
 * bytes, is the bits bits at bit 5. Returns false when a tag could
 * change the target.
 */
static bool pc_target(const Arm64Jit *j, uint32_t insn, unsigned bits,
                      uint64_t *target)
{
	uint64_t offset =
		sign_extend64(field32(insn, 5 + bits - 1, 5) << 2, bits + 2);

	*target = j->pc + offset;
	return arm64_branch_addr_fixed(j->el, *target);
}

/* B and BL. */
static bool branch_imm(Arm64Jit *j, uint32_t insn)
{
	uint64_t target = j->pc + sign_extend64(field32(insn, 25, 0) << 2, 28);

	if (!arm64_branch_addr_fixed(j->el, target))
		return false;
	if (bit32(insn, 31)) /* BL */
		store_const(j, x_off(30), j->pc + 4);
	store_pc(j, target);
	return true;
}

/* CBZ and CBNZ. */
static bool compare_branch(Arm64Jit *j, uint32_t insn)
{
	X64Width w = width(insn);
	uint64_t target;

	if (!pc_target(j, insn, 19, &target))
		return false;
	load_x(j, w, X64_RAX, field32(insn, 4, 0));
	x64_test_rr(j->e, w, X64_RAX, X64_RAX);
	branch_unless(j, bit32(insn, 24) ? X64_E : X64_NE, target);
	return true;
}

/* TBZ and TBNZ. */
static bool test_branch(Arm64Jit *j, uint32_t insn)
{
	unsigned bit_pos = bit32(insn, 31) << 5 | field32(insn, 23, 19);
	uint64_t target;

	if (!pc_target(j, insn, 14, &target))
		return false;
	load_x(j, X64_64, X64_RAX, field32(insn, 4, 0));
	x64_bt_ri(j->e, X64_64, X64_RAX, (uint8_t)bit_pos);
	branch_unless(j, bit32(insn, 24) ? X64_AE : X64_B, target);
	return true;
}

/* B.cond. */
static bool conditional_branch(Arm64Jit *j, uint32_t insn)
{
	uint64_t target;

	if (bit32(insn, 4)) /* BC.cond: FEAT_HBC, UNDEFINED */
		return false;
	if (!pc_target(j, insn, 19, &target))
		return false;
	test_cond(j, field32(insn, 3, 0));
	branch_unless(j, X64_AE, target);
	return true;
}

/* BR, BLR and RET. */
static bool branch_register(Arm64Jit *j, uint32_t insn)
{
	unsigned opc = field32(insn, 24, 21);

	/* The Armv8.0 forms; ERET, DRPS and the rest are the interpreter's. */
	if (field32(insn, 20, 16) != 0x1f || field32(insn, 15, 10) != 0 ||
	    field32(insn, 4, 0) != 0 || opc > 2)
		return false;
	load_x(j, X64_64, X64_RSI, field32(insn, 9, 5));
	if (opc == 1) /* BLR, after reading Xn, which may be X30 */
		store_const(j, x_off(30), j->pc + 4);
	x64_mov_rr(j->e, X64_64, X64_RDI, X64_RBX);
	x64_call(j->e, (uintptr_t)arm64_branch_addr);
	x64_store(j->e, X64_64, X64_RBX, OFF(pc), X64_RAX);
	j->pc_set = true;
	return true;
}

/* Data Processing -- Immediate, as arm64_exec_dp_imm(). */
static bool dp_imm(Arm64Jit *j, uint32_t insn)
{
	switch (field32(insn, 25, 22)) { /* op1 */
	case 0x0:                        /* 00xx */
	case 0x1:
	case 0x2:
	case 0x3:
		return pc_rel_addressing(j, insn);
	case 0x4: /* 010x */
	case 0x5:
		return add_sub_imm(j, insn);
	case 0xa: /* 101x */
	case 0xb:
		return move_wide(j, insn);
	default:
		return false;
	}
}

/* Data Processing -- Register, as arm64_exec_dp_reg(). */
static bool dp_reg(Arm64Jit *j, uint32_t insn)
{
	unsigned op2 = field32(insn, 24, 21);

	if (bit32(insn, 28) || (op2 & 9) == 9) /* op1; 1xx1: extended register */
		return false;
	if (!(op2 & 8)) /* 0xxx */
		return logical_shifted(j, insn);
	return add_sub_shifted(j, insn); /* 1xx0 */
}

/* Branches, as arm64_exec_branch_sys(); the rest is the interpreter's. */
static bool branch_sys(Arm64Jit *j, uint32_t insn)
{
	unsigned op0 = field32(insn, 31, 29);

	switch (op0 & 3) {
	case 0: /* x00 */
		return branch_imm(j, insn);
	case 1: /* x01 */
		return bit32(insn, 25) ? test_branch(j, insn) : compare_branch(j, insn);
	case 3: /* x11 */
		return false;
	default:
		break;
	}
	if (op0 == 2) /* 010, with bits 25:24 = 00 */
		return field32(insn, 25, 24) == 0 && conditional_branch(j, insn);
	return bit32(insn, 25) && branch_register(j, insn); /* 110 */
}

bool arm64_jit_insn(Arm64Jit *j, uint32_t insn)
{
	switch (arm64_group(insn)) {
	case ARM64_GROUP_DP_IMM:
		return dp_imm(j, insn);
	case ARM64_GROUP_DP_REG:
		return dp_reg(j, insn);
	case ARM64_GROUP_BRANCH_SYS:
		return branch_sys(j, insn);
	default:
		return false;
	}
}
