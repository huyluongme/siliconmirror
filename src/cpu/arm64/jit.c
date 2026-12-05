/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Huy Luong Duc */

/*
 * The JIT of the AArch64 model, phases 3a and 3e (docs/architecture.md,
 * "The JIT"): blocks of guest code and run() of a core that has a JIT
 * cache. The interpreter stays the specification: a core executes the
 * same instructions in the same virtual time with the JIT as without it.
 *
 * A block starts at the PC and holds the instructions after it in the
 * same 4KB page, at most BLOCK_MAX of them. It ends after an instruction
 * of the group "Branches, Exception Generating and System instructions"
 * of C4.1: they may change the PC, PSTATE, the translation regime or the
 * interrupt masks; but not after MRS, a hint or a barrier, which do not
 * (ends_block()). An instruction that jit_insn.c translates has code of
 * its own (phase 3b: integer data processing and branches; 3c: loads and
 * stores of the general-purpose registers); each other one is a call of
 * block_step(), the interpreter's step without its fetch, with the word
 * that the block read from RAM. The code of a load or a store may jump
 * to its slow path, after the block's return, which calls block_step()
 * through block_slow() and comes back (Arm64JitSlow).
 *
 * The code of the block may take as fixed what the cache keeps it for
 * (ARM64_JIT_FLAGS()): the Exception level and PSTATE.SP, so which
 * stack pointer register 31 means. Code of its own leaves the PC and
 * the count of instructions behind; the block stores and counts them
 * before it calls the interpreter, and at its end.
 *
 * A block is found through the fetch page cache (ARM64_PAGE_FETCH), which
 * holds what the interpreter's fetch translated and checked: the page is
 * RAM, and the instruction fetch is permitted at the Exception level.
 * When the PC's page is not there, the interpreter steps the instruction,
 * and its fetch fills the page cache. A block is kept for the physical
 * address and the virtual address of its first instruction, the
 * Exception level and PSTATE.SP.
 *
 * Code written to RAM is seen as the interpreter sees it, at the next
 * instruction. The cache watches each page that it holds blocks of, and
 * a write that the bus makes to the page drops them: a device's DMA, a
 * loader, a core's slow path. The cores' write page caches skip watched
 * pages, so their writes to them take the slow path: a page is dropped
 * from every core's write page cache when a block of it is translated,
 * and is not filled in again while watched. A block stops after an
 * instruction that dropped blocks, which may have been its own later
 * instructions: the next block is found, or translated, from what RAM
 * holds then.
 *
 * Chaining (phase 3e.2). A block that ends with a branch to an address
 * of its own (B, BL, B.cond, CBZ, CBNZ, TBZ and TBNZ with code of their
 * own), or that goes on past its last instruction (at the end of its
 * page, or after BLOCK_MAX), has an exit for each address it may go to.
 * An exit stores the PC and counts, then jumps into the code of the
 * block that it is linked to, past the start that only a call needs,
 * when that block is the one find_block() would give (emit_exit()); else
 * it records itself in the core and returns, and the dispatcher links it
 * to the next block it finds, if that is the exit's (link_exit()). Each
 * check that the dispatcher makes before a block holds in a chain too:
 *  - room in the turn: a block that an exit enters checks it first, and
 *    returns when the turn has no room for it;
 *  - the interrupt decision: it depends on the interrupt inputs, which
 *    only a device changes (the block stops, see below), and on what
 *    only System instructions, exceptions and ERET change, which end a
 *    block without an exit;
 *  - a PC aligned and PSTATE.IL clear: a branch to an address of its own
 *    keeps them; a running core and machine: a block stops otherwise.
 * Linking translated blocks so that one goes on to the next without the
 * dispatcher is common in dynamic binary translators (general knowledge).
 *
 * Indirect exits (phase 3e.3). Each core keeps the blocks that the
 * dispatcher found last in a table, at the entry of their virtual
 * address (Arm64Cpu.jit_table). A block that ends with BR, BLR or RET
 * with code of its own looks up the PC there and jumps into the code of
 * the entry's block when it is the block that find_block() would give
 * (emit_indirect()); else it returns, and the dispatcher, which looks in
 * the table first too, writes the block it finds into it. The table is
 * emptied after a flush (table_check()). A table of recent translations
 * looked up by the target of an indirect branch is common in dynamic
 * translators too (general knowledge).
 *
 * Flags (phase 3d). Block code keeps PSTATE.NZCV in the form of the x86
 * flags, Arm64Cpu.jit_nzcv (jit.h), and the interpreter in nzcv: the
 * dispatcher converts one to the other around the call of a block, and
 * block_step() around the interpreter's step. No other function that
 * block code calls reads or writes PSTATE.NZCV or takes an exception
 * (arm64_branch_addr(), arm64_jit_count(), whose trap goes through the
 * slow path): one that does must convert too. Keeping a guest's flags
 * in the host's own form is common in dynamic translators (general
 * knowledge).
 *
 * Virtual time stays exact:
 *  - a block runs only when the turn has room for all its instructions,
 *    else the interpreter steps them one by one;
 *  - each instruction counts in Cpu.executed as it ends, as in the
 *    interpreter's loop, so machine_now() is the same inside a block
 *    wherever something can read it: code of its own, which cannot,
 *    counts in a sum before the next call of the interpreter;
 *  - the interpreter looks for an interrupt to take before each
 *    instruction, the JIT before each block that the dispatcher calls
 *    (and the chain that follows it). Whether an interrupt is
 *    taken depends on the core's interrupt inputs, HCR_EL2, SCR_EL3,
 *    PSTATE.DAIF and the Exception level (interrupt.c); within a block
 *    only the inputs can change, through a device that an MMIO access
 *    reaches, so a block stops after an instruction that changed them;
 *  - a block also stops after an instruction that raised an exception,
 *    that left the core not running or that stopped the machine, or that
 *    dropped blocks (above).
 *
 * Translating blocks of guest code into host code, kept in a cache, is
 * the common technique of dynamic binary translators, and so is
 * dropping translations when the pages they came from are written
 * (general knowledge); this design is written from the Arm ARM and the
 * Intel SDM, without reading any other project's source.
 */

