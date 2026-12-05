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

#include "core/counter.h"
#include "core/machine.h"
#include "cpu/arm64/cpu.h"
#include "cpu/arm64/internal.h"
#include "cpu/arm64/jit.h"
#include "cpu/jit/cache.h"
#include "test.h"
#include "util/byteorder.h"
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
	SystemCounter counter;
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
#define WFE 0xd503205f      /* wfe */
#define SEV 0xd503209f      /* sev */
#define SEVL 0xd50320bf     /* sevl */
#define X9_PROBE 0xd2a20009 /* movz x9, #0x1000, lsl #16 */

/* A system counter whose count is the time in nanoseconds. */
static uint64_t counter_read(void *ctx, uint64_t now)
{
	(void)ctx;
	return now;
}

static uint64_t counter_time_of(void *ctx, uint64_t now, uint64_t count)
{
	(void)ctx;
	return count < now ? now : count;
}

static const SystemCounterOps counter_ops = {
	.read = counter_read,
	.time_of = counter_time_of,
};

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
	Arm64Config config = {
		.reset_pc = CODE, .highest_el = 3, .counter = &s->counter};

	s->m = machine_create();
	system_counter_init(&s->counter, &counter_ops, NULL);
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
 * A loop: blocks end at branches, and the first instruction of a page
 * is the interpreter's, whose fetch fills the page cache. WFI does not
 * end a block (phase 3e.1): the last one goes on to 64 instructions,
 * through the UDFs after the program.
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
			CHECK(block(&p, CODE + 20) && block(&p, CODE + 20)->count == 64);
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
			/* The WFI does not end it: 35 ADDs, the WFI and 28 UDFs. */
			CHECK(block(&p, CODE + 260) && block(&p, CODE + 260)->count == 64);
		}
		pair_free(&p);
	}

	/*
	 * From 0x80fdc, 11 ADDs and a WFI: the interpreter's first, a block
	 * of eight to the end of the page, the interpreter's first of the
	 * next page, a block of 64 (an ADD, the WFI and UDFs).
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
			CHECK(block(&p, 0x81004) && block(&p, 0x81004)->count == 64);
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
			/* Two ADDs, the WFI and UDFs. */
			CHECK(block(&p, CODE + 8) && block(&p, CODE + 8)->count == 64);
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

/*
 * Whether insn ends a block: an instruction of the group of the
 * branches, but MRS, the hints and the barriers (phase 3e.1).
 */
static bool ends_block(uint32_t insn)
{
	if ((insn & 0xfff00000) == 0xd5300000 || (insn & 0xffffe01f) == 0xd503201f)
		return false;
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
	/* Hints and barriers, Rt 31; and with any Rt, UNDEFINED but 31. */
	{"hints", 0xfffff01f, 0xd503201f, false, true},
	{"barriers, CLREX", 0xfffff01f, 0xd503301f, false, true},
	{"hints, barriers, any Rt", 0xffffe000, 0xd5032000, false, true},
	/*
     * Their fields with L 1, and with bits 31:22 1101011100 (branch
     * register opc 1000, op2 not 11111): UNDEFINED, never a NOP.
     */
	{"hints, barriers with L 1", 0xffffe01f, 0xd523201f, false, true},
	{"hints, barriers with bit 25", 0xffffe01f, 0xd703201f, false, true},
	/* MRS, mostly UNDEFINED; test_system_mid() reads registers. */
	{"MRS", 0xfff00000, 0xd5300000, false, true},
	/* The interpreter's, each one. */
	{"ADD, SUB (immediate, with tags), MIN, MAX (immediate)", 0x1f800000,
     0x11800000, true, false},
	{"CRC32, CRC32C", 0x7fe0e000, 0x1ac04000, true, false},
};

#define DP_CLASSES 21

/*
 * The instructions that jit_insn.c leaves to the interpreter in the
 * classes it covers: CRC32 and CRC32C, CLREX, WFE, WFI, SEV and SEVL;
 * MRS has its own rule, native().
 */
static bool left(uint32_t insn)
{
	return (insn & 0x7fe0e000) == 0x1ac04000 ||
	       (insn & 0xfffff0ff) == 0xd503305f || insn == WFE || insn == WFI ||
	       insn == SEV || insn == SEVL;
}

/* MRS of CNTPCT_EL0 or CNTVCT_EL0, with any Rt. */
static bool reads_count(uint32_t insn)
{
	return (insn & 0xffffffe0) == 0xd53be020 ||
	       (insn & 0xffffffe0) == 0xd53be040;
}

/*
 * Whether the block for el and sp_sel has code of its own for insn, of a
 * class that jit_insn.c covers, which the interpreter executed at EL1
 * without an exception when executed: an MRS when it reads a count or
 * reads a field by sysreg.c's rule (phase 3f; test_mrs() checks the rule
 * on registers one by one), any other instruction when the interpreter
 * executed it and jit_insn.c does not leave it.
 */
static bool native(uint32_t insn, unsigned el, bool sp_sel, bool executed)
{
	size_t offset;

	if ((insn & 0xfff00000) == 0xd5300000)
		return reads_count(insn) ||
		       arm64_sysreg_plain_read(el, sp_sel, insn, &offset);
	return executed && !left(insn);
}

/* WFE and WFI, which may halt the core: test_system_mid() runs them. */
static bool waits(uint32_t insn)
{
	return insn == WFE || insn == WFI;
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

/*
 * MRS, hints and barriers in the middle of a block (phase 3e.1): one
 * block from the first MRS to the B, where the MRS of CNTVCT_EL0 (phase
 * 3f), the barriers, NOP, YIELD, the ADDs and the B have code of their
 * own, the rest is the interpreter's (MRS of NZCV among them).
 * WFE goes on, as SEVL set the Event Register; WFI halts the core.
 */
static const uint32_t system_mid[] = {
	0xd2800000, /* mov x0, #0 */
	0xd53be041, /* mrs x1, cntvct_el0 */
	ADD_X0,     /* add x0, x0, #1 */
	0xd5033bbf, /* dmb ish */
	0xd5033f9f, /* dsb sy */
	0xd5033fdf, /* isb */
	NOP,        /* nop */
	0xd503203f, /* yield */
	SEVL,       /* sevl */
	WFE,        /* wfe */
	0xd503305f, /* clrex */
	0xd53b4203, /* mrs x3, nzcv */
	ADD_X0,     /* add x0, x0, #1 */
	WFI,        /* wfi */
	B_SELF,     /* b . */
};

static void test_system_mid(void)
{
	Pair p;

	for (int run = 0; run < 2; run++) {
		PAIR_INIT(&p, 1, system_mid);
		BOTH(&p, s, s->c[0]->nzcv = 0x60000000);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[0], 2);
		CHECK_EQ(p.jit.c[0]->x[3], 0x60000000);
		CHECK(!p.jit.c[0]->event_register);
		CHECK_EQ(p.jit.c[0]->cpu.state, CPU_HALTED);
		if (run == 1) {
			CHECK_EQ(p.jit.jit->translations, 1);
			CHECK(block(&p, CODE + 4) && block(&p, CODE + 4)->count == 14);
			CHECK(block(&p, CODE + 4) && block(&p, CODE + 4)->native == 9);
		}
		pair_free(&p);
	}
}

/*
 * MRS of registers one by one (phase 3f), from random states at each
 * Exception level and PSTATE.SP: the same as the interpreter, and code
 * of its own exactly at the levels given. That of SP_EL0 only while it
 * is not the stack pointer; the counts always, their traps in the slow
 * path; a register with a trap on its read (SCTLR_EL1: TRVM; CTR_EL0:
 * UCT), one that is no field (MIDR_EL1, SP_EL1, CNTFRQ_EL0), the PMU's
 * and the debug block's never.
 */
#define NEVER 4

static void test_mrs(void)
{
	static const struct {
		uint32_t insn;
		unsigned min_el; /* code of its own from this level, or NEVER */
		bool sp_el0;     /* and only with PSTATE.SP 1 */
	} regs[] = {
		{0xd5384101, 1, true},      /* mrs x1, sp_el0 */
		{0xd538d082, 1, false},     /* mrs x2, tpidr_el1 */
		{0xd53bd043, 0, false},     /* mrs x3, tpidr_el0 */
		{0xd53bd064, 0, false},     /* mrs x4, tpidrro_el0 */
		{0xd53cd045, 2, false},     /* mrs x5, tpidr_el2 */
		{0xd53ed046, 3, false},     /* mrs x6, tpidr_el3 */
		{0xd53bd05f, 0, false},     /* mrs xzr, tpidr_el0 */
		{0xd538c00e, 1, false},     /* mrs x14, vbar_el1 */
		{0xd53c402f, 2, false},     /* mrs x15, elr_el2 */
		{0xd53be047, 0, false},     /* mrs x7, cntvct_el0 */
		{0xd53be028, 0, false},     /* mrs x8, cntpct_el0 */
		{0xd53be05f, 0, false},     /* mrs xzr, cntvct_el0 */
		{0xd5381009, NEVER, false}, /* mrs x9, sctlr_el1 */
		{0xd538000a, NEVER, false}, /* mrs x10, midr_el1 */
		{0xd53b9c0b, NEVER, false}, /* mrs x11, pmcr_el0 */
		{0xd530024c, NEVER, false}, /* mrs x12, mdscr_el1 */
		{0xd53b002d, NEVER, false}, /* mrs x13, ctr_el0 */
		{0xd53c4110, NEVER, false}, /* mrs x16, sp_el1 */
		{0xd53be011, NEVER, false}, /* mrs x17, cntfrq_el0 */
		{0xd51be047, NEVER, false}, /* msr cntvct_el0, x7: UNDEFINED */
	};
	Pair p;

	diff_init(&p);
	BOTH(&p, s, s->c[0]->sys.sctlr[1] = 0); /* CTR_EL0 traps at EL0 */
	for (unsigned i = 0; i < ARRAY_SIZE(regs); i++) {
		check_insn(&p, regs[i].insn);
		for (unsigned el = 0; el < 4; el++)
			for (unsigned sp_sel = 0; sp_sel < 2; sp_sel++)
				check_native(&p, el, sp_sel, regs[i].insn,
				             el >= regs[i].min_el &&
				                 (sp_sel || !regs[i].sp_el0));
	}
	pair_free(&p);
}

