# Architecture

siliconmirror is split into modules, one directory each under `src/`.
Modules form layers: a module may use the modules below it, never the
ones above. This keeps the core independent of any CPU architecture or
board, so new ones can be added without changing it.

## Source tree

The full planned layout is shown below. A directory is created when its
first code lands, so some of them do not exist yet.

```
.github/workflows/    Continuous integration
cmake/                CMake helper files (for example the AArch64
                      toolchain used to build test programs)
docs/                 Design documentation
  architecture.md     This file
  boards/             One page per board: memory map, devices, boot
scripts/              Developer scripts
src/
  util/               Generic helpers: bit operations, byte order,
                      flattened device trees
  core/               Board-independent core: memory bus, interrupt
                      lines, virtual time and timed events, the system
                      counter, the CPU, character stream, block device,
                      audio output and network link interfaces, the
                      machine main loop
  cpu/
    arm64/            AArch64 decoder, interpreter, MMU, system registers
    jit/              The JIT's guest-independent parts: an x86-64
                      emitter, executable memory, the cache of blocks
  hw/                 Device models, grouped by kind
    char/             UARTs (pl011, bcm2835_aux)
    gpio/             GPIO blocks (bcm2835_gpio)
    intc/             Interrupt controllers (bcm2836_local, bcm2835_ic)
    timer/            Timers (bcm2835_systimer)
    sd/               SD host controllers and SD cards
    usb/              USB: host controllers (dwc2), devices, hubs
    net/              Ethernet controllers (lan95xx, on USB)
    i2c/              I2C masters (bcm2835_bsc)
    display/          Display blocks (bcm2835_hvs)
    misc/             Everything else (bcm2835_mbox, bcm2835_pm)
  backend/            Host resources used by devices
    char/             Character streams: stdio, file, socket
    block/            Block storage: raw image files
    audio/            Audio outputs: WAV files, the host's sound card
    net/              Network links: the host's TAP devices, pcap files,
                      the user network (a router with NAT, DHCP, TCP)
  boot/               Boot methods: direct kernel load; MBR, FAT and
                      config.txt reading for the Raspberry Pi firmware
  machine/            Board definitions (raspi3b): CPUs, memory map,
                      devices, boot method; the list of boards for -M;
                      the Ethernet cable between a port and a link
  debug/              GDB stub, instruction tracing
  frontend/           Command line, machine configuration files, main()
tests/
  unit/               C unit tests for single modules
  cli/                Command-line tests
  baremetal/          AArch64 test programs run inside the emulator
  uboot/              A U-Boot session on the raspi3b
  linux/              A Linux session on the raspi3b
  raspios/            A Raspberry Pi OS session on the raspi3b
  fuzz/               Fuzzers for what an SD card holds
```

## Layers

```mermaid
flowchart TD
    frontend --> machine
    frontend --> debug
    machine --> boot
    machine --> hw
    machine --> cpu
    boot --> backend
    debug --> backend
    hw --> core
    cpu --> core
    backend --> core
    core --> util
```

A module may include headers from every module it can reach by following
the arrows, and from no other module:

| Module     | May include                                         |
|------------|-----------------------------------------------------|
| `util`     | nothing                                             |
| `core`     | `util`                                              |
| `backend`  | `core`, `util`                                      |
| `cpu`      | `core`, `util`                                      |
| `hw`       | `core`, `util`                                      |
| `boot`     | `backend`, `core`, `util`                           |
| `debug`    | `backend`, `core`, `util`                           |
| `machine`  | `backend`, `boot`, `cpu`, `hw`, `core`, `util`      |
| `frontend` | everything                                          |

`make test` enforces this table with
[scripts/check-layering.sh](../scripts/check-layering.sh). When you add a
module, add it to both the script and this table.

Two consequences are worth stating plainly:

- `core` knows nothing about ARM or the Raspberry Pi. It talks to CPUs and
  devices only through small interfaces (function pointer tables) that
  they implement.
- `hw` and `cpu` do not know about each other. A device raises an
  interrupt line; the machine connects that line to an interrupt
  controller, and the controller to a CPU.

## Devices and back ends

