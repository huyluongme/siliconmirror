/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Huy Luong Duc */

/*
 * Code of their own for single A64 instructions, in the blocks of jit.c
 * (performance phases 3b and 3c). Each function here is the interpreter's
 * function of the same name written in x86-64: dp_imm.c, dp_reg.c,
 * branch_sys.c and load_store.c hold the specification, with their
 * references to C6.2.
 * The decode follows theirs, field for field; an encoding that they
 * would not execute (UNDEFINED) or that this file does not cover is left
 * to the interpreter, which the block then calls.
 *
 * Covered: all the integer instructions of Armv8.0 in Data Processing --
 * Immediate and Data Processing -- Register, but CRC32 and CRC32C, which
 * stay with the interpreter (x86's CRC32 instruction is CRC-32C only);
 * and the branches: B, BL, B.cond, CBZ, CBNZ, TBZ, TBNZ, BR, BLR and RET;
 * the barriers and hints that do nothing in this model (phase 3e.1);
 * MRS of the registers that are fields of the core with no trap on
 * their read, and of the counts CNTPCT_EL0 and CNTVCT_EL0 (phase 3f);
 * the loads and stores of the general-purpose registers: the load/store
 * register classes (all the addressing modes, the unprivileged forms,
 * the prefetches), the literal loads and the pairs. The SIMD&FP forms
 * stay with the interpreter (whether FP is enabled depends on CPACR_EL1
 * and CPTR_ELx, which can change while a block is kept), and so do the
 * exclusive and ordered class and the structure loads and stores.
 *
 * Flags. x86-64's ADD, SUB and AND set SF, ZF, CF and OF from the result
 * as AddWithCarry() (J1.4.3.218) and the logical instructions set N, Z, C
 * and V, at 32 or 64 bits alike, but for C after a subtraction: AArch64
 * subtracts y by adding NOT(y) + 1, whose carry out is 1 when there is no
 * borrow, and CF is the borrow (Intel SDM vol. 1, 3.4.3.1; vol. 2, SUB).
 * AND clears CF and OF, as ANDS and BICS clear C and V (SDM vol. 2, AND).
 * SBC and SBCS add NOT(y) with ADC, so their carry needs no inversion.
 * The code keeps PSTATE.NZCV in the image of jit.h (phase 3d): LAHF and
 * SETO AL after the flag-setting instruction, CMC first after a
 * subtraction, then a 16-bit store; EFLAGS then hold the flags with CF =
 * C, and an instruction right after that reads them uses EFLAGS as they
 * are (Arm64Jit.flags_live).
 *
 * Conditions. With CF = C, an Arm condition is an x86 condition, but HI
 * and LS, which become one once CF is complemented (cond_flags()). When
 * the last instruction did not leave the flags, SAHF loads them from the
 * image, and ADD AL, 0x7F gives OF.
 *
 * Branches. AArch64_BranchAddr() removes a tag from the target as
 * TCR_ELx.TBI says, which may change while a block is kept. A branch to
 * an address of its own (PC-relative) has code of its own when the tag
 * would not change the target, whatever TBI is; the others are left to
 * the interpreter; it leaves the PC to the block's exits, which may go
 * on to the next block (jit.c, phase 3e.2). A branch to a register calls
 * arm64_branch_addr() and stores the PC.
 */

#include "cpu/arm64/jit.h"
#include "cpu/arm64/sysreg.h"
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