/*
 * The counts in the middle of a block: each read sees the instructions
 * before it, CNTVCT_EL0 is CNTPCT_EL0 less CNTVOFF_EL2, and the block
 * counts each instruction once, with no slow path. The code of a count
 * passes the core in RDI itself. The interpreter executes the first ADD,
 * whose fetch fills the fetch page cache; the block starts after it.
 * (Only the long run gives the distances: see test_time().)
 */
static const uint32_t counts[] = {
	ADD_X0,     /* add x0, x0, #1 */
	0xb1000400, /* adds x0, x0, #1: its flags' code changes RDI */
	0xd53be047, /* mrs x7, cntvct_el0 */
	0xd53be028, /* mrs x8, cntpct_el0 */
	ADD_X0,     /* add x0, x0, #1 */
	0xd53be05f, /* mrs xzr, cntvct_el0 */
	WFI,        /* wfi */
};

static void test_counts(void)
{
	Pair p;

	for (int run = 0; run < 2; run++) {
		PAIR_INIT(&p, 1, counts);
		BOTH(&p, s, s->c[0]->timer.cntvoff_el2 = 0x1000);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[0], 3);
		if (run == 1) {
			CHECK_EQ(p.jit.c[0]->x[8] - p.jit.c[0]->x[7], 0x1001);
			CHECK_EQ(p.jit.c[0]->x[8], 3 * MACHINE_NS_PER_INSN);
			CHECK(block(&p, CODE + 4) && block(&p, CODE + 4)->native == 5);
			CHECK_EQ(p.jit.jit->slow, 0); /* no read left to the interpreter */
		}
		pair_free(&p);
	}
}

/*
 * The traps of the counts, which the code of a block meets at run time:
 * at EL0 without the enables of CNTKCTL_EL1, to EL1; CNTPCT_EL0 at EL0
 * and EL1 without CNTHCTL_EL2.EL1PCTEN, to EL2. The block, ADD, ADD, the
 * MRS, ADD, B, has code for each of them; a trap ends it after the
 * ADDs, and the core runs the B . at the vector.
 */
static void test_count_traps(void)
{
	static const struct {
		unsigned el;
		uint32_t mrs;
		uint64_t kctl, hctl;
		unsigned target; /* 0 for none */
	} cases[] = {
		{0, 0xd53be048, 0, 1, 1}, /* mrs x8, cntvct_el0 */
		{0, 0xd53be048, 2, 0, 0},
		{0, 0xd53be028, 0, 1, 1}, /* mrs x8, cntpct_el0 */
		{0, 0xd53be028, 1, 0, 2},
		{0, 0xd53be028, 1, 1, 0},
		{1, 0xd53be028, 0, 0, 2},
		{1, 0xd53be028, 0, 1, 0},
		{1, 0xd53be048, 0, 0, 0},
		{2, 0xd53be028, 0, 0, 0},
	};
	uint32_t code[] = {ADD_X0, ADD_X0, 0, ADD_X0, B_SELF};
	Pair p;

	diff_init(&p);
	BOTH(&p, s, put(s, VECTORS + 0x400, &code[4], 1));
	for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
		unsigned t = cases[i].target, el = cases[i].el;
		const JitBlock *b;

		code[2] = cases[i].mrs;
		warm(&p, el);
		BOTH(&p, s, {
			Arm64Cpu *c = s->c[0];

			put(s, CODE, code, ARRAY_SIZE(code));
			c->el = el;
			c->sp_sel = true;
			c->pc = CODE;
			c->x[0] = 0;
			c->x[8] = 0x5555;
			c->timer.cntkctl_el1 = cases[i].kctl;
			c->timer.cnthctl_el2 = cases[i].hctl;
			c->sys.esr[1] = c->sys.esr[2] = 0;
		});
		jit_cache_flush(p.jit.jit);
		run_both(&p, 5, cases[i].mrs, __LINE__);
		b = jit_cache_find(p.jit.jit, CODE, CODE, ARM64_JIT_FLAGS(el, true));
		CHECK(b != NULL && b->native == 5);
		CHECK_EQ(p.jit.c[0]->x[0], t != 0 ? 2 : 3);
		CHECK_EQ(p.jit.c[0]->el, t != 0 ? t : el);
		if (t != 0) {
			CHECK_EQ(p.jit.c[0]->x[8], 0x5555);
			CHECK_EQ(p.jit.c[0]->sys.elr[t], CODE + 8);
			CHECK_EQ(EC(p.jit.c[0]->sys.esr[t]), 0x18);
			CHECK_EQ(p.interp.c[0]->sys.elr[t], CODE + 8);
		} else {
			CHECK_EQ(p.jit.c[0]->x[8], p.interp.c[0]->x[8]);
		}
	}
	pair_free(&p);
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
			bool executed;

			if (waits(insn))
				continue;
			executed = check_insn(&p, insn) && classes[k].covered;
			check_native(&p, 1, false, insn, native(insn, 1, false, executed));
			check_native(&p, 1, true, insn, native(insn, 1, true, executed));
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
			executed = check_insn(&p, insn) && !left(insn);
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
 * The image of PSTATE.NZCV that block code keeps (phase 3d): each value
 * both ways; the bits of AH that LAHF fills besides N, Z and C are
 * ignored.
 */
static void test_image(void)
{
	for (uint32_t v = 0; v < 16; v++) {
		uint32_t nzcv = v << 28;
		uint32_t image = arm64_jit_image(nzcv);

		CHECK_EQ(image, (v & 8 ? 0x8000u : 0) | (v & 4 ? 0x4000u : 0) |
		                    (v & 2 ? 0x0100u : 0) | (v & 1));
		CHECK_EQ(arm64_jit_nzcv(image), nzcv);
		CHECK_EQ(arm64_jit_nzcv(image | 0x3e00), nzcv);
	}
}

/*
 * Each flag-setting instruction, then each instruction that reads the
 * flags, for each condition (phase 3d): right after it, so that the
 * reader uses the x86 flags as they are; after an instruction with code
 * of its own, so that it loads them from the image; after one that the
 * interpreter executes (CRC32X); and in the next block, after B to it.
 * The block at CODE must have code of its own for all the others.
 */
static void test_flag_pairs(void)
{
	static const uint32_t setters[] = {
		0xab020020, /* adds x0, x1, x2 */
		0x2b020020, /* adds w0, w1, w2 */
		0xeb020020, /* subs x0, x1, x2 */
		0x6b020020, /* subs w0, w1, w2 */
		0xf100043f, /* cmp x1, #1 */
		0xea020020, /* ands x0, x1, x2 */
		0x6a020020, /* ands w0, w1, w2 */
		0xba020020, /* adcs x0, x1, x2 */
		0x7a020020, /* sbcs w0, w1, w2 */
		0xfa421025, /* ccmp x1, x2, #0x5, ne */
		0x3a42202a, /* ccmn w1, w2, #0xa, cs */
	};
	/* The readers, with the condition in bits 15:12 when cond is set. */
	static const struct {
		uint32_t insn;
		bool cond;
	} readers[] = {
		{0x54000800, false}, /* b.<cond> .+0x100: the condition in 3:0 */
		{0x9a850483, true},  /* csinc x3, x4, x5, <cond> */
		{0x5a850483, true},  /* csneg w3, w4, w5, <cond> */
		{0xfa450086, true},  /* ccmp x4, x5, #0x6, <cond> */
		{0x9a0800e6, false}, /* adc x6, x7, x8 */
		{0x7a0800e6, false}, /* sbcs w6, w7, w8 */
	};
	static const uint32_t gaps[] = {
		0,          /* none */
		0xaa0a03e9, /* mov x9, x10 */
		0x9acb4d49, /* crc32x w9, w10, x11 */
		0x14000001, /* b .+4 */
	};
	Pair p;

	diff_init(&p);
	for (unsigned s_ = 0; s_ < ARRAY_SIZE(setters); s_++)
		for (unsigned r = 0; r < ARRAY_SIZE(readers); r++)
			for (unsigned cond = 0; cond < 16; cond++) {
				uint32_t reader = readers[r].insn;

				if (r == 0)
					reader |= cond;
				else if (readers[r].cond)
					reader |= cond << 12;
				else if (cond != 0)
					continue;
				for (unsigned g = 0; g < ARRAY_SIZE(gaps); g++) {
					uint32_t code[4];
					unsigned n = 0, native;
					const JitBlock *b;

					code[n++] = setters[s_];
					if (g != 0)
						code[n++] = gaps[g];
					code[n++] = reader;
					if (r != 0)
						code[n++] = B_SELF;
					BOTH(&p, s, put(s, CODE, code, n));
					warm(&p, 3);
					for (unsigned k = 0; k < 16; k++) {
						uint64_t x1 = value(), x2 = value();

						random_state(&p, 3, true);
						BOTH(&p, s, s->c[0]->x[1] = x1);
						BOTH(&p, s, s->c[0]->x[2] = x2);
						run_both(&p, n, reader, __LINE__);
					}
					/* The block at CODE ends at B.cond, B .+4 or B_SELF. */
					native = g == 3 ? 2 : n - (g == 2);
					b = block(&p, CODE);
					if (b == NULL || b->native != native) {
						fprintf(stderr,
						        "0x%08" PRIx32 " then 0x%08" PRIx32
						        ", gap %u: %d with code of their own\n",
						        setters[s_], reader, g,
						        b != NULL ? (int)b->native : -1);
						test_failures++;
					}
				}
			}
	pair_free(&p);
}

/*
 * Flags that the interpreter sets inside a block (FCMP, whose FMOVs and
 * itself are the interpreter's), then B.cond: block_step() gives them
 * back to the block's code in the image.
 */