`hw/` holds what the guest sees: a PL011 UART with its registers. `backend/`
holds what the host provides: your terminal, a log file, a socket. The
machine connects the two, so the same PL011 model can print to a terminal
or write to a file without any change to its code.

Since `hw` may not depend on `backend`, the two meet through an interface
defined in `core`: a UART writes to and reads from a `CharStream`
(`core/char_stream.h`), and each back end in `backend/char/` implements
one: `file.c` for output to a file, `stdio.c` for the terminal or
whatever standard input and output are.

An Ethernet port meets the host the same way, through a `NetLink`
(`core/net.h`), with frames as the host's network stack carries them,
without their FCS. The cable between them, `machine/net_cable.c`, is
the partner's MAC: it drops the port's runts and frames with a wrong
FCS, pads the host's frames and adds their FCS, and gives them to the
port one at a time, each when its last bit would have crossed the
cable at the link's speed. It is in `machine` because it knows both
sides; any board with an Ethernet port can use it.

The back ends in `backend/net/` are the cable's other end: `tap.c`
(the host's TAP device), `pcap.c` (a capture) and `user*.c` (a router
inside smirror that reaches the outside through the host's sockets).
Each call gives the virtual time, so that a back end with timers, as
the router's NAT mappings and TCP retransmissions, counts them in it.

Devices are grouped by kind, not by board. A PL011 exists on many ARM
boards, so a future board can reuse it directly.

## Machines and boot methods

A board (`machine/raspi3b.c`) only assembles parts: it creates the CPUs
and RAM, maps each device at its address, wires interrupt lines and picks
a boot method. `machine/board.c` lists the boards that `-M` can select.

The machine owns everything the board creates: the CPUs, and with
`machine_add_device()` the device models and back ends, which it resets
and destroys with it.

The boot method decides how software gets into memory:

- `boot/direct`: read a file given with `-kernel`, which the board then
  places as its firmware would. Used for development and tests.
- The Raspberry Pi firmware's boot, done without running the firmware:
  `boot/mbr`, `boot/fat` and `boot/rpi_config` read the SD card's
  partition table, its FAT boot partition and `config.txt`;
  `util/fdt` reads, changes and writes the device tree, and
  `boot/rpi_overlay` applies the overlays and parameters that
  `config.txt` names; the board's own
  `machine/raspi3b_firmware` puts them together, as the firmware does
  for that board, and `machine/raspi3b_property` answers the Arm through
  the mailboxes afterwards; `machine/raspi3b_vchiq` is the VideoCore's
  end of VCHIQ, and `machine/raspi3b_smem` and `machine/raspi3b_mmal`
  its services.

Each board has a page in `docs/boards/` with its memory map, its boot
and how it differs from the real hardware.

## Virtual time

Virtual time counts nanoseconds and only moves while the machine runs.
Each instruction takes 1 ns, as on a nominal 1 GHz CPU. Time therefore
depends on the number of instructions run, not on the speed of the host,
and running the same guest twice gives exactly the same result.

The main loop, `machine_run()` in `core/machine.c`, works in turns:

1. A turn covers 1 µs of virtual time, or less when an event is due
   sooner.
2. Each running CPU executes the instructions that fit in the turn, one
   CPU after the other.
3. Virtual time moves to the end of the turn and the events that are due
   fire, for example a timer that raises an interrupt and wakes a CPU.

When every CPU is waiting (WFI, WFE), time jumps straight to the next
event. When no event is pending either, nothing can ever happen again, so
the machine stops with `MACHINE_STOP_IDLE`.

With `-clock host` (`machine_follow_host()`), virtual time follows the
host's monotonic clock instead, as QEMU's does by default. A turn still
counts its instructions, but when the CPUs ran slower than the host,
the next turn starts at the host's time; and when every CPU waits, the
machine sleeps until the host's clock reaches the next event, polling
the input every 1 ms of it, which may wake a CPU sooner. A guest that
waits, such as U-Boot in its delays, then waits as long as on the
board, not as long as its instructions take; runs no longer repeat
exactly, so the tests use the default. At the end of a turn, the
machine tells its idle listener, if a device set one, when every CPU
has stopped running or one runs again: a device that watches the bus
traffic of the CPUs, such as the AXI outstanding interrupt of the
BCM2836, uses it.

Known limits, to be handled when the devices that need it arrive:

- While a CPU runs, `machine_now()` gives its own time: the start of
  the turn plus the instructions it has run in it. The CPUs take turns
  through the same stretch of time, so one that runs later in a turn
  can reach a device at an earlier time than the one before it; a
  device whose state follows time, like a counter, then keeps the later
  time.
- An event that a CPU schedules during its turn fires at the end of the
  turn at the earliest, up to 1 µs late. A timer's state that software
  reads, such as `ISTATUS`, is computed at the time of the read, so it
  is exact; only the interrupt is late.
- An interrupt that a CPU raises for another, such as through a
  mailbox, reaches it at its next instruction. If that CPU runs later
  in the same turn, it sees the interrupt up to 1 µs of virtual time
  before it was sent.
- Input from the host, such as the keys typed for a UART, comes when the
  main loop polls it, every 1 ms of virtual time (`MACHINE_POLL_NS`).
  When every CPU waits and no event is pending, the main loop waits for
  input instead of stopping as idle, as long as a device listens and
  more input can come. Host input comes at no fixed virtual time, so a
  run that takes input from a terminal does not repeat exactly; one
  that takes it from a file does.

## The JIT

The interpreter is the reference model, and the only one on hosts other
than x86-64 Linux. The JIT, being built in stages (performance phase 3,
`.claude/knowledge/performance.md`), will translate guest code into host
code. Its guest-independent parts live in `src/cpu/jit/`:

- `x64.c`: an emitter of x86-64 instructions (Intel SDM vol. 2). It
  writes bytes into a buffer, choosing the encoding GNU as chooses, so
  `tests/unit/test_jit_x64.c` checks every byte against the assembler
  (`.claude/tools/x64_bytes_check.py`) and runs small functions.
- `exec_mem.c`: memory for the translated code, never writable and
  executable at the same address (W^X). One `memfd_create()` file is
  mapped twice: code is written through the read-write view and run
  through the read-execute one. Where the host refuses it (not Linux,
  `vm.memfd_noexec = 2`, a security policy), the JIT is unavailable.
- `cache.c`: the translated blocks, found by the physical and virtual
  address of their first instruction and by flags (what else the code
  depends on), with their code in one executable memory. One cache
  serves all the cores of a machine. Code is written only between
  blocks; when the code memory or the table of blocks is full, the
  cache is emptied and translation starts again. A block's code
  depends on the 4 KB page of RAM that holds its first instruction:
  the cache watches the page on the bus (`bus_watch_ram()`), and a
  write that the bus makes to a watched page (`bus_write()`,
  `bus_write_block()`: a device's DMA, a loader, a core's slow path)
  drops the page's blocks. The page is watched again when a block of it
  is translated again. A block also keeps where an exit of another
  block enters its code, NULL once dropped, and its own exits' links
  (phase 3e.2).

The AArch64 side is `src/cpu/arm64/jit.c` and `jit_insn.c`, which
`-jit on` turns on (`Arm64Config.jit`; off by default):

- A block starts at the PC and holds the instructions after it in the
  same 4 KB page of RAM, at most 64: it ends after a branch, an
  exception-generating or a System instruction, but not after MRS, a
  hint or a barrier, which change nothing that the block takes as fixed
  (DMB, DSB, ISB and the hints that do nothing have no code at all). It
  is found through the
  fetch page cache, so with the interpreter's translation and permission
  checks; on a miss the interpreter steps the instruction and its fetch
  fills that cache. The cache key is (PA, VA, Exception level,
  PSTATE.SP), so the code may take the stack pointer as fixed.
- `jit_insn.c` gives an instruction x86-64 code of its own when it
  covers it (phase 3b: the integer data processing instructions but
  CRC32, and the branches; phase 3c: the loads and stores of the
  general-purpose registers; phase 3f: MRS, below),
  decoded as the interpreter decodes it; every other instruction, and
  every UNDEFINED encoding, is a call of the interpreter's step without
  its fetch (`arm64_step_insn()`). The guest's registers stay in
  `Arm64Cpu`: each instruction loads its operands and stores its
  results. The x86 flags of ADD, SUB and AND give N, Z, C and V (C
  inverted after a subtraction, by CMC). Inside block code PSTATE.NZCV
  stays in the x86 form (phase 3d): LAHF and SETO AL store it in
  `Arm64Cpu.jit_nzcv`, and an instruction right after the one that set
  the flags reads EFLAGS as they are, any other loads them back with
  SAHF; each Arm condition is then an x86 condition. The dispatcher and
  `block_step()` convert it to and from `nzcv`, which the rest of the
  code uses; the JIT needs LAHF and SAHF in 64-bit mode. The code leaves
  the PC and the count of instructions behind and the block catches up
  before each call of the interpreter and at its end. A branch to an
  address of its own has code of its own only when TBI could not change
  its target; a branch to a register calls `arm64_branch_addr()`.
- Chaining (phase 3e.2). A block that ends with a branch to an address
  of its own, or that goes on past its last instruction (at the end of
  its page, or after 64), has an exit for each address it may go to
  (`JitBlock.exits`, two for a conditional branch). An exit stores the
  PC, counts, and jumps into the code of the block it is linked to,
  past the start that only a call needs (`JitBlock.chain`), when that
  block is the one the dispatcher would find: still kept (a drop sets
  its chain to NULL) and, for a target in another page, in the page
  that the core's fetch page cache maps the target's page to, at the
  block's Exception level (three compares; within a page no check is
  needed, since nothing before an exit changes that cache). Else the
  exit records itself in the core (`Arm64Cpu.jit_exit`) and returns;
  the dispatcher links it to the next block it finds when that block
  is the exit's: at its address, for the same flags, and, for an exit
  within its page, in the same page. Links are data; no code is
  patched. A block that an exit enters first checks that the turn has
  room for it (`Arm64Cpu.jit_limit`), else returns. `JitCache.links`
  and `JitCache.calls` count the links made and the blocks that the
  dispatcher calls.