/* The same, where register 31 is the stack pointer. */
static int32_t xsp_off(const Arm64Jit *j, unsigned n)
{
	return n == 31 ? j->sp : x_off(n);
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
	x64_load(j->e, w, host, X64_RBX, xsp_off(j, n));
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
	x64_store(j->e, X64_64, X64_RBX, xsp_off(j, d), host);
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
 * PSTATE.NZCV = the flags of the last ADD, SUB or AND, in the image
 * (jit.h): N, Z, C and V are SF, ZF, CF and OF, but C is NOT CF after a
 * subtraction (sub), so CMC first. EFLAGS then hold PSTATE.NZCV with CF =
 * C (flags_live). Uses RAX.
 */
static void set_nzcv(Arm64Jit *j, bool sub)
{
	X64Emitter *e = j->e;

	if (sub)
		x64_cmc(e);
	x64_lahf(e);
	x64_setcc(e, X64_O, X64_RAX);
	x64_store_narrow(e, 16, X64_RBX, OFF(jit_nzcv), X64_RAX);
	j->flags_live = true;
}

/*
 * EFLAGS = PSTATE.NZCV from the image, CF = C: OF from V, as 0x7F + V
 * overflows only for V = 1, then the others from AH. Uses RAX.
 */
static void load_flags(Arm64Jit *j)
{
	x64_load_zx(j->e, 16, X64_RAX, X64_RBX, OFF(jit_nzcv));
	x64_add_al(j->e, 0x7f);
	x64_sahf(j->e);
}

/*
 * The x86 condition that holds when cond holds for PSTATE.NZCV
 * (ConditionHolds(), J1.4.3.363; the x86 conditions of SDM vol. 1 table
 * B-1), after the code emitted here, which loads EFLAGS from the image
 * unless the last instruction left them (flags_in). With CF = C, each
 * condition is one x86 condition but HI (C = 1 and Z = 0) and LS, which
 * are A and BE once CF is complemented. AL and NV always hold: CMP of a
 * register with itself sets ZF. Uses RAX.
 */
static X64Cond cond_flags(Arm64Jit *j, unsigned cond)
{
	static const X64Cond conds[14] = {
		X64_E,  X64_NE, X64_B,  X64_AE, X64_S, X64_NS, X64_O,
		X64_NO, X64_A,  X64_BE, X64_GE, X64_L, X64_G,  X64_LE,
	};

	if (cond >= 14) {
		x64_alu_rr(j->e, X64_CMP, X64_32, X64_RAX, X64_RAX);
		return X64_E;
	}
	if (!j->flags_in)
		load_flags(j);
	if (cond == 8 || cond == 9) /* HI, LS */
		x64_cmc(j->e);
	return conds[cond];
}

/* The x86 condition that holds when c does not (SDM vol. 1 table B-1). */
static X64Cond negate(X64Cond c)
{
	return (X64Cond)(c ^ 1);
}

/* host = ShiftReg(m, type, amount) at w bits, amount below w. */
static void shift_reg(Arm64Jit *j, X64Width w, X64Reg host, unsigned m,
                      unsigned type, unsigned amount)
{
	load_x(j, w, host, m);
	if (amount != 0)
		x64_shift_ri(j->e, shifts[type], w, host, (uint8_t)amount);
}

/*
 * host = ExtendReg(m, option, shift), all 64 bits, of which the caller
 * uses the low datasize: the low len bits of Xm moved to the top, then
 * shifted down, logically or arithmetically, to bit shift.
 */
static void extend_x(Arm64Jit *j, X64Reg host, unsigned m, unsigned option,
                     unsigned shift)
{
	unsigned len = 8u << (option & 3);

	load_x(j, X64_64, host, m);
	if (len < 64) {
		x64_shift_ri(j->e, X64_SHL, X64_64, host, (uint8_t)(64 - len));
		x64_shift_ri(j->e, option & 4 ? X64_SAR : X64_SHR, X64_64, host,
		             (uint8_t)(64 - len - shift));
	} else if (shift != 0) {
		x64_shift_ri(j->e, X64_SHL, X64_64, host, (uint8_t)shift);
	}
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

/* AND, ORR, EOR and ANDS (immediate). */
static bool logical_imm(Arm64Jit *j, uint32_t insn)
{
	/* opc: AND, ORR, EOR, ANDS. */
	static const X64Alu ops[4] = {X64_AND, X64_OR, X64_XOR, X64_AND};
	X64Width w = width(insn);
	unsigned opc = field32(insn, 30, 29);
	unsigned imm_n = bit32(insn, 22);
	unsigned n = field32(insn, 9, 5);
	unsigned d = field32(insn, 4, 0);
	uint64_t imm, tmask;

	if (w == X64_32 && imm_n)
		return false; /* UNDEFINED */
	if (!arm64_decode_bit_masks(w == X64_64 ? 64 : 32, imm_n,
	                            field32(insn, 15, 10), field32(insn, 21, 16),
	                            true, &imm, &tmask))
		return false; /* UNDEFINED */
	if (opc == 1 && n == 31) {
		/* MOV (bitmask immediate), ORR with the zero register. */
		store_const(j, xsp_off(j, d), imm);
		return true;
	}
	load_x(j, w, X64_RAX, n);
	alu_imm(j, ops[opc], w, X64_RAX, imm, X64_RCX);
	/* Rd 31 is SP, except for ANDS where it is the zero register. */
	if (opc == 3) {
		store_x(j, d, X64_RAX);
		set_nzcv(j, false);
	} else {
		store_xsp(j, d, X64_RAX);
	}
	return true;
}

/*
 * SBFM, BFM and UBFM, with their aliases. N = sf makes the element of
 * DecodeBitMasks() datasize bits wide (which also rules out its
 * Undefined()), and then the masks select a field of the source: bits
 * imms to immr placed at bit 0 when imms >= immr (the ...BFX and ...BFXIL
 * forms), else bits imms to 0 placed at bit datasize - immr (...BFIZ,
 * BFI). A shift left takes bit imms to the top, a shift right takes the
 * field to its place: arithmetic for SBFM, whose top bits are copies of
 * bit imms, else logical. BFM keeps the destination's other bits.
 */
static bool bitfield(Arm64Jit *j, uint32_t insn)
{
	X64Width w = width(insn);
	unsigned datasize = w == X64_64 ? 64 : 32;
	unsigned opc = field32(insn, 30, 29);
	unsigned immr = field32(insn, 21, 16);
	unsigned imms = field32(insn, 15, 10);
	unsigned d = field32(insn, 4, 0);

	if (opc == 3) /* UNALLOCATED */
		return false;
	if (bit32(insn, 22) != bit32(insn, 31) ||
	    (datasize == 32 && (immr >= 32 || imms >= 32)))
		return false; /* UNDEFINED */

	unsigned up = datasize - 1 - imms;
	unsigned down = imms >= immr ? up + immr : immr - 1 - imms;
	uint64_t mask = w == X64_64 ? UINT64_MAX : UINT32_MAX;

	load_x(j, w, X64_RAX, field32(insn, 9, 5));
	if (up != 0)
		x64_shift_ri(j->e, X64_SHL, w, X64_RAX, (uint8_t)up);
	if (down != 0)
		x64_shift_ri(j->e, opc == 0 ? X64_SAR : X64_SHR, w, X64_RAX,
		             (uint8_t)down);
	if (opc == 1) {
		/* The field's bits: the same shifts of all ones. */
		uint64_t field = ((mask << up) & mask) >> down;

		load_x(j, w, X64_RCX, d);
		alu_imm(j, X64_AND, w, X64_RCX, ~field & mask, X64_RDX);
		x64_alu_rr(j->e, X64_OR, w, X64_RAX, X64_RCX);
	}
	store_x(j, d, X64_RAX);
	return true;
}

/* EXTR, and its alias ROR (immediate) where Rn is Rm. */
static bool extract(Arm64Jit *j, uint32_t insn)
{
	X64Width w = width(insn);
	unsigned lsb = field32(insn, 15, 10);
	unsigned m = field32(insn, 20, 16);
	unsigned n = field32(insn, 9, 5);

	/* op21 (bits 30:29) and o0 (bit 21) are 0 in every allocated form. */
	if (field32(insn, 30, 29) != 0 || bit32(insn, 21))
		return false; /* UNDEFINED */
	if (bit32(insn, 22) != bit32(insn, 31) || (w == X64_32 && lsb >= 32))
		return false; /* UNDEFINED */

	/* Bits lsb + datasize - 1 to lsb of Rn:Rm. */
	load_x(j, w, X64_RAX, m);
	if (lsb != 0 && n == m) {
		x64_shift_ri(j->e, X64_ROR, w, X64_RAX, (uint8_t)lsb);
	} else if (lsb != 0) {
		load_x(j, w, X64_RCX, n);
		x64_shift_ri(j->e, X64_SHR, w, X64_RAX, (uint8_t)lsb);
		x64_shift_ri(j->e, X64_SHL, w, X64_RCX,
		             (uint8_t)((w == X64_64 ? 64 : 32) - lsb));
		x64_alu_rr(j->e, X64_OR, w, X64_RAX, X64_RCX);
	}
	store_x(j, field32(insn, 4, 0), X64_RAX);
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

/* ADD, ADDS, SUB and SUBS (extended register). */
static bool add_sub_extended(Arm64Jit *j, uint32_t insn)
{
	X64Width w = width(insn);
	bool sub = bit32(insn, 30);
	unsigned shift = field32(insn, 12, 10);
	unsigned d = field32(insn, 4, 0);

	if (field32(insn, 23, 22) != 0 || shift > 4) /* opt, imm3 */
		return false;                            /* UNDEFINED */
	extend_x(j, X64_RCX, field32(insn, 20, 16), field32(insn, 15, 13), shift);
	load_xsp(j, w, X64_RAX, field32(insn, 9, 5));
	x64_alu_rr(j->e, sub ? X64_SUB : X64_ADD, w, X64_RAX, X64_RCX);
	/* Rn 31 is SP; Rd 31 is SP for ADD and SUB, the zero register else. */
	if (bit32(insn, 29)) {
		store_x(j, d, X64_RAX);
		set_nzcv(j, sub);
	} else {
		store_xsp(j, d, X64_RAX);
	}
	return true;
}

/* ADC, ADCS, SBC and SBCS: CF = PSTATE.C, then ADC with Rm or NOT(Rm). */
static bool add_sub_carry(Arm64Jit *j, uint32_t insn)
{
	X64Width w = width(insn);

	load_x(j, w, X64_RCX, field32(insn, 20, 16));
	if (bit32(insn, 30)) /* SBC, SBCS */
		x64_not(j->e, w, X64_RCX);
	load_x(j, w, X64_RAX, field32(insn, 9, 5));
	/* CF = C: as the last instruction left it, else from the image. */
	if (!j->flags_in) {
		x64_load_zx(j->e, 16, X64_RDX, X64_RBX, OFF(jit_nzcv));
		x64_bt_ri(j->e, X64_32, X64_RDX, 8);
	}
	x64_alu_rr(j->e, X64_ADC, w, X64_RAX, X64_RCX);
	store_x(j, field32(insn, 4, 0), X64_RAX);
	if (bit32(insn, 29))
		set_nzcv(j, false);
	return true;
}

/*
 * CCMN and CCMP, register and immediate: the flags of the comparison if
 * the condition holds, else the nzcv field.
 */
static bool conditional_compare(Arm64Jit *j, uint32_t insn)
{
	X64Width w = width(insn);
	bool sub = bit32(insn, 30); /* CCMP; CCMN adds */
	X64Alu op = sub ? X64_CMP : X64_ADD;
	unsigned field = field32(insn, 20, 16); /* Rm or imm5 */
	X64Label skip, end;

	/* S must be 1, o2 and o3 must be 0. */
	if (!bit32(insn, 29) || bit32(insn, 10) || bit32(insn, 4))
		return false; /* UNDEFINED */
	skip = x64_jcc(j->e, negate(cond_flags(j, field32(insn, 15, 12))));
	load_x(j, w, X64_RAX, field32(insn, 9, 5));
	if (bit32(insn, 11)) {
		x64_alu_ri(j->e, op, w, X64_RAX, (int32_t)field);
	} else {
		load_x(j, w, X64_RCX, field);
		x64_alu_rr(j->e, op, w, X64_RAX, X64_RCX);
	}
	set_nzcv(j, sub);
	end = x64_jmp(j->e);
	x64_bind(j->e, skip);
	x64_store_imm(j->e, X64_32, X64_RBX, OFF(jit_nzcv),
	              imm32(arm64_jit_image(field32(insn, 3, 0) << 28)));
	x64_bind(j->e, end);
	j->flags_live = false; /* the two paths leave different EFLAGS */
	return true;
}

/*
 * CSEL, CSINC, CSINV and CSNEG: Rm's value made first, then CMOV. NOT,
 * LEA and MOV keep the flags that the last instruction may have left.
 */
static bool conditional_select(Arm64Jit *j, uint32_t insn)
{
	X64Width w = width(insn);
	unsigned op2 = field32(insn, 11, 10);
	X64Cond cond;

	if (bit32(insn, 29) || op2 >= 2) /* S = 1 or op2 = 1x: UNALLOCATED */
		return false;
	load_x(j, w, X64_RCX, field32(insn, 20, 16));
	if (bit32(insn, 30)) /* CSINV, CSNEG */
		x64_not(j->e, w, X64_RCX);
	if (op2 & 1) /* CSINC, CSNEG: the low w bits of the sum serve */
		x64_lea(j->e, X64_RCX, X64_RCX, 1);
	cond = cond_flags(j, field32(insn, 15, 12));
	load_x(j, w, X64_RAX, field32(insn, 9, 5));
	x64_cmov(j->e, negate(cond), w, X64_RAX, X64_RCX);
	store_x(j, field32(insn, 4, 0), X64_RAX);
	return true;
}

/*
 * RAX = Xn / Xm at w bits, rounding towards zero: 0 when Xm is 0, and
 * -Xn (which wraps for the most negative value) when a signed Xm is -1,
 * the two cases where DIV or IDIV would raise #DE.
 */
static void divide(Arm64Jit *j, X64Width w, bool is_signed, unsigned n,
                   unsigned m)
{
	X64Emitter *e = j->e;
	X64Label zero;

	load_x(j, w, X64_RCX, m);
	x64_mov_ri(e, X64_RAX, 0);
	x64_test_rr(e, w, X64_RCX, X64_RCX);
	zero = x64_jcc(e, X64_E);
	load_x(j, w, X64_RAX, n);
	if (is_signed) {
		X64Label minus_one, end;

		x64_alu_ri(e, X64_CMP, w, X64_RCX, -1);
		minus_one = x64_jcc(e, X64_E);
		x64_cdq(e, w);
		x64_idiv(e, w, X64_RCX);
		end = x64_jmp(e);
		x64_bind(e, minus_one);
		x64_neg(e, w, X64_RAX);
		x64_bind(e, end);
	} else {
		x64_mov_ri(e, X64_RDX, 0);
		x64_div(e, w, X64_RCX);
	}
	x64_bind(e, zero);
}

/* UDIV, SDIV, LSLV, LSRV, ASRV and RORV; CRC32 is the interpreter's. */
static bool dp_2source(Arm64Jit *j, uint32_t insn)
{
	X64Width w = width(insn);
	unsigned opcode = field32(insn, 15, 10);
	unsigned n = field32(insn, 9, 5);
	unsigned m = field32(insn, 20, 16);

	if (bit32(insn, 29)) /* S = 1: SUBPS (FEAT_MTE), or UNALLOCATED */
		return false;
	switch (opcode) {
	case 0x02: /* UDIV */
	case 0x03: /* SDIV */
		divide(j, w, opcode == 0x03, n, m);
		break;
	case 0x08: /* LSLV */
	case 0x09: /* LSRV */
	case 0x0a: /* ASRV */
	case 0x0b: /* RORV */
		/* x86 takes the count modulo 32 or 64, as the operand2 % datasize. */
		load_x(j, w, X64_RCX, m);
		load_x(j, w, X64_RAX, n);
		x64_shift_cl(j->e, shifts[opcode & 3], w, X64_RAX);
		break;
	default: /* CRC32, CRC32C, or UNDEFINED */
		return false;
	}
	store_x(j, field32(insn, 4, 0), X64_RAX);
	return true;
}

/*
 * RAX = ((RAX >> k) & mask) | ((RAX & mask) << k) at w bits: the pairs
 * of k-bit groups that mask selects every other one of swapped.
 */
static void swap_groups(Arm64Jit *j, X64Width w, unsigned k, uint64_t mask)
{
	X64Emitter *e = j->e;

	x64_mov_ri(e, X64_RDX, w == X64_64 ? mask : mask & UINT32_MAX);
	x64_mov_rr(e, X64_64, X64_RCX, X64_RAX);
	x64_shift_ri(e, X64_SHR, w, X64_RAX, (uint8_t)k);
	x64_alu_rr(e, X64_AND, w, X64_RAX, X64_RDX);
	x64_alu_rr(e, X64_AND, w, X64_RCX, X64_RDX);
	x64_shift_ri(e, X64_SHL, w, X64_RCX, (uint8_t)k);
	x64_alu_rr(e, X64_OR, w, X64_RAX, X64_RCX);
}

/*
 * RAX = top - the number of the highest set bit of RAX, or top + 1 when
 * RAX is 0: CLZ for top = datasize - 1.
 */
static void leading_zeros(Arm64Jit *j, X64Width w, unsigned top)
{
	X64Emitter *e = j->e;

	x64_bsr(e, w, X64_RCX, X64_RAX);
	x64_mov_ri(e, X64_RDX, UINT64_MAX);
	x64_cmov(e, X64_E, w, X64_RCX, X64_RDX); /* ZF: RAX was 0 */
	x64_mov_ri(e, X64_RAX, top);
	x64_alu_rr(e, X64_SUB, w, X64_RAX, X64_RCX);
}

/* RBIT, REV16, REV32, REV, CLZ and CLS. */
static bool dp_1source(Arm64Jit *j, uint32_t insn)
{
	X64Width w = width(insn);
	unsigned datasize = w == X64_64 ? 64 : 32;
	unsigned opcode = field32(insn, 15, 10);

	/* S = 1, or opcode2 != 00000: FEAT_PAuth instructions, UNALLOCATED. */
	if (bit32(insn, 29) || field32(insn, 20, 16) != 0)
		return false;
	if (opcode > 5 || (opcode == 3 && datasize == 32))
		return false; /* FEAT_CSSC, or UNALLOCATED */
	load_x(j, w, X64_RAX, field32(insn, 9, 5));
	switch (opcode) {
	case 0x00: /* RBIT: the bytes, then the nibbles, pairs and bits */
		x64_bswap(j->e, w, X64_RAX);
		swap_groups(j, w, 4, UINT64_C(0x0f0f0f0f0f0f0f0f));
		swap_groups(j, w, 2, UINT64_C(0x3333333333333333));
		swap_groups(j, w, 1, UINT64_C(0x5555555555555555));
		break;
	case 0x01: /* REV16 */
		swap_groups(j, w, 8, UINT64_C(0x00ff00ff00ff00ff));
		break;
	case 0x02: /* REV32, and REV for 32 bits */
		x64_bswap(j->e, w, X64_RAX);
		if (w == X64_64)
			x64_shift_ri(j->e, X64_ROR, w, X64_RAX, 32);
		break;
	case 0x03: /* REV for 64 bits */
		x64_bswap(j->e, w, X64_RAX);
		break;
	case 0x04: /* CLZ */
		leading_zeros(j, w, datasize - 1);
		break;
	default: /* CLS: CLZ of x EOR (x >> 1, arithmetic), less one */
		x64_mov_rr(j->e, X64_64, X64_RCX, X64_RAX);
		x64_shift_ri(j->e, X64_SAR, w, X64_RCX, 1);
		x64_alu_rr(j->e, X64_XOR, w, X64_RAX, X64_RCX);
		leading_zeros(j, w, datasize - 2);
		break;
	}
	store_x(j, field32(insn, 4, 0), X64_RAX);
	return true;
}

/*
 * MADD, MSUB, SMADDL, SMSUBL, UMADDL, UMSUBL, SMULH and UMULH. The
 * products: IMUL r, r for the low datasize bits, which are the same
 * signed or unsigned; for SMADDL, IMUL of the 32-bit halves into
 * EDX:EAX, joined; for UMADDL, IMUL of the zero-extended halves, whose
 * product fits 64 bits; for SMULH and UMULH, the RDX of IMUL and MUL.
 */
static bool dp_3source(Arm64Jit *j, uint32_t insn)
{
	X64Width w = width(insn);
	unsigned op31 = field32(insn, 23, 21);
	bool sub = bit32(insn, 15); /* o0 */
	unsigned n = field32(insn, 9, 5);
	unsigned m = field32(insn, 20, 16);
	unsigned a = field32(insn, 14, 10);
	unsigned d = field32(insn, 4, 0);

	if (field32(insn, 30, 29) != 0) /* op54 */
		return false;
	if (w == X64_32 && op31 != 0)
		return false; /* UNDEFINED */
	if (op31 == 3 || op31 == 4 || op31 == 7)
		return false; /* MADDPT, MSUBPT (FEAT_CPA), or UNALLOCATED */
	if ((op31 == 2 || op31 == 6) && sub)
		return false; /* UNALLOCATED */
	switch (op31) {
	case 0: /* MADD, MSUB */
		load_x(j, w, X64_RAX, n);
		load_x(j, w, X64_RCX, m);
		x64_imul_rr(j->e, w, X64_RAX, X64_RCX);
		break;
	case 1: /* SMADDL, SMSUBL */
		load_x(j, X64_32, X64_RAX, n);
		load_x(j, X64_32, X64_RCX, m);
		x64_imul(j->e, X64_32, X64_RCX);
		x64_shift_ri(j->e, X64_SHL, X64_64, X64_RDX, 32);
		x64_alu_rr(j->e, X64_OR, X64_64, X64_RAX, X64_RDX);
		break;
	case 5: /* UMADDL, UMSUBL */
		load_x(j, X64_32, X64_RAX, n);
		load_x(j, X64_32, X64_RCX, m);
		x64_imul_rr(j->e, X64_64, X64_RAX, X64_RCX);
		break;
	default: /* SMULH, UMULH */
		load_x(j, X64_64, X64_RAX, n);
		load_x(j, X64_64, X64_RCX, m);
		if (op31 == 2)
			x64_imul(j->e, X64_64, X64_RCX);
		else
			x64_mul(j->e, X64_64, X64_RCX);
		store_x(j, d, X64_RDX);
		return true;
	}
	if (sub) {
		load_x(j, w, X64_RCX, a);
		x64_alu_rr(j->e, X64_SUB, w, X64_RCX, X64_RAX);
		store_x(j, d, X64_RCX);
		return true;
	}
	if (a != 31) { /* else MUL, SMULL, UMULL */
		load_x(j, w, X64_RCX, a);
		x64_alu_rr(j->e, X64_ADD, w, X64_RAX, X64_RCX);
	}
	store_x(j, d, X64_RAX);
	return true;
}

/*
 * The end of a branch to target: the block's exit stores the PC (jit.c).
 */
static void branch_to(Arm64Jit *j, uint64_t target)
{
	j->exit_va[0] = target;
	j->num_exits = 1;
}

/*
 * The end of a conditional branch to target, whose condition the x86
 * flags hold: the PC is the next instruction's when skip holds, else
 * target. The block's exits test skip and store the PC (jit.c).
 */
static void branch_unless(Arm64Jit *j, X64Cond skip, uint64_t target)
{
	j->exit_va[0] = target;
	j->exit_va[1] = j->pc + 4;
	j->exit_skip = skip;
	j->num_exits = 2;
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
	branch_to(j, target);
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
	branch_unless(j, negate(cond_flags(j, field32(insn, 3, 0))), target);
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
	/* RAX keeps the PC for the block's indirect exit (jit.c). */
	x64_store(j->e, X64_64, X64_RBX, OFF(pc), X64_RAX);
	j->pc_set = true;
	return true;
}

/*
 * The System instructions that the interpreter runs as NOP, as
 * system_space(), hint() and barrier() of branch_sys.c decode them: DMB,
 * DSB and ISB (op2 4 to 6), and the hints but WFE, WFI, SEV and SEVL
 * (CRm:op2 2 to 5), each with Rt 31. Their code is none: the block only
 * counts them. CLREX and the rest are the interpreter's.
 */
static bool system_nop(uint32_t insn)
{
	unsigned crm_op2 = field32(insn, 11, 5);

	if (field32(insn, 4, 0) != 0x1f)
		return false;
	switch (field32(insn, 21, 12)) { /* L, op0, op1, CRn */
	case 0x032:                      /* hints */
		return crm_op2 < 2 || crm_op2 > 5;
	case 0x033: /* barriers */
		return (crm_op2 & 7) >= 4 && (crm_op2 & 7) <= 6;
	default:
		return false;
	}
}

/* A jump to the slow path of the instruction being translated. */
static void slow_jump(Arm64Jit *j, X64Cond cond)
{
	Arm64JitSlow *s = &j->slow[j->num_slow];

	s->from[s->jumps++] = x64_jcc(j->e, cond);
}

/* The end of the code of insn, which has a slow path. */
static void slow_end(Arm64Jit *j, uint32_t insn)
{
	Arm64JitSlow *s = &j->slow[j->num_slow++];

	s->back = j->e->pos;
	s->insn = insn;
	s->pc = j->pc;
	s->pending = j->pending;
}

/*
 * MRS (phase 3f): of a register that is a field of the core, whose read
 * nothing traps at this Exception level and PSTATE.SP (sysreg.c's
 * arm64_sysreg_plain_read()), Xt = the field; of CNTPCT_EL0 or
 * CNTVCT_EL0, a call of arm64_jit_count() (jit.c), with the slow path
 * when the read traps. The interpreter executes the others.
 */
static bool system_read(Arm64Jit *j, uint32_t insn)
{
	uint16_t encoding = (uint16_t)field32(insn, 20, 5);
	unsigned t = field32(insn, 4, 0);
	size_t offset;

	if ((insn & 0xfff00000) != 0xd5300000) /* MRS: L 1, op0 1x */
		return false;
	if (encoding == ARM64_CNTPCT_EL0 || encoding == ARM64_CNTVCT_EL0) {
		x64_mov_rr(j->e, X64_64, X64_RDI, X64_RBX);
		x64_mov_ri(j->e, X64_RSI, insn);
		x64_mov_ri(j->e, X64_RDX, j->pending);
		x64_call(j->e, (uintptr_t)arm64_jit_count);
		x64_test_rr(j->e, X64_32, X64_RAX, X64_RAX);
		slow_jump(j, X64_E);
		slow_end(j, insn);
		return true;
	}
	if (!arm64_sysreg_plain_read(j->el, j->sp_sel, insn, &offset))
		return false;
	x64_load(j->e, X64_64, X64_RAX, X64_RBX, (int32_t)offset);
	store_x(j, t, X64_RAX); /* none for XZR */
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
	case 0x8: /* 100x */
	case 0x9:
		return logical_imm(j, insn);
	case 0xa: /* 101x */
	case 0xb:
		return move_wide(j, insn);
	case 0xc: /* 110x */
	case 0xd:
		return bitfield(j, insn);
	case 0xe: /* 111x */
	case 0xf:
		return extract(j, insn);
	default: /* 011x: FEAT_MTE and FEAT_CSSC only, UNDEFINED */
		return false;
	}
}

/* Data Processing -- Register, as arm64_exec_dp_reg(). */
static bool dp_reg(Arm64Jit *j, uint32_t insn)
{
	unsigned op2 = field32(insn, 24, 21);

	/* op1, bit 28, clear: the logical and add/subtract classes. */
	if (!bit32(insn, 28)) {
		if (!(op2 & 8)) /* 0xxx */
			return logical_shifted(j, insn);
		if (op2 & 1) /* 1xx1 */
			return add_sub_extended(j, insn);
		return add_sub_shifted(j, insn); /* 1xx0 */
	}
	switch (op2) {
	case 0x0: /* op3 = 000000: Add/subtract (with carry) */
		return field32(insn, 15, 10) == 0 && add_sub_carry(j, insn);
	case 0x2:
		return conditional_compare(j, insn);
	case 0x4:
		return conditional_select(j, insn);
	case 0x6: /* op0, bit 30, selects 1 source or 2 source */
		return bit32(insn, 30) ? dp_1source(j, insn) : dp_2source(j, insn);
	default: /* 1xxx: 3 source; 0xx1: UNALLOCATED */
		return (op2 & 8) && dp_3source(j, insn);
	}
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
	if (field32(insn, 25, 22) == 4) /* 1101010100 */
		return system_nop(insn) || system_read(j, insn);
	return bit32(insn, 25) && branch_register(j, insn); /* 110 */
}

/*
 * Loads and stores. The code checks, before it changes anything, that the
 * interpreter would make the access through its page cache: in
 * single_access() (mem.c), an aligned access to a page that the cache
 * holds for this kind of access and this Exception level reads or writes
 * the host memory and does nothing else, but tell the exclusive monitors
 * of a write, which they need only while one is in the Exclusive Access
 * state. So the code goes on when the address is aligned to the size of
 * each register's access, when the base is SP SP is aligned to 16 (then
 * CheckSPAlignment() passes whatever SCTLR_ELx.SA is), a pair is in one
 * page, no monitor is in the Exclusive Access state for a store, and the
 * page cache holds the page; else it jumps to its slow path, where the
 * interpreter executes the instruction: an unaligned access, Device
 * memory, a fault, MMIO, a page that the cache does not hold yet (which
 * the interpreter's access then fills in), a page with code of the JIT
 * (which the write page cache never holds). An alignment check that
 * SCTLR_ELx.A asks for never needs the code: only an unaligned access
 * fails it.
 */

/* The page cache entries are 1 << PAGE_SHIFT bytes, indexed by VA[17:12]. */
#define PAGE_SHIFT 5
_Static_assert(sizeof(Arm64Page) == 1u << PAGE_SHIFT,
               "an Arm64Page is 32 bytes");

/* One access of the code: a register, or a pair of registers. */
typedef struct MemAccess {
	unsigned size; /* bytes of each register */
	bool store;
	bool signed_load;
	X64Width regsize; /* what a load writes */
	unsigned el;      /* whose permissions it checks */
	bool pair;
} MemAccess;

/* RAX = Xn or SP; to the slow path when SP is not aligned to 16. */
static void base_address(Arm64Jit *j, unsigned n)
{
	load_xsp(j, X64_64, X64_RAX, n);
	if (n == 31) {
		x64_test_ri(j->e, X64_32, X64_RAX, 15);
		slow_jump(j, X64_NE);
	}
}

/*
 * The checks of the access a at the address in RAX, which RAX keeps; RDX
 * = its host memory.
 */
static void host_address(Arm64Jit *j, const MemAccess *a)
{
	X64Emitter *e = j->e;
	unsigned kind = a->store ? ARM64_PAGE_WRITE : ARM64_PAGE_READ;
	int32_t pages =
		OFF(pages) + (int32_t)(kind * ARM64_PAGE_ENTRIES * sizeof(Arm64Page));

	if (a->size > 1) {
		x64_test_ri(e, X64_32, X64_RAX, (int32_t)a->size - 1);
		slow_jump(j, X64_NE);
	}
	if (a->pair) { /* the second register's access starts a page */
		x64_lea(e, X64_RCX, X64_RAX, (int32_t)a->size);
		x64_test_ri(e, X64_32, X64_RCX, 0xfff);
		slow_jump(j, X64_E);
	}
	if (a->store) {
		x64_mov_ri(e, X64_RCX, (uintptr_t)&arm64_exclusive_pes);
		x64_alu_mi(e, X64_CMP, X64_32, X64_RCX, 0, 0);
		slow_jump(j, X64_NE);
	}
	/* RCX = the entry of the page, arm64_page_find(). */
	x64_mov_rr(e, X64_64, X64_RCX, X64_RAX);
	x64_shift_ri(e, X64_SHR, X64_64, X64_RCX, 12 - PAGE_SHIFT);
	x64_alu_ri(e, X64_AND, X64_32, X64_RCX,
	           (ARM64_PAGE_ENTRIES - 1) << PAGE_SHIFT);
	x64_alu_rr(e, X64_ADD, X64_64, X64_RCX, X64_RBX);
	x64_mov_rr(e, X64_64, X64_RDX, X64_RAX);
	x64_alu_ri(e, X64_AND, X64_64, X64_RDX, -0x1000);
	x64_alu_rm(e, X64_CMP, X64_64, X64_RDX, X64_RCX,
	           pages + (int32_t)offsetof(Arm64Page, va));
	slow_jump(j, X64_NE);
	x64_alu_mi(e, X64_CMP, X64_32, X64_RCX,
	           pages + (int32_t)offsetof(Arm64Page, el), (int32_t)a->el);
	slow_jump(j, X64_NE);
	x64_load(e, X64_64, X64_RDX, X64_RCX,
	         pages + (int32_t)offsetof(Arm64Page, host));
	x64_test_rr(e, X64_64, X64_RDX, X64_RDX);
	slow_jump(j, X64_E);
	x64_mov_rr(e, X64_32, X64_RCX, X64_RAX);
	x64_alu_ri(e, X64_AND, X64_32, X64_RCX, 0xfff);
	x64_alu_rr(e, X64_ADD, X64_64, X64_RDX, X64_RCX);
}

/* host = what a load of a writes to its register, from [RDX + disp]. */
static void load_data(Arm64Jit *j, const MemAccess *a, X64Reg host,
                      int32_t disp)
{
	unsigned bits = 8 * a->size;

	if (a->size == 8)
		x64_load(j->e, X64_64, host, X64_RDX, disp);
	else if (a->signed_load)
		x64_load_sx(j->e, a->regsize, bits, host, X64_RDX, disp);
	else if (a->size == 4)
		x64_load(j->e, X64_32, host, X64_RDX, disp);
	else
		x64_load_zx(j->e, bits, host, X64_RDX, disp);
}

/* [RDX + disp] = the low bytes of host that a store of a writes. */
static void store_data(Arm64Jit *j, const MemAccess *a, X64Reg host,
                       int32_t disp)
{
	if (a->size >= 4)
		x64_store(j->e, a->size == 8 ? X64_64 : X64_32, X64_RDX, disp, host);
	else
		x64_store_narrow(j->e, 8 * a->size, X64_RDX, disp, host);
}

/*
 * The access a of Rt, and of Rt2 for a pair, at the address in RAX. A
 * store reads its registers before the writeback; a load pair with
 * Rt == Rt2 leaves the second value, as the interpreter.
 */
static void access(Arm64Jit *j, const MemAccess *a, unsigned t, unsigned t2)
{
	host_address(j, a);
	if (a->store) {
		load_x(j, X64_64, X64_RSI, t);
		store_data(j, a, X64_RSI, 0);
		if (a->pair) {
			load_x(j, X64_64, X64_RSI, t2);
			store_data(j, a, X64_RSI, (int32_t)a->size);
		}
		return;
	}
	load_data(j, a, X64_RSI, 0);
	if (a->pair)
		load_data(j, a, X64_RDI, (int32_t)a->size);
	store_x(j, t, X64_RSI);
	if (a->pair)
		store_x(j, t2, X64_RDI);
}

/* After the access: Xn or SP = the address in RAX, plus offset after it. */
static void write_back(Arm64Jit *j, unsigned n, bool postindex, int32_t offset)
{
	if (postindex)
		x64_alu_ri(j->e, X64_ADD, X64_64, X64_RAX, offset);
	store_xsp(j, n, X64_RAX);
}

/*
 * The addressing of the load/store register classes: an immediate offset,
 * or Xm extended and shifted when m is not -1.
 */
typedef struct Addressing {
	int32_t offset;
	int m;
	unsigned option, shift;
	bool wback, postindex, unprivileged;
} Addressing;

/* As load_store_register() of load_store.c, for the general-purpose registers.
 */
static bool load_store_register(Arm64Jit *j, uint32_t insn,
                                const Addressing *ad)
{
	Arm64RegisterAccess decoded;
	unsigned n = field32(insn, 9, 5);
	unsigned t = field32(insn, 4, 0);
	bool wback = ad->wback;

	if (!arm64_decode_register_access(field32(insn, 31, 30),
	                                  field32(insn, 23, 22), &decoded))
		return false;
	if (decoded.prefetch) /* a hint: nothing to do */
		return !wback && !ad->unprivileged;
	if (wback && n == t && n != 31 && !decoded.store)
		wback = false; /* Constraint_WBSUPPRESS */

	MemAccess a = {
		.size = decoded.size,
		.store = decoded.store,
		.signed_load = decoded.signed_load,
		.regsize = decoded.regsize == 64 ? X64_64 : X64_32,
		.el = ad->unprivileged && j->el == 1 ? 0 : j->el,
	};

	base_address(j, n);
	if (ad->m >= 0) {
		extend_x(j, X64_RCX, (unsigned)ad->m, ad->option, ad->shift);
		x64_alu_rr(j->e, X64_ADD, X64_64, X64_RAX, X64_RCX);
	} else if (!ad->postindex && ad->offset != 0) {
		x64_alu_ri(j->e, X64_ADD, X64_64, X64_RAX, ad->offset);
	}
	access(j, &a, t, t);
	if (wback)
		write_back(j, n, ad->postindex, ad->offset);
	slow_end(j, insn);
	return true;
}

/* As load_literal() of load_store.c, for the general-purpose registers. */
static bool load_literal(Arm64Jit *j, uint32_t insn)
{
	unsigned opc = field32(insn, 31, 30);
	MemAccess a = {.size = 4, .regsize = X64_32, .el = j->el};

	if (bit32(insn, 26)) /* SIMD&FP */
		return false;
	switch (opc) {
	case 0: /* LDR, 32-bit */
		break;
	case 1: /* LDR, 64-bit */
		a.size = 8;
		a.regsize = X64_64;
		break;
	case 2: /* LDRSW */
		a.signed_load = true;
		a.regsize = X64_64;
		break;
	default: /* PRFM: a hint */
		return true;
	}
	x64_mov_ri(j->e, X64_RAX,
	           j->pc + sign_extend64(field32(insn, 23, 5) << 2, 21));
	access(j, &a, field32(insn, 4, 0), 0);
	slow_end(j, insn);
	return true;
}

/* As load_store_pair() of load_store.c, for the general-purpose registers. */
static bool load_store_pair(Arm64Jit *j, uint32_t insn, bool wback,
                            bool postindex, bool no_allocate)
{
	unsigned opc = field32(insn, 31, 30);
	bool load = bit32(insn, 22);
	unsigned t2 = field32(insn, 14, 10);
	unsigned n = field32(insn, 9, 5);
	unsigned t = field32(insn, 4, 0);

	if (bit32(insn, 26) || opc == 3)
		return false;
	if (opc == 1 && (!load || no_allocate))
		return false;

	unsigned scale = 2 + (opc >> 1);
	int32_t offset =
		(int32_t)(sign_extend64(field32(insn, 21, 15), 7) << scale);
	MemAccess a = {
		.size = 1u << scale,
		.store = !load,
		.signed_load = opc == 1, /* LDPSW */
		.regsize = opc == 0 ? X64_32 : X64_64,
		.el = j->el,
		.pair = true,
	};

	if (wback && (t == n || t2 == n) && n != 31 && load)
		wback = false; /* Constraint_WBSUPPRESS */
	base_address(j, n);
	if (!postindex && offset != 0)
		x64_alu_ri(j->e, X64_ADD, X64_64, X64_RAX, offset);
	access(j, &a, t, t2);
	if (wback)
		write_back(j, n, postindex, offset);
	slow_end(j, insn);
	return true;
}

/* Loads and Stores, as arm64_exec_load_store(). */
static bool load_store(Arm64Jit *j, uint32_t insn)
{
	int32_t imm9 = (int32_t)sign_extend64(field32(insn, 20, 12), 9);
	Addressing ad = {.offset = imm9, .m = -1};

	switch (field32(insn, 29, 28)) {
	case 0: /* exclusive and ordered, the structure classes */
		return false;
	case 1:
		return !bit32(insn, 24) && load_literal(j, insn);
	case 2:
		switch (field32(insn, 24, 23)) {
		case 0: /* no-allocate pair (offset) */
			return load_store_pair(j, insn, false, false, true);
		case 1: /* post-indexed */
			return load_store_pair(j, insn, true, true, false);
		case 2: /* offset */
			return load_store_pair(j, insn, false, false, false);
		default: /* pre-indexed */
			return load_store_pair(j, insn, true, false, false);
		}
	default:
		break;
	}

	/* xx11: the load/store register classes, SIMD&FP left. */
	unsigned scale = field32(insn, 31, 30);

	if (bit32(insn, 26))
		return false;
	if (bit32(insn, 24)) { /* unsigned immediate */
		ad.offset = (int32_t)(field32(insn, 21, 10) << scale);
		return load_store_register(j, insn, &ad);
	}
	if (bit32(insn, 21)) {
		/* Register offset; atomics, LDRAA and LDRAB are left. */
		if (field32(insn, 11, 10) != 2 || !(field32(insn, 15, 13) & 2))
			return false;
		ad.m = (int)field32(insn, 20, 16);
		ad.option = field32(insn, 15, 13);
		ad.shift = bit32(insn, 12) ? scale : 0;
		return load_store_register(j, insn, &ad);
	}
	switch (field32(insn, 11, 10)) {
	case 0: /* unscaled immediate */
		break;
	case 1: /* immediate post-indexed */
		ad.wback = ad.postindex = true;
		break;
	case 2: /* unprivileged */
		ad.unprivileged = true;
		break;
	default: /* immediate pre-indexed */
		ad.wback = true;
		break;
	}
	return load_store_register(j, insn, &ad);
}

bool arm64_jit_insn(Arm64Jit *j, uint32_t insn)
{
	j->flags_in = j->flags_live;
	j->flags_live = false;
	switch (arm64_group(insn)) {
	case ARM64_GROUP_DP_IMM:
		return dp_imm(j, insn);
	case ARM64_GROUP_DP_REG:
		return dp_reg(j, insn);
	case ARM64_GROUP_BRANCH_SYS:
		return branch_sys(j, insn);
	case ARM64_GROUP_LOAD_STORE:
		return load_store(j, insn);
	default:
		return false;
	}
}