static void test_interp_flags(void)
{
	Pair p;

	diff_init(&p);
	for (uint32_t cond = 0; cond < 16; cond++) {
		const uint32_t code[] = {
			0x9e670021,        /* fmov d1, x1 */
			0x9e670042,        /* fmov d2, x2 */
			0x1e622020,        /* fcmp d1, d2 */
			0x54000800 | cond, /* b.<cond> .+0x100 */
		};
		const JitBlock *b;

		BOTH(&p, s, put(s, CODE, code, ARRAY_SIZE(code)));
		warm(&p, 3);
		for (unsigned k = 0; k < 16; k++) {
			uint64_t x1 = value(), x2 = k & 1 ? x1 : value();

			random_state(&p, 3, true);
			BOTH(&p, s, s->c[0]->x[1] = x1);
			BOTH(&p, s, s->c[0]->x[2] = x2);
			run_both(&p, ARRAY_SIZE(code), code[3], __LINE__);
			/* FCMP set the flags: no exception, no branch to VECTORS. */
			CHECK(p.jit.c[0]->pc == CODE + 16 ||
			      p.jit.c[0]->pc == CODE + 12 + 0x100);
		}
		b = block(&p, CODE);
		CHECK(b != NULL && b->native == 1);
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

/*
 * Loads and stores (performance phase 3c). The state of a load or store
 * holds addresses in its registers, mostly of DATA, which holds random
 * bytes; at EL0 and EL1, stage 1 translation may be on, with pages
 * that EL0 may access or not, read-only pages, the probe as Device
 * memory, and the first GB mapped at ALIAS too. Each state runs twice
 * from a cold TLB: the first access misses the page cache, the second
 * finds it. Both sides must stay alike, the RAM where an access may
 * write included, stops and exceptions too.
 */

#define DATA 0xc0000
#define DATA_SIZE 0x20000
#define L2 (TABLES + 0x1000)
#define L3 (TABLES + 0x2000)
#define ALIAS 0x40000000
/* TCR_EL1: T0SZ 25, 39-bit VAs from level 1, 4KB granule; EPD1. */
#define TCR_EL1_WALK (25 | UINT64_C(1) << 23)
/* SCTLR_ELx: M, A, SA, SA0. */
#define SCTLR_M 0x1
#define SCTLR_C 0x4
#define SCTLR_CHECKS 0x1a
/* Two pages in DATA: EL1 only, and read-only. */
#define DATA_EL1 (DATA + 0x10000)
#define DATA_RO (DATA + 0x11000)
/* A VA past the RAM, 512KB after CODE, that maps DATA_RO. */
#define FAR_VA (CODE + 0x80000)

/* AP[2:1] of the descriptor of the page of RAM i. */
static uint64_t page_ap(uint64_t i)
{
	if (i == CODE >> 12 || i == VECTORS >> 12 || i == DATA_RO >> 12)
		return 3 << 6; /* read-only, code at EL1 and EL0 */
	if (i == DATA_EL1 >> 12)
		return 0;
	if (i == 0 || (i >= DATA >> 12 && i < (DATA + DATA_SIZE) >> 12))
		return 1 << 6; /* read and write at EL1 and EL0 */
	return 0;
}

/* The bytes of ldst_refill(). */
static uint8_t ldst_refill_data[DATA_SIZE];

/*
 * The translation tables at TABLES: VA = PA in the first GB and at
 * ALIAS, the RAM in pages of Normal memory (MAIR_EL1 attribute 0), the
 * probe in a 2MB block of Device memory (attribute 1), FAR_VA to
 * DATA_RO, all with AF.
 */
static void ldst_init(Pair *p)
{
	static uint8_t data[DATA_SIZE];

	for (size_t i = 0; i < sizeof data; i++)
		data[i] = (uint8_t)rnd();
	for (size_t i = 0; i < sizeof ldst_refill_data; i++)
		ldst_refill_data[i] = (uint8_t)rnd();
	diff_init(p);
	BOTH(p, s, {
		Bus *bus = s->m->bus;

		CHECK_EQ(bus_write(bus, TABLES, 8, L2 | 3), BUS_OK);
		CHECK_EQ(bus_write(bus, TABLES + 8, 8, L2 | 3), BUS_OK);
		CHECK_EQ(bus_write(bus, L2, 8, L3 | 3), BUS_OK);
		CHECK_EQ(bus_write(bus, L2 + 8 * (PROBE >> 21), 8, PROBE | 0x405),
		         BUS_OK);
		for (uint64_t i = 0; i < 0x100; i++)
			CHECK_EQ(
				bus_write(bus, L3 + 8 * i, 8, i << 12 | page_ap(i) | 0x403),
				BUS_OK);
		CHECK_EQ(bus_write(bus, L3 + 8 * (FAR_VA >> 12), 8,
		                   DATA_RO | 3 << 6 | 0x403),
		         BUS_OK);
		memcpy(bus_ram_pointer(bus, DATA, DATA_SIZE), data, DATA_SIZE);
		s->c[0]->sys.ttbr0[1] = TABLES;
		s->c[0]->sys.mair[1] = 0xff;
	});
}

/*
 * DATA on both sides = other random bytes than ldst_init() put there, so
 * that a store run again with the same registers writes what was not there.
 */
static void ldst_refill(Pair *p)
{
	BOTH(p, s,
	     memcpy(bus_ram_pointer(s->m->bus, DATA, DATA_SIZE), ldst_refill_data,
	            DATA_SIZE));
}

/* A value for a register of a load or store: mostly an address of DATA. */
static uint64_t address_value(void)
{
	uint64_t r = rnd();
	uint64_t at = DATA + 0x1000 + rnd() % 0x10000;

	switch (r % 16) {
	case 0:
	case 1:
	case 2:
		return at & ~UINT64_C(15);
	case 3:
		return at & ~UINT64_C(7);
	case 4:
		return at & ~UINT64_C(3);
	case 5:
		return at;
	case 6: /* around the end of a page */
		return (at | 0xfff) + 1 - 4 * (rnd() % 5) - (rnd() & 1) * (rnd() % 4);
	case 7:
		return ALIAS + (at & ~UINT64_C(7));
	case 8:
		return PROBE + 4 * (rnd() % 5);
	case 9: /* a tag, which TBI may remove */
		return (r & UINT64_C(0xff00000000000000)) | (at & ~UINT64_C(7));
	case 10:
		return DATA_EL1 + 8 * (rnd() % 0x400);
	case 11:
		return DATA_RO + 8 * (rnd() % 0x400);
	case 12: /* an index */
		return (uint64_t)((int64_t)(rnd() % 0x200) - 0x100);
	case 13:
		return rnd() % 0x100;
	default:
		return value();
	}
}

/* Whether the RAM where loads and stores may write is the same. */
static bool same_ram(const Pair *p)
{
	const uint8_t *a = bus_ram_pointer(p->interp.m->bus, 0, 0x100000);
	const uint8_t *b = bus_ram_pointer(p->jit.m->bus, 0, 0x100000);

	return memcmp(a, b, 0x9000) == 0 &&
	       memcmp(a + CODE, b + CODE, 0x2000) == 0 &&
	       memcmp(a + DATA, b + DATA, DATA_SIZE) == 0;
}

/* Run both sides for n instructions: they must stop alike, if they stop. */
static void run_same(Pair *p, uint64_t n, uint32_t insn, int line)
{
	MachineStop a = machine_run(p->interp.m, n);
	MachineStop b = machine_run(p->jit.m, n);

	if (a == b && alike(p) && same_ram(p))
		return;
	if (reports++ < MAX_REPORTS) {
		fprintf(stderr,
		        "line %d: instruction 0x%08" PRIx32 ", EL%u: stop %d / %d, ",
		        line, insn, p->interp.c[0]->el, (int)a, (int)b);
		for (unsigned i = 0; i < 31; i++)
			if (p->interp.c[0]->x[i] != p->jit.c[0]->x[i])
				fprintf(stderr, "x%u 0x%" PRIx64 " / 0x%" PRIx64 ", ", i,
				        p->interp.c[0]->x[i], p->jit.c[0]->x[i]);
		fprintf(stderr, "RAM %s\n", same_ram(p) ? "same" : "differs");
		same(p, line);
	}
	test_failures++;
}

/* A state of a load or store, applied to both sides as often as asked. */
typedef struct LdstState {
	uint64_t x[31], sp[4];
	unsigned el;
	bool sp_sel;
	uint32_t daif;
} LdstState;

static void ldst_state(Pair *p, LdstState *st, unsigned el, bool sp_sel,
                       bool mmu)
{
	uint64_t checks = rnd();

	st->el = el;
	st->sp_sel = sp_sel;
	for (unsigned i = 0; i < 31; i++)
		st->x[i] = address_value();
	for (unsigned i = 0; i < 4; i++)
		st->sp[i] = address_value();
	random_state(p, el, sp_sel);
	BOTH(p, s, {
		Arm64Cpu *c = s->c[0];

		for (unsigned e = 1; e < 4; e++)
			c->sys.sctlr[e] =
				(c->sys.sctlr[e] & ~(uint64_t)(SCTLR_CHECKS | SCTLR_M)) |
				((checks >> (8 * e)) & SCTLR_CHECKS);
		if (mmu)
			c->sys.sctlr[1] |= SCTLR_M;
		c->sys.tcr[1] |= TCR_EL1_WALK;
		arm64_tlb_flush(c);
		c->pc = WARM;
	});
	st->daif = p->interp.c[0]->daif;
	run_same(p, 1, B_SELF, __LINE__); /* the fetch page cache for CODE */
}

/* Both sides at CODE in the state st, with no IRQ and open monitors. */
static void ldst_apply(Pair *p, const LdstState *st)
{
	BOTH(p, s, {
		Arm64Cpu *c = s->c[0];

		memcpy(c->x, st->x, sizeof st->x);
		memcpy(c->sp_el, st->sp, sizeof st->sp);
		c->el = st->el;
		c->sp_sel = st->sp_sel;
		c->daif = st->daif;
		c->pc = CODE;
		c->cpu.state = CPU_RUNNING;
		for (unsigned e = 1; e < 4; e++)
			c->sys.esr[e] = 0;
		irq_set(arm64_cpu_input(c, ARM64_INPUT_IRQ), false);
		arm64_monitor_clear(c);
	});
}

/*
 * Classes of loads and stores. In a covered class, exactly the encodings
 * that are not UNDEFINED have code of their own.
 */
static const InsnClass ldst_classes[] = {
	{"load/store register (unsigned immediate)", 0x3f000000, 0x39000000, true,
     true},
	{"load/store register (immediate)", 0x3f200000, 0x38000000, true, true},
	{"load/store register (register offset)", 0x3f200c00, 0x38200800, true,
     true},
	{"load/store register, bit 21 set", 0x3f200000, 0x38200000, true, true},
	{"LDR, STR X (unsigned immediate)", 0xff800000, 0xf9000000, true, true},
	{"LDR, STR X (immediate)", 0xffa00000, 0xf8000000, true, true},
	/* imm19 below 0x1000: within 16KB after the instruction. */
	{"load register (literal), near", 0x3ffe0000, 0x18000000, false, true},
	{"load register (literal)", 0x3f000000, 0x18000000, false, true},
	{"load/store pair", 0x3e000000, 0x28000000, true, true},
	{"LDP, STP X", 0xfe000000, 0xa8000000, true, true},
	{"exclusive and ordered", 0x3f000000, 0x08000000, true, false},
	{"SIMD&FP register (unsigned immediate)", 0x3f000000, 0x3d000000, true,
     false},
	{"SIMD&FP pair", 0x3e000000, 0x2c000000, true, false},
	{"SIMD structures", 0xbf000000, 0x0c000000, true, false},
	{"SIMD&FP register (literal)", 0x3f000000, 0x1c000000, false, false},
	/* RCpc and newer classes, UNDEFINED on Armv8.0 */
	{"after the literals, bit 24 set", 0x3f000000, 0x19000000, true, false},
};

/* A random encoding of ldst_classes[k]. */
static uint32_t ldst_encoding(unsigned k)
{
	const InsnClass *cl = &ldst_classes[k];
	uint32_t insn = ((uint32_t)rnd() & ~cl->mask) | cl->value;
	uint64_t r = rnd();

	for (unsigned i = 0; cl->regs && i < 4; i++) {
		static const unsigned at[4] = {0, 5, 10, 16};

		if (((r >> (2 * i)) & 3) == 0)
			insn |= 31u << at[i];
	}
	return insn;
}

/*
 * Whether the last run took the exception of an UNDEFINED instruction at
 * CODE to EL1. With PSTATE.SP set its vector is sync_handler's, whose
 * first instruction raises none.
 */
static bool undefined_at_el1(const Pair *p)
{
	const Arm64Cpu *c = p->interp.c[0];

	return c->sys.esr[1] != 0 && EC(c->sys.esr[1]) == 0 &&
	       c->sys.elr[1] == CODE;
}

#define LDST_ENCODINGS 64

static void test_loads_stores(void)
{
	Pair p;

	ldst_init(&p);
	for (unsigned k = 0; k < ARRAY_SIZE(ldst_classes); k++) {
		int failures = test_failures;

		for (unsigned i = 0; i < LDST_ENCODINGS; i++) {
			uint32_t insn = ldst_encoding(k);
			bool undef = false;

			BOTH(&p, s, put(s, CODE, &insn, 1));
			jit_cache_flush(p.jit.jit);
			for (unsigned el = 0; el < 4; el++) {
				for (unsigned n = 0; n < 4; n++) {
					LdstState st;

					ldst_state(&p, &st, el, n & 1, n & 2);
					for (int rep = 0; rep < 2; rep++) {
						if (rep == 1)
							ldst_refill(&p);
						ldst_apply(&p, &st);
						run_same(&p, 2, insn, __LINE__);
						if (el == 1 && rep == 0 && n == 1)
							undef = undefined_at_el1(&p);
					}
				}
			}
			check_native(&p, 1, false, insn, ldst_classes[k].covered && !undef);
			check_native(&p, 1, true, insn, ldst_classes[k].covered && !undef);
		}
		if (test_failures != failures)
			fprintf(stderr, "class %s: %d failures\n", ldst_classes[k].name,
			        test_failures - failures);
	}
	pair_free(&p);
}

#define LDR_X0_X1 0xf9400020      /* ldr x0, [x1] */
#define LDUR_X0_X1_1 0xf8401020   /* ldur x0, [x1, #1] */
#define LDRB_W0_X1_1 0x39400420   /* ldrb w0, [x1, #1] */
#define LDURH_W0_X1_1 0x78401020  /* ldurh w0, [x1, #1] */
#define LDRH_W0_X1_2 0x79400420   /* ldrh w0, [x1, #2] */
#define LDR_X0_SP 0xf94003e0      /* ldr x0, [sp] */
#define LDP_X0_X2_X1 0xa9400820   /* ldp x0, x2, [x1] */
#define LDP_W0_W2_X1 0x29400820   /* ldp w0, w2, [x1] */
#define STR_X0_X1 0xf9000020      /* str x0, [x1] */
#define STP_X0_X2_X1 0xa9000820   /* stp x0, x2, [x1] */
#define LDXR_X3_X4 0xc85f7c83     /* ldxr x3, [x4] */
#define LDTR_X2_X1 0xf8400822     /* ldtr x2, [x1] */
#define LDR_X2_X3 0xf9400062      /* ldr x2, [x3] */
#define LDR_X0_X9 0xf9400120      /* ldr x0, [x9] */
#define LDR_X0_LIT8 0x58000040    /* ldr x0, . + 8 */
#define PRFM_X1 0xf9800020        /* prfm pldl1keep, [x1] */
#define LDRB_W0_SP 0x394003e0     /* ldrb w0, [sp] */
#define LDR_X0_X1_8 0xf8408420    /* ldr x0, [x1], #8 */
#define LDR_X1_X1_8 0xf8408421    /* ldr x1, [x1], #8 */
#define STR_X1_X1_8 0xf8008c21    /* str x1, [x1, #8]! */
#define LDTR_X2_X1_8 0xf8408822   /* ldtr x2, [x1, #8] */
#define MOVZ_X0_16 0xd2800200     /* movz x0, #16 */
#define LDR_X2_X1_X0 0xf8606822   /* ldr x2, [x1, x0] */
#define LDR_X0_UXTW 0xf8634820    /* ldr x0, [x1, w3, uxtw] */
#define LDR_X0_SXTW 0xf863c820    /* ldr x0, [x1, w3, sxtw] */
#define LDR_X0_LITM8 0x58ffffc0   /* ldr x0, . - 8 */
#define LDR_X0_LIT512K 0x58400000 /* ldr x0, . + 0x80000 */
#define LDRSW_X0_LIT0 0x98000000  /* ldrsw x0, . (itself: negative) */
#define STR_X8_X1 0xf9000028      /* str x8, [x1] */
#define LDPSW_X0_X2_X1 0x69400820 /* ldpsw x0, x2, [x1] */

/*
 * Blocks of loads and stores whose second run takes the slow path a known
 * number of times: the checks of the code, one by one. At EL1 with
 * stage 1 translation unless said; SCTLR_ELx.A and SA clear.
 */
typedef struct FastCase {
	const char *name;
	uint32_t code[3]; /* B_SELF after them */
	unsigned el;
	bool mmu;
	uint64_t x1, x3, sp;
	unsigned slow;
} FastCase;

#define PAGE (DATA + 0x2000)

static const FastCase fast_cases[] = {
	{"aligned", {LDR_X0_X1}, 1, true, PAGE, 0, 0, 0},
	{"aligned, MMU off", {LDR_X0_X1}, 1, false, PAGE, 0, 0, 0},
	{"aligned, EL3", {LDR_X0_X1}, 3, false, PAGE, 0, 0, 0},
	{"aligned, EL0", {LDR_X0_X1}, 0, true, PAGE, 0, 0, 0},
	{"EL0, no access", {LDR_X0_X1}, 0, true, DATA_EL1, 0, 0, 1},
	{"unaligned", {LDUR_X0_X1_1}, 1, true, PAGE, 0, 0, 1},
	{"byte", {LDRB_W0_X1_1}, 1, true, PAGE, 0, 0, 0},
	{"halfword, unaligned", {LDURH_W0_X1_1}, 1, true, PAGE, 0, 0, 1},
	{"halfword", {LDRH_W0_X1_2}, 1, true, PAGE, 0, 0, 0},
	{"SP", {LDR_X0_SP}, 1, true, 0, 0, PAGE, 0},
	{"SP not aligned to 16", {LDR_X0_SP}, 1, true, 0, 0, PAGE + 8, 1},
	{"pair", {LDP_X0_X2_X1}, 1, true, PAGE, 0, 0, 0},
	{"pair at a page's end", {LDP_X0_X2_X1}, 1, true, PAGE + 0xff0, 0, 0, 0},
	{"pair across pages", {LDP_X0_X2_X1}, 1, true, PAGE + 0xff8, 0, 0, 1},
	{"pair of W", {LDP_W0_W2_X1}, 1, true, PAGE + 0xff8, 0, 0, 0},
	{"pair of W across", {LDP_W0_W2_X1}, 1, true, PAGE + 0xffc, 0, 0, 1},
	{"pair, unaligned", {LDP_W0_W2_X1}, 1, true, PAGE + 2, 0, 0, 1},
	{"store", {STR_X0_X1}, 1, true, PAGE, 0, 0, 0},
	{"store pair", {STP_X0_X2_X1}, 1, true, PAGE + 0xff0, 0, 0, 0},
	{"store, read-only", {STR_X0_X1}, 1, true, DATA_RO, 0, 0, 1},
	{"store, monitor", {LDXR_X3_X4, STR_X0_X1}, 1, true, PAGE, 0, 0, 1},
	{"another EL", {LDR_X0_X1, LDTR_X2_X1}, 1, true, PAGE, 0, 0, 2},
	{"another VA", {LDR_X0_X1, LDR_X2_X3}, 1, true, PAGE, ALIAS + PAGE, 0, 2},
	{"the same page", {LDR_X0_X1, LDR_X2_X3}, 1, true, PAGE, PAGE + 8, 0, 0},
	{"MMIO", {LDR_X0_X9}, 1, true, 0, 0, 0, 1},
	{"MMIO after two", {ADD_X5, ADD_X5, LDR_X0_X9}, 3, false, 0, 0, 0, 1},
	{"literal", {LDR_X0_LIT8}, 1, true, 0, 0, 0, 0},
	{"prefetch", {PRFM_X1}, 3, false, 0x20000000, 0, 0, 0},
	{"odd page", {LDR_X0_X1}, 1, true, PAGE + 0x1000, 0, 0, 0},
	{"byte, SP not aligned to 16", {LDRB_W0_SP}, 1, true, 0, 0, PAGE + 1, 1},
	{"post-indexed", {LDR_X0_X1_8}, 1, true, PAGE, 0, 0, 0},
	{"post-indexed, base loaded", {LDR_X1_X1_8}, 1, true, PAGE, 0, 0, 0},
	{"pre-indexed, base stored", {STR_X1_X1_8}, 1, true, PAGE, 0, 0, 0},
	{"unprivileged, EL0", {LDTR_X2_X1_8}, 0, true, PAGE, 0, 0, 0},
	{"register X0", {MOVZ_X0_16, LDR_X2_X1_X0}, 1, true, PAGE, 0, 0, 0},
	{"register, UXTW", {LDR_X0_UXTW}, 1, true, PAGE, 0x180, 0, 0},
	{"register, SXTW", {LDR_X0_SXTW}, 1, true, PAGE + 0x10, 0xfffffff8, 0, 0},
	{"literal before", {LDR_X0_LITM8}, 1, true, 0, 0, 0, 0},
	{"literal 512KB on", {LDR_X0_LIT512K}, 1, true, 0, 0, 0, 0},
	{"LDRSW literal", {LDRSW_X0_LIT0}, 1, true, 0, 0, 0, 0},
	{"LDPSW", {STR_X8_X1, LDPSW_X0_X2_X1}, 1, true, PAGE, 0, 0, 0},
};

/* Run the block of f, the second time with the count of its slow paths. */
static void fast_case(Pair *p, const FastCase *f)
{
	uint32_t code[4];
	unsigned n = 0;
	LdstState st = {.el = f->el, .sp_sel = true};

	while (n < 3 && f->code[n] != 0)
		code[n] = f->code[n], n++;
	code[n] = B_SELF;
	BOTH(p, s, put(s, CODE, code, n + 1));
	jit_cache_flush(p->jit.jit);
	for (unsigned i = 0; i < 31; i++)
		st.x[i] = UINT64_C(0x1111111111111111) * (i + 1);
	st.x[1] = f->x1;
	st.x[3] = f->x3;
	st.x[4] = DATA + 0x5000;
	st.x[9] = PROBE;
	st.sp[f->el] = f->sp;
	random_state(p, f->el, true);
	BOTH(p, s, {
		Arm64Cpu *c = s->c[0];

		for (unsigned e = 1; e < 4; e++)
			c->sys.sctlr[e] &= ~(uint64_t)(SCTLR_CHECKS | SCTLR_M);
		if (f->mmu) /* C too: the monitor of LDXR needs it */
			c->sys.sctlr[1] |= SCTLR_M | SCTLR_C;
		c->sys.tcr[1] = TCR_EL1_WALK;
		arm64_tlb_flush(c);
		c->pc = WARM;
	});
	st.daif = p->interp.c[0]->daif;
	run_same(p, 1, B_SELF, __LINE__);
	ldst_apply(p, &st);
	run_same(p, n + 1, code[0], __LINE__);

	uint64_t slow = p->jit.jit->slow;

	ldst_refill(p);
	ldst_apply(p, &st);
	run_same(p, n + 1, code[0], __LINE__);
	if (p->jit.jit->slow - slow != f->slow) {
		fprintf(stderr, "%s: %" PRIu64 " slow paths, not %u\n", f->name,
		        p->jit.jit->slow - slow, f->slow);
		test_failures++;
	}
	if (p->jit.c[0]->pc != CODE + 4 * n && f->slow == 0) {
		fprintf(stderr, "%s: at 0x%" PRIx64 "\n", f->name, p->jit.c[0]->pc);
		test_failures++;
	}
}

static void test_fast_path(void)
{
	Pair p;

	ldst_init(&p);
	for (size_t i = 0; i < ARRAY_SIZE(fast_cases); i++)
		fast_case(&p, &fast_cases[i]);
	pair_free(&p);
}

/*
 * A store to a page that the write page cache held when a block was
 * translated from it since: the entry is still there, without its host
 * memory, and the store takes the slow path, which drops the block.
 */
static void test_watched_store(void)
{
	static const uint32_t code[] = {STR_X0_X1, B_SELF};
	uint32_t b_self = B_SELF;
	uint64_t other = CODE + 0x1000;
	const Arm64Page *entry;
	LdstState st = {.el = 3, .sp_sel = true};
	Pair p;

	ldst_init(&p);
	BOTH(&p, s, put(s, CODE, code, 2));
	BOTH(&p, s, put(s, other, &b_self, 1));
	st.x[0] = 0x0123456789abcdef;
	st.x[1] = other + 0x800;
	random_state(&p, 3, true);
	st.daif = p.interp.c[0]->daif;
	BOTH(&p, s, s->c[0]->pc = WARM);
	run_same(&p, 1, B_SELF, __LINE__);
	ldst_apply(&p, &st);
	run_same(&p, 2, STR_X0_X1, __LINE__); /* fills the entry */
	entry = &p.jit.c[0]->pages[ARM64_PAGE_WRITE]
	                          [(other >> 12) & (ARM64_PAGE_ENTRIES - 1)];
	CHECK_EQ(entry->va, other);
	CHECK(entry->host != NULL);

	/* The interpreter fetches B_SELF there, then the JIT translates it. */
	BOTH(&p, s, s->c[0]->pc = other);
	run_same(&p, 1, B_SELF, __LINE__);
	run_same(&p, 1, B_SELF, __LINE__);
	CHECK_EQ(entry->va, other);
	CHECK(entry->host == NULL);

	uint64_t slow = p.jit.jit->slow, dropped = p.jit.jit->dropped;

	st.x[0] = 0xfedcba9876543210;
	ldst_apply(&p, &st);
	run_same(&p, 2, STR_X0_X1, __LINE__);
	CHECK_EQ(p.jit.jit->slow, slow + 1);
	CHECK_EQ(p.jit.jit->dropped, dropped + 1);
	CHECK_EQ(load_le64(bus_ram_pointer(p.jit.m->bus, other + 0x800, 8)),
	         0xfedcba9876543210);
	pair_free(&p);
}

/*
 * Blocks of loads and stores mixed with data processing and with loads
 * of the probe's time, which counts the instructions before them, in the
 * state of a load or store at EL1 or EL3: each run twice in full, then
 * in small turns.
 */
static void test_ldst_blocks(void)
{
	static const uint64_t turns[] = {1, 2, 3, 5, 7};
	Pair p;

	ldst_init(&p);
	for (unsigned t = 0; t < 300; t++) {
		uint32_t code[17];
		unsigned n = 0, len = 2 + (unsigned)(rnd() % 15);
		unsigned el = rnd() & 1 ? 1 : 3;
		LdstState st;

		while (n + 1 < len) {
			switch (rnd() % 6) {
			case 0:
				code[n++] = LDR_X0_X9;
				break;
			case 1:
				code[n++] = encoding((unsigned)(rnd() % DP_CLASSES));
				break;
			default:
				/* The covered classes. */
				code[n++] = ldst_encoding((unsigned)(rnd() % 10));
				break;
			}
		}
		code[n++] = B_SELF;
		BOTH(&p, s, put(s, CODE, code, n));
		jit_cache_flush(p.jit.jit);
		ldst_state(&p, &st, el, rnd() & 1, rnd() & 1);
		st.x[9] = PROBE;
		for (int rep = 0; rep < 2; rep++) {
			ldst_apply(&p, &st);
			run_same(&p, n, code[0], __LINE__);
		}
		ldst_apply(&p, &st);
		for (unsigned i = 0; i < ARRAY_SIZE(turns); i++)
			run_same(&p, turns[i], code[0], __LINE__);
	}
	pair_free(&p);
}

/*
 * Chaining (performance phase 3e.2): an exit of a block to a fixed
 * address goes on to the block that it is linked to, without the
 * dispatcher, while that block is the one the dispatcher would find.
 */

/* One turn of n instructions on both sides; compares them after it. */
static MachineStop turn(Pair *p, uint64_t n, int line)
{
	MachineStop a = machine_run(p->interp.m, n);
	MachineStop b = machine_run(p->jit.m, n);

	if (a != b) {
		fprintf(stderr, "line %d: stops %d / %d\n", line, (int)a, (int)b);
		test_failures++;
	}
	same(p, line);
	return a;
}

#define TURN(p, n) turn(p, n, __LINE__)

/*
 * The loop: the block at CODE + 4 goes to the loop's block at CODE + 8,
 * which goes to itself until the loop ends, then to the block of the WFI,
 * which would go on past its 64 instructions. An exit is linked when it
 * is first taken; the dispatcher calls the loop's block twice, before
 * and after its exit to itself is linked, and each other block once.
 */
static void test_chain_loop(void)
{
	const JitBlock *a, *b, *w;
	Pair p;

	PAIR_INIT(&p, 1, loop);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	a = block(&p, CODE + 4);
	b = block(&p, CODE + 8);
	w = block(&p, CODE + 20);
	CHECK(a != NULL && b != NULL && w != NULL);
	if (a != NULL && b != NULL && w != NULL) {
		CHECK(a->exits[0].va == CODE + 8 && a->exits[0].link == b);
		CHECK(a->exits[1].va == CODE + 20 && a->exits[1].link == NULL);
		CHECK(b->exits[0].va == CODE + 8 && b->exits[0].link == b);
		CHECK(b->exits[1].va == CODE + 20 && b->exits[1].link == w);
		CHECK(w->exits[0].va == CODE + 20 + 4 * 64);
		CHECK(w->exits[0].link == NULL && w->exits[1].va == 0);
	}
	CHECK_EQ(p.jit.jit->links, 3);
	CHECK_EQ(p.jit.jit->calls, 4);
	CHECK(p.jit.c[0]->jit_exit == NULL);
	pair_free(&p);
}

/* A loop of one block of three instructions that goes to itself. */
static const uint32_t room[] = {
	ADD_X0,     /* add x0, x0, #1 */
	ADD_X0,     /* 1: add x0, x0, #1 */
	0x91000421, /* add x1, x1, #1 */
	0x17fffffe, /* b 1b */
};

/*
 * A block that an exit enters runs only when the turn has room for all
 * of it, as one that the dispatcher calls: in turns of every length the
 * sides stay alike. In a turn of 3 * k instructions from the loop, the
 * dispatcher calls its block once, which goes to itself k - 1 times.
 */
static void test_chain_room(void)
{
	Pair p;

	for (uint64_t n = 1; n <= 70; n++) {
		PAIR_INIT(&p, 1, room);
		for (int i = 0; i < 12; i++)
			TURN(&p, n);
		pair_free(&p);
	}

	PAIR_INIT(&p, 1, room);
	/* The interpreter's ADD, the block called twice: linked between. */
	TURN(&p, 7);
	CHECK_EQ(p.jit.jit->calls, 2);
	CHECK_EQ(p.jit.jit->links, 1);
	CHECK_EQ(p.jit.c[0]->pc, CODE + 4);
	for (uint64_t k = 1; k <= 5; k++) {
		TURN(&p, 3 * k);
		CHECK_EQ(p.jit.jit->calls, 2 + k);
	}
	CHECK_EQ(p.jit.c[0]->x[1], 2 + 15);
	CHECK_EQ(p.jit.jit->links, 1);
	pair_free(&p);
}

/*
 * A store to the probe raises the IRQ in the middle of a loop whose
 * blocks go to each other: the block stops after it, and the dispatcher
 * takes the interrupt before the next instruction, as the interpreter.
 */
static const uint32_t irq_chain[] = {
	X9_PROBE,   /* movz x9, #0x1000, lsl #16 */
	0x52800021, /* mov w1, #1 */
	0xd50342ff, /* msr daifclr, #2 */
	0xd2800282, /* mov x2, #20 */
	ADD_X5,     /* 1: add x5, x5, #1 */
	0xd1000442, /* sub x2, x2, #1 */
	0xf100285f, /* cmp x2, #10 */
	0x54000041, /* b.ne 2f */
	0xb9000521, /* str w1, [x9, #4] */
	0xb5ffff62, /* 2: cbnz x2, 1b */
	WFI,        /* wfi */
};

static void test_chain_irq(void)
{
	Pair p;

	for (int run = 0; run < 2; run++) {
		PAIR_INIT(&p, 1, irq_chain);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[6], 10);
		CHECK_EQ(p.jit.c[0]->x[11], 1);
		CHECK_EQ(p.jit.c[0]->x[5], 20);
		if (run == 1)
			CHECK_EQ(p.jit.jit->links, 5);
		pair_free(&p);
	}
}

/*
 * The loop goes to f, in the next page, through a B whose exit is linked
 * to f's block. Halfway, a store from the loop's page writes a new ADD at
 * f: f's block is dropped, so the B goes to the dispatcher, which
 * translates f again and links the exit to the new block.
 */
#define F_PAGE (CODE + 0x1000)

static const uint32_t drop_loop[] = {
	0xd2a00103, /* movz x3, #0x8, lsl #16 */
	0xf2820003, /* movk x3, #0x1000: f */
	0x18000122, /* ldr w2, 4f */
	0xd2800141, /* mov x1, #10 */
	0x140003fc, /* 1: b f */
	0xd1000421, /* 2: sub x1, x1, #1 */
	0xf100143f, /* cmp x1, #5 */
	0x54000041, /* b.ne 3f */
	0xb9000062, /* str w2, [x3] */
	0xb5ffff61, /* 3: cbnz x1, 1b */
	WFI,        /* wfi */
	0x91019000, /* 4: add x0, x0, #100 */
};

static const uint32_t drop_f[] = {
	ADD_X0,     /* f: add x0, x0, #1 */
	0x17fffc04, /* b 2b */
};

static void test_chain_drop(void)
{
	Pair p;

	for (int run = 0; run < 2; run++) {
		const JitBlock *b, *f;

		PAIR_INIT(&p, 1, drop_loop);
		BOTH(&p, s, put(s, F_PAGE, drop_f, ARRAY_SIZE(drop_f)));
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[0], 5 + 5 * 100);
		b = block(&p, CODE + 16);
		f = block(&p, F_PAGE);
		CHECK(b != NULL && f != NULL && b->exits[0].link == f);
		if (run == 1)
			CHECK_EQ(p.jit.jit->dropped, 2); /* f's, and the B's after f */
		pair_free(&p);
	}
}

