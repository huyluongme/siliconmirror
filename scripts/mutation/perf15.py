# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Huy Luong Duc

# The page cache (performance phase 3g): 256 entries a kind, and the
# lists of the TLB and page cache entries filled since the TLB last
# emptied, which a flush and a drop of a watched page go through
# (cpu.h, mmu.c, cpu.c); the lines changed since 8addcb7, in the
# working tree.
SNAPSHOT = None
FILES = [
	{"path": p, "lines": "since:8addcb7"} for p in [
		"src/cpu/arm64/cpu.h",
		"src/cpu/arm64/mmu.c",
		"src/cpu/arm64/cpu.c",
	]]
WORKERS = 3
JOBS = 3