- Indirect exits (phase 3e.3). Each core keeps a table of the blocks
  that the dispatcher found last, at the entry of their VA
  (`Arm64Cpu.jit_table`, 4096 entries); the dispatcher looks there
  before the cache's hash. A block that ends with BR, BLR or RET with
  code of its own looks up the PC there, and jumps into the chain of
  the entry's block when it is the one the dispatcher would find: at
  the PC, for the flags of the exit's block, in the page that the fetch
  page cache maps the PC's page to at its Exception level, and kept.
  Else it returns, and the dispatcher fills the entry. A core empties
  its table when the cache was flushed since (`Arm64Cpu.jit_flushes`),
  before it reads it: a flush leaves the forgotten blocks' chains in
  place, over code that is written again.
- MRS (phase 3f). A read of a system register that is only a field of
  `Arm64Cpu` at the block's Exception level and PSTATE.SP, with no
  control that could trap it, is one load and one store
  (`arm64_sysreg_plain_read()`, beside `access_sysreg()` in
  `sysreg.c`, holds the rule): TPIDR_EL0..EL3, TPIDRRO_EL0, SP_EL0
  while PSTATE.SP is 1, and the others of that kind. MRS CNTVCT_EL0
  and CNTPCT_EL0 call `arm64_jit_count()`, which counts the pending
  instructions for the read and writes Xt, or, when CNTKCTL_EL1 or
  CNTHCTL_EL2 traps it, sends the instruction to its slow path, where
  the interpreter takes the trap. Every other MRS, and every MSR (it
  ends the block), calls the interpreter.
