# Mutation testing

"xài mutation test đầy đủ đi, đừng làm nhanh, tôi không muốn có bất kì sai
sót nào": every task gets a full mutation run on the lines it changed.

## How

1. Write `scripts/mutation/<name>.py` (next number after the latest
   `linuxNN.py`):
   ```python
   SNAPSHOT = None            # the working tree
   FILES = [
       {"path": "src/hw/net/lan95xx.c", "lines": "since:<last commit>"},
       {"path": "src/boot/new_file.c", "lines": "all"},
   ]
   WORKERS = 4
   JOBS = 3
   ```
2. `python3 scripts/mutation/mutate.py scripts/mutation/<name>.py ~/.cache/siliconmirror-mutation/<name>.log`
   in the background (`--count` first to see how many). It works on
   copies in `~/.cache/siliconmirror-mutation/w*`, never on the tree;
   the same command resumes after a stop. About 1-1.5 hours per 1500.
3. Never build or run the tests while it runs (same CPU, time-outs),
   and never run two at once (same work directories). Editing the tree
   is harmless: the copies were taken at the start. Log line numbers are
   those of that snapshot.
4. Classify each survivor: a real gap (write the test), equivalent (say
   why), or code that can go (remove it). Then run the survivors again
   with a new log: `mutate.py CONFIG NEW.log OLD.log`. After big code
   changes, a fresh full run is better (new lines are not in OLD.log).
   A fresh run needs a new LOG name: renaming the old LOG leaves its
   `LOG.results`, and the run under the old name resumes from it,
   mixing both versions of the code (seen in linux28).
5. Commit the config as its own commit, `scripts/mutation: <topic>`.
   Report only totals and the classes of survivors.

## Tests that stay bounded

A mutant can make a loop endless. A test must then end, not flood: a
fake that CHECKs each call printed without end and ctest kept 13 GB of
output in RAM (the OOM killer took VS Code); a WAV test's back end made
2.6 million files. Fakes print once and `abort()` on a call out of
contract; tests that make files or memory grow are bounded (`alarm()`,
capped sizes). After an OOM, clean `w*/build` and run again from the
start: under memory pressure tests fail for other reasons, and mutants
pass for killed. 3 workers on the owner's 14 GB machine.

## Equivalent classes seen

Buffer sizes and limit constants off by one; out-of-memory paths;
`va_end` and `PRINTF_FORMAT` mutants; `>=` against `>` where equality
cannot happen or gives the same result; initial values always
overwritten; `break` at the end of the last case; `free` deletions
(leaks only); sanity checks that callers make impossible; values after
a stop; uninitialised stack reads that happen to be zero (a one-off
MSan build can confirm). Host I/O: `EAGAIN` and `EWOULDBLOCK` are the
same value on Linux; a regular file writes partly only at its limit,
after which the next write fails, so the pointer's advance is never
seen; `write()` returns 0 only for 0 bytes; code under `#else` of
another host. JIT (perf5): the constants of a hash that only spreads
entries over buckets; masks on an address the caller has aligned; a
"fits" check (`<=` to `<`) whose other side is the exact, slower path; a
test and jump after the last call that lands where the code falls
through. JIT translation (perf7): a field read one bit wider where the
bit is fixed in the class (bit 24 of ADR, bit 21 of shifted register),
or where `sign_extend64()` masks it off; a shortcut whose general path
gives the same result (MOV through ORR with XZR, no ADD of 0); a mask
loop to 16 (bit 16 is never selected); the packing of a key whose
fields only need to stay apart. MRS in the JIT (perf14): the
system register's encoding read one bit wider (bit 21, L) where the
cast to `uint16_t` drops it; another non-zero result where the code
only tests for zero. A board's leaks in its failure paths: `main()` still holds
the pointer in `BoardOptions`, so LeakSanitizer sees it reachable.
What only root can reach (a real TAP device's flags, a read-only open)
is checked by hand, not in CI.

## Gaps it found that tests had missed

A test that skips when the code under test fails in a way that
looks like the host's (net_tap test_tun took a mutant's success for
"allowed to make devices"): decide a skip with the test's own probe,
never with the code under test. Descriptors 0 (`close(0)` first) and
fd leaks (`fcntl(fd, F_GETFD)` after destroy). Error paths of malformed
input (broken overrides, fixups); boundaries
(offset 0 vs non-zero, single-character names, the first word of a
list); messages of warnings never checked; a dtparam dropped after a
failed overlay. TCP (linux29): a full host socket, which the test makes
itself by sending into the router's socket until nothing moves for
longer than the host's delayed ACK (40 ms); a virtual clock started at
the wrap of the ISN clock; every field of a RST; idle periods before a
timeout is measured (a stale timer doubles it). JIT (perf5): a PC
misaligned in bit 0 as well as bit 1; a block to the end of a page long
enough that a wrong stride stops it early; code rounding at `used % 16
== 1`; a leaked mapping (count the memfd's lines in /proc/self/maps);
an option's default when both values give the same results: run with
one file descriptor free (`tests/baremetal/one_free_fd.sh`, prlimit), so
which file fails shows which path ran. JIT (perf6): a loop over a page
cache that stops after entry 0 passes when the test's code is in the
page of entry 0 (put it elsewhere); a bitmap's `bit / 63` is caught
only at bit 63; a bitmap one word short only by a region whose last
byte is alone in its page. JIT translation (perf7): random encodings
almost never make several fixed fields valid at once (BR's fields under
another op0, opc with bit 24): list such encodings by hand; a register
that the ABI does not keep (RDI after a call) may still hold the right
value, so deleting its set-up passes until other code clobbers it.
JIT chaining (perf12): a page cache index taken with one bit too many
(`& 65`) and a same-page test with `&` for `^` pass with the next page
as the target (page 0x81 against 0x80): use a page sharing no bit with
the block's, whose entry takes all six bits (0x7e); a block that runs
once at a page's end is never made (the first fetch of a page goes to
the interpreter), so fill the fetch page cache first; a condition left
0 (X64_O) is caught only when x86's OF is set at that point.

JIT indirect exits (perf13): a lookup that only saves time (the
dispatcher's table before the cache's hash) gives the same results
without it; a test sees it by what it keeps: an exact copy of a block
put in the entry must still be there after the run.
A JIT call whose argument setup is deleted can pass when the register
still holds the value by chance (RDI holds the core after another
call): put an instruction whose code clobbers it (ADDS, for its flags)
before the one under test.

Mutation testing does not prove a model right: a
misread datasheet passes it. Real software (U-Boot, Linux) is the
strongest check.

## Stopping a run

SIGINT does not stop it. `kill -9` the python3 process, then
`pkill -9 -f siliconmirror-mutation` as the last command of a Bash call
(it also kills that shell); check in a new call with
`ps aux | grep -E "mutate.py|siliconmirror-mutation/w[0-9]" | grep -v grep`.
