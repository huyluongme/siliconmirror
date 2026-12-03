/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Huy Luong Duc */

/*
 * Helpers shared by the source files of the AArch64 model. Not for use
 * outside src/cpu/arm64/, except by its unit tests.
 */

#ifndef CPU_ARM64_INTERNAL_H
#define CPU_ARM64_INTERNAL_H

#include <stdint.h>

#include "core/bus.h"
#include "cpu/arm64/cpu.h"
#include "util/bits.h"

/*
 * General-purpose registers, C1.2.6.1 and the X accessor in J1.2.3.260:
 * register number 31 reads as zero and writes to it are discarded. A
 * 32-bit write clears the upper 32 bits.
 */
static inline uint64_t get_x(const Arm64Cpu *c, unsigned n)
{
	return n == 31 ? 0 : c->x[n];
}

static inline void set_x(Arm64Cpu *c, unsigned n, uint64_t value)
{
	if (n != 31)
		c->x[n] = value;
}

static inline void set_w(Arm64Cpu *c, unsigned n, uint32_t value)
{
	set_x(c, n, value);
}

/*
 * The current stack pointer, from the SP accessor in J1.2.3.259:
 * PSTATE.SP == 0 selects SP_EL0, otherwise SP_ELx for the current EL.
 */
static inline uint64_t *current_sp(Arm64Cpu *c)
{
	return &c->sp_el[c->sp_sel ? c->el : 0];
}

/* Register n, where 31 means the current stack pointer. */
static inline uint64_t get_xsp(Arm64Cpu *c, unsigned n)
{
	return n == 31 ? *current_sp(c) : c->x[n];
}

static inline void set_xsp(Arm64Cpu *c, unsigned n, uint64_t value)
{
	if (n == 31)
		*current_sp(c) = value;
	else
		c->x[n] = value;
}

/*
 * EL2Enabled(): EL2 is implemented and the lower Exception levels are
 * Non-secure, the only state that has EL2 in Armv8.0.
 */
static inline bool arm64_el2_enabled(const Arm64Cpu *c)
{
	if (c->config.highest_el < 2)
		return false;
	return c->config.highest_el == 2 || (c->sys.scr_el3 & ARM64_SCR_NS);
}

/* All ones in the low datasize bits; datasize is 32 or 64. */
static inline uint64_t datasize_mask(unsigned datasize)
{
	return datasize == 64 ? UINT64_MAX : UINT32_MAX;
}

/* All ones in the low size bytes; size is 1, 2, 4 or 8. */
static inline uint64_t bytes_mask(unsigned size)
{
	return size == 8 ? UINT64_MAX : (UINT64_C(1) << (8 * size)) - 1;
}

/*
 * SIMD&FP registers, the V and Vpart accessors in J1.2.3: a write of
 * fewer than 128 bits, V{datasize}(n) = value, clears the bits above.
 * set_v() writes the 128 bits, as two halves.
 */
static inline uint64_t get_d(const Arm64Cpu *c, unsigned n)
{
	return c->v[n].d[0];
}

static inline void set_v(Arm64Cpu *c, unsigned n, uint64_t lo, uint64_t hi)
{
	c->v[n].d[0] = lo;
	c->v[n].d[1] = hi;
}

/* V{8 * size}(n) = value, for size 1, 2, 4 or 8 bytes. */
static inline void set_scalar(Arm64Cpu *c, unsigned n, unsigned size,
                              uint64_t value)
{
	set_v(c, n, value & bytes_mask(size), 0);
}

/*
 * Element index of size bytes (1, 2, 4 or 8) of a 128-bit vector, the
 * Elem accessor of J1.2.3. The index must lie within the vector.
 */
static inline uint64_t vreg_elem(const Arm64Vreg *v, unsigned index,
                                 unsigned size)
{
	unsigned bit = index * size * 8;

	return (v->d[bit / 64] >> (bit % 64)) & bytes_mask(size);
}

static inline void vreg_set_elem(Arm64Vreg *v, unsigned index, unsigned size,
                                 uint64_t value)
{
	unsigned bit = index * size * 8;
	uint64_t mask = bytes_mask(size) << (bit % 64);
	uint64_t *d = &v->d[bit / 64];

	*d = (*d & ~mask) | ((value << (bit % 64)) & mask);
}

