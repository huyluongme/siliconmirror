# Performance plan

Agreed 2026-11-14; each step is its own commit after approval. Measure
before and after (numbers in the commit message). Never trade exactness
for speed: the interpreter is the specification. Unmodelled behaviour
still stops the machine.

## Done

- Phase 0: `scripts/bench.sh` (200M-instruction loop; U-Boot to the
  prompt).
- Phase 1: page caches for fetch and data accesses
  (`Arm64Page pages[3][64]`, emptied by `arm64_tlb_flush`), division-free
  counter reads (`util/muldiv.h`). U-Boot to the prompt 73.6 s -> 34.4 s.
- Phase 2: `-clock host` (`backend/clock/host`, `machine_follow_host`):
  U-Boot 2.9 s. The default stays virtual (deterministic tests).
- Before the JIT (2026-11-25): MRS of CNTPCT_EL0 and CNTVCT_EL0 goes
  straight to `arm64_timer_read_count()`, ahead of the table search
  (gprof: the counter path was 20 % of U-Boot to the prompt, 290 M
  reads in 2.54 G instructions). U-Boot to the prompt 37.8 s -> 33.9 s;
  the loop unchanged (noise 1.9-2.1 s).

Baseline then: about 70-110 M instructions/s; QEMU about 1 G/s on the
same loop.

Session times on the owner's machine (release, 2026-11-23): U-Boot
209 s, Linux 118 s, Pi OS 1296 s alone before the DWC2's `SOF`; with
it, and the sessions run 4 at a time, 233 s, 135 s and 1453 s. `SOF`
interrupts the guest every 125 us of virtual time while Linux keeps a
periodic transfer queued (always, with the hub's and the LAN9514's
interrupt endpoints), as on the board.

## Phase 3.0: the profile (2026-11-25, at e0ac2bb)

Host side: gprof (`build/prof`, `-pg`; perf is blocked by
`perf_event_paranoid` 4; give each process its own file with
`GMON_OUT_PREFIX`, or drive's gmon.out overwrites smirror's). Guest
side: a throwaway patch in `step()` that samples (EL, PC, word) every
1024 instructions (bound the hash probe: Pi OS has over 1 M distinct
sampled PCs), U-Boot's PCs mapped through its System.map (relocation
found by matching words), the kernel's read by disassembly.

- Host time in `cpu/arm64`: 88 % (U-Boot + Linux), 92 % (Pi OS); the
  device models 3 % and 0.5 %. The JIT is the right next step.
- U-Boot + Linux session: about 9.1 G guest instructions. 67 % in U-Boot
  at EL2, nearly all waiting: `get_ticks` + `__udelay` 43 % (the 2 s
  autoboot countdown, delays), `bcm2835_send_cmd` 14 % (SD polling).
  Kernel: the 8250 mini UART's `wait_for_xmitr` (LSR & 0x60) 14 %, a
  byte loop testing `\`, `"`, digits and identifiers 13 % (likely the
  trace events' print_fmt update at boot; an inference). 580 M counter
  reads, each through about ten functions (`exec_sysreg` ->
  `access_sysreg` -> `arm64_timer_trap` ... `machine_now`).
- Pi OS session: about 58 G guest instructions, 67 % at EL0, 33 % at
  EL1; about 45 M instructions/s. Flat: the top 1000 PCs hold 15 % of
  EL0 and 20 % of EL1. Mix at both ELs: branches 20 %, loads 19 %,
  stores 9 %, moves and adds 19 %, compares 6-7 %, SIMD/FP under 2 %.
  The same kernel string loop 5 %.
- What it means for the JIT: integer, load/store and branch translation
  (3b, 3c) covers nearly all of it; SIMD can stay with the interpreter.
  The code is large and flat, so translation must be cheap and the
  cache large, and invalidation when pages are reused (exec, exit) must
  be right and fast; maybe translate a block only after it runs N
  times. `ret`/`br` lookups matter (branches 20 %). The busy waits are
  the board's own behaviour and stay: virtual time must pass; a JIT
  makes them cheaper, and a fast path for `MRS CNTPCT/CNTVCT` (also in
  the interpreter) shortens U-Boot's waits.

## Phase 3: JIT (weeks; the owner decides when)

Own design, x86-64 hosts first; the interpreter stays as the reference
and for other hosts.

- Translate A64 basic blocks into x86-64 code in an mmap'd buffer;
  block cache keyed by (PA, EL, regime); a dispatcher, then chaining.
- System instructions, exceptions and rare cases call the interpreter.
- Invalidate on writes to translated pages (dirty tracking in the bus)
  and on TLB flushes.
- Correctness: a differential test mode runs interpreter and JIT on the
  same code and compares states per block; all unit tests in both modes;
  U-Boot and Linux boot.
- Milestones, measured after each: 3a infrastructure ("call the
  interpreter" translation), 3b integer ALU and branches, 3c loads and
  stores with a TLB fast path, 3d lazy NZCV, 3e chaining. Target
  >= 500 M instructions/s.
- Profile first: in Linux's boot, find what is hot (gprof on the release
  build).

## Phase 3a: the design agreed with the owner (2026-11-25)

- 3a.1: an x86-64 emitter and executable memory in `src/cpu/jit/`
  (guest-independent; the `cpu` module). W^X: one memfd mapped twice,
  written through one view and run through the other. Linux x86-64
  only; other hosts keep the interpreter. Unit tests check the bytes
  (Intel SDM vol. 2, checked with GNU as) and run small functions.
  Done (2026-11-25): `x64.c` (push/pop/ret, MOV forms, LEA, the eight
  ALU operations on registers, immediates and memory, TEST, CALL near
  or through RAX, forward JMP/Jcc with labels; a full buffer drops the
  code and sets `full`) and `exec_mem.c`; 79 encodings checked with GNU
  as by `.claude/tools/x64_bytes_check.py`. Shifts, IMUL, SETcc, MOVZX
  and backward jumps come with 3b-3d, when a translation needs them.
  A function that calls into an ExecMem is marked `EXEC_MEM_CALLER`:
  clang's -fsanitize=function (ci-clang) reads a type signature 8 bytes
  before an indirect call's target, which generated code lacks (SEGV at
  the start of the mapping).
- 3a.2: blocks and the dispatcher. A block starts at the PC, stays in
  one 4 KB page of RAM, and ends at a branch, a system instruction, an
  exception-generating one or the page's end; 3a translates each
  instruction into a call of the interpreter. The cache key is
  (PA, VA, EL, flags), found through the fetch page cache (the same
  translation and permission checks as the interpreter); one cache for
  all the cores. Exact virtual time: a block runs only when the slice
  has room for all of it (else `step()` one by one), `executed` counts
  each instruction, interrupts are checked at each block's start and
  after an MMIO access or a system instruction. `-jit on|off`, off by
  default until 3b/3c give the same boot logs.
  Done (2026-11-26): `src/cpu/jit/cache.c` (hash on the PA, 64 MB of
  code and 2^19 blocks for a machine, flush when full) and
  `src/cpu/arm64/jit.c` (at most 64 instructions a block; RBX the core,
  R12 the helper). Refinement of the interrupt rule, exact and simpler:
  a block stops after any instruction that changed `Arm64Cpu.asserted`
  (only devices change it, through an MMIO access); the other inputs of
  the decision (HCR_EL2, SCR_EL3, DAIF, EL) change only through System
  instructions and exceptions, which end blocks. On a fetch page cache
  miss the interpreter steps one instruction (its fetch translates), so
  the JIT never translates addresses itself. `tests/unit/test_arm64_jit.c`
  compares both modes turn by turn. Measured (release, best of 2): the
  loop 2.17 s -> 2.36 s, U-Boot to the prompt 36.8 s -> 42.4 s, same
  output: slower, as expected of calls into the interpreter, since the
  loop's blocks are 2 instructions and each costs a lookup (page cache,
  hash) and an indirect call. 3b's native code and 3e's chaining are
  where the speed comes from.
