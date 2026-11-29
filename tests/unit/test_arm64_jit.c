/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Huy Luong Duc */

/*
 * The JIT of the AArch64 model (src/cpu/arm64/jit.c) against the
 * interpreter, its specification. Each test runs one program on two
 * machines, the second with a JIT cache, in turns of many sizes or in
 * one long turn, and after each turn compares what the guest and the
 * machine can see: registers, PSTATE, the exception registers of EL3,
 * the instructions executed, the virtual time, why the machine stopped.
 * Then it checks the blocks that the JIT made.
 *
 * A probe device at PROBE reads as the virtual time (offset 0), drives
 * the IRQ input of core 0 (4), turns core 0 off as a power controller
 * would (12) and stops the machine (16). The vectors at VECTORS count
 * synchronous exceptions in X8 and return after the instruction (or,
 * for a misaligned PC, to the instruction after the aligned one) with
 * PSTATE.IL clear; an
 * IRQ copies X5 into X6, lowers the IRQ input and counts in X11.
 *
 * The programs were assembled with GNU as (aarch64-linux-gnu-as).
 */

#include "core/machine.h"
#include "cpu/arm64/cpu.h"
#include "cpu/jit/cache.h"
#include "test.h"
#include "util/macros.h"

#include <string.h>
#include <unistd.h>

#if defined(__linux__) && defined(__x86_64__)

#define CODE 0x80000
#define VECTORS 0x90000
#define TABLES 0xa0000
#define PROBE 0x10000000
#define MAX_CORES 2

/* Instructions in all the turns of a run: a mutant may loop. */
#define RUN_LIMIT 20000

#define EC(esr) ((uint32_t)((esr) >> 26))
#define EC_ILLEGAL_STATE 0x0e
#define EC_PC_ALIGNMENT 0x22

typedef struct Side {
	Machine *m;
	Arm64Cpu *c[MAX_CORES];
	JitCache *jit; /* NULL on the interpreter's side */
} Side;

typedef struct Pair {
	Side interp, jit;
	unsigned cores;
} Pair;

static uint64_t probe_read(void *ctx, uint64_t offset, unsigned size)
{
	Side *s = ctx;

	(void)size;
	return offset == 0 ? machine_now(s->m) : 0;
}

static void probe_write(void *ctx, uint64_t offset, uint64_t value,
                        unsigned size)
{
	Side *s = ctx;

	(void)size;
	if (offset == 4)
		irq_set(arm64_cpu_input(s->c[0], ARM64_INPUT_IRQ), value & 1);
	else if (offset == 12)
		s->c[0]->cpu.state = CPU_OFF;
	else if (offset == 16)
		machine_stop(s->m, MACHINE_STOP_SHUTDOWN, "the probe stops it");
}

static const BusMmioOps probe_ops = {.read = probe_read, .write = probe_write};

/* At VECTORS + 0x200: a synchronous exception from EL3. */
static const uint32_t sync_handler[] = {
	0x91000508, /* add x8, x8, #1 */
	0xd53e4027, /* mrs x7, elr_el3 */
	0x927ef4e7, /* and x7, x7, #~3 */
	0x910010e7, /* add x7, x7, #4 */
	0xd51e4027, /* msr elr_el3, x7 */
	0xd53e4007, /* mrs x7, spsr_el3 */
	0x926bf8e7, /* and x7, x7, #~(1 << 20): PSTATE.IL clear */
	0xd51e4007, /* msr spsr_el3, x7 */
	0xd69f03e0, /* eret */
};

/* At VECTORS + 0x280: an IRQ at EL3. */
static const uint32_t irq_handler[] = {
	0xaa0503e6, /* mov x6, x5 */
	0xb900053f, /* str wzr, [x9, #4] */
	0x9100056b, /* add x11, x11, #1 */
	0xd69f03e0, /* eret */
};

#define ADD_X5 0x910004a5   /* add x5, x5, #1 */
#define ADD_X0 0x91000400   /* add x0, x0, #1 */
#define WFI 0xd503207f      /* wfi */
#define X9_PROBE 0xd2a20009 /* movz x9, #0x1000, lsl #16 */

static void put(Side *s, uint64_t pa, const uint32_t *words, size_t n)
{
	for (size_t i = 0; i < n; i++)
		CHECK_EQ(bus_write(s->m->bus, pa + 4 * i, 4, words[i]), BUS_OK);
}

/*
 * A machine with cores; with a JIT cache of code_size bytes of code and
 * max_blocks blocks when max_blocks is not 0.
 */
static void side_init(Side *s, unsigned cores, size_t code_size,
                      size_t max_blocks)
{
	Arm64Config config = {.reset_pc = CODE, .highest_el = 3};

	s->m = machine_create();
	CHECK_EQ(bus_map_ram(s->m->bus, "ram", 0, 0x100000), BUS_OK);
	CHECK_EQ(bus_map_mmio(s->m->bus, "probe", PROBE, 0x1000, &probe_ops, s),
	         BUS_OK);
	s->jit = NULL;
	if (max_blocks != 0) {
		s->jit = jit_cache_create(s->m->bus, code_size, max_blocks);
		CHECK(s->jit != NULL);
	}
	config.jit = s->jit;
	for (unsigned i = 0; i < cores; i++) {
		Cpu *cpu;

		config.mpidr = i;
		cpu = arm64_cpu_create(&config);
		CHECK(machine_add_cpu(s->m, cpu));
		s->c[i] = arm64_cpu_of(cpu);
		s->c[i]->sys.vbar[3] = VECTORS;
		s->c[i]->sys.scr_el3 |= ARM64_SCR_IRQ | ARM64_SCR_RW;
	}
	put(s, VECTORS + 0x200, sync_handler, ARRAY_SIZE(sync_handler));
	put(s, VECTORS + 0x280, irq_handler, ARRAY_SIZE(irq_handler));
}

/* Two machines with the program code at CODE; the JIT's cache has
 * code_size bytes of code and max_blocks blocks. */
static void pair_init(Pair *p, unsigned cores, const uint32_t *code, size_t n,
                      size_t code_size, size_t max_blocks)
{
	p->cores = cores;
	side_init(&p->interp, cores, 0, 0);
	side_init(&p->jit, cores, code_size, max_blocks);
	put(&p->interp, CODE, code, n);
	put(&p->jit, CODE, code, n);
}

#define PAIR_INIT(p, cores, code)                                              \
	pair_init(p, cores, code, ARRAY_SIZE(code), 1 << 20, 1024)

static void pair_free(Pair *p)
{
	jit_cache_destroy(p->jit.jit); /* before its bus */
	machine_destroy(p->interp.m);
	machine_destroy(p->jit.m);
}

/* Do the same to both sides. */
#define BOTH(p, s, stmt)                                                       \
	do {                                                                       \
		Side *s = &(p)->interp;                                                \
		stmt;                                                                  \
		s = &(p)->jit;                                                         \
		stmt;                                                                  \
	} while (0)