/*
 * An exit to another page goes on to its block only while the core's
 * fetch page cache maps the target's page as for that block: the VA of
 * the entry, its Exception level, the block's page. The entry of T's
 * page is written as a fetch that translated T would leave it
 * (arm64_page_fill(); the MMU is off): T's block comes from Y, while T
 * itself, where the interpreter fetches without that entry, holds other
 * code. A and T's block go to each other. Between turns, the entry
 * changes, and A, linked to Y's block, must go where the interpreter
 * goes; on two cores that map T each its own way, the links are shared.
 * T is the next page, or page 0x7e: its number has no bit in common
 * with A's, nor its entry in a page cache (0x7e) with A's (0x80).
 */
#define PG_T (CODE + 0x1000)  /* the next page */
#define PG_T2 (CODE - 0x2000) /* page 0x7e, under A's page 0x80 */
#define PG_Y (CODE + 0x3000)  /* its code adds 1 */
#define PG_Z (CODE + 0x4000)  /* adds 1000 */
/* The same entry of a page cache as t. */
#define PG_FAR(t) ((t) + ((uint64_t)ARM64_PAGE_ENTRIES << 12))

/* B at from, to to. */
static uint32_t b_to(uint64_t from, uint64_t to)
{
	return 0x14000000 | (uint32_t)(((to - from) >> 2) & 0x3ffffff);
}

