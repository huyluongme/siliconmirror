# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Huy Luong Duc

# Chaining the direct exits (performance phase 3e.2): the exits of a
# block and their checks, the chain's room check, the links that the
# dispatcher writes (jit.c), the branches that leave the PC to the exits
# (jit_insn.c), what a block keeps for the exits of others (cache.c),
# and JMP r64 (x64.c); the lines changed since 0e14ea3, in the working
# tree.
SNAPSHOT = None
FILES = [
	{"path": p, "lines": "since:0e14ea3"} for p in [
		"src/cpu/arm64/jit.c",
		"src/cpu/arm64/jit_insn.c",
		"src/cpu/jit/cache.c",
		"src/cpu/jit/x64.c",
	]]
WORKERS = 3
JOBS = 3
