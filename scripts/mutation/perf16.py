# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Huy Luong Duc

# The counter reads (performance phase 3h): the core timer's kept read,
# stepped edge by edge (bcm2836_local.c), the counter's window and the
# inline read path (counter.h, counter.c, machine.h, event.h), and the
# one-call trap check and read (timer.c, jit.c); the lines changed since
# f9fb1ea, in the working tree.
SNAPSHOT = None
FILES = [
	{"path": p, "lines": "since:f9fb1ea"} for p in [
		"src/hw/intc/bcm2836_local.c",
		"src/core/counter.h",
		"src/core/counter.c",
		"src/core/machine.h",
		"src/core/event.h",
		"src/cpu/arm64/timer.c",
		"src/cpu/arm64/jit.c",
	]]
WORKERS = 3
JOBS = 3