/* The fetch page cache of core on both sides: va at el gives pa. */
static void map_fetch(Pair *p, unsigned core, uint64_t va, unsigned el,
                      uint64_t pa)
{
	BOTH(p, s,
	     CHECK(arm64_page_fill(s->c[core], ARM64_PAGE_FETCH, va, el, pa,
	                           0xff) != NULL));
}

/*
 * A, at CODE, adds 1 to x1 and goes to T, at t; the code at T, Y and Z,
 * which runs at t, adds 100, 1 and 1000 to x0 and goes back to A.
 */
static void pages_init(Pair *p, unsigned cores, uint64_t t)
{
	static const uint32_t adds[] = {0x91019000 /* add x0, x0, #100 */, ADD_X0,
	                                0x910fa000 /* add x0, x0, #1000 */};
	const uint64_t pas[] = {t, PG_Y, PG_Z};
	const uint32_t a[] = {0x91000421 /* add x1, x1, #1 */, b_to(CODE + 4, t)};

	pair_init(p, cores, a, ARRAY_SIZE(a), 1 << 20, 1024);
	for (int i = 0; i < 3; i++) {
		const uint32_t code[] = {adds[i], b_to(t + 4, CODE)};

		BOTH(p, s, put(s, pas[i], code, ARRAY_SIZE(code)));
	}
}