- A load or a store has a fast path in the block and a slow path out of
  line. The fast path reads or writes host memory when the interpreter's
  own page cache (`Arm64Cpu.pages`) holds the page for this kind of
  access and Exception level, the address is aligned (a pair in one
  page, SP aligned to 16 when it is the base) and, for a store, no
  exclusive monitor is in the Exclusive Access state: what
  `single_access()` does on a hit. Else, before anything has changed,
  the slow path calls the interpreter for the whole instruction, with
  the PC stored and the instructions before it counted: MMIO, faults,
  unaligned accesses, watched code pages, and misses, which fill the
  page cache. `JitCache.slow` counts the slow paths taken.
- Virtual time stays exact: a block runs only when the turn has room for
  all of it (else the interpreter steps), each instruction counts in
  `Cpu.executed` as it ends, interrupts are looked for before each
  block that the dispatcher calls, and a block stops after an
  instruction that changed the core's interrupt inputs (an MMIO access
  can), raised an exception, stopped the core or the machine. Within a
  block, and in a chain of blocks, nothing else that decides whether an
  interrupt is taken can change: only System instructions, exceptions
  and ERET change it, and they end a block without an exit.
- Code that is written is seen at the next instruction, as in the
  interpreter. The cores' write page caches hold no watched page, so
  their writes to code go through the bus: translating a block drops
  its page from every core's write page cache, and a watched page is
  not filled in again. A block stops after an instruction that dropped
  blocks, so code that rewrites its own next instructions runs the new
  ones.