#include "cpu/arm64/jit.h"

#include <string.h>

#include "core/machine.h"
#include "cpu/jit/cache.h"
#include "cpu/jit/x64.h"
#include "util/byteorder.h"

#define BLOCK_MAX ARM64_JIT_BLOCK_MAX

/*
 * Whether a block ends after insn: an instruction of the group
 * "Branches, Exception Generating and System instructions" of C4.1, but
 * MRS, the hints (bits 31:12 = 0xd5032, Rt 31) and the barriers (0xd5033,
 * Rt 31), which change nothing that the code of a block or the interrupt
 * rule takes as fixed (phase 3e.1): MRS writes a general-purpose
 * register, the barriers and hints are NOP in this model but for CLREX,
 * which clears the monitor, SEV and SEVL, which set Event Registers, and
 * WFE and WFI, which may halt the core. What they may change besides,
 * block_step() sees: an exception (a trap), the interrupt inputs, the
 * core's state, a stop.
 */
static bool ends_block(uint32_t insn)
{
	if ((insn & 0xfff00000) == 0xd5300000) /* MRS: L 1, op0 1x */
		return false;
	if ((insn & 0xffffe01f) == 0xd503201f) /* CRn 0010 or 0011, Rt 31 */
		return false;
	return arm64_group(insn) == ARM64_GROUP_BRANCH_SYS;
}

/*
 * Execute insn, the instruction at the PC, for the code of a block.
 * Returns whether the block goes on to its next instruction.
 */
static int block_step(Arm64Cpu *c, uint32_t insn)
{
	uint32_t asserted = c->asserted;
	uint64_t dropped = c->config.jit->dropped;
	Arm64StepEnd end;

	c->nzcv = arm64_jit_nzcv(c->jit_nzcv);
	end = arm64_step_insn(c, insn);
	c->jit_nzcv = arm64_jit_image(c->nzcv);
	if (end == ARM64_STEP_STOP)
		return 0;
	c->cpu.executed++;
	return end == ARM64_STEP_DONE && c->asserted == asserted &&
	       c->config.jit->dropped == dropped && c->cpu.state == CPU_RUNNING &&
	       c->cpu.machine->stop == MACHINE_STOP_NONE;
}

/*
 * The slow path of an instruction with code of its own, at pc (see
 * Arm64JitSlow): the block has not stored the PC and has not counted its
 * pending instructions before insn. Both are done here, before the
 * interpreter executes insn; when the block goes on, the count is taken
 * back, since the block counts those instructions and insn later.
 */