static void test_chain_pages(void)
{
	static const uint64_t added[] = {1, 100, 100, 1000, 100};
	static const uint64_t ts[] = {PG_T, PG_T2};
	uint64_t x0;
	Pair p;

	for (int run = 0; run < 10; run++) {
		uint64_t t = ts[run / 5];
		const JitBlock *a, *y;
		uint64_t calls;

		pages_init(&p, 1, t);
		map_fetch(&p, 0, t, 3, PG_Y);
		TURN(&p, 41);
		a = block(&p, CODE);
		y = jit_cache_find(p.jit.jit, PG_Y, t, ARM64_JIT_FLAGS(3, 1));
		CHECK(a != NULL && y != NULL && a->exits[0].link == y);
		CHECK_EQ(p.jit.jit->links, 3);
		CHECK_EQ(p.jit.jit->calls, 4);
		switch (run % 5) {
		case 1: /* another page in T's entry */
			map_fetch(&p, 0, PG_FAR(t), 3, PG_Y);
			break;
		case 2: /* T's page at another Exception level */
			map_fetch(&p, 0, t, 2, PG_Y);
			break;
		case 3: /* T's page mapped to another page */
			map_fetch(&p, 0, t, 3, PG_Z);
			break;
		case 4: /* emptied, as by a TLBI */
			BOTH(&p, s, arm64_tlb_flush(s->c[0]));
			break;
		}
		BOTH(&p, s, s->c[0]->pc = CODE);
		x0 = p.jit.c[0]->x[0];
		calls = p.jit.jit->calls;
		TURN(&p, 4);
		CHECK_EQ(p.jit.c[0]->x[0] - x0, added[run % 5]);
		CHECK_EQ(p.jit.jit->calls - calls, run % 5 == 0 ? 1 : 2);
		pair_free(&p);
	}

	/*
	 * Core 1 maps T to Y, core 0 to T's own page; each core runs a slice
	 * in turn.
	 */
	pages_init(&p, 2, PG_T);
	map_fetch(&p, 1, PG_T, 3, PG_Y);
	for (int i = 0; i < 6; i++)
		TURN(&p, 2345);
	/* As many T as A, or one less; core 0 adds 100s, core 1 1s. */
	x0 = p.jit.c[0]->x[0] / 100;
	CHECK(p.jit.c[0]->x[0] % 100 == 0 && x0 > 0);
	CHECK(x0 <= p.jit.c[0]->x[1] && x0 + 1 >= p.jit.c[0]->x[1]);
	x0 = p.jit.c[1]->x[0];
	CHECK(x0 > 0 && x0 <= p.jit.c[1]->x[1] && x0 + 1 >= p.jit.c[1]->x[1]);
	CHECK(p.jit.jit->links > 4); /* each core links A to its own block */
	pair_free(&p);
}

/*
 * An exit that left without a link is linked to the next block that the
 * dispatcher finds only when that is the exit's block: at its address,
 * for the same flags, in the same page for an exit within its page. The
 * B at CODE + 4 leaves at the end of a turn; before the next, the PC, the
 * flags or the page of the code change, and the block found then must
 * not be linked: back to the first state, the B goes to 1f.
 */
#define LK_T (CODE + 0x80c)  /* past half a page: its bit 11 differs */
#define LK_Y (CODE + 0x1000) /* the next page */

static const uint32_t lk_code[] = {
	0x91000421, /* add x1, x1, #1 */
	0x14000202, /* b 1f */
	0x91000442, /* add x2, x2, #1 */
	WFI,        /* wfi */
};
static const uint32_t lk_t[] = {
	0x910003e3, /* 1: mov x3, sp */
	ADD_X0,     /* add x0, x0, #1 */
	WFI,        /* wfi */
};
static const uint32_t lk_y[] = {0x91019000 /* add x0, x0, #100 */, WFI};

