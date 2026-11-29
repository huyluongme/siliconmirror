# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Huy Luong Duc

# Loads and stores in native code (performance phase 3c): the new x86
# instructions of the emitter (MOVZX, MOVSX and MOVSXD from memory, MOV
# of 8 and 16 bits to memory, TEST with an immediate, backward JMP and
# Jcc), the slow paths of jit.c, the translation of the load/store
# register classes, the literal loads and the pairs in jit_insn.c, and
# the decode of the register access made shared in load_store.c; the
# lines changed since 23d35ca, in the working tree.
SNAPSHOT = None
FILES = [
	{"path": p, "lines": "since:23d35ca"} for p in [
		"src/cpu/arm64/jit_insn.c",
		"src/cpu/arm64/jit.c",
		"src/cpu/jit/x64.c",
		"src/cpu/arm64/load_store.c",
	]]
WORKERS = 3
JOBS = 3