/* The same for Vn. */
static inline uint64_t get_elem(const Arm64Cpu *c, unsigned n, unsigned index,
                                unsigned size)
{
	return vreg_elem(&c->v[n], index, size);
}

static inline void set_elem(Arm64Cpu *c, unsigned n, unsigned index,
                            unsigned size, uint64_t value)
{
	vreg_set_elem(&c->v[n], index, size, value);
}

/*
 * ExtendReg() from J1.2.3.42: the low 8, 16, 32 or 64 bits of register
 * m, zero- or sign-extended, then shifted left by 0 to 4. option is
 * UXTB, UXTH, UXTW, UXTX, SXTB, SXTH, SXTW, SXTX for 0 to 7
 * (DecodeRegExtend()).
 */
static inline uint64_t extend_reg(Arm64Cpu *c, unsigned m, unsigned option,
                                  unsigned shift, unsigned datasize)
{
	unsigned len = 8u << (option & 3);
	uint64_t value = get_x(c, m);

	if (len < 64) {
		if (option & 4)
			value = sign_extend64(value, len);
		else
			value &= ((uint64_t)1 << len) - 1;
	}
	return (value << shift) & datasize_mask(datasize);
}

/*
 * AddWithCarry() from J1.4.3.218, for datasize 32 or 64: returns the low
 * datasize bits of x + y + carry_in, zero-extended, and stores N, Z, C
 * and V in *nzcv, in their positions in the NZCV register.
 */
static inline uint64_t add_with_carry(unsigned datasize, uint64_t x, uint64_t y,
                                      unsigned carry_in, uint32_t *nzcv)
{
	uint64_t mask = datasize_mask(datasize);
	uint64_t sign = (uint64_t)1 << (datasize - 1);

	x &= mask;
	y &= mask;

	uint64_t result = (x + y + carry_in) & mask;

	/*
	 * The carry out of the top bit is 1 when both operands have it set,
	 * or when one has and the carry into it cleared it in the result.
	 * The signed result overflows when both operands have the same sign
	 * and the result has the other one.
	 */
	uint64_t carry = ((x & y) | ((x | y) & ~result)) & sign;
	uint64_t overflow = (x ^ result) & (y ^ result) & sign;

	*nzcv = (result & sign ? ARM64_NZCV_N : 0) |
	        (result == 0 ? ARM64_NZCV_Z : 0) | (carry ? ARM64_NZCV_C : 0) |
	        (overflow ? ARM64_NZCV_V : 0);
	return result;
}

/*
 * ConditionHolds() from J1.4.3.363: whether cond holds for the flags
 * nzcv, in their positions in the NZCV register.
 */
static inline bool nzcv_holds(uint32_t nzcv, unsigned cond)
{
	bool n = nzcv & ARM64_NZCV_N, z = nzcv & ARM64_NZCV_Z;
	bool cf = nzcv & ARM64_NZCV_C, v = nzcv & ARM64_NZCV_V;
	bool result;

	switch (cond >> 1) {
	case 0: /* EQ or NE */
		result = z;
		break;
	case 1: /* CS or CC */
		result = cf;
		break;
	case 2: /* MI or PL */
		result = n;
		break;
	case 3: /* VS or VC */
		result = v;
		break;
	case 4: /* HI or LS */
		result = cf && !z;
		break;
	case 5: /* GE or LT */
		result = n == v;
		break;
	case 6: /* GT or LE */
		result = n == v && !z;
		break;
	default:         /* AL */
		return true; /* 1111 is also always true */
	}
	return (cond & 1) ? !result : result;
}

/* Whether cond holds for PSTATE.NZCV. */
static inline bool condition_holds(const Arm64Cpu *c, unsigned cond)
{
	return nzcv_holds(c->nzcv, cond);
}

/* Instruction groups of the top-level A64 encoding table, C4.1. */
typedef enum Arm64Group {
	ARM64_GROUP_RESERVED,
	ARM64_GROUP_SME,
	ARM64_GROUP_SVE,
	ARM64_GROUP_UNALLOCATED,
	ARM64_GROUP_DP_IMM,
	ARM64_GROUP_BRANCH_SYS,
	ARM64_GROUP_DP_REG,
	ARM64_GROUP_SIMD_FP,
	ARM64_GROUP_LOAD_STORE,
} Arm64Group;

/* The group an instruction belongs to. */
Arm64Group arm64_group(uint32_t insn);