static void test_chain_link(void)
{
	Pair p;

	for (int run = 0; run < 4; run++) {
		const JitBlock *a;

		PAIR_INIT(&p, 1, lk_code);
		BOTH(&p, s, put(s, LK_T, lk_t, ARRAY_SIZE(lk_t)));
		BOTH(&p, s, put(s, LK_Y + (LK_T & 0xfff), lk_y, ARRAY_SIZE(lk_y)));
		BOTH(&p, s, s->c[0]->sp_el[0] = 0x1000);
		BOTH(&p, s, s->c[0]->sp_el[3] = 0x3000);
		TURN(&p, 1); /* the interpreter's ADD fills the page cache */
		TURN(&p, 1); /* the B's block leaves by its exit, not linked */
		a = block(&p, CODE + 4);
		CHECK(a != NULL && p.jit.c[0]->jit_exit == &a->exits[0]);
		switch (run) {
		case 1: /* another address */
			BOTH(&p, s, s->c[0]->pc = CODE + 8);
			break;
		case 2: /* other flags */
			BOTH(&p, s, s->c[0]->sp_sel = false);
			break;
		case 3: /* another page */
			map_fetch(&p, 0, CODE, 3, LK_Y);
			break;
		}
		CHECK_EQ(TURN(&p, 200), MACHINE_STOP_IDLE);
		CHECK(p.jit.c[0]->jit_exit == NULL);
		if (a != NULL) {
			CHECK(a->exits[0].link == (run == 0 ? block(&p, LK_T) : NULL));
			CHECK(run == 0 || a->exits[0].link == NULL);
		}
		CHECK_EQ(p.jit.jit->links, run == 0 ? 1 : 0);

		BOTH(&p, s, s->c[0]->sp_sel = true);
		map_fetch(&p, 0, CODE, 3, CODE);
		resume(&p, 0, CODE + 4);
		CHECK_EQ(TURN(&p, 200), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[3], 0x3000);
		CHECK_EQ(p.jit.jit->links, 1);
		pair_free(&p);
	}
}

/*
 * A block that ends at the end of its page, or after 64 instructions,
 * goes on to the next instruction through an exit, also to another
 * page. The last instruction of such a block may be the interpreter's:
 * when it raises an exception, the block ends without its exit.
 */
static const uint32_t fall_loop[] = {
	ADD_X0,     /* 1: add x0, x0, #1, at 0x80ff0 */
	ADD_X0,     /* add x0, x0, #1 */
	ADD_X0,     /* add x0, x0, #1 */
	ADD_X0,     /* add x0, x0, #1 */
	0xd1000421, /* sub x1, x1, #1, at 0x81000 */
	0xb5ffff61, /* cbnz x1, 1b */
	WFI,        /* wfi */
};
static const uint32_t fall_udf[] = {
	ADD_X0, /* at 0x80ff4 */
	ADD_X0, /* add x0, x0, #1 */
	UDF,    /* udf #0, the last of the page */
	ADD_X0, /* add x0, x0, #1 */
	WFI,    /* wfi */
};

/*
 * Both exits of the CBZ at the end of the page go to other pages. The
 * fetch page cache maps the page first, so that the first fetch makes a
 * block rather than leaving it to the interpreter.
 */
static const uint32_t fall_cbz[] = {
	0xb4008022, /* cbz x2, 0x82000, at 0x80ffc */
	ADD_X0,     /* add x0, x0, #1 */
	WFI,        /* wfi */
};
static const uint32_t fall_far[] = {
	0x91019000, /* add x0, x0, #100, at 0x82000 */
	WFI,        /* wfi */
};

static void test_chain_fall(void)
{
	uint32_t adds[101];
	Pair p;

	for (int run = 0; run < 2; run++) {
		const JitBlock *q, *s2;

		PAIR_INIT(&p, 1, fall_loop);
		BOTH(&p, s, put(s, 0x80ff0, fall_loop, ARRAY_SIZE(fall_loop)));
		BOTH(&p, s, s->c[0]->pc = 0x80ff0);
		BOTH(&p, s, s->c[0]->x[1] = 5);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[0], 20);
		q = block(&p, 0x80ff0);
		s2 = block(&p, 0x81000);
		CHECK(q != NULL && s2 != NULL && q->exits[0].va == 0x81000);
		CHECK(q != NULL && q->exits[0].link == s2);
		if (run == 1)
			CHECK_EQ(p.jit.jit->links, 4);
		pair_free(&p);
	}

	for (unsigned i = 0; i < 100; i++)
		adds[i] = ADD_X0;
	adds[100] = WFI;
	PAIR_INIT(&p, 1, adds);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	CHECK_EQ(p.jit.c[0]->x[0], 100);
	CHECK(block(&p, CODE + 4) != NULL &&
	      block(&p, CODE + 4)->exits[0].va == CODE + 260 &&
	      block(&p, CODE + 4)->exits[0].link == block(&p, CODE + 260));
	pair_free(&p);

	for (int run = 0; run < 2; run++) {
		PAIR_INIT(&p, 1, fall_udf);
		BOTH(&p, s, put(s, 0x80ff4, fall_udf, ARRAY_SIZE(fall_udf)));
		BOTH(&p, s, s->c[0]->pc = 0x80ff4);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[8], 1);
		CHECK_EQ(p.jit.c[0]->x[0], 3);
		pair_free(&p);
	}

	for (int run = 0; run < 4; run++) {
		const JitBlock *q;

		PAIR_INIT(&p, 1, fall_cbz);
		BOTH(&p, s, put(s, 0x80ffc, fall_cbz, ARRAY_SIZE(fall_cbz)));
		BOTH(&p, s, put(s, 0x82000, fall_far, ARRAY_SIZE(fall_far)));
		map_fetch(&p, 0, CODE, 3, CODE);
		BOTH(&p, s, s->c[0]->pc = 0x80ffc);
		BOTH(&p, s, s->c[0]->x[2] = (uint64_t)(run & 1));
		CHECK_EQ(run & 2 ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[0], run & 1 ? 1 : 100);
		q = block(&p, 0x80ffc);
		CHECK(q != NULL && q->exits[0].va == 0x82000 &&
		      q->exits[1].va == 0x81000);
		pair_free(&p);
	}

	/*
	 * The last instruction of a block that falls to the next page
	 * overflows, which sets x86's OF: the block still has one exit.
	 */
	for (int run = 0; run < 2; run++) {
		const JitBlock *q;

		PAIR_INIT(&p, 1, adds);
		BOTH(&p, s, put(s, 0x80ff8, adds, 3));
		BOTH(&p, s, put(s, 0x81004, &(uint32_t){WFI}, 1));
		map_fetch(&p, 0, CODE, 3, CODE);
		BOTH(&p, s, s->c[0]->pc = 0x80ff8);
		BOTH(&p, s, s->c[0]->x[0] = INT64_MAX - 1);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[0], (uint64_t)INT64_MAX + 2);
		q = block(&p, 0x80ff8);
		CHECK(q != NULL && q->count == 2 && q->exits[0].va == 0x81000 &&
		      q->exits[1].va == 0);
		pair_free(&p);
	}
}

/*
 * A cache of one or two blocks, emptied at most translations: an exit
 * that left without a link while its block was forgotten is linked
 * only as its place holds then (a new block, or the old one, unused).
 */
static void test_chain_flush(void)
{
	static const uint64_t links[] = {1, 3};
	Pair p;

	for (int run = 0; run < 4; run++) {
		size_t blocks = 1 + (run & 1);

		pair_init(&p, 1, loop, ARRAY_SIZE(loop), 1 << 20, blocks);
		CHECK_EQ(run < 2 ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[0], 300);
		CHECK_EQ(p.jit.m->insns, 303);
		if (run < 2) {
			CHECK_EQ(p.jit.jit->flushes, 3 - blocks);
			CHECK_EQ(p.jit.jit->links, links[run]);
		}
		pair_free(&p);
	}
}

/*
 * Indirect exits (performance phase 3e.3): a block that ends with BR, BLR
 * or RET goes on to the block in its core's table entry of the PC, when
 * that is the block that the dispatcher would find.
 */
#define CALL_F (CODE + 0x30)
#define CALL_G (CODE + 0x40)
#define CALL_END (CODE + 0x50)
#define RET 0xd65f03c0
#define BR_X13 0xd61f01a0

/* x1 times: f, then g through X12; then to X13. */
static const uint32_t calls[] = {
	0xd2800003,                                     /* mov x3, #0 */
	0x9400000b,                                     /* 1: bl f */
	BLR_X12,                                        /* blr x12: g */
	0xd1000421,                                     /* sub x1, x1, #1 */
	0xb5ffffa1,                                     /* cbnz x1, 1b */
	BR_X13,                                         /* br x13: the end */
	UDF,        UDF, UDF, UDF,    UDF, UDF, ADD_X0, /* f: add x0, x0, #1 */
	RET,        UDF, UDF, ADD_X5,                   /* g: add x5, x5, #1 */
	RET,        UDF, UDF, WFI,                      /* the end */
};

static void calls_init(Pair *p, unsigned cores, size_t max_blocks, uint64_t n)
{
	pair_init(p, cores, calls, ARRAY_SIZE(calls), 1 << 20, max_blocks);
	for (unsigned i = 0; i < cores; i++) {
		BOTH(p, s, s->c[i]->x[1] = n);
		BOTH(p, s, s->c[i]->x[12] = CALL_G);
		BOTH(p, s, s->c[i]->x[13] = CALL_END);
	}
}

/* The entry of va in the table of c. */
static JitBlock **entry_of(Arm64Cpu *c, uint64_t va)
{
	return &c->jit_table[(va >> 2) & (ARM64_JIT_TABLE - 1)];
}

/*
 * The table of a core of s holds only blocks that its cache keeps since
 * its last flush, each in the entry of its VA.
 */
static bool table_ok(const Side *s, unsigned core)
{
	const JitCache *cache = s->jit;

	for (size_t i = 0; i < ARM64_JIT_TABLE; i++) {
		const JitBlock *b = s->c[core]->jit_table[i];

		if (b != NULL &&
		    (b < cache->blocks || b >= cache->blocks + cache->num_blocks ||
		     ((b->va >> 2) & (ARM64_JIT_TABLE - 1)) != i))
			return false;
	}
	return s->c[core]->jit_flushes == cache->flushes;
}

/*
 * The dispatcher calls each block of the loop once, but for the block of
 * the BL (twice: before its link from the CBNZ, and after) and that of
 * the BR to the end (once): from the second time on, the RETs and the BLR
 * go through the table, whatever the count of calls.
 */