static bool same_core(const Arm64Cpu *a, const Arm64Cpu *b)
{
	return a->pc == b->pc && a->el == b->el && a->nzcv == b->nzcv &&
	       a->daif == b->daif && a->sp_sel == b->sp_sel && a->il == b->il &&
	       a->cpu.state == b->cpu.state && a->cpu.executed == b->cpu.executed &&
	       a->asserted == b->asserted &&
	       memcmp(a->x, b->x, sizeof(a->x)) == 0 &&
	       memcmp(a->sp_el, b->sp_el, sizeof(a->sp_el)) == 0 &&
	       a->sys.elr[3] == b->sys.elr[3] && a->sys.esr[3] == b->sys.esr[3] &&
	       a->sys.spsr[3] == b->sys.spsr[3] && a->sys.far[3] == b->sys.far[3];
}

/* Whether both sides look the same. */
static bool alike(const Pair *p)
{
	const Machine *a = p->interp.m, *b = p->jit.m;
	bool cores = true;

	for (unsigned i = 0; i < p->cores; i++)
		cores = cores && same_core(p->interp.c[i], p->jit.c[i]);
	return cores && a->insns == b->insns && machine_now(a) == machine_now(b) &&
	       a->stop == b->stop && strcmp(a->stop_message, b->stop_message) == 0;
}

/* Whether both sides look the same; prints what differs once. */
static bool same(const Pair *p, int line)
{
	const Machine *a = p->interp.m, *b = p->jit.m;

	if (alike(p))
		return true;
	fprintf(stderr,
	        "line %d: the JIT differs: pc 0x%" PRIx64 " / 0x%" PRIx64
	        ", instructions %" PRIu64 " / %" PRIu64 ", x5 %" PRIu64
	        " / %" PRIu64 ", stop \"%s\" / \"%s\"\n",
	        line, p->interp.c[0]->pc, p->jit.c[0]->pc, a->insns, b->insns,
	        p->interp.c[0]->x[5], p->jit.c[0]->x[5], a->stop_message,
	        b->stop_message);
	test_failures++;
	return false;
}

/* Turns of many sizes, around the length of the blocks. */
static const uint64_t small_turns[] = {1, 2, 3, 4, 5, 7, 11, 64, 65};
static const uint64_t long_turn[] = {RUN_LIMIT};

/*
 * Run both sides in the turns given, over and over, until they stop
 * other than at the limit of a turn; compare them after each turn.
 * Returns why they stopped, MACHINE_STOP_LIMIT when they differ or
 * do not stop.
 */
static MachineStop run_turns(Pair *p, const uint64_t *turns, size_t n, int line)
{
	uint64_t total = 0;

	for (size_t i = 0; total < RUN_LIMIT; i++) {
		MachineStop a = machine_run(p->interp.m, turns[i % n]);
		MachineStop b = machine_run(p->jit.m, turns[i % n]);

		total += turns[i % n];
		if (a != b || !same(p, line))
			return MACHINE_STOP_LIMIT;
		if (a != MACHINE_STOP_LIMIT)
			return a;
	}
	fprintf(stderr, "line %d: no stop after %d instructions\n", line,
	        RUN_LIMIT);
	test_failures++;
	return MACHINE_STOP_LIMIT;
}

#define RUN_SMALL(p)                                                           \
	run_turns(p, small_turns, ARRAY_SIZE(small_turns), __LINE__)
#define RUN_LONG(p) run_turns(p, long_turn, 1, __LINE__)

/* The block at va (= pa) that the JIT made at EL3, NULL if none. */
static const JitBlock *block(const Pair *p, uint64_t va)
{
	return jit_cache_find(p->jit.jit, va, va, ARM64_JIT_FLAGS(3, 1));
}

/*
 * A loop: blocks end at branches and at system instructions, and the
 * first instruction of a page is the interpreter's, whose fetch fills
 * the page cache.
 */
static const uint32_t loop[] = {
	0xd2800000, /* mov x0, #0 */
	0xd2800c81, /* mov x1, #100 */
	0x91000c00, /* 1: add x0, x0, #3 */
	0xd1000421, /* sub x1, x1, #1 */
	0xb5ffffc1, /* cbnz x1, 1b */
	WFI,        /* wfi */
};

static void test_loop(void)
{
	Pair p;

	for (int run = 0; run < 2; run++) {
		PAIR_INIT(&p, 1, loop);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[0], 300);
		CHECK_EQ(p.jit.m->insns, 303);
		if (run == 1) {
			CHECK_EQ(p.jit.jit->translations, 3);
			CHECK(block(&p, CODE) == NULL);
			CHECK(block(&p, CODE + 4) && block(&p, CODE + 4)->count == 4);
			CHECK(block(&p, CODE + 8) && block(&p, CODE + 8)->count == 3);
			CHECK(block(&p, CODE + 20) && block(&p, CODE + 20)->count == 1);
		}
		pair_free(&p);
	}
}

/*
 * Virtual time inside a block counts each instruction as it ends. (A
 * turn that ends at the limit takes the time of a whole slice: only the
 * long run gives the distances.)
 */
static const uint32_t timing[] = {
	X9_PROBE,   /* movz x9, #0x1000, lsl #16 */
	0xf9400120, /* ldr x0, [x9] */
	ADD_X5,     /* add x5, x5, #1 */
	0xf9400121, /* ldr x1, [x9] */
	0xf9400122, /* ldr x2, [x9] */
	ADD_X5,     /* add x5, x5, #1 */
	0xf9400123, /* ldr x3, [x9] */
	WFI,        /* wfi */
};

static void test_time(void)
{
	Pair p;

	for (int run = 0; run < 2; run++) {
		PAIR_INIT(&p, 1, timing);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		if (run == 1) {
			CHECK_EQ(p.jit.c[0]->x[1] - p.jit.c[0]->x[0], 2);
			CHECK_EQ(p.jit.c[0]->x[2] - p.jit.c[0]->x[1], 1);
			CHECK_EQ(p.jit.c[0]->x[3] - p.jit.c[0]->x[2], 2);
		}
		pair_free(&p);
	}
}

/*
 * An IRQ that an MMIO write raises in the middle of a block is taken
 * after that instruction; one raised while masked, after the MSR that
 * unmasks it.
 */
static const uint32_t irq_unmasked[] = {
	X9_PROBE,   /* movz x9, #0x1000, lsl #16 */
	0x52800021, /* mov w1, #1 */
	0xd50342ff, /* msr daifclr, #2 */
	ADD_X5,     /* add x5, x5, #1 */
	0xb9000521, /* str w1, [x9, #4] */
	ADD_X5,     /* add x5, x5, #1 */
	ADD_X5,     /* add x5, x5, #1 */
	ADD_X5,     /* add x5, x5, #1 */
	WFI,        /* wfi */
};

