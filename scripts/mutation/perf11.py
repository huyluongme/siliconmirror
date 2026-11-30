# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Huy Luong Duc

# Longer blocks (performance phase 3e.1): MRS, the hints and the
# barriers no longer end a block (ends_block() in jit.c), and the
# barriers and hints that do nothing have code of their own, none
# (system_nop() in jit_insn.c); the lines changed since 6ecfd10, in the
# working tree.
SNAPSHOT = None
FILES = [
	{"path": p, "lines": "since:6ecfd10"} for p in [
		"src/cpu/arm64/jit_insn.c",
		"src/cpu/arm64/jit.c",
	]]
WORKERS = 3
JOBS = 3
