# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Huy Luong Duc

# The indirect exits (performance phase 3e.3): the core's table of recent
# blocks, the dispatcher's lookup in it and its emptying after a flush,
# the indirect exit of a block that ends with BR, BLR or RET (jit.c), and
# the table in the core (cpu.h); the lines changed since 775e477, in the
# working tree.
SNAPSHOT = None
FILES = [
	{"path": p, "lines": "since:775e477"} for p in [
		"src/cpu/arm64/jit.c",
		"src/cpu/arm64/cpu.h",
	]]
WORKERS = 3
JOBS = 3
