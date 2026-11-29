# Status

Update this file at the end of every task, in the same commit as the
work (or the next one), so a new session starts from here.

- **Date:** 2026-11-28
- **master:** 3990140 (phase 3a.4 and its notes; 3b.1 on top once
  committed).
- **Phase 3.0 done:** the profile before the JIT, in
  `.claude/knowledge/performance.md` ("Phase 3.0"): 92 % of Pi OS's host
  time is the interpreter; the guest code is flat integer, load/store
  and branch code; U-Boot's waits are most of the Linux session.
- **Board:** raspi3b. Roadmap items 1-5 done: from power on, the
  firmware HLE, U-Boot, Linux to the BusyBox shell
  (`docs/boot-logs/raspi3b-uboot-linux.log`), and an unmodified
  Raspberry Pi OS Lite to its login prompt
  (`docs/boot-logs/raspi3b-raspios.log`, `tests/raspios/`).
  Networking to the host is done: `-net tap`, `-net pcap`, `-net user`
  with TCP and `hostfwd`.
- **Last task:** performance phase 3b.1: integer instructions and
  branches in native code (`src/cpu/arm64/jit_insn.c`): ADR/ADRP,
  ADD/SUB (immediate, shifted register) with and without flags,
  MOVN/MOVZ/MOVK, logical (shifted register), B, BL, B.cond, CBZ/CBNZ,
  TBZ/TBNZ, BR, BLR, RET; the rest stays calls of the interpreter. The
  cache key gains PSTATE.SP (`ARM64_JIT_FLAGS()`). A differential test
  in test_arm64_jit.c runs random encodings of 18 classes from random
  states at every EL against the interpreter and checks which got code
  of their own. Measured (bench.sh, off -> on): loop 2.30 -> 0.68 s
  (296 M instructions/s), U-Boot -clock virtual 38.6 -> 32.0 s. Plan
  and details: `.claude/knowledge/performance.md`, "Phase 3b".

## Next tasks

1. **Next: performance phase 3b.2**: the rest of the integer
   instructions in jit_insn.c (logical immediate, bitfield, EXTR,
   extended register, ADC/SBC, CCMP/CCMN, CSEL family, multiplies,
   divides, variable shifts, REV, CLZ, CLS, RBIT; CRC32 stays), each
   class moved to `covered` in test_arm64_jit.c's table; then 3b.3
   (measure, docs), 3c (loads and stores), 3d (lazy NZCV), 3e
   (chaining). Plan: `.claude/knowledge/performance.md`, "Phase 3b".
2. The console hang: typing while the kernel prints a line (see
   tests/linux/user.txt); find which side (PL011 or the guest) loops.
3. Display (HVS channels, pixelvalves, HDMI) and USB keyboard/mouse.
4. I2C, SPI, PWM devices; Bluetooth; WiFi (SDIO chip).
5. A second board: the add-board skill.
6. Last, nice to have: MMAL streaming (VCHIQ bulk transfers, port
   formats, enable, buffers; ISP and image_fx in C; video decode and
   encode would need a host codec library, the owner's call),
   `/effort xhigh`. Not needed by Pi OS Lite or by switch-like boards.
   Audio extras (mixing, bulk, IEC958) only if a user needs them.
   UDP forwards (`hostfwd=udp:`) if a user needs them.

## Open questions only a real board can answer

`lsusb -v -d 0424:ec00 | grep -E "bcdDevice|bDeviceProtocol"`,
`lsusb -v -d 0424:9514 | grep bmAttributes` (ours 0xC0; a LAN9512 shows
0xE0), `sudo ethtool -d eth0 | head -5` (ID_REV revision; ours 0).
`v4l2-ctl -d 10 --list-formats-out` (ours: MPG4 H264 H263 MJPG; the
order after MPG4 and H263 itself are guesses), `-d 18 --list-formats-out`
and `--list-formats` (ours: YU12 NC12), `-d 31 --list-formats-out`.
`vcgencmd version`, `measure_temp`, `get_mem arm`, `measure_volts`,
`get_throttled`, and `for c in arm core v3d h264 isp uart emmc; do
vcgencmd measure_clock $c; done` (the shapes and clock numbers ours
follow), and `vcgencmd foo` (what an unknown command answers).
`sudo ethtool eth0` with a cable, and `cat /sys/class/net/eth0/carrier`
right after `ip link set eth0 down; ip link set eth0 up` (whether the
lite reset at open drops the link: ours keeps it).
`amixer -c Headphones contents` after boot (the controls' starting
values; ours follow Linux: switch off, 0 dB, auto).
On Raspberry Pi OS with no display: the HVS's `DISPCTRL` and `DISPSTAT`
as the firmware leaves them (`sudo busybox devmem 0x3f400000` with vc4
blacklisted; ours read 0), and which VCHIQ services the firmware has
(`sudo vcgencmd version` works, so `GCMD` at least).