/* The group's name as the manual writes it, with ASCII dashes. */
const char *arm64_group_name(Arm64Group group);

/* What happened when the CPU tried to execute an instruction. */
typedef enum Arm64Exec {
	/* Executed; next_pc holds the address of the next instruction. */
	ARM64_EXEC_OK,
	/*
	 * UNDEFINED by the architecture, or by this CPU's feature set: the
	 * CPU takes an Undefined Instruction exception.
	 */
	ARM64_EXEC_UNDEFINED,
	/* Valid, but this model does not implement it yet. */
	ARM64_EXEC_UNIMPLEMENTED,
	/*
	 * A data access reached an address where the machine emulates
	 * nothing; c->data_abort describes it. What the real board does there
	 * is not known, so the machine stops.
	 */
	ARM64_EXEC_DATA_ABORT,
	/* The instruction raised an exception; c->exception describes it. */
	ARM64_EXEC_EXCEPTION,
} Arm64Exec;

/* Exception classes for ESR_ELx.EC, D24.2.44. */
#define ARM64_EC_UNKNOWN 0x00
#define ARM64_EC_WFX 0x01
#define ARM64_EC_FP_ACCESS 0x07
#define ARM64_EC_ILLEGAL_STATE 0x0e
#define ARM64_EC_SVC 0x15
#define ARM64_EC_HVC 0x16
#define ARM64_EC_SMC 0x17
#define ARM64_EC_SYSREG 0x18
#define ARM64_EC_INSTRUCTION_ABORT_LOWER 0x20
#define ARM64_EC_INSTRUCTION_ABORT_SAME 0x21
#define ARM64_EC_PC_ALIGNMENT 0x22
#define ARM64_EC_DATA_ABORT_LOWER 0x24
#define ARM64_EC_DATA_ABORT_SAME 0x25
#define ARM64_EC_SP_ALIGNMENT 0x26
#define ARM64_EC_BRK 0x3c

/* The Data Fault Status Code of an Alignment fault, ESR_ELx.ISS[5:0]. */
#define ARM64_DFSC_ALIGNMENT 0x21

/*
 * An ESR_ELx value for an exception from AArch64 state: IL is 1, as every
 * A64 instruction is 32 bits long (AArch64_ExceptionClass(), J1.2.2.27).
 */
static inline uint32_t arm64_esr(unsigned ec, uint32_t iss)
{
	return (uint32_t)ec << 26 | UINT32_C(1) << 25 | iss;
}

/* Decode and execute one instruction; c->pc is its address. */
Arm64Exec arm64_execute(Arm64Cpu *c, uint32_t insn);

/*
 * From cpu.c, the interpreter's step, which the JIT (jit.c) shares.
 * arm64_step() takes a pending interrupt, or fetches and executes the
 * instruction at the PC and takes the exception that it raises; it
 * returns false when the machine stops. arm64_step_insn() is its second
 * half: it executes insn, the instruction that a fetch from the PC read,
 * and says how insn ended.
 */
typedef enum Arm64StepEnd {
	ARM64_STEP_DONE,      /* completed: the PC is the next instruction's */
	ARM64_STEP_EXCEPTION, /* raised an exception, which was taken */
	ARM64_STEP_STOP,      /* the machine stops */
} Arm64StepEnd;

bool arm64_step(Arm64Cpu *c);
Arm64StepEnd arm64_step_insn(Arm64Cpu *c, uint32_t insn);

/*
 * From jit.c: run() of a core with a JIT cache (Arm64Config.jit), which
 * executes the same instructions as the interpreter in the same virtual
 * time, mostly through translated blocks.
 */
uint64_t arm64_jit_run(Arm64Cpu *c, uint64_t max_insns);