static const uint32_t irq_masked[] = {
	X9_PROBE,   /* movz x9, #0x1000, lsl #16 */
	0x52800021, /* mov w1, #1 */
	0xb9000521, /* str w1, [x9, #4] */
	ADD_X5,     /* add x5, x5, #1 */
	ADD_X5,     /* add x5, x5, #1 */
	0xd50342ff, /* msr daifclr, #2 */
	ADD_X5,     /* add x5, x5, #1 */
	WFI,        /* wfi */
};

static void test_irq(void)
{
	Pair p;

	for (int run = 0; run < 4; run++) {
		if (run < 2)
			PAIR_INIT(&p, 1, irq_unmasked);
		else
			PAIR_INIT(&p, 1, irq_masked);
		CHECK_EQ(run & 1 ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[6], run < 2 ? 1 : 2);
		CHECK_EQ(p.jit.c[0]->x[11], 1);
		CHECK_EQ(p.jit.c[0]->x[5], run < 2 ? 4 : 3);
		pair_free(&p);
	}
}

/* An exception in the middle of a block ends it. */
static const uint32_t undefined[] = {
	ADD_X5,     /* add x5, x5, #1 */
	0x00000000, /* udf #0 */
	ADD_X5,     /* add x5, x5, #1 */
	ADD_X5,     /* add x5, x5, #1 */
	WFI,        /* wfi */
};

static void test_exception(void)
{
	Pair p;

	for (int run = 0; run < 2; run++) {
		PAIR_INIT(&p, 1, undefined);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[8], 1);
		CHECK_EQ(p.jit.c[0]->x[5], 3);
		pair_free(&p);
	}
}

/*
 * What stops a block in the middle: an access to nothing, which stops
 * the machine; a device that turns the core off; one that stops the
 * machine.
 */
static const uint32_t missing[] = {
	0xd2a4000a, /* movz x10, #0x2000, lsl #16 */
	ADD_X5,     /* add x5, x5, #1 */
	0xf9400140, /* ldr x0, [x10] */
	ADD_X5,     /* add x5, x5, #1 */
	WFI,        /* wfi */
};

static const uint32_t core_off[] = {
	X9_PROBE,   /* movz x9, #0x1000, lsl #16 */
	ADD_X5,     /* add x5, x5, #1 */
	0xb9000d3f, /* str wzr, [x9, #12] */
	ADD_X5,     /* add x5, x5, #1 */
	WFI,        /* wfi */
};

static const uint32_t probe_stop[] = {
	X9_PROBE,   /* movz x9, #0x1000, lsl #16 */
	ADD_X5,     /* add x5, x5, #1 */
	0xb900113f, /* str wzr, [x9, #16] */
	ADD_X5,     /* add x5, x5, #1 */
	WFI,        /* wfi */
};

static void test_stop(void)
{
	Pair p;

	for (int run = 0; run < 2; run++) {
		PAIR_INIT(&p, 1, missing);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_ERROR);
		CHECK(strstr(p.jit.m->stop_message, "0x0000000020000000") != NULL);
		CHECK_EQ(p.jit.c[0]->x[5], 1);
		pair_free(&p);

		PAIR_INIT(&p, 1, core_off);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->cpu.state, CPU_OFF);
		CHECK_EQ(p.jit.c[0]->x[5], 1);
		pair_free(&p);

		PAIR_INIT(&p, 1, probe_stop);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_SHUTDOWN);
		CHECK_EQ(p.jit.c[0]->x[5], 1);
		pair_free(&p);
	}
}

/*
 * The faults of a misaligned PC and of PSTATE.IL come before a block:
 * a branch to 0x80012, then (MOVK_X3_11) to 0x80011.
 */
#define MOVK_X3_11 0xf2800223 /* movk x3, #0x11 */

static uint32_t misaligned[] = {
	0xd2a00103, /* movz x3, #0x8, lsl #16 */
	0xf2800243, /* movk x3, #0x12 */
	0xd61f0060, /* br x3 */
	0x910190a5, /* add x5, x5, #100 */
	0x910190a5, /* add x5, x5, #100 */
	ADD_X5,     /* add x5, x5, #1 */
	WFI,        /* wfi */
};

static const uint32_t two_adds[] = {ADD_X0, ADD_X0, WFI};

static void test_pc_faults(void)
{
	Pair p;

	for (int run = 0; run < 2; run++) {
		for (int target = 0; target < 2; target++) {
			uint32_t code[ARRAY_SIZE(misaligned)];

			memcpy(code, misaligned, sizeof(code));
			if (target == 1)
				code[1] = MOVK_X3_11;
			PAIR_INIT(&p, 1, code);
			CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
			CHECK_EQ(p.jit.c[0]->x[8], 1);
			CHECK_EQ(p.jit.c[0]->x[5], 1);
			CHECK_EQ(p.jit.c[0]->sys.far[3], target ? 0x80011 : 0x80012);
			CHECK_EQ(EC(p.jit.c[0]->sys.esr[3]), EC_PC_ALIGNMENT);
			pair_free(&p);
		}

		PAIR_INIT(&p, 1, two_adds);
		BOTH(&p, s, s->c[0]->il = true);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[8], 1);
		CHECK_EQ(p.jit.c[0]->x[0], 1); /* the first ADD did not run */
		CHECK_EQ(EC(p.jit.c[0]->sys.esr[3]), EC_ILLEGAL_STATE);
		pair_free(&p);
	}
}

/*
 * Blocks of at most 64 instructions, which run only when the turn has
 * room for all of them, and which end at the end of a page.
 */
static void test_length(void)
{
	uint32_t adds[101];
	Pair p;

	for (unsigned i = 0; i < 100; i++)
		adds[i] = ADD_X0;
	adds[100] = WFI;
	for (int run = 0; run < 3; run++) {
		static const uint64_t fifty[] = {50};

		PAIR_INIT(&p, 1, adds);
		if (run == 2)
			CHECK_EQ(run_turns(&p, fifty, 1, __LINE__), MACHINE_STOP_IDLE);
		else
			CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[0], 100);
		if (run == 1) {
			CHECK_EQ(p.jit.jit->translations, 2);
			CHECK(block(&p, CODE + 4) && block(&p, CODE + 4)->count == 64);
			CHECK(block(&p, CODE + 260) && block(&p, CODE + 260)->count == 36);
		}
		pair_free(&p);
	}

	/*
	 * From 0x80fdc, 11 ADDs and a WFI: the interpreter's first, a block
	 * of eight to the end of the page, the interpreter's first of the
	 * next page, a block of two.
	 */
	for (int run = 0; run < 2; run++) {
		PAIR_INIT(&p, 1, adds);
		BOTH(&p, s, put(s, 0x80fdc, &adds[89], 12));
		BOTH(&p, s, s->c[0]->pc = 0x80fdc);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[0], 11);
		if (run == 1) {
			CHECK_EQ(p.jit.jit->translations, 2);
			CHECK(block(&p, 0x80fe0) && block(&p, 0x80fe0)->count == 8);
			CHECK(block(&p, 0x81004) && block(&p, 0x81004)->count == 2);
		}
		pair_free(&p);
	}
}