static int block_slow(Arm64Cpu *c, uint32_t insn, uint64_t pc, uint64_t pending)
{
	c->config.jit->slow++;
	c->pc = pc;
	c->cpu.executed += pending;
	if (!block_step(c, insn))
		return 0;
	c->cpu.executed -= pending + 1;
	return 1;
}

int arm64_jit_count(Arm64Cpu *c, uint32_t insn, uint64_t pending)
{
	uint16_t encoding = (uint16_t)field32(insn, 20, 5);
	uint64_t count;
	unsigned target;

	c->cpu.executed += pending;
	target = arm64_timer_count(c, encoding, &count);
	c->cpu.executed -= pending;
	if (target != 0)
		return 0;
	set_x(c, field32(insn, 4, 0), count);
	return 1;
}

/* What the code of a block for c depends on besides its addresses. */
static uint32_t block_flags(const Arm64Cpu *c)
{
	return ARM64_JIT_FLAGS(c->el, c->sp_sel);
}

/*
 * Before a call of the interpreter and at the end of a block: store the
 * PC, pc, when an instruction with code of its own left it behind, and
 * count the pending instructions that ended since the last time.
 */
static void sync(X64Emitter *e, uint64_t pc, bool *pc_behind, unsigned *pending)
{
	if (*pc_behind) {
		x64_mov_ri(e, X64_RAX, pc);
		x64_store(e, X64_64, X64_RBX, ARM64_JIT_OFF(pc), X64_RAX);
		*pc_behind = false;
	}
	if (*pending != 0) {
		x64_alu_mi(e, X64_ADD, X64_64, X64_RBX, ARM64_JIT_OFF(cpu.executed),
		           (int32_t)*pending);
		*pending = 0;
	}
}

/*
 * The call of block_slow() for the slow path s, after the block's return:
 * back to the epilogue at exit when it gives 0, else to the code after
 * the instruction's.
 */
static void emit_slow(X64Emitter *e, const Arm64JitSlow *s, size_t exit)
{
	for (unsigned k = 0; k < s->jumps; k++)
		x64_bind(e, s->from[k]);
	x64_mov_rr(e, X64_64, X64_RDI, X64_RBX);
	x64_mov_ri(e, X64_RSI, s->insn);
	x64_mov_ri(e, X64_RDX, s->pc);
	x64_mov_ri(e, X64_RCX, s->pending);
	x64_call(e, (uintptr_t)block_slow);
	x64_test_rr(e, X64_32, X64_RAX, X64_RAX);
	x64_jcc_back(e, X64_E, exit);
	x64_jmp_back(e, s->back);
}

/*
 * The jumps of an exit to its unlinked path: no link; for a target in
 * another page, the VA, the Exception level and the host memory of the
 * fetch page cache's entry; the linked block dropped.
 */
#define UNLINKED_JUMPS 5

/* The displacement from RBX of the fetch page cache's entry for va. */
static int32_t fetch_entry(uint64_t va)
{
	size_t i = ARM64_PAGE_FETCH * ARM64_PAGE_ENTRIES +
	           ((va >> 12) & (ARM64_PAGE_ENTRIES - 1));

	return ARM64_JIT_OFF(pages) + (int32_t)(i * sizeof(Arm64Page));
}

/*
 * Exit k of the block b, at block_va at Exception level el, to va, after
 * the code of its instructions: store the PC, count the pending
 * instructions, then jump into the code of the block that the exit is
 * linked to (its chain) when that block is still kept and, for va in
 * another page than block_va, when the fetch page cache still maps va's
 * page at el to the block's page, as find_block() looks it up; else to
 * an unlinked path, with RCX holding the exit. link_exit() checks the
 * rest once, when it links the exit.
 */