/* The same for each group of C4.1, in the source file named after it. */
Arm64Exec arm64_exec_dp_imm(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_exec_branch_sys(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_exec_dp_reg(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_exec_load_store(Arm64Cpu *c, uint32_t insn);

/*
 * A load or store of one general-purpose register, in load_store.c, which
 * the JIT shares. arm64_decode_register_access() decodes size (bits
 * 31:30) and opc (bits 23:22) of the load/store register classes, from
 * their tables in C4.1, for VR = 0; it returns false for UNALLOCATED
 * combinations.
 */
typedef struct Arm64RegisterAccess {
	unsigned size; /* bytes accessed: 1, 2, 4 or 8 */
	bool store;
	bool signed_load; /* sign-extend the data instead of zero-extending */
	unsigned regsize; /* bits written to Rt by a load: 32 or 64 */
	bool prefetch;    /* PRFM or PRFUM */
} Arm64RegisterAccess;

bool arm64_decode_register_access(unsigned size, unsigned opc,
                                  Arm64RegisterAccess *access);
Arm64Exec arm64_exec_simd_fp(Arm64Cpu *c, uint32_t insn);

/*
 * DecodeBitMasks() from J1.2.3.19, for M = datasize, in dp_imm.c: the
 * masks of the logical immediates (immediate) and the bitfield moves.
 * Returns false where the pseudocode calls Undefined().
 */
bool arm64_decode_bit_masks(unsigned datasize, unsigned imm_n, unsigned imms,
                            unsigned immr, bool immediate, uint64_t *wmask,
                            uint64_t *tmask);

/*
 * The integer classes of the SIMD&FP group, from simd_int.c, for simd.c:
 * Advanced SIMD two-register miscellaneous and across lanes, and their
 * scalar forms, with scalar pairwise. scalar picks the scalar class.
 */
Arm64Exec arm64_simd_two_reg_misc(Arm64Cpu *c, uint32_t insn, bool scalar);
Arm64Exec arm64_simd_across_lanes(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_simd_scalar_pairwise(Arm64Cpu *c, uint32_t insn);

/* The floating-point instructions of Advanced SIMD, simd_fp.c. */
Arm64Exec arm64_simd_fp_same(Arm64Cpu *c, uint32_t insn, bool scalar);
Arm64Exec arm64_simd_fp_misc(Arm64Cpu *c, uint32_t insn, bool scalar);
Arm64Exec arm64_simd_fp_across(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_simd_fp_pairwise(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_simd_fp_fixed(Arm64Cpu *c, uint32_t insn, bool scalar);
Arm64Exec arm64_simd_fp_by_element(Arm64Cpu *c, uint32_t insn, bool scalar);

/* The scalar floating-point classes, fp_scalar.c. */
Arm64Exec arm64_fp_int_conversion(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_fp_fixed_conversion(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_fp_one_source(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_fp_two_source(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_fp_three_source(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_fp_compare(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_fp_cond_compare(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_fp_cond_select(Arm64Cpu *c, uint32_t insn);

/* Advanced SIMD shift by immediate and its scalar form, simd_shift.c. */
Arm64Exec arm64_simd_shift_imm(Arm64Cpu *c, uint32_t insn, bool scalar);

/*
 * Advanced SIMD three same and its scalar form, simd_same.c, which also
 * has SQDMULH and SQRDMULH of one element of size bytes for simd_long.c:
 * the high half of twice a * b, rounded when round is set, saturated.
 */
Arm64Exec arm64_simd_three_same(Arm64Cpu *c, uint32_t insn, bool scalar);
uint64_t arm64_simd_doubling_mul_high(Arm64Cpu *c, uint64_t a, uint64_t b,
                                      unsigned size, bool round);

/*
 * Advanced SIMD three different and x indexed element, and their scalar
 * forms, simd_long.c.
 */
Arm64Exec arm64_simd_three_different(Arm64Cpu *c, uint32_t insn, bool scalar);
Arm64Exec arm64_simd_by_element(Arm64Cpu *c, uint32_t insn, bool scalar);

/* TBL and TBX, the permutes and EXT, simd_perm.c. */
Arm64Exec arm64_simd_table_lookup(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_simd_permute(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_simd_extract(Arm64Cpu *c, uint32_t insn);

/*
 * The Advanced SIMD load/store structure classes, from simd_ldst.c:
 * LD1-LD4 and ST1-ST4 of multiple structures and of a single structure,
 * and LD1R-LD4R. The caller has checked that insn is in one of them.
 */
Arm64Exec arm64_exec_simd_ldst(Arm64Cpu *c, uint32_t insn);

/*
 * Exceptions, from exception.c. arm64_raise() makes the current
 * instruction raise a synchronous exception that returns to it, and
 * returns ARM64_EXEC_EXCEPTION; arm64_take_exception() then takes the
 * exception that c->exception describes. arm64_take_interrupt() takes an
 * IRQ, or FIQ, to target_el before the instruction at the PC.
 * arm64_el1_target() is where an Undefined Instruction exception goes.
 */
Arm64Exec arm64_raise(Arm64Cpu *c, unsigned target_el, unsigned ec,
                      uint32_t iss);
void arm64_take_exception(Arm64Cpu *c);
void arm64_take_interrupt(Arm64Cpu *c, unsigned target_el, bool fiq);
unsigned arm64_el1_target(const Arm64Cpu *c);
Arm64Exec arm64_exec_exception_gen(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_exec_eret(Arm64Cpu *c);
Arm64Exec arm64_check_wfx_trap(Arm64Cpu *c, bool wfe);
Arm64Exec arm64_check_sp_alignment(Arm64Cpu *c);

/*
 * The traps of the SIMD&FP registers and instructions, CPACR_EL1.FPEN,
 * CPTR_EL2.TFP and CPTR_EL3.TFP. arm64_fp_trap_target() is the Exception
 * level that a use traps to, or 0. arm64_check_fp_enabled() raises the
 * trap of an instruction, AArch64_CheckFPEnabled(); arm64_fp_trap() that
 * of an instruction, or of an access to FPCR or FPSR, to target.
 */
unsigned arm64_fp_trap_target(const Arm64Cpu *c);
Arm64Exec arm64_fp_trap(Arm64Cpu *c, unsigned target, bool instruction);
Arm64Exec arm64_check_fp_enabled(Arm64Cpu *c);
Arm64Exec arm64_alignment_fault(Arm64Cpu *c, uint64_t address, bool write);
Arm64Exec arm64_abort(Arm64Cpu *c, bool instruction, uint32_t iss,
                      uint64_t far);
void arm64_pc_alignment_fault(Arm64Cpu *c);
void arm64_illegal_state(Arm64Cpu *c);

/*
 * Interrupts, from interrupt.c. arm64_interrupt_init() sets up the
 * inputs, low. arm64_take_pending_interrupt() takes the interrupt that
 * is pending and not masked, if there is one, and says whether it did.
 * arm64_interrupt_pending() is AArch64_InterruptPending(): whether any
 * IRQ or FIQ is pending, masked or not. arm64_isr() is ISR_EL1.
 */
void arm64_interrupt_init(Arm64Cpu *c);
bool arm64_take_pending_interrupt(Arm64Cpu *c);
bool arm64_interrupt_pending(const Arm64Cpu *c);
uint64_t arm64_isr(const Arm64Cpu *c);

/* Whether an interrupt may be pending: false is the quick common case. */
static inline bool arm64_interrupt_requested(const Arm64Cpu *c)
{
	return c->asserted != 0 ||
	       (c->sys.hcr_el2 & (ARM64_HCR_VI | ARM64_HCR_VF)) != 0;
}

/* SEV, from cpu.c: signal an event to every PE of the machine. */
void arm64_send_event(Arm64Cpu *c);

/*
 * SetEventRegister(), from cpu.c: an event for this PE only, such as one
 * from an event stream of the Generic Timer. A PE waiting in WFE wakes.
 */
void arm64_set_event_register(Arm64Cpu *c);

/*
 * The Generic Timer, from timer.c. arm64_timer_init() sets up the
 * timers' events and listens to the system counter; it fails when the
 * counter has too many listeners. arm64_timer_trap() returns where an
 * MRS or MSR of a Generic Timer register traps to, 0 if it does not, or
 * -1 if it is UNDEFINED; the caller has checked the lowest Exception
 * level and whether the register is read-only. arm64_timer_read_count()
 * executes MRS of CNTPCT_EL0 or CNTVCT_EL0, which arm64_timer_trap()
 * leaves to it: arm64_timer_count() gives where that MRS traps to, or 0
 * and in *count the value it reads, at the time of the instructions that
 * c->cpu.executed counts (the JIT's arm64_jit_count() uses it; one call
 * for both, since the cores read the count very often). arm64_timer_read() and
 * arm64_timer_write() access a register without checks; they return
 * false for an encoding that is not a Generic Timer register.
 */
bool arm64_timer_init(Arm64Cpu *c);
void arm64_timer_reset(Arm64Cpu *c);
int arm64_timer_trap(const Arm64Cpu *c, uint16_t encoding, bool read);
Arm64Exec arm64_timer_read_count(Arm64Cpu *c, uint32_t insn);
unsigned arm64_timer_count(const Arm64Cpu *c, uint16_t encoding,
                           uint64_t *count);
bool arm64_timer_read(Arm64Cpu *c, uint16_t encoding, uint64_t *value);
bool arm64_timer_write(Arm64Cpu *c, uint16_t encoding, uint64_t value);

/*
 * The Performance Monitors, from pmu.c. arm64_pmu_owns() tells whether an
 * encoding is one of their registers, and arm64_pmu_access() executes MRS
 * or MSR of one. arm64_pmu_read() and arm64_pmu_write() access one as a
 * debugger does, without the access checks; they return false for one
 * that does not exist, and for a write that is not allowed.
 * arm64_pmu_mdcr_el2_written() checks MDCR_EL2 after MSR wrote it: it
 * returns ARM64_EXEC_UNIMPLEMENTED with c->detail for what is not
 * emulated.
 */
/*
 * Self-hosted debug, from debug.c: the same functions for its registers,
 * and arm64_debug_reset().
 */
bool arm64_debug_owns(uint16_t encoding);
const char *arm64_debug_name(uint16_t encoding);
Arm64Exec arm64_debug_access(Arm64Cpu *c, uint32_t insn);
bool arm64_debug_read(Arm64Cpu *c, uint16_t encoding, uint64_t *value);
bool arm64_debug_write(Arm64Cpu *c, uint16_t encoding, uint64_t value);
void arm64_debug_reset(Arm64Cpu *c);

bool arm64_pmu_owns(uint16_t encoding);
const char *arm64_pmu_name(uint16_t encoding);
Arm64Exec arm64_pmu_access(Arm64Cpu *c, uint32_t insn);
Arm64Exec arm64_pmu_mdcr_el2_written(Arm64Cpu *c);
bool arm64_pmu_read(Arm64Cpu *c, uint16_t encoding, uint64_t *value);
bool arm64_pmu_write(Arm64Cpu *c, uint16_t encoding, uint64_t value);
void arm64_pmu_reset(Arm64Cpu *c);

/*
 * System registers, from sysreg.c: MRS and MSR (register), MSR
 * (immediate), and the reset values. arm64_sysreg_name() returns NULL
 * for an encoding that the model does not implement.
 */
Arm64Exec arm64_exec_sysreg(Arm64Cpu *c, uint32_t insn);

/*
 * For the JIT: whether insn, an MRS executed at Exception level el with
 * PSTATE.SP sp_sel, does nothing but copy the 64-bit field of Arm64Cpu at
 * *offset into Xt, whatever the other state of the core: a register held
 * in a field, with no control that traps its read, read at its lowest
 * Exception level or above; or SP_EL0 while it is not the current stack
 * pointer. False for anything else, which the interpreter executes.
 */
bool arm64_sysreg_plain_read(unsigned el, bool sp_sel, uint32_t insn,
                             size_t *offset);
uint64_t arm64_model_value(const Arm64Cpu *c, uint16_t encoding);
Arm64Exec arm64_exec_msr_imm(Arm64Cpu *c, uint32_t insn);
void arm64_sysreg_reset(Arm64Cpu *c);

/*
 * The trap of an MRS, MSR or System instruction to target_el: EC 0x18,
 * with the fields of the instruction as the ISS (D24.2.44).
 */
Arm64Exec arm64_sys_trap(Arm64Cpu *c, unsigned target_el, uint32_t insn);

/*
 * Whether HCR_EL2.TIDCP traps this MRS, MSR or System instruction from
 * EL1: the encodings reserved for IMPLEMENTATION DEFINED functionality,
 * with op0 = 3 or 1 and CRn = 11 or 15. Whether it traps them from EL0 is
 * IMPLEMENTATION DEFINED; this model leaves them UNDEFINED there.
 */
bool arm64_tidcp_traps(const Arm64Cpu *c, uint32_t insn);
const char *arm64_sysreg_name(const Arm64Cpu *c, uint16_t encoding);
bool arm64_sysreg_table_is_sorted(void);

/* What an address is translated for: AccessType in J1, for the MMU. */
typedef enum Arm64Access {
	ARM64_ACCESS_READ,
	ARM64_ACCESS_WRITE,
	ARM64_ACCESS_IFETCH,
	ARM64_ACCESS_DC_ZVA,        /* a write that faults on Device memory */
	ARM64_ACCESS_DC_CLEAN,      /* DC CVAC, CVAU, CIVAC */
	ARM64_ACCESS_DC_INVALIDATE, /* DC IVAC */
	ARM64_ACCESS_IC,            /* IC IVAU */
} Arm64Access;

/* The faults of stage 1 translation, Fault in J1. */
typedef enum Arm64Fault {
	ARM64_FAULT_NONE,
	ARM64_FAULT_ADDRESS_SIZE,
	ARM64_FAULT_TRANSLATION,
	ARM64_FAULT_ACCESS_FLAG,
	ARM64_FAULT_PERMISSION,
	ARM64_FAULT_ALIGNMENT,
} Arm64Fault;

/*
 * The result of a translation: a fault and its lookup level, or the
 * physical address with the memory attribute from MAIR_ELx (attr), the
 * shareability field of the descriptor (sh) and the NS attribute.
 */
typedef struct Arm64Translation {
	Arm64Fault fault;
	unsigned level;
	uint64_t pa;
	uint8_t attr;
	uint8_t sh;
	bool ns;
} Arm64Translation;

/*
 * The MMU, from mmu.c. arm64_translate() translates va for an access
 * from el, with the translation regime and permissions of el, and
 * stores the result in *t: it returns ARM64_EXEC_OK, also when the
 * translation faults, ARM64_EXEC_DATA_ABORT when a translation table
 * walk reads where the machine emulates nothing, or
 * ARM64_EXEC_UNIMPLEMENTED. aligned says whether the access is aligned
 * to its size. arm64_translation_fault() raises the Data Abort or
 * Instruction Abort of a fault, with far for FAR_ELx. arm64_at() is the
 * AT instruction for el, which sets PAR_EL1. arm64_tlb_flush() empties
 * the TLB. arm64_branch_addr() is AArch64_BranchAddr() (J1.4.3.221): the
 * address that a branch to target goes to, without its tag when TBI
 * applies. arm64_branch_addr_fixed() says whether that address is target
 * at el whatever TCR_ELx.TBI is: whether the top byte of target already
 * holds what removing a tag would write there.
 */
Arm64Exec arm64_translate(Arm64Cpu *c, uint64_t va, Arm64Access access,
                          unsigned el, bool aligned, Arm64Translation *t);
Arm64Exec arm64_translation_fault(Arm64Cpu *c, uint64_t far, Arm64Access access,
                                  const Arm64Translation *t);
Arm64Exec arm64_at(Arm64Cpu *c, uint64_t va, unsigned el, bool write);
void arm64_tlb_flush(Arm64Cpu *c);

/*
 * The page of va, when an access of kind with the permissions of el
 * translated it before, or NULL. An access whose bytes are all in that
 * page may use it: the translation, the permission and the memory type
 * would be the same, until the TLB empties.
 */
static inline const Arm64Page *arm64_page_find(const Arm64Cpu *c, unsigned kind,
                                               uint64_t va, unsigned el)
{
	uint64_t page = va & ~(uint64_t)0xfff;
	const Arm64Page *p = &c->pages[kind][(va >> 12) & (ARM64_PAGE_ENTRIES - 1)];

	if (p->host == NULL || p->va != page || p->el != el)
		return NULL;
	return p;
}

/*
 * Keep the page of va, which an access of kind with the permissions of
 * el translated to pa with memory attributes attr, when it is RAM; but
 * not for a write to a page that the bus watches (a JIT translated code
 * from it): those writes go through the bus, which tells the JIT.
 * Returns the host memory of the byte at va, or NULL.
 */
uint8_t *arm64_page_fill(Arm64Cpu *c, unsigned kind, uint64_t va, unsigned el,
                         uint64_t pa, uint8_t attr);

/*
 * Forget the page at pa, a multiple of 4KB, in the page cache of kind:
 * an access there translates again, and fills the entry anew.
 */
void arm64_page_drop(Arm64Cpu *c, unsigned kind, uint64_t pa);
uint64_t arm64_branch_addr(const Arm64Cpu *c, uint64_t target);
bool arm64_branch_addr_fixed(unsigned el, uint64_t target);

/*
 * From cpu.c: empty the TLB of every AArch64 PE of the machine, for a
 * TLBI instruction.
 */
void arm64_tlb_flush_all_pes(Arm64Cpu *c);

/*
 * From cpu.c: forget the page at pa, a multiple of 4KB, in the write page
 * cache of every AArch64 PE of the machine, when the bus watches it: the
 * writes to it must go through the bus.
 */
void arm64_drop_write_page_all_pes(Arm64Cpu *c, uint64_t pa);

/*
 * The System instructions with op0 = 1: DC, IC, AT and TLBI, from
 * sysinsn.c.
 */
Arm64Exec arm64_exec_sys(Arm64Cpu *c, uint32_t insn);
bool arm64_sys_table_is_sorted(void);

/*
 * Data accesses of size 1, 2, 4 or 8 bytes, from mem.c, through the
 * MMU. They return ARM64_EXEC_OK, ARM64_EXEC_EXCEPTION for a fault,
 * ARM64_EXEC_DATA_ABORT where the machine emulates nothing, or
 * ARM64_EXEC_UNIMPLEMENTED; the instruction then returns the same.
 */
Arm64Exec arm64_mem_read(Arm64Cpu *c, uint64_t address, unsigned size,
                         uint64_t *value);
Arm64Exec arm64_mem_write(Arm64Cpu *c, uint64_t address, unsigned size,
                          uint64_t value);

/*
 * The same, with the permissions of el in the current translation
 * regime: EL0's for LDTR and STTR at EL1.
 */
Arm64Exec arm64_mem_read_as(Arm64Cpu *c, uint64_t address, unsigned size,
                            unsigned el, uint64_t *value);
Arm64Exec arm64_mem_write_as(Arm64Cpu *c, uint64_t address, unsigned size,
                             unsigned el, uint64_t value);

/*
 * A SIMD&FP data access of size bytes: 1, 2, 4, 8, 16 or 32 (a pair of
 * Q registers). data holds the bytes in little-endian order, eight in
 * each word, the first word first. pair marks an LDP or STP, whose
 * alignment is that of one of its two registers. A read changes data
 * only when it succeeds; a write that faults may have written a part.
 */
Arm64Exec arm64_mem_read_vec(Arm64Cpu *c, uint64_t address, unsigned size,
                             bool pair, uint64_t *data);
Arm64Exec arm64_mem_write_vec(Arm64Cpu *c, uint64_t address, unsigned size,
                              bool pair, const uint64_t *data);

/*
 * The exclusive monitors. arm64_exec_exclusive(), from exclusive.c,
 * executes the Load/store exclusive class of C4.1. From cpu.c:
 * arm64_monitor_mark() puts the PE's monitor in the Exclusive Access
 * state, for what c->monitor holds; arm64_monitor_clear() returns it to
 * Open Access, for a Store-Exclusive, CLREX, an exception return and a
 * reset; arm64_monitor_written(), below, tells the monitors of the other
 * PEs that the PE wrote size bytes at pa, through arm64_monitor_search().
 * A monitor marks a block of ARM64_ERG bytes, the Exclusives reservation
 * granule of CTR_EL0.ERG.
 */
#define ARM64_ERG 64u /* the Cortex-A53's, 16 words: one cache line */

Arm64Exec arm64_exec_exclusive(Arm64Cpu *c, uint32_t insn);
void arm64_monitor_mark(Arm64Cpu *c);
void arm64_monitor_clear(Arm64Cpu *c);
void arm64_monitor_search(Arm64Cpu *c, uint64_t pa, unsigned size);

/*
 * How many PEs of every machine have a monitor in the Exclusive Access
 * state. While there are none, a write has no monitor to clear: it spares
 * every store the search, so it may count PEs of other machines too.
 */
extern unsigned arm64_exclusive_pes;

static inline void arm64_monitor_written(Arm64Cpu *c, uint64_t pa,
                                         unsigned size)
{
	if (arm64_exclusive_pes != 0)
		arm64_monitor_search(c, pa, size);
}

/*
 * Keep, for the message that stops the machine, a bus access of size
 * bytes at a physical address that failed with status: a read of a
 * translation table when walk is set, or else an access to the virtual
 * address va. Returns ARM64_EXEC_DATA_ABORT.
 */
Arm64Exec arm64_bus_failure(Arm64Cpu *c, uint64_t address, unsigned size,
                            bool write, BusStatus status, bool walk,
                            uint64_t va);

#endif /* CPU_ARM64_INTERNAL_H */