/* Run both sides again from va at el, after a WFI. */
static void again(Pair *p, uint64_t va, unsigned el)
{
	BOTH(p, s, s->c[0]->pc = va);
	BOTH(p, s, s->c[0]->el = el);
	BOTH(p, s, s->c[0]->cpu.state = CPU_RUNNING);
}

/* A block is kept for its Exception level and its virtual address. */
static void test_key(void)
{
	Pair p;

	PAIR_INIT(&p, 1, two_adds);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	again(&p, CODE, 1);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	CHECK_EQ(p.jit.c[0]->x[0], 4);
	CHECK_EQ(p.jit.jit->translations, 2);
	CHECK(jit_cache_find(p.jit.jit, CODE + 4, CODE + 4,
	                     ARM64_JIT_FLAGS(3, 1)) != NULL);
	CHECK(jit_cache_find(p.jit.jit, CODE + 4, CODE + 4,
	                     ARM64_JIT_FLAGS(1, 1)) != NULL);
	pair_free(&p);

	/*
	 * Stage 1 translation at EL3 maps the first two GB to the first: the
	 * code at VA 0x80000 and at 0x40080000. TCR_EL3 0x20019: 39-bit VAs
	 * from level 1, 4KB granule; a level 1 block of Normal memory
	 * (MAIR_EL3 attribute 0 is 0xff) with AF.
	 */
	PAIR_INIT(&p, 1, two_adds);
	BOTH(&p, s, {
		CHECK_EQ(bus_write(s->m->bus, TABLES, 8, 0x401), BUS_OK);
		CHECK_EQ(bus_write(s->m->bus, TABLES + 8, 8, 0x401), BUS_OK);
		s->c[0]->sys.tcr[3] = 0x20019;
		s->c[0]->sys.ttbr0[3] = TABLES;
		s->c[0]->sys.mair[3] = 0xff;
		s->c[0]->sys.sctlr[3] |= ARM64_SCTLR_M;
	});
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	again(&p, 0x40000000 + CODE, 3);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	CHECK_EQ(p.jit.c[0]->x[0], 4);
	CHECK_EQ(p.jit.jit->translations, 2);
	CHECK(jit_cache_find(p.jit.jit, CODE + 4, CODE + 4,
	                     ARM64_JIT_FLAGS(3, 1)) != NULL);
	CHECK(jit_cache_find(p.jit.jit, CODE + 4, 0x40000000 + CODE + 4,
	                     ARM64_JIT_FLAGS(3, 1)) != NULL);
	pair_free(&p);
}

/* The cores of a machine share the cache. */
static void test_cores(void)
{
	Pair p;

	for (int run = 0; run < 2; run++) {
		PAIR_INIT(&p, 2, loop);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[0], 300);
		CHECK_EQ(p.jit.c[1]->x[0], 300);
		if (run == 1)
			CHECK_EQ(p.jit.jit->translations, 3);
		pair_free(&p);
	}
}

/* A full cache is emptied, and translation starts again. */
static void test_full(void)
{
	Pair p;

	for (int run = 0; run < 2; run++) {
		pair_init(&p, 1, loop, ARRAY_SIZE(loop), 4096, 2);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[0], 300);
		if (run == 1) {
			CHECK_EQ(p.jit.jit->flushes, 1);
			CHECK_EQ(p.jit.jit->translations, 3);
			CHECK_EQ(p.jit.jit->num_blocks, 1);
			CHECK(block(&p, CODE + 20) != NULL);
		}
		pair_free(&p);
	}
}

/*
 * Code that writes the instruction after the next one, in its own block
 * (x2 = CODE + 12, w3 the new instruction): the block stops after an
 * instruction that dropped blocks, so the next instruction is the new
 * one, as in the interpreter. The first write, of the interpreter before
 * the page has blocks, is to x4: in another page, or in the code's page,
 * which it puts in the write page cache: the translation of the block
 * must drop it from there, or the block's write would not be seen.
 */
#define ADD_X5_10 0x910028a5 /* add x5, x5, #10 */
#define NOP 0xd503201f       /* nop */

static const uint32_t patch_own[] = {
	0xb9000083, /* str w3, [x4] */
	0xb9000043, /* str w3, [x2] */
	ADD_X5,     /* add x5, x5, #1 */
	ADD_X5,     /* add x5, x5, #1: becomes add x5, x5, #10 */
	WFI,        /* wfi */
};

static void test_patch_own(void)
{
	Pair p;

	for (int run = 0; run < 4; run++) {
		PAIR_INIT(&p, 1, patch_own);
		BOTH(&p, s, {
			s->c[0]->x[2] = CODE + 12;
			s->c[0]->x[3] = ADD_X5_10;
			s->c[0]->x[4] = run & 2 ? CODE + 0x800 : CODE + 0x1000;
		});
		CHECK_EQ(run & 1 ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[5], 11);
		if (run & 1) {
			CHECK_EQ(p.jit.jit->dropped, 1);
			CHECK_EQ(p.jit.jit->translations, 2);
			CHECK(block(&p, CODE + 4) == NULL);
			CHECK(block(&p, CODE + 8) && block(&p, CODE + 8)->count == 3);
		}
		pair_free(&p);
	}
}

/* Run core of both sides from va. */
static void resume(Pair *p, unsigned core, uint64_t va)
{
	BOTH(p, s, s->c[core]->pc = va);
	BOTH(p, s, s->c[core]->cpu.state = CPU_RUNNING);
}

/*
 * Another core's write page cache. Core 1 writes to the page of core 0's
 * code twice: the first write drops the page's blocks, so the second
 * puts the page in core 1's write page cache. When core 0 translates a
 * block of the page again, the page must leave that cache too, or core
 * 1's write of a new instruction would not be seen. Core 0's code is at
 * CODE3, whose page is not the first entry of a page cache.
 */
#define CODE2 (CODE + 0x4000)
#define CODE3 (CODE + 0x1000)

static const uint32_t core0_code[] = {
	NOP,    /* nop */
	ADD_X5, /* add x5, x5, #1: core 1 makes it add x5, x5, #10 */
	WFI,    /* wfi */
};

static const uint32_t core1_code[] = {
	WFI,        /* wfi */
	0xb9000043, /* str w3, [x2] */
	0xb9000043, /* str w3, [x2] */
	WFI,        /* wfi */
	0xb90000c4, /* str w4, [x6] */
	WFI,        /* wfi */
};

static void test_patch_other_core(void)
{
	Pair p;

	PAIR_INIT(&p, 2, core0_code);
	BOTH(&p, s, {
		put(s, CODE3, core0_code, ARRAY_SIZE(core0_code));
		put(s, CODE2, core1_code, ARRAY_SIZE(core1_code));
		s->c[0]->pc = CODE3;
		s->c[1]->pc = CODE2;
		s->c[1]->x[2] = CODE3 + 0x800;
		s->c[1]->x[4] = ADD_X5_10;
		s->c[1]->x[6] = CODE3 + 4;
	});
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	CHECK_EQ(p.jit.c[0]->x[5], 1);
	resume(&p, 1, CODE2 + 4);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	CHECK_EQ(p.jit.jit->dropped, 1);
	resume(&p, 0, CODE3);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	CHECK_EQ(p.jit.c[0]->x[5], 2);
	resume(&p, 1, CODE2 + 16);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	CHECK(p.jit.jit->dropped > 1); /* the blocks that core 0 made again */
	resume(&p, 0, CODE3);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	CHECK_EQ(p.jit.c[0]->x[5], 12);
	pair_free(&p);
}