- 3a.3: invalidation. A page with translated code is watched: the CPU's
  write page cache skips it (entries dropped when it becomes watched),
  and `bus_write`/`bus_write_block` to it (device DMA, other cores, the
  slow path) drop its blocks. Code memory is reused only between
  blocks; full means flush everything. A common technique of dynamic
  translators (general knowledge; no other project's source read).
  Done (2026-11-28): the bus keeps a bit for each 4 KB page of each RAM
  region (`bus_watch_ram()`, `bus_ram_watched()`); a write through
  `bus_write()`/`bus_write_block()` to a watched page ends the watch
  and, after the write, calls the bus's one watcher
  (`bus_set_watcher()`). `jit_cache_create(bus, ...)` makes the cache
  that watcher; `jit_cache_add()` watches the block's page, and a table
  of pages (one entry for each page, its blocks linked) lets a write
  take the page's blocks out of their bucket chains (`dropped` counts
  them). AArch64: `arm64_page_fill()` keeps no write entry for a
  watched page; translating a block drops its page from every core's
  write page cache (`arm64_drop_write_page_all_pes()`); a block stops
  after an instruction that dropped blocks, so code that rewrites its
  own next instructions runs the new ones, as in the interpreter.
  Measured (release): U-Boot then Linux to the shell with `-jit on`,
  the boot log byte-identical to the interpreter's, 193 s against
  157 s. `-jit off` unchanged within noise (best of 3, master then
  this: U-Boot 36.80 -> 36.89 s, loop 2.20 -> 2.08 s). Left for when
  3b measures it: a page that holds code and data written often loses
  its blocks at each write after a run; dropping only the blocks that
  a write overlaps would keep the others.
