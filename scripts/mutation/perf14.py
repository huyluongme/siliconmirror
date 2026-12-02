# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Huy Luong Duc

# MRS in the JIT (performance phase 3f): the rule for a plain read of a
# system register (sysreg.c), the counter's trap check split from its
# value (timer.c), the block's PSTATE.SP and the counter read from a
# block (jit.c, jit.h), and the MRS a block compiles (jit_insn.c); the
# lines changed since 5d1d567, in the working tree.
SNAPSHOT = None
FILES = [
	{"path": p, "lines": "since:5d1d567"} for p in [
		"src/cpu/arm64/sysreg.c",
		"src/cpu/arm64/timer.c",
		"src/cpu/arm64/jit.c",
		"src/cpu/arm64/jit.h",
		"src/cpu/arm64/jit_insn.c",
	]]
WORKERS = 3
JOBS = 3