/* A device's write to the code (bus_write_block()) drops blocks too. */
static void test_device_write(void)
{
	static const uint8_t add_x0_5[] = {0x00, 0x14, 0x00, 0x91};
	Pair p;

	PAIR_INIT(&p, 1, two_adds);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	BOTH(&p, s,
	     CHECK_EQ(bus_write_block(s->m->bus, CODE + 4, add_x0_5, 4), BUS_OK));
	again(&p, CODE, 3);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	CHECK_EQ(p.jit.c[0]->x[0], 8);
	CHECK_EQ(p.jit.jit->dropped, 1);
	CHECK_EQ(p.jit.jit->translations, 2);
	pair_free(&p);
}

/*
 * The differential test of the instructions that have code of their own
 * (src/cpu/arm64/jit_insn.c): encodings of each class, random but for
 * the bits that select the class, each one run from many random states
 * on both sides. An instruction of the data processing classes is at
 * CODE with B_SELF after it, a block of two that a turn of two runs; a
 * branch is a block alone, run in a turn of one, so the target is never
 * fetched. The states are at each Exception level and PSTATE.SP, with
 * TCR_ELx.TBI set or clear (it decides the target of a branch), and
 * hold values where carries, overflows and signs change.
 */

#define B_SELF 0x14000000      /* b . */
#define LDR_W9_SELF 0x18000009 /* ldr w9, . */
#define X10_PROBE 0xd2a2000a   /* movz x10, #0x1000, lsl #16 */
#define LDR_X11_X10 0xf940014b /* ldr x11, [x10] */
#define UDF 0x00000000         /* udf #0 */
#define X12_CODE 0xd2a0010c    /* movz x12, #0x8, lsl #16: CODE */
#define X12_TAG 0xf2ffe00c     /* movk x12, #0xff00, lsl #48 */
#define BR_X12 0xd61f0180      /* br x12 */
#define BLR_X12 0xd63f0180     /* blr x12 */

/* The last word of CODE's page, B_SELF, run to fill the page cache. */
#define WARM (CODE + 0xffc)

/* Differences reported at most, so that a wrong translation cannot
 * flood the output; the rest only count as failures. */
#define MAX_REPORTS 10

static unsigned reports;

/* xorshift64 (Marsaglia, 2003) from a fixed seed: a failure repeats. */
static uint64_t rng = 0x9e3779b97f4a7c15;

static uint64_t rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return rng;
}

static const uint64_t edges[] = {
	0,          1,
	2,          0x7f,
	0x80,       0xff,
	0x7fffffff, 0x80000000,
	0xffffffff, 0x100000000,
	0xfffffffe, 0xffffffff80000000,
	INT64_MAX,  (uint64_t)INT64_MIN,
	UINT64_MAX, UINT64_MAX - 1,
};

/* An edge half of the time, else random 32 or 64 bits. */
static uint64_t value(void)
{
	uint64_t r = rnd();

	if (r & 1)
		return edges[(r >> 8) % ARRAY_SIZE(edges)];
	return r & 2 ? rnd() : rnd() >> 32;
}

/* TBI of TCR_EL1 (TBI0 and TBI1), TCR_EL2 and TCR_EL3: bits 37, 38, 20. */
#define TCR_TBI01 (UINT64_C(3) << 37)
#define TCR_TBI (UINT64_C(1) << 20)

/*
 * Both cores in the same random state at CODE, at el with PSTATE.SP
 * sp_sel, with ESR_ELx of el clear: registers, NZCV, TBI.
 */
static void random_state(Pair *p, unsigned el, bool sp_sel)
{
	uint64_t x[31], sp[4];
	uint32_t nzcv = (uint32_t)(rnd() & 15) << 28;
	uint64_t tbi = rnd();

	for (unsigned i = 0; i < 31; i++)
		x[i] = value();
	for (unsigned i = 0; i < 4; i++)
		sp[i] = value();
	BOTH(p, s, {
		Arm64Cpu *c = s->c[0];

		memcpy(c->x, x, sizeof x);
		memcpy(c->sp_el, sp, sizeof sp);
		c->nzcv = nzcv;
		c->el = el;
		c->sp_sel = sp_sel;
		c->il = false;
		c->pc = CODE;
		c->cpu.state = CPU_RUNNING;
		c->sys.esr[el] = 0;
		c->sys.tcr[1] = tbi & TCR_TBI01;
		c->sys.tcr[2] = tbi & TCR_TBI;
		c->sys.tcr[3] = (tbi >> 1) & TCR_TBI;
	});
}

/* Run both sides for n instructions; they must stay alike. */
static void run_both(Pair *p, uint64_t n, uint32_t insn, int line)
{
	MachineStop a = machine_run(p->interp.m, n);
	MachineStop b = machine_run(p->jit.m, n);

	if (a == MACHINE_STOP_LIMIT && b == MACHINE_STOP_LIMIT && alike(p))
		return;
	if (reports++ < MAX_REPORTS) {
		fprintf(stderr, "line %d: instruction 0x%08" PRIx32 ", EL%u: ", line,
		        insn, p->interp.c[0]->el);
		for (unsigned i = 0; i < 31; i++)
			if (p->interp.c[0]->x[i] != p->jit.c[0]->x[i])
				fprintf(stderr, "x%u 0x%" PRIx64 " / 0x%" PRIx64 ", ", i,
				        p->interp.c[0]->x[i], p->jit.c[0]->x[i]);
		fprintf(stderr, "nzcv 0x%" PRIx32 " / 0x%" PRIx32 ", stop %d / %d\n",
		        p->interp.c[0]->nzcv, p->jit.c[0]->nzcv, (int)a, (int)b);
		if (!same(p, line))
			return;
	}
	test_failures++;
}

/*
 * Two machines of one core for the tests below, with each Exception
 * level able to run code at CODE in AArch64. The vectors of EL1 and EL2
 * are those of EL3: at 0, they would take the entry of the fetch page
 * cache that CODE takes.
 */
static void diff_init(Pair *p)
{
	static const uint32_t code[] = {UDF, B_SELF};

	PAIR_INIT(p, 1, code);
	BOTH(p, s, put(s, WARM, &code[1], 1));
	BOTH(p, s, {
		s->c[0]->sys.hcr_el2 |= ARM64_HCR_RW;
		s->c[0]->sys.scr_el3 |= ARM64_SCR_NS;
		s->c[0]->sys.vbar[1] = VECTORS;
		s->c[0]->sys.vbar[2] = VECTORS;
	});
}