- 3a.4: unit, bare-metal and session tests in both modes (the boot logs
  must be byte-identical: virtual time shows any difference in the
  instruction count), `scripts/bench.sh`, mutation, docs.
  Done (2026-11-28): `add_guest_test()` (tests/CMakeLists.txt) runs each
  bare-metal program again as `<name>-jit` with `-jit on` where the JIT
  runs (`SMIRROR_TEST_JIT`: Linux x86-64), the two modes of one test
  taking turns (RESOURCE_LOCK: an SD card smirror locks); every session
  of tests/uboot, tests/linux and tests/raspios has a `-jit` twin
  (`SMIRROR_TEST_JIT_MODES`), the hostfwd sessions taking turns on
  their host ports. `scripts/boot-log.sh` boots each chain in both
  modes at once and fails unless the logs are identical (40 min wall
  for both chains, against 27 for the interpreter alone). Raspberry Pi
  OS with `-jit on`, tried for the first time: byte-identical. The
  single-instruction unit tests stay interpreter-only (one instruction
  a turn never holds a block, owner's choice): 3b adds a differential
  test of each translated instruction against the interpreter on many
  states, in test_arm64_jit.c. No C changed, so no mutation run; two
  hand-made faults in jit.c instead: counting each instruction of a
  block twice fails baremetal.timer-jit alone; not stopping a block
  when `asserted` changes passes every bare-metal twin (a late
  interrupt by a few instructions changes nothing they print) and
  fails unit.arm64_jit, which is where that rule is tested.
  Measured (bench.sh, release, best of 3, off -> on): loop 2.27 ->
  2.48 s, U-Boot -clock virtual 37.6 -> 47.1 s, -clock host 3.03 ->
  3.10 s.

## Phase 3b: the plan agreed with the owner (2026-11-28)

Integer data processing and branches get x86-64 code of their own in
`src/cpu/arm64/jit_insn.c`; the rest stays calls of the interpreter.
Three steps, each a task with its mutation run and boot log:

- 3b.1: the framework, the x86 instructions it needs, the differential
  test; ADR/ADRP, ADD/SUB (immediate, shifted register) with and
  without flags, MOVN/MOVZ/MOVK, logical (shifted register), and all
  the branches (B, BL, B.cond, CBZ/CBNZ, TBZ/TBNZ, BR, BLR, RET).
- 3b.2: the rest of the integer instructions: logical (immediate),
  bitfield, EXTR, extended register, ADC/SBC, CCMP/CCMN, CSEL and its
  family, multiplies, divides, variable shifts, REV, CLZ, CLS, RBIT.
  CRC32 stays with the interpreter (x86's CRC32 is CRC-32C only).
- 3b.3: measure, docs.

Choices: the guest's registers stay in `Arm64Cpu` (load, operate,
store); NZCV is computed after each instruction that sets it (lazy
NZCV is 3d): SETcc of SF, ZF, CF (inverted after a subtraction) and OF,
shifted into bits 31:28. A condition is a 16-bit mask from the
interpreter's `nzcv_holds()`, tested with BT on NZCV >> 28. The PC and
`executed` are stored only before a call of the interpreter and at the
block's end. The cache key gains PSTATE.SP (`ARM64_JIT_FLAGS()`), so
SP is a fixed displacement. A PC-relative branch has code of its own
only when `arm64_branch_addr_fixed()`: TBI, which can change while a
block is kept, could not change its target; BR/BLR/RET call
`arm64_branch_addr()`.

- 3b.1 done (2026-11-28): x64.c gained shifts and rotations by an
  immediate, NOT, SETcc (with REX for SPL-DIL), MOVZX r32, r8, BT (27
  encodings checked with GNU as, 106 in all). The block catches up the
  PC and the count before each call of the interpreter and at its end.
  JitBlock.native
  counts the instructions with code of their own. test_arm64_jit.c:
  160 random encodings of each of 18 classes, 6 states at each EL with
  PSTATE.SP alternating and random TBI (edge values half the time),
  checking that `native` is exactly what the interpreter executes at
  EL1 in the 12 classes that jit_insn.c covers (some all UNDEFINED) and
  0 in the 6 it leaves; BR/BLR/RET with each field wrong, and their
  fields under op0 x11 and the exception generating instructions (random
  bits almost never make those fields valid: a mutant of `case 3` lived
  until then); branches at 0x1000 to targets below 0, the
  interpreter's at EL2/EL3 and native at EL0/EL1; the flags for every
  pair of 16 edge values; B.cond for every condition and NZCV; 300
  random blocks mixing code of its own with a literal load, a load of
  the probe's time and UDF. Two lessons of the
  test: flush the cache for each encoding (the blocks of 1024 fill it),
  and keep VBAR_EL1/EL2 off page 0, whose fetch page cache entry is
  CODE's (64 entries). Hand-made faults before the mutation run:
  carry not inverted after SUB (7595 failures), no TBI check on B (530),
  PC not stored before a call (1715), count not added (the loop never
  ends; alarm(60)). Mutation (perf7): 663 of 688 killed, 25 equivalent
  (fields one bit wider where the bit is fixed or masked off, shortcuts
  whose general path is the same, array sizes, the key's packing). It
  found three gaps (BR with opc bit 24 and the other fields valid;
  `movzx edi, sil`; RDI not set before calling `arm64_branch_addr()`,
  which passed because `block_step()` happens to leave the core in RDI:
  `set_nzcv` now uses RDI, so a flag-setting instruction before a BR
  clobbers it, and test_blocks ends blocks with BR/BLR to CODE tagged
  0xff with TBI on) and a MOVZX after SETcc that the shifts make
  useless (removed; `x64_movzx8()` stays for 3b.2's UXTB).
  Measured (bench.sh, release, best of 3, off -> on): loop 2.30 ->
  0.68 s (296 M instructions/s), U-Boot -clock virtual 38.6 -> 32.0 s
  (3a.4: 47.1), -clock host 2.99 -> 2.86 s.
- 3b.2 done (2026-11-29): x64.c gained shifts by CL, NEG, MUL, IMUL
  (one and two operands), DIV, IDIV, CDQ/CQO, CMOVcc, BSR, BSWAP (36
  encodings checked with GNU as, 142 in all; 3b.3 removed MOVZX). jit_insn.c covers every
  integer instruction of Armv8.0 in the two data processing groups but
  CRC32/CRC32C. Choices: bitfield moves are two shifts (left to put bit
  imms at the top, right, SAR for SBFM, to the field's place), BFM adds
  a mask of the same shifts of all ones; extended registers are two
  shifts too (UXTB as well); SBC is
  ADC of NOT(Rm), so no carry inversion; CSEL builds Rm's value first
  and CMOVs, as the condition test is the last thing before it; the
  divides branch around #DE (divisor 0 gives 0, signed -1 is NEG);
  CLZ is BSR with a CMOV of -1 for 0 (no LZCNT: not every host has
  it); CLS is CLZ(x EOR x ASR 1) - 1; RBIT is BSWAP and three swaps
  of nibbles, pairs and bits; SMADDL is the 32-bit IMUL's EDX:EAX
  joined. `decode_bit_masks()` is now `arm64_decode_bit_masks()`,
  shared with the JIT. test_arm64_jit.c: 21 covered data processing
  classes (some narrowed so valid encodings are frequent), CRC32 kept
  as the interpreter's, test_blocks drawing from all 21, 34 more
  instructions in test_flags' edge pairs (divides by 0 and -1, the
  most negative value, the multiplies, the shifts by a register, the
  counts), and test_bit_flips: 13 instructions and each encoding one
  bit away that is still data processing (random encodings missed
  immr, imms or lsb = 32 at 32 bits, and bits the narrowed classes
  fix). Hand-made faults before the mutation run: SBFM shifting
  logically, CLS off by one, SDIV by -1 not negated, SBC without NOT,
  ADC's carry from bit 28, RBIT without its last swap, CCMP's nzcv
  shifted by 27: all failed.
  Mutation (perf8): 847 mutants, 818 killed, 29 equivalent (fields one
  bit wider where the bit is fixed or masked off, shortcuts whose
  general path gives the same, an array size, REX of a register below
  8, CLS with ASR 2: the top differing bit is the same for any shift,
  and the interpreter's bitfield check of DecodeBitMasks(), which the
  checks before it make unreachable). It found 14 gaps, which
  test_bit_flips closes: immr, imms and lsb = 32 at 32 bits, the top
  bit of the 2 and 1 source opcodes, S of the 2 source group, opcode2
  of the 1 source group, and bit 15 of ADC's op3.
- 3b.3 done (2026-11-29): measured (bench.sh, release, best of 3,
  off -> on): loop 2.13 -> 0.62 s (325 M instructions/s, 3.45 times),
  U-Boot -clock virtual 32.7 -> 27.5 s (1.19 times), -clock host 2.94
  -> 2.74 s. 3b.2 gained little over 3b.1 (0.68 s, 32.0 s): U-Boot's
  time is most likely in loads, stores and the calls of the interpreter around
  them, which is 3c's work. `x64_movzx8()` removed: nothing used it
  since 3b.2's UXTB became two shifts, and 3c's byte loads need the
  memory forms (MOVZX/MOVSX r, m8), another encoding; `op2_rr8()` is
  SETcc's alone, with /0 fixed. Mutation (perf9): 18 of 18 killed.

## Phase 3c: the plan agreed with the owner (2026-11-30)

Loads and stores of the general-purpose registers get code of their
own, as one task (the owner's choice: not split into steps).

- Fast path, in the block: compute the address; it goes on only when
  the address is aligned to the access's size (to each register's for a
  pair, both in one page), SP is a multiple of 16 when it is the base,
  the core's page cache (`c->pages`, the interpreter's own) holds the
  page for this kind of access and the EL (VA of the page, EL, host not
  NULL), and, for a store, `arm64_exclusive_pes` is 0. Then the host
  memory is read or written, the register written, the base written
  back. This is exactly the hit path of `single_access()` for an
  aligned access, so SCTLR_ELx.A and SA need not be read: an unaligned
  access always takes the slow path. Nothing reads virtual time there.
- Slow path, out of line after the block's return: no guest state has
  changed yet; a helper stores the PC, counts the pending instructions
  and calls `block_step()` with the word, so the interpreter executes
  the whole instruction (MMIO, faults and exceptions, unaligned or
  page-crossing accesses, watched code pages, a page cache miss, which
  fills the cache for next time), and takes back the count on going on
  (the block counts the instruction itself later). A 0 from it ends the
  block, as today. Backward JMP/Jcc return to the code after it.
- Covered: LDR/STR of every size and the signed loads, with unsigned
  offset, unscaled, pre- and post-index, unprivileged (LDTR/STTR: EL0's
  entries at EL1) and register offset; LDR (literal) and LDRSW
  (literal); PRFM (a count only); LDP, STP, LDPSW, LDNP, STNP. The
  CONSTRAINED UNPREDICTABLE choices of load_store.c, at translation.
- Left to the interpreter: SIMD&FP loads and stores (the FP enable bits
  of CPACR_EL1 and CPTR_ELx can change while a block is kept; SIMD/FP
  is under 2 % of instructions), the exclusive and ordered class (LDXR,
  STXR, LDAR, STLR), the structure loads and stores (LD1-LD4).
- x64.c gains MOVZX/MOVSX r, m8/m16, MOVSXD r64, m32, MOV m8, r8 and
  MOV m16, r16, backward JMP/Jcc, checked with GNU as.
- Tests: test_arm64_jit.c compares both modes on random loads and
  stores: aligned and unaligned addresses, ends of pages, SP misaligned
  with SA on and off, SCTLR.A on and off, MMIO (the probe), faults and
  missing memory, LDTR with EL0 permissions, a monitor in the Exclusive
  state, a store to the block's own code page; each run twice (cache
  miss, then hit), and the data RAM compared. The bare-metal and
  session twins, and byte-identical boot logs in both modes.
- Then measure (bench.sh, and the U-Boot then Linux session; the hit
  rate of the 64-entry page cache) and decide on SIMD&FP, LDAR/STLR or
  a larger page cache. The fast path inline and the slow path calling
  the interpreter is the common technique of dynamic translators
  (general knowledge; no other project's source read).
- 3c done (2026-11-30), as planned, in one task. Measured (release,
  best of 3, off -> on): loop 2.32 -> 0.64 s (no loads in it: 3b's
  number), U-Boot -clock virtual 36.7 -> 18.5 s (1.98 times; 3b.3 had
  27.5 s on), -clock host 2.97 -> 2.66 s. Sessions (ctest, one at a
  time): U-Boot 191 -> 109 s, Linux 124 -> 53 s (2.3 times). The page
  cache (64 entries) in the Linux session with -jit on, by a throwaway
  counter: 1.42 G loads and stores through native code, 26.9 M slow
  paths (1.9 %, misses, MMIO and faults together): a larger cache would
  gain little. Next by the profile: 3d (lazy NZCV), 3e (chaining);
  SIMD&FP and LDAR/STLR only if a profile shows them.
  Tests: test_loads_stores (16 classes, 2 new uncovered: SIMD&FP
  literal, bit 24 set after the literals), test_fast_path (41 cases,
  each with its exact count of slow paths), test_watched_store,
  test_ldst_blocks. DATA gets other bytes before the second run of a
  state (ldst_refill()), else a store run again writes what is already
  there and a store deleted goes unseen: the mutation run found that.
  Mutation (perf10): 628 mutants, 597 killed, 31 equivalent (fields one
  bit wider where the bit is fixed, as bit 25 of the group or bit 24 of
  a literal; masks of extend_x() and sign_extend64() dropping the bit
  added; size checks no access size hits (3, test with 0); the pair
  check's 0xffe, as the address is aligned; MOVSXD always 64 bits, so
  the regsize of a 32-bit signed load is unused; Arm64Page.va at
  offset 0; regsize 31 or 33, only compared with 64; a break after the
  switch's last case; one stub too many, after the ret; return 2 for
  1; the TEST EAX after the call of block_slow(), kept though gcc's
  code leaves ZF right without it, as the ABI promises no flags).

## Phase 3d: the measurement before the design (2026-11-30, at 6ecfd10)

Before designing lazy NZCV, two throwaway patches measured what it and
chaining could gain, by doubling a cost and timing the difference
(release, -jit on, best of 3 for the loop and U-Boot -clock virtual,
best of 2 for the Linux session; each pair run alternately):

- The flag code doubled (`set_nzcv()` computed twice, `test_cond()`
  emitted twice): loop 0.648 -> 0.758 s (+17 %), U-Boot 19.08 ->
  19.35 s (+1.4 %), Linux 52.0 -> 54.4 s (+4.6 %). This is the most
  that removing all flag work could save.
- The block lookup doubled (`find_block()` called twice before each
  block): loop 0.651 -> 1.304 s (+100 %), U-Boot 19.9 -> 30.1 s
  (+51 %), Linux 57.0 -> 79.3 s (+39 %) (this pair ran on a slower,
  noisier machine state). The lookup is a chain of dependent loads
  (page cache entry, the cache, its bucket, the block), so each costs
  about as much as the loop's whole block; chaining removes it for
  direct branches, with the dispatcher's return and call.

### Phase 3d: measured again after 3e.3 (2026-12-01, at 5d1d567)

The same doubling of the flag code (the second set_nzcv() in R8-R11,
so the result stays right; test_cond() twice), release, -jit on,
alternating, best of 3 (the Linux session of 2): loop 0.233 -> 0.336 s
(+44 %), U-Boot -clock virtual 10.30 -> 10.70 s (+4 %, near the noise),
the Linux session 25.57 -> 26.48 s (+4 %). Lazy NZCV can save at most
about 4 % of the sessions.

What the dispatcher and block_step() still do, by gprof (`build/prof`)
on the Linux session with -jit on: 378 M calls of arm64_step_insn(), of
which 320 M are arm64_exec_sysreg(). A throwaway count of the encodings
there (all at EL1, the kernel): MRS SP_EL0 165 M (`current`), MRS
TPIDR_EL1 78 M (the per-cpu offset), MRS CNTVCT_EL0 76 M (the delay
loops); DAIF, CNTPCT_EL0 and CTR_EL0 under 2 M together. A bare-metal
loop with one MRS per iteration (100 M iterations, -jit on, best of 3;
0.248 s with a MOV in its place): SP_EL0 2.53 s, TPIDR_EL1 2.86 s,
CNTVCT_EL0 1.94 s, so 23, 26 and 17 ns each through block_step(). For
the session that is about 7 s of 25.5 s (28 %), far more than the flags.

## Phase 3e: the plan agreed with the owner (2026-11-30)

The owner chose 3e before 3d. A throwaway tally of how blocks end
(Linux session, -jit on, at 6ecfd10): 2.67 G blocks run, 2.5
instructions each. Their last instruction: B.cond, CBZ, CBNZ, TBZ or
TBNZ 52.0 %, a hint 12.6 % (the YIELD of cpu_relax() and the like), MRS
12.0 %, B or BL 10.2 %, BR, BLR, RET or ERET 10.0 %, a barrier 3.0 %,
none (page end or 64 instructions) 0.1 %, SYS, MSR and exception
generating together 0.2 %.

Three steps, each a task with its mutation run and boot log:

- 3e.1: longer blocks. MRS, the hints and the barriers no longer end a
  block: they change nothing that a block or the interrupt rule takes
  as fixed (the Exception level, PSTATE.SP, DAIF, HCR_EL2, SCR_EL3, the
  translation regime), and what they may change, block_step() already
  sees (an exception, `asserted`, a core halted by WFI or WFE, a stop).
  DMB, DSB, ISB and the hints that branch_sys.c runs as NOP get code of
  their own: none, only the count. CLREX, WFE, WFI, SEV, SEVL and MRS
  stay calls of the interpreter. Removes 27.6 % of the block ends.
- 3e.2: chaining the direct exits. A block that ends with a branch to a
  fixed address (B, BL, B.cond, CBZ, CBNZ, TBZ, TBNZ with code of their
  own) or that runs past its last instruction has an exit for each
  address it can go to (two for a conditional branch). An exit jumps
  to the next block's code, without going back to the dispatcher,
  when:
  - a link to the next block is set and the block is still kept: the
    exit reads the link in its own JitBlock, then the target's `chain`
    (its code after the prologue), NULL once a write to its page
    dropped it; an indirect jump with one target for each exit;
  - for a target in another page, the core's fetch page cache still
    maps the target's page, at this Exception level, to the physical
    page of the target block: find_block()'s own check, a few compares
    at fixed offsets from RBX;
  - the turn has room for the target block, checked at the target's
    chain entry: `executed + count <= limit`, the turn's max_insns kept
    in Arm64Cpu; else back to the dispatcher, which steps the
    interpreter as today.
  Nothing else that the dispatcher checks can have changed since the
  chain's first block: the interrupt decision (its inputs change only
  through MMIO, which ends a block, the rest through MSR, exceptions and
  ERET, which end a block that does not chain), PSTATE.IL, the PC's
  alignment, the core's state, the machine's stop. Same-page links need
  no page check: the page's entry was checked when the chain entered
  the block, and nothing in a block that chains changes the fetch page
  cache.
  Links are data, no code is patched. An unlinked exit records itself
  in the core and returns; when the dispatcher's next step finds a block
  for that PC (no interrupt taken, no interpreter step, no flush in
  between), it writes the link, after checking the target's VA, flags
  and, within a page, its page. A drop sets `chain` to NULL; a link
  pending across a flush is not written. x64.c gains JMP r64.
- 3e.3: the indirect branches (BR, BLR, RET: 10 %) and the dispatcher
  itself through a per-core table of recent blocks indexed by the VA,
  each entry checked as above (VA, flags, page, kept), emptied after a
  flush. Decided after measuring 3e.2.

Tests: the new classes of 3e.1 against the interpreter (exact count of
code of its own); blocks with MRS of the counter, WFI and WFE in the
middle; chains across the turn's limit at every boundary, a remap of a
target page between turns, a target dropped by a write from another
page, a flush with a link pending, an interrupt asserted by MMIO in a
chain; counters of links made and of blocks the dispatcher calls; the
bare-metal and session twins, byte-identical boot logs. Linking
translated blocks so that one goes to the next without the dispatcher
is common in dynamic translators (general knowledge; no other project's
source read).

3e.1 done (2026-11-30). Measured (release, -jit on, best of 3, the
Linux session best of 2; before -> after): U-Boot -clock virtual
20.24 -> 13.97 s (-31 %), the Linux session 50.83 -> 37.26 s (-27 %),
the counting loop 0.630 s both (it has no hint, barrier or MRS). The
blocks ending at a WFI now run on to the next end (the tests that ran
into UDF after WFI count 64 instructions). Mutation perf11: 75
mutants (2 did not compile), 72 killed after two new classes (the
hint and barrier fields with L 1, and with bit 25 set: UNDEFINED, not
NOP), 3 equivalent: CRm:op2 read with bit 12 (only the barriers have
it, and they use its low 3 bits), L:op0:op1:CRn read with bit 22
(always 0 in a system instruction), `(crm_op2 & 6) >= 4` for
`(crm_op2 & 7) >= 4` (both mean bit 2).

3e.2 done (2026-12-01). As planned, with three choices made in the
design:

- A link is checked when it is written, fully: the target block is at
  the exit's VA, for the flags of the exit's own block, and, for an exit
  within its page, in that block's PA page. Whenever the exit runs
  later, that block is the one find_block() would give, if the exit's
  own run-time checks pass (target kept; for another page, the entry
  as below): the exit's block runs only while its page is mapped as
  when it was entered, and nothing before an exit changes the EL,
  PSTATE.SP or the fetch page cache (TLB flushes come only from TLBI,
  MSR, reset and the board, all at a block's end or between turns). So
  the pending exit (`Arm64Cpu.jit_exit`) is simply linked to the next
  block the dispatcher finds, or dropped; no rule about interrupts,
  interpreter steps or flushes in between. A pending exit whose block
  a flush forgot points into a JitBlock slot that holds either the old
  block (unreachable, its links cleared when reused) or a new one
  (consistent, `from` and `va` set by jit_cache_add() and add_block()).
- The page check of an exit to another page compares the entry's VA,
  EL and host pointer with the target block's (`JitBlock.host`), not
  its PA: an emptied entry (all zero) then never matches, which a PA
  of 0 could, and the bus has no RAM aliases, so the host page is the
  PA page.
- A call from the dispatcher jumps over the room check that an exit's
  entry makes: the dispatcher checked it, and a stricter check would
  otherwise make the dispatcher call the block forever.

Measured (release, -jit on, alternating 3e.1 and 3e.2 on the same
machine state; best of 3, the Linux session of 2): the loop 0.646 ->
0.237 s (-63 %), U-Boot -clock virtual 14.62 -> 11.24 s (-23 %, noisy),
the Linux session 38.59 -> 31.59 s (-18 %).

What is left for 3e.3, counted with a throwaway patch (Linux session,
-jit on, 4 cores summed): 1937 M blocks run, 1655 M (85 %) entered by an
exit, 282 M called by the dispatcher. The chains that the dispatcher
called ended: 271 M (96 %) at a block without an exit (BR, BLR, RET,
ERET, a System instruction or one the interpreter runs at the end),
6.2 M at an exit not linked, 5.3 M at a target without room in the
turn, 0.15 M at an instruction that stopped the block. The dispatcher
also stepped the interpreter 25 M times (15 M for lack of room, 10 M
for a fetch page cache miss). 276 K links made, 384 K translations, 4
flushes, 22 K blocks dropped. So 3e.3 (the indirect branches) is where
the dispatcher's remaining calls are.
Against the interpreter (release, -jit off, the same machine state,
best of 3, the Linux session once): the loop 2.42 s (10.2 times),
U-Boot 36.97 s (3.3 times), the Linux session 123.6 s (3.9 times).

Mutation perf12 (jit.c, jit_insn.c, cache.c, x64.c since 0e14ea3): 219
mutants, 1 did not compile, 205 killed (4 of them by the tests that
the first run asked for: both exits of a CBZ at a page's end in other
pages, a target page whose entry takes all six bits of the index and
whose number shares no bit with the block's, a block that falls to the
next page with x86's OF set), 14 equivalent: larger arrays; the fetch
kind's index 0 times or over the entries; checks added to exits within
the page (`>> 11`, `|`, `<< 12`, which drops them only for pages that
differ in bits 52-63, out of a direct branch's reach); bit 0 of a
target (a multiple of 4); `offsetof(Arm64Page, va)` 0; `skip`'s first
value (set before its use); the jump over the room check unbound (rel32
0: the dispatcher's call makes the check, which passes as the
dispatcher's did); the return of the last instruction tested when the
block ends at a branch (nothing follows but the end); the NULL slot of
a full table (jit_cache_add() refuses the block too).

### Phase 3e.3: the plan (2026-12-01, agreed with the owner)

What 3e.2 left: the 271 M chains that end at a block without an exit
end nearly all at BR, BLR or RET (in the tally above ERET and the
System instructions are a small part: ERET a few per exception, the
rest 0.2 % of the block ends). They go back to the dispatcher only to
find the next block. The hottest waits are such chains: U-Boot's
`__udelay` calls `get_ticks` (BL, RET), the kernel's `wait_for_xmitr`
reads the LSR through `serial_in` (BLR, RET).

- A per-core table of recent blocks, `Arm64Cpu.jit_table`: 4096
  pointers to JitBlock (32 KB a core), indexed by bits 13:2 of a
  block's VA, NULL for none. The dispatcher writes each block that
  find_block() gives into the entry of its VA. The size is a choice of
  this model, to measure (the hit rate with a throwaway counter; 1024
  and 16384 compared).
- An indirect exit: a block whose last instruction is BR, BLR or RET
  with code of its own, after its code stored the PC and the block
  counted, reads the entry of the PC and jumps to the entry's block's
  chain when all of these hold, else returns to the dispatcher:
  - the entry holds a block, at the PC (so the PC is aligned), for the
    flags of the exit's own block (EL and PSTATE.SP: nothing in a block
    changes them);
  - the fetch page cache's entry of the PC maps the PC's page, at that
    EL, to the block's host page (3e.2's check of an exit to another
    page; arm64_page_find()'s `host != NULL` holds since the block's
    host is not NULL);
  - the block is kept (`chain` not NULL).
  The block is then the one find_block() would give: the same VA, flags
  and PA (the same host page, the bus has no RAM aliases; the same
  offset in the page as the VA), and a kept block is the only one for
  its (PA, VA, flags). The dispatcher's other checks hold as for 3e.2's
  exits: the interrupt decision, PSTATE.IL, a running core and machine;
  the room in the turn at the chain's entry. No link and no pending
  exit: a miss returns, and the dispatcher fills the entry.
- The dispatcher looks in the table first: when the entry of the PC
  holds a kept block at (PA, VA, flags), it skips jit_cache_find()'s
  hash.
- Emptied after a flush: the blocks a flush forgets keep their `chain`,
  into code that a later translation writes over. Each core keeps the
  cache's count of flushes (`JitCache.flushes`) as it was when it last
  emptied its table; find_block() empties the table when the counts
  differ, before it reads the table and again after translate(), which
  may flush. A flush happens only between blocks (a translation by the
  dispatcher of some core, or the machine's reset between turns), so
  no block's code reads the table between a flush and its emptying.
- About 25 x86 instructions with what x64.c has: the entries' addresses
  are computed with SHL or SHR, AND and ADD (no index addressing).
  `_Static_assert` that an Arm64Page is 32 bytes.
- Expected: a few percent overall (3e.2 removed 1655 M dispatcher calls
  for 7 s), more in the waits above. Measured as 3e.2: the loop (no
  indirect branch: no change expected), U-Boot -clock virtual, the
  Linux session, alternating 3e.2 and 3e.3 builds.

Tests, against the interpreter: a loop of BL and RET (the dispatcher's
calls bounded), BLR X30, BR to another page; the misses: an entry at
another VA (the same index), for other flags (another EL, PSTATE.SP),
a fetch page entry of another EL, a page remapped between turns, a
dropped target, a misaligned target; the turn's room at every boundary
of a chain through an indirect exit; an interrupt asserted by MMIO
before a RET; the table empty after a flush (a machine reset, a full
cache) before any block runs; the dispatcher's use of the table (a
remapped page, a dropped block); the bare-metal and session twins,
byte-identical boot logs. A table of recent translations looked up by
the target address of indirect branches is common in dynamic
translators (general knowledge; no other project's source read).

3e.3 done (2026-12-01), as planned. In the tests, copies of a real
block that differ in one field stand in a table entry, for each check
of the exit and of the dispatcher (a block of another page differs in
both its PA and its host page, as a real one would).

Measured (release, -jit on, alternating 3e.2 and 3e.3 on the same
machine state; best of 3, the Linux session of 2): U-Boot -clock
virtual 10.68 -> 9.04 s (-15 %), the Linux session 26.99 -> 22.29 s
(-17 %); more than the estimate, since the hot waits are chains of
calls and returns. The machine was faster than at 3e.2's measures (3e.2
gave 11.24 and 31.59 s then). The loop has no indirect branch. The
table's size, on the Linux session (2 runs each): 1024 entries 22.3 s,
16384 22.1 s, 4096 24.7 s, all within the noise of the machine
(22-25 s between runs of one binary): 4096 kept.
Against the interpreter (release, alternating -jit off and on, best of
3, the Linux session once off and best of 2 on; a noisier machine
state): U-Boot 34.00 / 10.31 s (3.3 times), the Linux session 131.05 /
24.99 s (5.2 times). The loop is not measured again (10.2 times).

Mutation perf13 (jit.c and cpu.h since 775e477): 105 mutants, 4 did
not compile, 100 killed (2 of them by the test that the first run asked
for: an exact copy of a block in the dispatcher's entry is taken as the
block, so the table is looked at before the hash), 1 removed code (the
exit read the PC again from the core, while RAX holds it: jit_insn.c's
branch to a register now says so), 4 equivalent: `fetch_entry(1)` for
`fetch_entry(0)` (the same page); the page mask -0xfff for -0x1000 (bit
0 of a PC that matched a block's VA is 0); `- offsetof(Arm64Page, va)`
(0); `n--` after the last miss label.

## Phase 3f: MRS in the JIT (2026-12-01, agreed and done)

Why: the measure after 3e.3 ("Phase 3d: measured again after 3e.3"):
320 M MRS in the Linux session cost about 28 % of it through
block_step(); the flags at most 4 %. The owner chose this before 3d.

- MSR stays the interpreter's: 0.6 M in the session (DAIF), and it
  ends its block, so the dispatcher sees a newly unmasked interrupt.
- A plain read: sysreg.c answers, for an MRS at an Exception level
  with a PSTATE.SP, whether it only reads a field of Arm64Cpu, and
  which: the register's table entry is KIND_FIELD with no flag that
  acts on a read (EL0_UMA, EL0_UCT, the TRAP_* ones), the level is at
  least its min_el, and neither the PMU nor the debug block owns it
  nor TIDCP can trap it (CRn 11, 15); or it is SP_EL0 while PSTATE.SP
  is 1. One function holds the rule beside access_sysreg(), so the two
  cannot part. Covers TPIDR_EL0..EL3, TPIDRRO_EL0, SP_EL0 and the other
  fields without traps. The code: one load from RBX + offset, one
  store into Xt (none for XZR). Else the interpreter, as now.
- The counts, MRS CNTVCT_EL0 and CNTPCT_EL0: timer.c's
  arm64_timer_read_count() splits into the trap check and the value;
  jit.c's arm64_jit_count(c, insn, pending) gives 0 when a trap applies,
  else counts the pending instructions only for the read (as
  block_slow() does), writes Xt and gives 1. The code calls it and
  jumps to the instruction's slow path on 0: the interpreter then takes
  the trap with the PC and the count stored.
- Tests (test_arm64_sysreg.c, test_arm64_timer.c, test_arm64_jit.c):
  the rule for each flag, min_el, SP_EL0 under both PSTATE.SP, an
  owned or TIDCP encoding; the code at EL0 and EL1 against the
  interpreter, Rt 31, a read mid-block sees the instructions before it,
  CNTVOFF_EL2, each trap of the counts (EL0 without CNTKCTL_EL1's
  enables, CNTPCT at EL1 without CNTHCTL_EL2.EL1PCTEN) with ELR and
  the count right; byte-identical boot logs.
- Measure: the MRS loops of the 3d measure, U-Boot -clock virtual, the
  Linux session (estimate: about 6-7 s of 25.5 s). Mutation on the
  changed lines.

Done as planned (the redundant XZR test in the code went: store_x()
skips register 31 already). Measured (release, -jit on, master 5d1d567
as A against 3f as B, alternated, best of 3, the Linux session best of
2): the MRS loops of 100 M iterations, MOV 0.246 / 0.253 s, SP_EL0
2.503 / 0.245 s, TPIDR_EL1 2.642 / 0.247 s, CNTVCT_EL0 2.158 / 1.546 s;
U-Boot -clock virtual 10.09 / 8.95 s; the Linux session 25.01 /
17.71 s (-29 %); the 200 M loop 0.234 s both. The interpreter, one run
each: U-Boot 39.68 s (34.00 s in the 3e.2 measure), the Linux session
129.68 s; so the JIT runs U-Boot 3.8-4.4 times and Linux 7.3 times as
fast as the interpreter. Boot logs unchanged.

What CNTVCT still costs (about 13 ns a read): the call and, in the
BCM2836 local block, counter_read(), two 128-bit mul_div_floor_ns()
for the edges of the 19.2 MHz counter. A follow-up, not agreed: keep
the last edge in the local block and step from it.

Mutation perf14: 127 mutants, 116 killed, then 4 more after three test
gaps were closed (a read left to the slow path: the test checks
JitCache.slow; MSR CNTVCT_EL0, which the MRS check keeps from the
count's code; the core in RDI, which an ADDS before the read clobbers),
2 removed with the XZR test, 5 equivalent (the encoding one bit wider
where uint16_t drops it, 4; a non-zero result where only zero is
tested).

## The probe after 3f (2026-12-02, at 8addcb7)

What the dispatcher and the slow paths still do, by throwaway counters
(release, -jit on; the patch is not kept) and gprof (`build/prof`), and
what three throwaway changes gain (release, -jit on, alternated, best
of 3, smirror's own time by /usr/bin/time; master: U-Boot -clock
virtual 7.9 s, the Linux session of tests/linux/session.txt 15.1-15.4 s;
the session's counts vary a little between runs, since drive types by
the host's clock).

- The page cache (Arm64Page, 64 entries a kind, indexed by VA[17:12])
  thrashes in the Linux session: 39 M fills, 34 M of them evicting a
  valid entry of another page (fetch 8.0 M, read 25.2 M, write 0.8 M);
  each a slow path or a dispatcher step and a TLB lookup or walk. 191 K
  TLBI empty all 4 cores (778 K arm64_tlb_flush()), a TLB (6 KB) and a
  page cache (6 KB) each time. 1024 entries a kind: 9 M fills, but the
  session went 15.1 -> 16.7 s, the memset of 96 KB at each flush.
  1024 entries and a flush that clears only the entries filled since the
  last one (a list of their indexes, the whole array when it overflows;
  the scan of arm64_drop_write_page_all_pes() over the same list):
  15.44 -> 13.99 s (-9 %), U-Boot unchanged (7.9 s).
- The counter: U-Boot makes 290 M reads of CNTPCT, the Linux session
  76 M of CNTVCT. Doing the read path twice in arm64_jit_count() (the
  trap check and arm64_timer_count(), so through machine_now(),
  system_counter_read(), counter_read()): U-Boot 7.96 -> 10.67 s, so
  about 9 ns and 2.7 s (a third of U-Boot) for the reads, and about
  0.7 s (5 %) of the Linux session. Keeping counter_read()'s last
  value until the next edge of the 19.2 MHz clock gained nothing:
  U-Boot's loop between reads runs longer than an edge (52 ns, 52
  instructions at MACHINE_NS_PER_INSN 1), so each read crosses one.
- The dispatcher in the Linux session: 20.6 M blocks called, 6.7 M turns,
  15.3 M interpreter steps because the next block does not fit in what
  is left of the turn (about 2.3 a turn), 9.9 M because the fetch page
  cache misses (above).
- block_step() in the Linux session, 9.6 M: loads and stores without code
  of their own 5.5 M (the exclusives, LDAR, STLR), SYS 1.56 M (DC ZVA
  about 0.95 M, 8 bus_write() each; TLBI 0.19 M), MRS that is not
  plain 0.89 M, MSR 0.76 M, MSR DAIFSet/Clr 0.71 M, ERET 37 K.
- The slow paths in the Linux session, 33.8 M: a page cache miss
  24.9 M, MMIO or a watched page 3.1 M, a store while a monitor is in
  the Exclusive Access state 3.5 M.

## Phase 3g: the page cache (2026-12-02, agreed and done)

Why: the probe above; the owner chose it, then 3h (the counter reads),
before 3d.

- `ARM64_PAGE_ENTRIES` 64 -> 256 (VA[19:12]). Measured with the lists
  below (release, -jit on, alternated, best of 3, two rounds; the
  machine was noisy, 1-2 s between runs of one binary): the Linux
  session, master 14.91 / 16.15 s, 256 13.54 / 13.39 s, 512 13.53 /
  13.71 s, 1024 13.81 / 15.54 s, 2048 14.78 s; U-Boot -clock virtual
  7.8-8.0 s for all. 256 is the smallest of the fastest.
- `Arm64Used` (cpu.h): each core lists the TLB entries and the page cache
  entries filled since the TLB last emptied; arm64_tlb_flush() clears
  those only, the whole page cache when its list (256) overflowed. The
  TLB's list cannot overflow (256 entries, a static assert). A page
  cache entry is listed once (`Arm64Page.used`), a TLB entry when its
  tag was 0. arm64_page_drop() (mmu.c), for the JIT's watched pages,
  scans the same list, or the kind's whole array after an overflow.
- Tests: test_used() in test_arm64_mmu.c (listed once, not for a page
  that is not RAM, a refill of the entry, the flush, the overflow and
  its saturation, a drop that keeps the other kinds); the JIT tests'
  PG_FAR now follows ARM64_PAGE_ENTRIES.

Against the interpreter, after 3g (same build, -jit off once, on best
of 3): U-Boot 37.39 -> 8.37 s (4.5 times), the Linux session 120.59 ->
14.86 s (8.1 times). The boot logs are byte-identical to 3f's.

## Phase 3h: the counter reads (2026-12-03, agreed and done)

Why: the probe after 3f; U-Boot reads CNTPCT 290 M times.

- The core timer (bcm2836_local.c) keeps where the last read got to:
  its count and accumulator, the time of the next edge with the
  remainder of k 1e9 / hz. A read in the same edge gives the count; one
  up to `READ_STEPS` (16) edges on steps there with additions (the
  accumulator, the remainder, the time); any other one computes from
  the base. A throwaway probe: U-Boot 242 M reads in the edge, 43 M
  stepped, 121 from the base; the Linux session 19 M, 48 M, 122 K.
- `SystemCounter.window` (counter.h): the model leaves "count C from
  time a to b", and the inline system_counter_read() answers there
  without the indirect call. machine_now(), event_queue_now() and
  system_counter_read() are inline; arm64_timer_count() does the trap
  check and the read in one call.
- Measured (release, -jit on, alternated, best of 3): cursor alone,
  U-Boot -clock virtual 8.83 -> 7.31 s; the window 7.37 -> 6.89 s; the
  merged call within the noise. Master -> 3h: U-Boot 8.79 -> 6.78 s
  (-23 %), the Linux session 15.01 -> 15.36 s and, another round,
  15.11 -> 14.98 s: within the machine's noise (the reads were at most
  about 5 % of it). Reading twice (a throwaway, as the probe did) still
  cost 1.75 s in U-Boot before the window.
- A read whose next edge is past 2^32 s, or on a clock above 2^32 Hz,
  computes from the base and leaves the window as it was: it still
  holds (only a change of the settings or a reset empties it).
- Tests: test_bcm2836_local.c checks the window as well as the count,
  since a model that never keeps a read gives the same counts:
  test_reads (20000 reads a case against the formulas in 128 bits, six
  settings), test_read_steps (16 edges stepped, 17 from the base),
  test_reads_after_changes, test_reads_at_the_ends (the next edge past
  64 bits, the last second of 2^32, 2^32 - 1 and 5e9 Hz);
  test_counter.c (new) the window of the read path.
- Mutation perf16: 138 mutants, 1 did not compile, 127 killed, then 1
  of the 10 survivors after a test; 9 equivalent: read_r > hz (r == hz
  is the same time as q + 1, r 0), now <= base_time and now >
  window.from (the same count and window either way), now >
  window.until in the step loop (a read on the edge fills the same
  window), the empty windows (0, 0, 1) of init and reset, reset's
  (0, 1, 0) and (1, 0, 0) (the count is 0 until a change, which
  empties the window), and / MACHINE_NS_PER_INSN (1).

Against the interpreter, after 3h (same build, -jit off once, on best
of 3): U-Boot 34.80 -> 6.79 s (5.1 times), the Linux session 129.16 ->
14.68 s (8.8 times; the interpreter run was slower than 3g's 120.59 s,
the machine's noise, so the README keeps 8). The boot logs are
byte-identical to 3g's.

## Phase 3d: lazy NZCV, the plan (2026-12-05, agreed)

Why: the doubling ("Phase 3d: measured again after 3e.3"): the flag
code is at most about 4 % of the sessions and 44 % of the loop. Today
a flag-setting instruction makes PSTATE.NZCV with 12 x86 instructions
(4 SETcc, 4 shifts, 3 ORs, a store), and a condition reads it back with
4 (load, shift, MOV, BT) that wait on that store.

The idea: inside block code PSTATE.NZCV lives in the x86 form; at the
border with C it is converted. Keeping a guest's flags in the host's
own flag form is common in dynamic translators (general knowledge);
this design is written from the SDM and the Arm ARM.

- The image, `Arm64Cpu.jit_nzcv` (uint32_t, below 0x10000): AX as LAHF
  and SETO AL leave it: bit 15 N (SF), bit 14 Z (ZF), bit 8 C (CF),
  bit 0 V (OF, 0 or 1); AH's other bits as LAHF gives them (AF, PF,
  bit 9 = 1), ignored (SDM vol. 2A LAHF: AH := SF:ZF:0:AF:0:PF:1:CF).
  CF is always Arm's C: after a subtraction the code complements CF
  first (CMC), so one rule holds for every producer.
- The border: arm64_jit_run() converts nzcv to the image before it
  calls a block and back after; block_step() converts back before the
  interpreter and to the image after. Nothing else in C reads or writes
  PSTATE.NZCV while block code runs: arm64_branch_addr() and
  arm64_jit_count() do not (a trap goes to the slow path, so through
  block_slow() and block_step()); MRS and MSR NZCV are KIND_NZCV, not
  plain reads, so the interpreter's. Outside block code nzcv holds
  (tests, exceptions, ERET, debug, the interpreter) and jit_nzcv means
  nothing. Two inline functions in jit.h convert (a table of 16 one
  way, shifts the other); jit.c's comment states the rule.
- Producers (ADDS, SUBS, ANDS, BICS and their aliases, ADCS, SBCS,
  CCMP, CCMN): [CMC], LAHF, SETO AL, a 16-bit store: 3 or 4
  instructions using RAX only (today RAX, RCX, RDX, RDI). EFLAGS then
  hold N, Z, C, V with CF = C.
- Live flags, at translation: Arm64Jit.flags_live is true after the
  code of a producer, false after any other instruction (code of its
  own or a call of the interpreter) and at the start of a block (the
  chain's room check). A consumer right after a producer uses EFLAGS.
- Conditions (Arm ARM J1.4.3.363 ConditionHolds(); SDM vol. 1 Table
  B-1), with CF = C: EQ E, NE NE, CS B, CC AE, MI S, PL NS, VS O, VC NO,
  GE GE, LT L, GT G, LE LE; HI and LS: CMC, then A and BE; AL and NV:
  CMP EAX, EAX, then E. Not live: MOVZX EAX, word [image]; ADD AL, 0x7F
  (OF = V: 0x7F + 1 overflows, 0x7F + 0 does not); SAHF (SF, ZF, AF, PF,
  CF from AH, OF kept; SDM vol. 2B SAHF), then the same.
- Consumers. B.cond: skip on the negated condition, the exits as now.
  CSEL, CSINC, CSINV, CSNEG: Rm + 1 by LEA (no flags); the restore,
  when needed, before Rn goes into RAX; CMOV on the negated condition.
  CCMP, CCMN: the skip path stores the constant image; flags_live false
  after them (the two paths leave different EFLAGS). ADC, SBC(S): CF is
  C when live, else MOVZX and BT 8 from the image.
- The host: LAHF and SAHF in 64-bit mode need CPUID.80000001H:ECX[0]
  (SDM vol. 2A, 2B: #UD otherwise); x86-64 processors since about 2006
  have it (general knowledge). The JIT checks it when the cache is
  made, and -jit on fails with its own message without it.
- Emitter (x64.c): LAHF, SAHF, CMC, ADD AL imm8, their encodings
  tested in test_jit_x64.c.
- Tests (test_arm64_jit.c, against the interpreter): each producer
  (ADDS, SUBS, ANDS, ADCS, SBCS, CCMP, CCMN at 64 and 32 bits) then
  each consumer (B.cond, CSINC, CCMP, ADC) for the 16 conditions and
  the edge values: right after (live), with an instruction of its own
  between (the image in the block), with the interpreter between, and
  in the next block (chained and through the dispatcher). The
  conversions: the 16 values both ways. test_flags and test_conditions
  stay.
- Measure: release, -jit on, alternated, best of 3: the loop, U-Boot
  -clock virtual, the Linux session. Expected: the loop about a quarter
  faster; the sessions 2-3 %, near the noise.
- Split: 3d.1 all of the above. 3d.2 only if a throwaway count after
  3d.1 shows many consumers without live flags: those whose condition
  reads one flag (EQ to VC) test its bit in memory (TEST m8, imm8: one
  instruction instead of three).

### Phase 3d.1: done (2026-12-05)

As planned. CSINC and CSNEG make Rm + 1 with LEA (64 bits; a 32-bit
CMOV takes the low half). The JIT needs CPUID.80000001H:ECX[0]:
jit_cache_create() fails with ENOTSUP without it, and -jit on says so.
Tests: test_jit_x64.c the encodings and a run of all 512 AH and OF
values through ADD AL, SAHF, CMC, LAHF and SETO; test_arm64_jit.c
test_image (the 16 values both ways) and test_flag_pairs (11 setters x
66 readers x 4 gaps x 16 states, against the interpreter, and the
block's count of code of its own), test_interp_flags (FCMP by the
interpreter inside a block, then B.cond).

Measured (release, -jit on, alternated with master c9d959a, smirror's
time by /usr/bin/time): the loop best of 3 0.21 -> 0.16 s (-24 %); the
Linux session best of 3 14.65 -> 14.15 s (-3.4 %); U-Boot -clock
virtual best of 7 6.16 -> 5.95 s, but its runs spread 5.95-7.35 s on
both sides: within the noise, as the doubling foretold (4 %).

Mutation perf17: 152 mutants, 137 killed, then 1 of the 15 survivors
after test_interp_flags (FCMP, the interpreter's, sets the flags in a
block, then B.cond: block_step() must give them back in the image); 14
equivalent: flags_live never set or flags_in never taken (the reader
loads the same flags from the image: only slower, and the loop's -24 %
shows the live path runs), load_zx of 15 or 17 bits (x64.c takes any
width but 8 as 16), a 15th entry of conds[] (never read), bit 4 in the
CCMP and B.cond condition fields (o3 and BC.cond, both turned away as
UNDEFINED before), and the host check (cache.c's ENOTSUP, x64.c's
CPUID test: only a host without LAHF in 64-bit mode tells them apart).
