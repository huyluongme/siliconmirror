# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Huy Luong Duc

# Lazy NZCV (performance phase 3d): the image of PSTATE.NZCV in the x86
# flags' form (jit.h), its conversion at the border (jit.c), the flag
# setters and readers (jit_insn.c), LAHF, SAHF, CMC and ADD AL and the
# host check (x64.c, cache.c); the lines changed since c9d959a, in the
# working tree.
SNAPSHOT = None
FILES = [
	{"path": p, "lines": "since:c9d959a"} for p in [
		"src/cpu/arm64/jit.h",
		"src/cpu/arm64/jit.c",
		"src/cpu/arm64/jit_insn.c",
		"src/cpu/jit/x64.c",
		"src/cpu/jit/cache.c",
	]]
WORKERS = 3
JOBS = 3
