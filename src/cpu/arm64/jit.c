/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Huy Luong Duc */

/*
 * The JIT of the AArch64 model, phase 3a (docs/architecture.md, "The
 * JIT"): blocks of guest code and run() of a core that has a JIT cache.
 * The interpreter stays the specification: a core executes the same
 * instructions in the same virtual time with the JIT as without it.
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
 * Virtual time stays exact:
 *  - a block runs only when the turn has room for all its instructions,
 *    else the interpreter steps them one by one;
 *  - each instruction counts in Cpu.executed as it ends, as in the
 *    interpreter's loop, so machine_now() is the same inside a block
 *    wherever something can read it: code of its own, which cannot,
 *    counts in a sum before the next call of the interpreter;
 *  - the interpreter looks for an interrupt to take before each
 *    instruction, the JIT before each block. Whether an interrupt is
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
	Arm64StepEnd end = arm64_step_insn(c, insn);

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
 * The code of a block of count instructions at the PC of c, a function of
 * the System V AMD64 ABI that takes the core: for each instruction, the
 * code of its own that jit_insn.c gives, else block_step(core, insn) and
 * a return when it gives 0. RBX holds the core and R12 block_step(),
 * callee-saved (ABI 3.2.1); three pushes after the return address leave
 * RSP at a multiple of 16 for the calls (3.2.2). Returns how many
 * instructions have code of their own.
 */
static unsigned emit_block(X64Emitter *e, const Arm64Cpu *c,
                           const uint32_t *insns, unsigned count)
{
	X64Label exits[BLOCK_MAX];
	unsigned num_exits = 0, native = 0, pending = 0;
	bool pc_behind = false;
	/*
	 * The stack pointer, as current_sp() selects it. Only a branch sets
	 * pc_set, and a branch ends the block.
	 */
	Arm64Jit j = {.e = e,
	              .el = c->el,
	              .sp = ARM64_JIT_OFF(sp_el) +
	                    8 * (int32_t)(c->sp_sel ? c->el : 0),
	              .pc = c->pc};

	x64_push(e, X64_RBX);
	x64_push(e, X64_R12);
	x64_push(e, X64_R13);
	x64_mov_rr(e, X64_64, X64_RBX, X64_RDI);
	x64_mov_ri(e, X64_R12, (uintptr_t)block_step);
	for (unsigned i = 0; i < count; i++, j.pc += 4) {
		j.pending = pending;
		if (arm64_jit_insn(&j, insns[i])) {
			native++;
			pending++;
			pc_behind = !j.pc_set;
			continue;
		}
		sync(e, j.pc, &pc_behind, &pending);
		x64_mov_rr(e, X64_64, X64_RDI, X64_RBX);
		x64_mov_ri(e, X64_RSI, insns[i]);
		x64_call_r(e, X64_R12);
		if (i + 1 < count) {
			x64_test_rr(e, X64_32, X64_RAX, X64_RAX);
			exits[num_exits++] = x64_jcc(e, X64_E);
		}
	}
	sync(e, j.pc, &pc_behind, &pending);
	size_t exit = e->pos;

	for (unsigned i = 0; i < num_exits; i++)
		x64_bind(e, exits[i]);
	x64_pop(e, X64_R13);
	x64_pop(e, X64_R12);
	x64_pop(e, X64_RBX);
	x64_ret(e);
	for (unsigned i = 0; i < j.num_slow; i++)
		emit_slow(e, &j.slow[i], exit);
	return native;
}

/* Add the block of count instructions at the PC, at pa; NULL if full. */
static const JitBlock *add_block(Arm64Cpu *c, JitCache *cache,
                                 const uint32_t *insns, unsigned count,
                                 uint64_t pa)
{
	X64Emitter e;
	unsigned native;
	JitBlock *b;

	jit_cache_begin(cache, &e);
	native = emit_block(&e, c, insns, count);
	b = jit_cache_add(cache, &e, pa, c->pc, block_flags(c), count);
	if (b != NULL)
		b->native = native;
	return b;
}

/*
 * Translate the block at the PC, whose physical address is pa and whose
 * page is at page in host memory. When the cache is full, it is emptied
 * and the block translated again. Returns NULL when the block does not
 * fit even in an empty cache. The cache watches the page of a block that
 * it keeps, so no core may write to it through its write page cache.
 */
static const JitBlock *translate(Arm64Cpu *c, JitCache *cache,
                                 const uint8_t *page, uint64_t pa)
{
	unsigned offset = (unsigned)(c->pc & 0xfff);
	uint32_t insns[BLOCK_MAX];
	unsigned count = 0;
	const JitBlock *b;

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
 * The block at the PC, translated now if it was not, or NULL when the
 * fetch page cache does not hold the PC's page.
 */
static const JitBlock *find_block(Arm64Cpu *c, JitCache *cache)
{
	const Arm64Page *page = arm64_page_find(c, ARM64_PAGE_FETCH, c->pc, c->el);
	uint64_t pa;
	const JitBlock *b;

	if (page == NULL)
		return NULL;
	pa = page->pa | (c->pc & 0xfff);
	b = jit_cache_find(cache, pa, c->pc, block_flags(c));
	return b != NULL ? b : translate(c, cache, page->host, pa);
}

EXEC_MEM_CALLER uint64_t arm64_jit_run(Arm64Cpu *c, uint64_t max_insns)
{
	Cpu *base = &c->cpu;
	JitCache *cache = c->config.jit;

	while (base->executed < max_insns && base->state == CPU_RUNNING &&
	       base->machine->stop == MACHINE_STOP_NONE) {
		const JitBlock *b = NULL;

		/* What the interpreter's step() does first. */
		if (arm64_interrupt_requested(c) && arm64_take_pending_interrupt(c)) {
			base->executed++;
			continue;
		}
		/* step() raises the faults of a misaligned PC and of PSTATE.IL. */
		if ((c->pc & 3) == 0 && !c->il)
			b = find_block(c, cache);
		if (b != NULL && b->count <= max_insns - base->executed) {
			b->code(c);
			continue;
		}
		if (!arm64_step(c))
			break;
		base->executed++;
	}
	return base->executed;
}
