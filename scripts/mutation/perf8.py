# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Huy Luong Duc

# The rest of the integer instructions in native code (performance
# phase 3b.2): the new x86 instructions of the emitter (shifts by CL,
# NEG, MUL, IMUL, DIV, IDIV, CDQ, CMOVcc, BSR, BSWAP), the translation of
# logical immediates, bitfield moves, EXTR, extended registers, ADC and
# SBC, CCMP and CCMN, the CSEL family, divides, shifts by a register,
# the 1 and 3 source instructions, and DecodeBitMasks() made shared; the
# lines changed since 29e1275, in the working tree.
SNAPSHOT = None
FILES = [
	{"path": p, "lines": "since:29e1275"} for p in [
		"src/cpu/arm64/jit_insn.c",
		"src/cpu/jit/x64.c",
		"src/cpu/arm64/dp_imm.c",
	]]
WORKERS = 3
JOBS = 3