/*
 * The fetch page cache holds the page of CODE for el: B_SELF at WARM,
 * run by the interpreter, whose fetch fills it. Each Exception level
 * takes the same entry of that cache.
 */
static void warm(Pair *p, unsigned el)
{
	random_state(p, el, rnd() & 1);
	BOTH(p, s, s->c[0]->pc = WARM);
	run_both(p, 1, B_SELF, __LINE__);
}

/* Whether insn is in the group of the branches, which end a block. */
static bool ends_block(uint32_t insn)
{
	return (insn >> 26 & 7) == 5;
}

/* States for each instruction at each Exception level. */
#define STATES 6

/*
 * Run insn, at CODE, from STATES random states at each Exception level.
 * Returns whether the interpreter executed it at EL1 without an
 * exception (which an UNDEFINED encoding raises).
 */
static bool check_insn(Pair *p, uint32_t insn)
{
	bool branch = ends_block(insn);
	bool executed = false;

	BOTH(p, s, put(s, CODE, &insn, 1));
	jit_cache_flush(p->jit.jit); /* room for all the blocks below */
	for (unsigned el = 0; el < 4; el++) {
		warm(p, el);
		for (unsigned k = 0; k < STATES; k++) {
			random_state(p, el, k & 1);
			run_both(p, branch ? 1 : 2, insn, __LINE__);
			if (el == 1 && k == 0)
				executed = p->interp.c[0]->sys.esr[1] == 0;
		}
	}
	return executed;
}

/*
 * Check that the block at CODE for el and sp_sel has code of its own for
 * insn exactly when the interpreter executed it; B_SELF always has.
 */
static void check_native(const Pair *p, unsigned el, bool sp_sel, uint32_t insn,
                         bool executed)
{
	unsigned want = (executed ? 1 : 0) + (ends_block(insn) ? 0 : 1);
	const JitBlock *b =
		jit_cache_find(p->jit.jit, CODE, CODE, ARM64_JIT_FLAGS(el, sp_sel));

	if (b != NULL && b->native == want)
		return;
	if (reports++ < MAX_REPORTS)
		fprintf(stderr,
		        "instruction 0x%08" PRIx32 ": %d with code of their own, not "
		        "%u\n",
		        insn, b != NULL ? (int)b->native : -1, want);
	test_failures++;
}

/*
 * A class of encodings: the bits of mask are those of value. In a class
 * that jit_insn.c covers, exactly the encodings that the interpreter
 * executes have code of their own; the others are the interpreter's.
 */
typedef struct InsnClass {
	const char *name;
	uint32_t mask, value;
	bool regs;    /* 4:0, 9:5 and 20:16 are registers: often make them 31 */
	bool covered; /* by jit_insn.c */
} InsnClass;

/*
 * The first DP_CLASSES are data processing classes that jit_insn.c
 * covers, some narrowed to make valid encodings more frequent.
 */
static const InsnClass classes[] = {
	{"ADR, ADRP", 0x1f000000, 0x10000000, true, true},
	{"ADD, SUB (immediate)", 0x1f800000, 0x11000000, true, true},
	{"MOVN, MOVZ, MOVK", 0x1f800000, 0x12800000, true, true},
	{"logical (shifted register)", 0x1f000000, 0x0a000000, true, true},
	{"ADD, SUB (shifted register)", 0x1f200000, 0x0b000000, true, true},
	{"logical (immediate)", 0x1f800000, 0x12000000, true, true},
	{"bitfield, EXTR", 0x1f000000, 0x13000000, true, true},
	/* sf = N = 1; sf = N = 0 with immr and imms below 32. */
	{"bitfield (64-bit)", 0x9fc00000, 0x93400000, true, true},
	{"bitfield (32-bit)", 0x9fe08000, 0x13000000, true, true},
	{"EXTR (64-bit)", 0xffe00000, 0x93c00000, true, true},
	{"EXTR (32-bit)", 0xffe08000, 0x13800000, true, true},
	{"ADD, SUB (extended register)", 0x1f200000, 0x0b200000, true, true},
	/* opt = 0, imm3 below 4. */
	{"ADD, SUB (extended register), valid", 0x1fe01000, 0x0b200000, true, true},
	{"data processing (register), op1 = 1", 0x1f000000, 0x1a000000, true, true},
	{"data processing (register), op1 = 1, op2 = 1xxx", 0x1f000000, 0x1b000000,
     true, true},
	{"ADC, SBC", 0x1fe0fc00, 0x1a000000, true, true},
	/* S = 1, o2 = o3 = 0. */
	{"CCMP, CCMN", 0x3fe00410, 0x3a400000, true, true},
	/* S = 0, op2 = 0x. */
	{"CSEL, CSINC, CSINV, CSNEG", 0x3fe00800, 0x1a800000, true, true},
	/* S = 0, opcode 00xxxx. */
	{"data processing (2 source)", 0x7fe0c000, 0x1ac00000, true, true},
	/* S = 0, opcode2 = 0, opcode 000xxx. */
	{"data processing (1 source)", 0x7fffe000, 0x5ac00000, true, true},
	/* op54 = 0. */
	{"data processing (3 source)", 0x7f000000, 0x1b000000, true, true},
	{"B, BL", 0x7c000000, 0x14000000, false, true},
	{"CBZ, CBNZ", 0x7e000000, 0x34000000, false, true},
	{"TBZ, TBNZ", 0x7e000000, 0x36000000, false, true},
	{"B.cond", 0xff000000, 0x54000000, false, true},
	/* B.cond, and UNDEFINED where bits 25:24 are not 00. */
	{"B.cond and the rest of 010101", 0xfc000000, 0x54000000, false, true},
	/* Compare and branch of FEAT_CMPBR, UNDEFINED. */
	{"x11101", 0x7c000000, 0x74000000, false, true},
	/* BR, BLR, RET and opc 3, UNDEFINED; any Rn. */
	{"BR, BLR, RET", 0xff9ffc1f, 0xd61f0000, false, true},
	/* The interpreter's, each one. */
	{"ADD, SUB (immediate, with tags), MIN, MAX (immediate)", 0x1f800000,
     0x11800000, true, false},
	{"CRC32, CRC32C", 0x7fe0e000, 0x1ac04000, true, false},
};

#define DP_CLASSES 21

/* CRC32 and CRC32C, which jit_insn.c leaves in the classes it covers. */
static bool crc32(uint32_t insn)
{
	return (insn & 0x7fe0e000) == 0x1ac04000;
}

/* A random encoding of class k. */
static uint32_t encoding(unsigned k)
{
	const InsnClass *cl = &classes[k];
	uint32_t insn = ((uint32_t)rnd() & ~cl->mask) | cl->value;

	if (cl->regs) {
		uint64_t r = rnd();

		for (unsigned i = 0; i < 3; i++) {
			static const unsigned at[3] = {0, 5, 16};

			if (((r >> (2 * i)) & 3) == 0)
				insn |= 31u << at[i];
		}
	}
	return insn;
}