## Headers and naming

- Each header sits next to its source file and is included by its path
  from `src/`, for example `#include "core/bus.h"`.
- Functions and types that a module exports start with the module or
  device name, for example `bus_read()` or `pl011_create()`.
- Everything else in a source file is `static`.

## Tests

- `tests/unit/`: one test program per module, linked against that module
  only, without the rest of the emulator. Where dtc and fdtget are
  installed, they check `util/fdt` and `boot/rpi_overlay` too: the
  cases of `tests/unit/overlay/` apply `config.txt` lines to trees that
  dtc compiles, and read the result with fdtget. What dtc does not
  write, such as broken declarations and fixups, `test_rpi_overlay`
  builds in memory.
- `tests/cli/`: run `smirror` with options and check its output and exit
  status.
- `tests/baremetal/`: small AArch64 programs, built with the cross
  toolchain, that run inside the emulator and print their result on the
  UART.
- `tests/uboot/`: U-Boot from power on, as a user at the serial console
  sees it: `drive.c` runs `smirror` on a pseudo-terminal, waits for what
  `session.txt` expects and types what it says. Its SD card comes from
  `scripts/uboot-card.sh`, which builds U-Boot and fetches the firmware
  files, both at pinned versions. The session takes minutes, so only
  optimized builds run it, and only on a host that has the card; the CI
  does not.
- `tests/linux/`: Linux the same way, with `drive.c`: the card of
  `scripts/linux-card.sh`, which the firmware boots, to the shell of
  its initramfs, then commands, a reboot and a power off. Optimized
  builds only, on a host that has the card.
- `tests/raspios/`: Raspberry Pi OS the same way: the card of
  `scripts/raspios-card.sh`, the release image as Raspberry Pi Imager
  writes it, through its first boot, which reboots, to the login
  prompt, then a login, commands and a power off. About ten minutes;
  optimized builds only, on a host that has the card.
- `tests/fuzz/`: libFuzzer targets for what smirror reads from an SD
  card, which may be anything: the MBR, FAT volumes, `config.txt` and
  devicetree blobs. `scripts/fuzz.sh` builds them with clang,
  AddressSanitizer and UBSan, and runs each from seeds that real tools
  make.
- Both modes of `-jit`: where the JIT runs (Linux x86-64), each
  bare-metal program (`add_guest_test()`) and each session runs again
  with `-jit on` as `<name>-jit`, which must give the same output, and
  `scripts/boot-log.sh` boots each chain in both modes and fails unless
  the two logs are the same byte for byte: on the virtual clock, a
  difference in what the guest ran shows in the times Linux prints.
  `tests/unit/test_arm64_jit.c` runs code on two machines, one in each
  mode, and compares them turn by turn; for each class of instructions
  that `jit_insn.c` covers, it runs random encodings from random states
  at each Exception level, both PSTATE.SP and TBI values, and checks
  that exactly the encodings that the interpreter executes got code of
  their own. The unit tests of single instructions run one instruction
  a turn, which never holds a whole block, so they test the interpreter
  alone.
