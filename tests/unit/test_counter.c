/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Huy Luong Duc */

/* The system counter's read path and its window (core/counter.h). */

#include <stdint.h>
#include <string.h>

#include "core/counter.h"
#include "test.h"

/* A counter model that counts its reads and gives now + 7. */
static unsigned reads;

static uint64_t fake_read(void *ctx, uint64_t now)
{
	(void)ctx;
	reads++;
	return now + 7;
}

static uint64_t fake_time_of(void *ctx, uint64_t now, uint64_t count)
{
	(void)ctx;
	(void)count;
	return now;
}

static const SystemCounterOps fake_ops = {
	.read = fake_read,
	.time_of = fake_time_of,
};

/* init empties the window, whatever the memory held: reads go to ops. */
static void test_init(void)
{
	SystemCounter sc;

	memset(&sc, 0x55, sizeof sc);
	system_counter_window(&sc, 0, UINT64_MAX, 99); /* all time but the end */
	system_counter_init(&sc, &fake_ops, NULL);
	reads = 0;
	CHECK_EQ(system_counter_read(&sc, 0), 7);
	CHECK_EQ(system_counter_read(&sc, 0x5555555555555555), 0x555555555555555c);
	CHECK_EQ(reads, 2);
	CHECK_EQ(system_counter_read(NULL, 100), 0);
}

/* Reads in the window give its count, the others go to ops. */
static void test_window(void)
{
	SystemCounter sc;

	system_counter_init(&sc, &fake_ops, NULL);
	system_counter_window(&sc, 100, 200, 42);
	reads = 0;
	CHECK_EQ(system_counter_read(&sc, 100), 42);
	CHECK_EQ(system_counter_read(&sc, 150), 42);
	CHECK_EQ(system_counter_read(&sc, 199), 42);
	CHECK_EQ(reads, 0);
	CHECK_EQ(system_counter_read(&sc, 99), 106);
	CHECK_EQ(system_counter_read(&sc, 200), 207);
	CHECK_EQ(system_counter_read(&sc, 0), 7);
	CHECK_EQ(reads, 3);

	/* An empty one, from == until, holds no time. */
	system_counter_window(&sc, 100, 100, 42);
	CHECK_EQ(system_counter_read(&sc, 100), 107);
}

int main(void)
{
	RUN_TEST(test_init);
	RUN_TEST(test_window);
	return test_summary();
}