/* Encodings of each class. */
#define ENCODINGS 160

static void test_insns(void)
{
	Pair p;

	diff_init(&p);
	for (unsigned k = 0; k < ARRAY_SIZE(classes); k++) {
		int failures = test_failures;

		for (unsigned i = 0; i < ENCODINGS; i++) {
			uint32_t insn = encoding(k);
			bool executed = check_insn(&p, insn);

			executed = executed && classes[k].covered && !crc32(insn);
			check_native(&p, 1, false, insn, executed);
			check_native(&p, 1, true, insn, executed);
		}
		if (test_failures != failures)
			fprintf(stderr, "class %s: %d failures\n", classes[k].name,
			        test_failures - failures);
	}
	pair_free(&p);
}

/*
 * BR, BLR and RET with each other field wrong, which makes them
 * UNDEFINED, ERET with Rn not 31, and the fields of BR X1 in the
 * exception generating instructions and in op0 x11 (FEAT_CMPBR). The
 * interpreter executes none of them without an exception, so none has
 * code of its own.
 */
static void test_branch_fields(void)
{
	static const uint32_t insns[] = {
		0xd61f0020, /* br x1 */
		0xd61e0020, /* op2 11110 */
		0xd61f0420, /* op3 000001 */
		0xd61f8020, /* op3 100000 */
		0xd61f0021, /* op4 00001 */
		0xd61f0030, /* op4 10000 */
		0xd67f0020, /* opc 3 */
		0xd69f0020, /* eret with Rn 1 */
		0xd6bf03e0, /* opc 5: DRPS */
		0xd71f0820, /* opc 8: BRAA, FEAT_PAuth */
		0xd71f0020, /* opc 8 with op3 000000 */
		0xd41f0000, /* exception generation, opc 000 LL 00 */
		0xd43f0000, /* brk #0xf800 */
		0x761f0020, /* op0 011 */
		0xf61f0020, /* op0 111 */
	};
	Pair p;

	diff_init(&p);
	for (unsigned i = 0; i < ARRAY_SIZE(insns); i++) {
		bool executed = check_insn(&p, insns[i]);

		CHECK_EQ(executed, i == 0);
		check_native(&p, 1, false, insns[i], executed);
		check_native(&p, 1, true, insns[i], executed);
	}
	pair_free(&p);
}

/*
 * Branches at LOW to targets below 0, whose top byte is 0xff: a tag at
 * EL2 and EL3, where TBI clears it, so they are the interpreter's there;
 * at EL0 and EL1, where TBI copies bit 55 into it, they have code of
 * their own.
 */
#define LOW 0x1000

static void test_wrapping(void)
{
	static const uint32_t insns[] = {
		0x17fffbff, /* b .-0x1004 */
		0x97fffbff, /* bl .-0x1004 */
		0xb4ff7fe0, /* cbz x0, .-0x1004 */
		0xb5ff7fe0, /* cbnz x0, .-0x1004 */
		0x36ff7fe0, /* tbz w0, #31, .-0x1004 */
		0x37ff7fe0, /* tbnz w0, #31, .-0x1004 */
		0x54ff7fe0, /* b.eq .-0x1004 */
		0x54ff7fe1, /* b.ne .-0x1004 */
	};
	static const uint32_t warm_code[] = {B_SELF};
	Pair p;

	diff_init(&p);
	BOTH(&p, s, put(s, LOW + 4, warm_code, 1));
	for (unsigned i = 0; i < ARRAY_SIZE(insns); i++) {
		BOTH(&p, s, put(s, LOW, &insns[i], 1));
		for (unsigned el = 0; el < 4; el++) {
			random_state(&p, el, true);
			BOTH(&p, s, s->c[0]->pc = LOW + 4);
			run_both(&p, 1, B_SELF, __LINE__);
			for (unsigned k = 0; k < 8; k++) {
				random_state(&p, el, true);
				BOTH(&p, s, s->c[0]->pc = LOW);
				run_both(&p, 1, insns[i], __LINE__);
			}

			const JitBlock *b =
				jit_cache_find(p.jit.jit, LOW, LOW, ARM64_JIT_FLAGS(el, true));

			CHECK(b != NULL && b->native == (el < 2));
		}
	}
	pair_free(&p);
}

/* Whether insn is in Data Processing -- Immediate or -- Register. */
static bool data_processing(uint32_t insn)
{
	return (insn >> 26 & 7) == 4 || (insn >> 25 & 7) == 5;
}

/*
 * Each instruction below, of a class that jit_insn.c covers, and each
 * encoding one bit away from it that is still data processing: code of
 * its own exactly when the interpreter executes it. Random encodings
 * seldom hit one value of a field, such as immr = 32 at 32 bits, which
 * one flip from 0 makes; or a bit that a class of the table fixes, such
 * as the top bit of the opcode of the 2 source instructions.
 */
static void test_bit_flips(void)
{
	static const uint32_t insns[] = {
		0x13000020, /* sbfx w0, w1, #0, #1 */
		0x33000020, /* bfxil w0, w1, #0, #1 */
		0xd3400020, /* ubfx x0, x1, #0, #1 */
		0x13820020, /* extr w0, w1, w2, #0 */
		0x93c20020, /* extr x0, x1, x2, #0 */
		0x12000020, /* and w0, w1, #0x1 */
		0x0b220020, /* add w0, w1, w2, uxtb */
		0x1a020020, /* adc w0, w1, w2 */
		0x7a420020, /* ccmp w1, w2, #0x0, eq */
		0x1a820020, /* csel w0, w1, w2, eq */
		0x1ac20820, /* udiv w0, w1, w2 */
		0x5ac00020, /* rbit w0, w1 */
		0x1b020c20, /* madd w0, w1, w2, w3 */
	};
	Pair p;

	diff_init(&p);
	for (unsigned i = 0; i < ARRAY_SIZE(insns); i++)
		for (unsigned b = 0; b <= 32; b++) {
			uint32_t insn = insns[i] ^ (b < 32 ? UINT32_C(1) << b : 0);
			bool executed;

			if (!data_processing(insn))
				continue;
			executed = check_insn(&p, insn) && !crc32(insn);
			check_native(&p, 1, false, insn, executed);
			check_native(&p, 1, true, insn, executed);
		}
	pair_free(&p);
}

/*
 * The instructions that set flags, and those with special cases (the
 * divides, multiplies, shifts by a register, counts), for each pair of
 * edges in X1 and X2, at EL3, with X3 and NZCV random.
 */
