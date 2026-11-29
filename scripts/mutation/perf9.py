# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Huy Luong Duc

# Performance phase 3b.3: x64_movzx8() removed (unused since 3b.2), and
# op2_rr8() left to SETcc with its ModR/M reg field fixed at 0; the
# lines changed since 01365bd, in the working tree.
SNAPSHOT = None
FILES = [
	{"path": "src/cpu/jit/x64.c", "lines": "since:01365bd"},
]
WORKERS = 3
JOBS = 3