static void emit_exit(X64Emitter *e, JitBlock *b, unsigned k, uint64_t block_va,
                      unsigned el, uint64_t va, unsigned pending,
                      X64Label *unlinked, unsigned *num_unlinked)
{
	x64_mov_ri(e, X64_RAX, va);
	x64_store(e, X64_64, X64_RBX, ARM64_JIT_OFF(pc), X64_RAX);
	if (pending != 0)
		x64_alu_mi(e, X64_ADD, X64_64, X64_RBX, ARM64_JIT_OFF(cpu.executed),
		           (int32_t)pending);
	x64_mov_ri(e, X64_RCX, (uintptr_t)&b->exits[k]);
	x64_load(e, X64_64, X64_RAX, X64_RCX, (int32_t)offsetof(JitExit, link));
	x64_test_rr(e, X64_64, X64_RAX, X64_RAX);
	unlinked[(*num_unlinked)++] = x64_jcc(e, X64_E);
	if (((va ^ block_va) >> 12) != 0) {
		int32_t entry = fetch_entry(va);

		x64_mov_ri(e, X64_RDX, va & ~(uint64_t)0xfff);
		x64_alu_rm(e, X64_CMP, X64_64, X64_RDX, X64_RBX,
		           entry + (int32_t)offsetof(Arm64Page, va));
		unlinked[(*num_unlinked)++] = x64_jcc(e, X64_NE);
		x64_alu_mi(e, X64_CMP, X64_32, X64_RBX,
		           entry + (int32_t)offsetof(Arm64Page, el), (int32_t)el);
		unlinked[(*num_unlinked)++] = x64_jcc(e, X64_NE);
		/* The same host memory is the same page: RAM has no aliases. */
		x64_load(e, X64_64, X64_RDX, X64_RAX,
		         (int32_t)offsetof(JitBlock, host));
		x64_alu_rm(e, X64_CMP, X64_64, X64_RDX, X64_RBX,
		           entry + (int32_t)offsetof(Arm64Page, host));
		unlinked[(*num_unlinked)++] = x64_jcc(e, X64_NE);
	}
	x64_load(e, X64_64, X64_RAX, X64_RAX, (int32_t)offsetof(JitBlock, chain));
	x64_test_rr(e, X64_64, X64_RAX, X64_RAX);
	unlinked[(*num_unlinked)++] = x64_jcc(e, X64_E);
	x64_jmp_r(e, X64_RAX);
}

/* The jumps of an indirect exit to the return: see emit_indirect(). */
#define INDIRECT_JUMPS 7

/* The fetch page cache's entry is found by shifts: (va >> 12) * 32. */
_Static_assert(sizeof(Arm64Page) == 32, "Arm64Page is 32 bytes");

/*
 * The indirect exit of a block at Exception level el with flags, after a
 * branch to a register whose code stored the PC and left it in RAX, which
 * the block's count does not change (phase 3e.3): jump into
 * the code of the block in the core's table entry of the PC when it is
 * the block that find_block() would give: at the PC, for flags, in the
 * page that the fetch page cache maps the PC's page to at el, and kept;
 * else to the return, through the labels in miss. The block that the
 * jump enters checks the room in the turn (its chain); the dispatcher's
 * other checks hold as for an exit to a fixed address (see the top of
 * this file).
 */