static void test_indirect_calls(void)
{
	static const uint64_t ns[] = {3, 50};
	static const uint64_t vas[] = {CODE + 4, CODE + 8, CODE + 12, CODE + 20,
	                               CALL_F,   CALL_G,   CALL_END};
	Pair p;

	for (int run = 0; run < 2; run++) {
		calls_init(&p, 1, 1024, ns[run]);
		CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[0], ns[run]);
		CHECK_EQ(p.jit.c[0]->x[5], ns[run]);
		CHECK_EQ(p.jit.jit->calls, 8);
		CHECK_EQ(p.jit.jit->links, 3);
		for (size_t k = 0; k < ARRAY_SIZE(vas); k++) {
			const JitBlock *b = block(&p, vas[k]);

			CHECK(b != NULL && *entry_of(p.jit.c[0], vas[k]) == b);
		}
		CHECK(table_ok(&p.jit, 0));
		pair_free(&p);
	}

	/* A chain through indirect exits ends where the turn has no room. */
	for (uint64_t n = 1; n <= 70; n++) {
		calls_init(&p, 1, 1024, 5);
		for (int i = 0; i < 12; i++)
			TURN(&p, n);
		CHECK(table_ok(&p.jit, 0));
		pair_free(&p);
	}
	calls_init(&p, 1, 1024, 5);
	CHECK_EQ(RUN_SMALL(&p), MACHINE_STOP_IDLE);
	pair_free(&p);
}

/*
 * After a first run of the loop, its table entries are changed before a
 * second run from the BL, to a copy of a block that differs in one field
 * that a check reads. In the entry of g, which the BLR's exit reads: the
 * VA (in the same entry), the flags, the page, dropped;
 * the BLR must go to the dispatcher, which calls g's block and puts it
 * back. In the entry of the BL's block, which the dispatcher reads: the
 * VA, the page, the flags, dropped; the dispatcher must find the block
 * itself and put it back. An exact copy there, the dispatcher takes as
 * the block, without the cache's hash.
 */
static void test_indirect_misses(void)
{
	for (int run = 0; run < 10; run++) {
		bool exit = run >= 1 && run <= 4;
		uint64_t va = exit ? CALL_G : CODE + 4;
		const JitBlock *b;
		JitBlock fake;
		uint64_t calls_before;
		Pair p;

		calls_init(&p, 1, 1024, 3);
		CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
		b = block(&p, va);
		CHECK(b != NULL);
		if (b == NULL) {
			pair_free(&p);
			continue;
		}
		fake = *b;
		switch (run) {
		case 1:
		case 5:
			fake.va += 4 * ARM64_JIT_TABLE;
			break;
		case 2:
		case 7:
			fake.flags = ARM64_JIT_FLAGS(3, 0);
			break;
		case 3:
		case 6: /* a block of another page */
			fake.pa ^= 0x1000;
			fake.host += 0x1000;
			break;
		case 4:
		case 8:
			fake.chain = NULL;
			break;
		}
		if (run != 0)
			*entry_of(p.jit.c[0], va) = &fake;
		resume(&p, 0, CODE + 4);
		BOTH(&p, s, s->c[0]->x[1] = 2);
		calls_before = p.jit.jit->calls;
		CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[5], 5);
		CHECK_EQ(p.jit.jit->calls - calls_before, exit ? 2 : 1);
		if (run == 9) {
			CHECK(*entry_of(p.jit.c[0], va) == &fake);
		} else {
			CHECK(*entry_of(p.jit.c[0], va) == b);
			CHECK(table_ok(&p.jit, 0));
		}
		pair_free(&p);
	}
}

/*
 * The BLR goes to g + 2 on the second run, whose entry holds g's block:
 * the PC alignment fault, as the interpreter takes it. The handler goes
 * on at g's RET.
 */
static void test_indirect_misaligned(void)
{
	Pair p;

	calls_init(&p, 1, 1024, 3);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	resume(&p, 0, CODE + 4);
	BOTH(&p, s, s->c[0]->x[1] = 2);
	BOTH(&p, s, s->c[0]->x[12] = CALL_G + 2);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	CHECK_EQ(p.jit.c[0]->x[8], 2);
	CHECK_EQ(p.jit.c[0]->x[5], 3);
	CHECK_EQ(p.jit.c[0]->x[0], 5);
	pair_free(&p);
}

/*
 * test_chain_pages with a BR to T: the indirect exit goes on to the
 * block of T's entry only while the fetch page cache maps T's page as
 * for that block. On the second run, from A or from T itself, where the
 * dispatcher looks in the table first.
 */
static void test_indirect_pages(void)
{
	static const uint64_t added[] = {1, 100, 100, 1000, 100};
	static const uint64_t ts[] = {PG_T, PG_T2};
	const uint32_t a[] = {0x91000421 /* add x1, x1, #1 */, BR_X12};

	for (int run = 0; run < 20; run++) {
		uint64_t t = ts[run / 10 % 2];
		bool from_t = run % 10 >= 5;
		const JitBlock *y;
		uint64_t x0, calls_before;
		Pair p;

		pages_init(&p, 1, t);
		BOTH(&p, s, put(s, CODE, a, ARRAY_SIZE(a)));
		BOTH(&p, s, s->c[0]->x[12] = t);
		map_fetch(&p, 0, t, 3, PG_Y);
		TURN(&p, 41);
		y = jit_cache_find(p.jit.jit, PG_Y, t, ARM64_JIT_FLAGS(3, 1));
		CHECK(y != NULL && *entry_of(p.jit.c[0], t) == y);
		switch (run % 5) {
		case 1: /* another page in T's entry */
			map_fetch(&p, 0, PG_FAR(t), 3, PG_Y);
			break;
		case 2: /* T's page at another Exception level */
			map_fetch(&p, 0, t, 2, PG_Y);
			break;
		case 3: /* T's page mapped to another page */
			map_fetch(&p, 0, t, 3, PG_Z);
			break;
		case 4: /* emptied, as by a TLBI */
			BOTH(&p, s, arm64_tlb_flush(s->c[0]));
			break;
		}
		BOTH(&p, s, s->c[0]->pc = from_t ? t : CODE);
		x0 = p.jit.c[0]->x[0];
		calls_before = p.jit.jit->calls;
		TURN(&p, 4);
		CHECK_EQ(p.jit.c[0]->x[0] - x0, added[run % 5]);
		if (!from_t)
			CHECK_EQ(p.jit.jit->calls - calls_before, run % 5 == 0 ? 1 : 2);
		CHECK(table_ok(&p.jit, 0));
		pair_free(&p);
	}
}

/*
 * A store to the probe in a function raises the IRQ: the function's
 * block stops after it, before its RET, and the dispatcher takes the
 * interrupt, as the interpreter.
 */
static const uint32_t irq_call[] = {
	X9_PROBE,                                   /* movz x9, #0x1000, lsl #16 */
	0x52800021,                                 /* mov w1, #1 */
	0xd50342ff,                                 /* msr daifclr, #2 */
	0xd2800282,                                 /* mov x2, #20 */
	ADD_X5,                                     /* 1: add x5, x5, #1 */
	0xd1000442,                                 /* sub x2, x2, #1 */
	0xf100285f,                                 /* cmp x2, #10 */
	0x54000041,                                 /* b.ne 2f */
	0x94000008,                                 /* bl h */
	0xb5ffff62,                                 /* 2: cbnz x2, 1b */
	WFI,                                        /* wfi */
	UDF,        UDF, UDF, UDF, UDF, 0xb9000521, /* h: str w1, [x9, #4] */
	RET,                                        /* ret */
};

static void test_indirect_irq(void)
{
	Pair p;

	for (int run = 0; run < 2; run++) {
		PAIR_INIT(&p, 1, irq_call);
		CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
		CHECK_EQ(p.jit.c[0]->x[6], 10);
		CHECK_EQ(p.jit.c[0]->x[11], 1);
		CHECK_EQ(p.jit.c[0]->x[5], 20);
		pair_free(&p);
	}
}

/*
 * A flush leaves the blocks that it forgot in their places, with their
 * chains: the tables must be emptied before a block reads them. A cache
 * of one to four blocks, emptied at most translations, on one core and
 * on two that share it; and a flush between turns (as by the machine's
 * reset), after which the loop's blocks are translated again.
 */
static void test_indirect_flush(void)
{
	Pair p;

	for (size_t blocks = 1; blocks <= 4; blocks++)
		for (unsigned cores = 1; cores <= 2; cores++)
			for (int run = 0; run < 2; run++) {
				calls_init(&p, cores, blocks, 5);
				CHECK_EQ(run ? RUN_LONG(&p) : RUN_SMALL(&p), MACHINE_STOP_IDLE);
				for (unsigned i = 0; i < cores; i++)
					CHECK_EQ(p.jit.c[i]->x[0], 5);
				if (cores == 1)
					CHECK(table_ok(&p.jit, 0));
				pair_free(&p);
			}

	calls_init(&p, 1, 1024, 3);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	jit_cache_flush(p.jit.jit);
	resume(&p, 0, CODE + 4);
	BOTH(&p, s, s->c[0]->x[1] = 2);
	CHECK_EQ(RUN_LONG(&p), MACHINE_STOP_IDLE);
	CHECK_EQ(p.jit.jit->translations, 7 + 7);
	CHECK(table_ok(&p.jit, 0));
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
	RUN_TEST(test_image);
	RUN_TEST(test_flag_pairs);
	RUN_TEST(test_interp_flags);
	RUN_TEST(test_blocks);
	RUN_TEST(test_system_mid);
	RUN_TEST(test_mrs);
	RUN_TEST(test_counts);
	RUN_TEST(test_count_traps);
	RUN_TEST(test_loads_stores);
	RUN_TEST(test_fast_path);
	RUN_TEST(test_watched_store);
	RUN_TEST(test_ldst_blocks);
	RUN_TEST(test_chain_loop);
	RUN_TEST(test_chain_room);
	RUN_TEST(test_chain_irq);
	RUN_TEST(test_chain_drop);
	RUN_TEST(test_chain_pages);
	RUN_TEST(test_chain_link);
	RUN_TEST(test_chain_fall);
	RUN_TEST(test_chain_flush);
	RUN_TEST(test_indirect_calls);
	RUN_TEST(test_indirect_misses);
	RUN_TEST(test_indirect_misaligned);
	RUN_TEST(test_indirect_pages);
	RUN_TEST(test_indirect_irq);
	RUN_TEST(test_indirect_flush);
	return test_summary();
}

#else

int main(void)
{
	puts("SKIP: the JIT needs a Linux x86-64 host");
	return 0;
}

#endif