static void test_flags(void)
{
	static const uint32_t insns[] = {
		0xab020020, /* adds x0, x1, x2 */
		0x2b020020, /* adds w0, w1, w2 */
		0xeb020020, /* subs x0, x1, x2 */
		0x6b020020, /* subs w0, w1, w2 */
		0xea020020, /* ands x0, x1, x2 */
		0x6a020020, /* ands w0, w1, w2 */
		0x6ae20c20, /* bics w0, w1, w2, ror #3 */
		0xab02003f, /* cmn x1, x2 */
		0x6b827c3f, /* cmp w1, w2, asr #31 */
		0xb1000420, /* adds x0, x1, #1 */
		0x713ffc20, /* subs w0, w1, #0xfff */
		0xeb0203e0, /* negs x0, x2 */
		0xba020020, /* adcs x0, x1, x2 */
		0x3a020020, /* adcs w0, w1, w2 */
		0xfa020020, /* sbcs x0, x1, x2 */
		0x7a020020, /* sbcs w0, w1, w2 */
		0x9a020020, /* adc x0, x1, x2 */
		0xfa421025, /* ccmp x1, x2, #0x5, ne */
		0x3a42202a, /* ccmn w1, w2, #0xa, cs */
		0x7a5fa823, /* ccmp w1, #0x1f, #0x3, ge */
		0xab22c820, /* adds x0, x1, w2, sxtw #2 */
		0x6b221020, /* subs w0, w1, w2, uxtb #4 */
		0xeb22e03f, /* cmp x1, x2, sxtx */
		0xf2089c20, /* ands x0, x1, #0xff00ff00ff00ff00 */
		0x7201043f, /* tst w1, #0x80000001 */
		0x9ac20c20, /* sdiv x0, x1, x2 */
		0x1ac20c20, /* sdiv w0, w1, w2 */
		0x9ac20820, /* udiv x0, x1, x2 */
		0x1ac20820, /* udiv w0, w1, w2 */
		0x9b427c20, /* smulh x0, x1, x2 */
		0x9bc27c20, /* umulh x0, x1, x2 */
		0x9b020c20, /* madd x0, x1, x2, x3 */
		0x1b028c20, /* msub w0, w1, w2, w3 */
		0x9b220c20, /* smaddl x0, w1, w2, x3 */
		0x9ba28c20, /* umsubl x0, w1, w2, x3 */
		0x9ac22020, /* lsl x0, x1, x2 */
		0x1ac22820, /* asr w0, w1, w2 */
		0x9ac22c20, /* ror x0, x1, x2 */
		0x1ac22420, /* lsr w0, w1, w2 */
		0xda82b420, /* csneg x0, x1, x2, lt */
		0x1a828420, /* csinc w0, w1, w2, hi */
		0xdac01020, /* clz x0, x1 */
		0x5ac01420, /* cls w0, w1 */
		0xdac01440, /* cls x0, x2 */
		0xdac00020, /* rbit x0, x1 */
		0x5ac00420, /* rev16 w0, w1 */
	};
	Pair p;

	diff_init(&p);
	for (unsigned i = 0; i < ARRAY_SIZE(insns); i++) {
		BOTH(&p, s, put(s, CODE, &insns[i], 1));
		warm(&p, 3);
		for (unsigned a = 0; a < ARRAY_SIZE(edges); a++)
			for (unsigned b = 0; b < ARRAY_SIZE(edges); b++) {
				random_state(&p, 3, true);
				BOTH(&p, s, s->c[0]->x[1] = edges[a]);
				BOTH(&p, s, s->c[0]->x[2] = edges[b]);
				run_both(&p, 2, insns[i], __LINE__);
			}
		check_native(&p, 3, true, insns[i], true);
	}
	pair_free(&p);
}

/* B.cond for each condition and each value of NZCV, at EL3. */
static void test_conditions(void)
{
	Pair p;

	diff_init(&p);
	for (uint32_t cond = 0; cond < 16; cond++) {
		uint32_t insn = 0x54000800 | cond; /* b.<cond> .+0x100 */

		BOTH(&p, s, put(s, CODE, &insn, 1));
		warm(&p, 3);
		for (uint32_t nzcv = 0; nzcv < 16; nzcv++) {
			random_state(&p, 3, true);
			BOTH(&p, s, s->c[0]->nzcv = nzcv << 28);
			run_both(&p, 1, insn, __LINE__);
		}
		check_native(&p, 3, true, insn, true);
	}
	pair_free(&p);
}

/*
 * Blocks of random instructions with code of their own, mixed with
 * instructions for the interpreter: a load from the code, a load of the
 * virtual time from the probe (which counts the instructions before
 * it), an UNDEFINED encoding (whose exception returns after it); then
 * B_SELF, or a BR or BLR to CODE with a tag, 0xff, that TCR_EL3.TBI
 * removes, after the calls of the interpreter that the block may have
 * made. Run at EL3 in turns of the block's length and in small turns.
 */
static void test_blocks(void)
{
	static const uint64_t turns[] = {0, 1, 2, 3, 5, 7};
	Pair p;

	diff_init(&p);
	for (unsigned t = 0; t < 300; t++) {
		uint32_t code[21];
		unsigned n = 0, len = 2 + (unsigned)(rnd() % 16);

		while (n + 1 < len) {
			switch (rnd() % 8) {
			case 0:
				code[n++] = LDR_W9_SELF;
				break;
			case 1:
				code[n++] = UDF;
				break;
			case 2:
				code[n++] = X10_PROBE;
				code[n++] = LDR_X11_X10;
				break;
			default:
				code[n++] = encoding((unsigned)(rnd() % DP_CLASSES));
				break;
			}
		}
		if (rnd() % 3 == 0) {
			code[n++] = B_SELF;
		} else {
			code[n++] = X12_CODE;
			code[n++] = X12_TAG;
			code[n++] = rnd() & 1 ? BR_X12 : BLR_X12;
		}
		BOTH(&p, s, put(s, CODE, code, n));
		warm(&p, 3);
		random_state(&p, 3, rnd() & 1);
		BOTH(&p, s, s->c[0]->sys.tcr[3] = TCR_TBI);
		for (unsigned i = 0; i < ARRAY_SIZE(turns); i++)
			run_both(&p, turns[i] != 0 ? turns[i] : n, code[0], __LINE__);
	}
	pair_free(&p);
}

int main(void)
{
	alarm(60); /* a mutant may loop in translated code */
	RUN_TEST(test_loop);
	RUN_TEST(test_time);
	RUN_TEST(test_irq);
	RUN_TEST(test_exception);
	RUN_TEST(test_stop);
	RUN_TEST(test_pc_faults);
	RUN_TEST(test_length);
	RUN_TEST(test_key);
	RUN_TEST(test_cores);
	RUN_TEST(test_full);
	RUN_TEST(test_patch_own);
	RUN_TEST(test_patch_other_core);
	RUN_TEST(test_device_write);
	RUN_TEST(test_insns);
	RUN_TEST(test_branch_fields);
	RUN_TEST(test_wrapping);
	RUN_TEST(test_bit_flips);
	RUN_TEST(test_flags);
	RUN_TEST(test_conditions);
	RUN_TEST(test_blocks);
	return test_summary();
}

#else

int main(void)
{
	puts("SKIP: the JIT needs a Linux x86-64 host");
	return 0;
}

#endif