static void emit_indirect(X64Emitter *e, unsigned el, uint32_t flags,
                          X64Label *miss)
{
	int32_t entry = fetch_entry(0);
	unsigned n = 0;

	/* RDX = the entry of the PC, in RAX: bits 13:2, times 8. */
	x64_mov_rr(e, X64_64, X64_RCX, X64_RAX);
	x64_shift_ri(e, X64_SHL, X64_64, X64_RCX, 1);
	x64_alu_ri(e, X64_AND, X64_32, X64_RCX, (ARM64_JIT_TABLE - 1) << 3);
	x64_alu_rr(e, X64_ADD, X64_64, X64_RCX, X64_RBX);
	x64_load(e, X64_64, X64_RDX, X64_RCX, ARM64_JIT_OFF(jit_table));
	x64_test_rr(e, X64_64, X64_RDX, X64_RDX);
	miss[n++] = x64_jcc(e, X64_E);
	x64_alu_rm(e, X64_CMP, X64_64, X64_RAX, X64_RDX,
	           (int32_t)offsetof(JitBlock, va));
	miss[n++] = x64_jcc(e, X64_NE);
	x64_alu_mi(e, X64_CMP, X64_32, X64_RDX, (int32_t)offsetof(JitBlock, flags),
	           (int32_t)flags);
	miss[n++] = x64_jcc(e, X64_NE);
	/* RCX = the core plus the offset of the fetch page cache's entry. */
	x64_mov_rr(e, X64_64, X64_RCX, X64_RAX);
	x64_shift_ri(e, X64_SHR, X64_64, X64_RCX, 12 - 5);
	x64_alu_ri(e, X64_AND, X64_32, X64_RCX,
	           (ARM64_PAGE_ENTRIES - 1) * (int32_t)sizeof(Arm64Page));
	x64_alu_rr(e, X64_ADD, X64_64, X64_RCX, X64_RBX);
	x64_alu_ri(e, X64_AND, X64_64, X64_RAX, -0x1000);
	x64_alu_rm(e, X64_CMP, X64_64, X64_RAX, X64_RCX,
	           entry + (int32_t)offsetof(Arm64Page, va));
	miss[n++] = x64_jcc(e, X64_NE);
	x64_alu_mi(e, X64_CMP, X64_32, X64_RCX,
	           entry + (int32_t)offsetof(Arm64Page, el), (int32_t)el);
	miss[n++] = x64_jcc(e, X64_NE);
	/* The same host memory is the same page: RAM has no aliases. */
	x64_load(e, X64_64, X64_RSI, X64_RDX, (int32_t)offsetof(JitBlock, host));
	x64_alu_rm(e, X64_CMP, X64_64, X64_RSI, X64_RCX,
	           entry + (int32_t)offsetof(Arm64Page, host));
	miss[n++] = x64_jcc(e, X64_NE);
	x64_load(e, X64_64, X64_RAX, X64_RDX, (int32_t)offsetof(JitBlock, chain));
	x64_test_rr(e, X64_64, X64_RAX, X64_RAX);
	miss[n++] = x64_jcc(e, X64_E);
	x64_jmp_r(e, X64_RAX);
}

/* What the translation of a block gives besides its code. */
typedef struct BlockCode {
	unsigned native;             /* instructions with code of their own */
	size_t chain;                /* where an exit enters the code */
	uint64_t exit_va[JIT_EXITS]; /* where the exits go; 0 for none */
} BlockCode;

/*
 * The code of a block of count instructions at the PC of c, which b will
 * be, a function of the System V AMD64 ABI that takes the core: for each
 * instruction, the code of its own that jit_insn.c gives, else
 * block_step(core, insn) and a return when it gives 0; then the exits,
 * if the block has any, or the indirect exit of a branch to a register. RBX
 * holds the core and R12 block_step(), callee-saved (ABI 3.2.1); three pushes
 * after the return address leave RSP at a multiple of 16 for the calls (3.2.2).
 * Every block has that start, so that the code of one goes on in the frame of
 * another: an exit enters after it, at the chain, which returns at once when
 * the turn has no room for the block (Cpu.executed + count > jit_limit). A call
 * jumps over that check, which the dispatcher made.
 */
