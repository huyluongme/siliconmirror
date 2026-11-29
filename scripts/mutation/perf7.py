# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Huy Luong Duc

# Integer data processing and branches in native code (performance
# phase 3b.1): the new x86 instructions of the emitter, the translation
# of single instructions, the block that catches up the PC and the
# count, the cache key with PSTATE.SP, and the check of a branch target
# against TBI; jit_insn.c whole, the lines changed since 3990140 in the
# others, in the working tree.
SNAPSHOT = None
FILES = [{"path": "src/cpu/arm64/jit_insn.c", "lines": "all"}] + [
	{"path": p, "lines": "since:3990140"} for p in [
		"src/cpu/jit/x64.c",
		"src/cpu/arm64/jit.c",
		"src/cpu/arm64/mmu.c",
		"src/cpu/arm64/internal.h",
		"src/cpu/arm64/cpu.h",
	]]
WORKERS = 3
JOBS = 3