static void emit_block(X64Emitter *e, const Arm64Cpu *c, JitBlock *b,
                       const uint32_t *insns, unsigned count, BlockCode *out)
{
	X64Label to_end[BLOCK_MAX + 1], unlinked[JIT_EXITS * UNLINKED_JUMPS];
	X64Label miss[INDIRECT_JUMPS];
	X64Label body, skip = 0;
	unsigned num_to_end = 0, num_unlinked = 0, pending = 0;
	bool pc_behind = false;
	/* Not at a branch: the block goes on to the next instruction. */
	bool falls = !ends_block(insns[count - 1]);
	/*
	 * The stack pointer, as current_sp() selects it. Only a branch sets
	 * pc_set or exits, and a branch ends the block.
	 */
	Arm64Jit j = {.e = e,
	              .el = c->el,
	              .sp_sel = c->sp_sel,
	              .sp = ARM64_JIT_OFF(sp_el) +
	                    8 * (int32_t)(c->sp_sel ? c->el : 0),
	              .pc = c->pc};

	*out = (BlockCode){0};
	x64_push(e, X64_RBX);
	x64_push(e, X64_R12);
	x64_push(e, X64_R13);
	x64_mov_rr(e, X64_64, X64_RBX, X64_RDI);
	x64_mov_ri(e, X64_R12, (uintptr_t)block_step);
	body = x64_jmp(e);
	out->chain = e->pos;
	x64_load(e, X64_64, X64_RAX, X64_RBX, ARM64_JIT_OFF(cpu.executed));
	x64_alu_ri(e, X64_ADD, X64_64, X64_RAX, (int32_t)count);
	x64_alu_rm(e, X64_CMP, X64_64, X64_RAX, X64_RBX, ARM64_JIT_OFF(jit_limit));
	to_end[num_to_end++] = x64_jcc(e, X64_A);
	x64_bind(e, body);
	for (unsigned i = 0; i < count; i++, j.pc += 4) {
		j.pending = pending;
		if (arm64_jit_insn(&j, insns[i])) {
			out->native++;
			pending++;
			pc_behind = !j.pc_set;
			continue;
		}
		sync(e, j.pc, &pc_behind, &pending);
		x64_mov_rr(e, X64_64, X64_RDI, X64_RBX);
		x64_mov_ri(e, X64_RSI, insns[i]);
		x64_call_r(e, X64_R12);
		if (i + 1 < count || falls) {
			x64_test_rr(e, X64_32, X64_RAX, X64_RAX);
			to_end[num_to_end++] = x64_jcc(e, X64_E);
		}
	}
	if (falls) {
		j.exit_va[0] = j.pc;
		j.num_exits = 1;
	}
	if (j.num_exits == 2)
		skip = x64_jcc(e, j.exit_skip);
	for (unsigned k = 0; k < j.num_exits; k++) {
		if (k == 1)
			x64_bind(e, skip);
		emit_exit(e, b, k, c->pc, c->el, j.exit_va[k], pending, unlinked,
		          &num_unlinked);
		out->exit_va[k] = j.exit_va[k];
	}
	if (j.num_exits != 0) {
		for (unsigned i = 0; i < num_unlinked; i++)
			x64_bind(e, unlinked[i]);
		x64_store(e, X64_64, X64_RBX, ARM64_JIT_OFF(jit_exit), X64_RCX);
	} else {
		sync(e, j.pc, &pc_behind, &pending);
		if (j.pc_set)
			emit_indirect(e, c->el, block_flags(c), miss);
	}
	size_t end = e->pos;

	for (unsigned i = 0; i < num_to_end; i++)
		x64_bind(e, to_end[i]);
	if (j.pc_set)
		for (unsigned i = 0; i < INDIRECT_JUMPS; i++)
			x64_bind(e, miss[i]);
	x64_pop(e, X64_R13);
	x64_pop(e, X64_R12);
	x64_pop(e, X64_RBX);
	x64_ret(e);
	for (unsigned i = 0; i < j.num_slow; i++)
		emit_slow(e, &j.slow[i], end);
}

/* Add the block of count instructions at the PC, at pa; NULL if full. */
static JitBlock *add_block(Arm64Cpu *c, JitCache *cache, const uint32_t *insns,
                           unsigned count, uint64_t pa)
{
	X64Emitter e;
	BlockCode code;
	JitBlock *b = jit_cache_begin(cache, &e);

	if (b == NULL)
		return NULL;
	emit_block(&e, c, b, insns, count, &code);
	b = jit_cache_add(cache, &e, pa, c->pc, block_flags(c), count, code.chain);
	if (b == NULL)
		return NULL;
	b->native = code.native;
	for (unsigned k = 0; k < JIT_EXITS; k++)
		b->exits[k].va = code.exit_va[k];
	return b;
}

/*
 * Translate the block at the PC, whose physical address is pa and whose
 * page is at page in host memory. When the cache is full, it is emptied
 * and the block translated again. Returns NULL when the block does not
 * fit even in an empty cache. The cache watches the page of a block that
 * it keeps, so no core may write to it through its write page cache.
 */
static JitBlock *translate(Arm64Cpu *c, JitCache *cache, const uint8_t *page,
                           uint64_t pa)
{
	unsigned offset = (unsigned)(c->pc & 0xfff);
	uint32_t insns[BLOCK_MAX];
	unsigned count = 0;
	JitBlock *b;

	do {
		insns[count] = load_le32(page + offset + 4 * count);
		count++;
	} while (count < BLOCK_MAX && offset + 4 * count < 0x1000 &&
	         !ends_block(insns[count - 1]));

	b = add_block(c, cache, insns, count, pa);
	if (b == NULL) {
		jit_cache_flush(cache);
		b = add_block(c, cache, insns, count, pa);
	}
	if (b != NULL)
		arm64_drop_write_page_all_pes(c, pa & ~(uint64_t)0xfff);
	return b;
}

/*
 * Empty the core's table of recent blocks when the cache was emptied
 * since: the blocks that a flush forgot keep their chain, into code that
 * later translations write over. A flush happens only between blocks,
 * in translate() or at the machine's reset between turns, so no code of
 * a block reads the table before the dispatcher has emptied it.
 */
static void table_check(Arm64Cpu *c, const JitCache *cache)
{
	if (c->jit_flushes != cache->flushes) {
		memset(c->jit_table, 0, sizeof(c->jit_table));
		c->jit_flushes = cache->flushes;
	}
}

/*
 * The block at the PC, translated now if it was not, or NULL when the
 * fetch page cache does not hold the PC's page. The core's table of
 * recent blocks, looked at first, keeps it in the entry of the PC for
 * the next lookup and for the indirect exits (emit_indirect()).
 */
static JitBlock *find_block(Arm64Cpu *c, JitCache *cache)
{
	const Arm64Page *page = arm64_page_find(c, ARM64_PAGE_FETCH, c->pc, c->el);
	JitBlock **entry = &c->jit_table[(c->pc >> 2) & (ARM64_JIT_TABLE - 1)];
	uint32_t flags = block_flags(c);
	uint64_t pa;
	JitBlock *b;

	if (page == NULL)
		return NULL;
	pa = page->pa | (c->pc & 0xfff);
	table_check(c, cache);
	b = *entry;
	if (b != NULL && b->pa == pa && b->va == c->pc && b->flags == flags &&
	    b->chain != NULL)
		return b;
	b = jit_cache_find(cache, pa, c->pc, flags);
	if (b == NULL) {
		b = translate(c, cache, page->host, pa);
		table_check(c, cache);
	}
	*entry = b;
	return b;
}

/*
 * Link exit, by which a block left without a link, to b, the block that
 * the dispatcher found next, when b is the exit's block: at the exit's
 * address, for the flags of the exit's own block, and, for an exit within
 * the page of its own block, in the same page. Whenever the exit runs
 * after that, b is the block that find_block() would give, if the exit's
 * code finds b still kept and, for an exit to another page, the page
 * mapped as b's: the exit's own block runs only while the fetch page
 * cache maps its page as when that block was found or entered, and
 * nothing that runs before an exit changes the Exception level,
 * PSTATE.SP or the fetch page cache. So an exit can be linked at any
 * time, also after the dispatcher stepped the interpreter, took an
 * interrupt, or emptied the cache (the exit's block, forgotten, does not
 * run again; a new block in its place starts with no links).
 */
static void link_exit(JitCache *cache, JitExit *exit, JitBlock *b)
{
	const JitBlock *from = exit->from;

	if (b->va != exit->va || b->flags != from->flags)
		return;
	if (((exit->va ^ from->va) >> 12) == 0 && ((b->pa ^ from->pa) >> 12) != 0)
		return;
	exit->link = b;
	cache->links++;
}

EXEC_MEM_CALLER uint64_t arm64_jit_run(Arm64Cpu *c, uint64_t max_insns)
{
	Cpu *base = &c->cpu;
	JitCache *cache = c->config.jit;

	c->jit_limit = max_insns;
	while (base->executed < max_insns && base->state == CPU_RUNNING &&
	       base->machine->stop == MACHINE_STOP_NONE) {
		JitBlock *b = NULL;

		/* What the interpreter's step() does first. */
		if (arm64_interrupt_requested(c) && arm64_take_pending_interrupt(c)) {
			base->executed++;
			continue;
		}
		/* step() raises the faults of a misaligned PC and of PSTATE.IL. */
		if ((c->pc & 3) == 0 && !c->il)
			b = find_block(c, cache);
		if (b != NULL && c->jit_exit != NULL) {
			link_exit(cache, c->jit_exit, b);
			c->jit_exit = NULL;
		}
		if (b != NULL && b->count <= max_insns - base->executed) {
			cache->calls++;
			c->jit_nzcv = arm64_jit_image(c->nzcv);
			b->code(c);
			c->nzcv = arm64_jit_nzcv(c->jit_nzcv);
			continue;
		}
		if (!arm64_step(c))
			break;
		base->executed++;
	}
	return base->executed;
}
