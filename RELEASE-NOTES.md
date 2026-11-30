# Release Notes

## v26.11.30.0053 — The loader reads the display controller but stops writing it

**Date:** 2026-11-30
**Status:** gate PASS; hardware run left a stripe on the next iOS boot.

The A5 device tree puts the CLCD at `0xa104000`, with layer 0's base at
`+0x44` and the scanned line at `+0x54` (Cascadia moved that base by hand and
the picture followed).  Writing our buffer address there from the loader did
take effect, but it also carried over: the next iOS boot briefly scanned our
framebuffer and showed a column of the loader's text until it repainted, then
the iPad restarted.  The loader now only *reads* base, position and status for
its report; re-initialising the display belongs in NetBSD, where a failure
cannot disturb iOS.

## v26.11.30.0045 — The panel stops being scanned at the hand-off

**Date:** 2026-11-30
**Status:** gate PASS; hardware probe answered.

The loader now paints the whole framebuffer red after its hold, immediately
before jumping.  On the iPad the screen stayed on the loader's two-line report
and then the device reset, so the red was never scanned: the display stops
being driven at the hand-off, and the loader's frame is the last one it shows.

That result also settles the framebuffer console.  The `/chosen` fix makes
`genfb0` and `wsdisplay0` attach in QEMU, but `simple-framebuffer` only writes
memory; on hardware that memory is no longer being scanned.  A panel console
on the iPad needs a display-controller driver that programs the panel, not
just a framebuffer node.

## v26.11.30.0040 — The panel becomes the kernel's console

**Date:** 2026-11-30
**Status:** the bundle gate PASSes and the QEMU boot reaches `wsdisplay0` and
the ramdisk shell; on hardware the bundle still resets about 45 seconds after
the hand-off and no kernel text has been seen.

The device tree carried its `simple-framebuffer` node at the root, but
NetBSD's `arm_simplefb` only searches `/chosen`, so genfb never attached and
the kernel had no console without the 30-pin UART.  The node now sits under
`/chosen`, and `/chosen` gained `#address-cells`/`#size-cells` so its `reg`
decodes.  The QEMU boot now prints

```
genfb0 at simplebus2: Simple Framebuffer (1024x768 32-bpp @ 0x9f6fc000)
wsdisplay0 at genfb0: console (default, vt100 emulation)
```

and continues to the ramdisk shell.

The loader report is now two short lines in a half-size font -- `R2`/`R3`
first, then `R0`/`R1` -- painted before the teal fill and the UART banner,
because the panel only scans one more frame after the hand-off.  It then holds
that frame for about five seconds before jumping, which also makes the text
photographable.  The gate samples the framebuffer during the hold, since the
kernel clears the screen as soon as `genfb` attaches.

## v26.11.29.2358 — The loader writes where it is on the glass

**Date:** 2026-11-29
**Status:** bundle gate and a bundle run PASS; the text has not been seen on
hardware.

The teal fill proved only that the loader ran.  It now also prints five lines
at the top left with a 5x7 font drawn at 6x6 pixels a dot: `A5BOOT NETBSD`,
the entry `R0`/`R1`, `R2`/`R3`, `CPSR`/`SCTLR` and `JMP 80008000`.  A kernel
that dies before its own console leaves those lines on screen, which is the
only register-level view available without the 30-pin UART.

Two notes from the first hardware attempt: the loader does run under iBEC's
`upgrade` boot (the panel changed), and the 120-second watchdog deadline did
not reset a hung kernel -- the screen stayed up and only Power+Home recovered
the iPad.  That deadline is not a safety net on hardware yet.

## v26.11.29.2310 — A first boot without the 30-pin UART

**Date:** 2026-11-29
**Status:** the loader change is in the bundle gate and a bundle run PASSes;
the panel checkpoint has not been seen on hardware.

No UART breakout is available, and the probe has nothing to say without one,
so the first boot now has two cable-free observations.  The loader fills the
bottom 384 rows of the panel with dark teal before jumping: a changed screen
proves the bundle ran even if the kernel dies before a console attaches.  The
top of the panel is left alone so the framebuffer console still draws there
and the emulator's framebuffer check still samples that area.  From
`applea5udc0` onward the same output also goes over USB CDC-ACM.

A correction to the USB console: it is output-only.  The console tee inherits
`cn_dev` from the UART, `/dev/console` still opens the UART's tty, so typing
into the ACM endpoint does not reach the shell.  The host-side section no
longer claims otherwise.

## v26.11.29.2300 — A console input path, and wdogctl actually runs

**Date:** 2026-11-29
**Status:** the gate drives `wdogctl -d` through the console and gets
`WDOG_DISARM:0`; the A5 hardware still has no console cable.

QEMU's `virt` machine has no A5 UART model and the kernel's console tty is
fed by that UART's interrupt handler, so a harness cannot send keystrokes.
The emulator's closest equivalent is now in the gate: test images carry
`/bin/a5-console-type`, which queues a line into the console tty with
`TIOCSTI`, and `/etc/wdogtest`, which runs before the shell and types

    wdogctl -d; echo WDOG_DISARM:$?

`test-a5-qemu.py --wdog-check` waits for the shell's `WDOG_DISARM:0` rather
than the prompt (the echoed command contains the label too).  The normal
ramdisk carries neither file.

That first execution exposed a wrong assumption: the ramdisk created
`/dev/sysmon` as char 250 from `majors.std`, but evbarm's generated `devsw.c`
puts sysmon at major **101**.  The image now creates `/dev/watchdog` (the
path `wdogctl` opens) and `/dev/sysmon` as char 101, minor 1, and the command
returns 0.  No driver change was needed: sysmon's module init runs for this
built-in kernel.

Adding the two programs overflowed the 10 MB image, so the ramdisk copies of
`sh`, `ls`, `cat`, `echo`, `ps`, `df`, `mkdir`, `rm` and both inits are now
stripped; their symbol tables were most of the difference.

## v26.11.29.2247 — Disarm the boot deadline from the ramdisk

**Date:** 2026-11-29
**Status:** builds and the emulator gate PASSes; `wdogctl` was not run, and
the A5 watchdog is hardware-only.

The 120-second deadline was armed on purpose but could not be disarmed from
the ramdisk, so every boot reset after two minutes.  `wdogctl` is now in the
crunch list, linked into the static `ramdisk-tools`, symlinked into `/bin`,
and the image creates `/dev/watchdog` and `/dev/sysmon` as char 101, minor
1, the sysmon major and watchdog minor.  At `# `, `wdogctl -d` stops the timer and `wdogctl -e -p 120`
arms it again at the driver's maximum.

The build confirms the symlink, its target and the device node (`101,1`,
mode 600) in the staged tree, and the wdogctl RCS string is in the stripped
binary; the emulator still cannot type at a shell, so the ioctl path is
checked only by inspection.

## v26.11.29.2244 — Wrap and check the PC-less kernelcache

**Date:** 2026-11-29
**Status:** the verifier passes on a container built from the same layout and
rejects a corrupted one; Cascadia's wrapper has not been run here.

`tools/make-a5-pcless.py` drives `make-pcless.py` from a Cascadia checkout and
then re-parses what it produced instead of trusting it: the img3 header and
tags, the absence of a KBAG, the complzss sizes and all-literal stream, the
single Mach-O `__TEXT` segment at 0x80000000 with its entry PC, iBEC's load
and heap limits, byte-for-byte equality with the bundle, and the bundle's own
DTB at 0x81000000.  It fails before the files reach the iPad, where a wrong
container costs a kloader sleep and a watchdog reset to discover.

`--verify-only` re-checks an existing output directory without a Cascadia
checkout, `--cascadia`/`CASCADIA` locates the wrapper, and the IPSW and device
tree default to a K93 firmware build's outputs.  The 16,779,789-byte bundle
becomes an 18,882,288-byte kernelcache in the synthetic check, inside iBEC's
0x3f00000 load limit and its 40 MiB heap room.

## v26.11.29.2242 — A PC-less route for the NetBSD bundle

**Date:** 2026-11-29
**Status:** the loader change is in the emulator gate; the iOS staging has
not been run.

iBEC's `upgrade` boot starts the bundle the way it starts a kernel, with the
MMU and caches on, while the loader assumed the state the probe reports (off).
The loader now clears SCTLR M, C, I and Z and invalidates the I-cache itself,
the same teardown Cascadia's loader performs, so either entry state works; the
bundle gate still PASSes.

`docs/netbsd-a5-hardware-bringup.md` gains a step 3 that stages the bundle on
the iPad's own iOS.  `/kernelcache` must be an img3 `krnl` wrapping a
`complzss` Mach-O whose single segment is the bundle at `0x80000000`; the
NetBSD bundle has that shape and goes in unchanged.  The container comes from
Cascadia's `make-pcless.py` (GPL, used from its checkout, not vendored), the
16,779,789-byte bundle becomes an ~18.9 MB kernelcache inside iBEC's limits,
and the existing Linux `/kernelcache` is backed up before it is replaced.

## v26.11.29.2238 — A CDC-ACM console on the A5 UDC

**Date:** 2026-11-29
**Status:** builds and the emulator gate PASSes; the console path has not run
against a USB host yet.

The UDC gadget carried only ECM, so NetBSD had no console without the 30-pin
UART breakout even though Linux on the same controller shows the hardware
supports ACM (`/dev/ttyGS0`).  The configuration now declares a second IAD
group, a CDC ACM control interface (2) and data interface (3), with EP4 for
notifications, EP5 bulk IN, and EP6 bulk OUT; the device class becomes
multifunction so both functions bind.

`apple_a5_udc` installs a console tee when the host sends
`SET_CONFIGURATION`: kernel output goes to both the previous console and EP5,
and `cngetc()` returns bytes the host typed into the ACM endpoint before
falling back to the old console.  The tee inherits `cn_dev`, so `/dev/console`
still opens the UART and the framebuffer console keeps working.  Nothing
changes in QEMU, where no host enumerates the gadget and the tee is never
installed.  `SET_LINE_CODING` is acknowledged (the seven data bytes are read
and discarded), `GET_LINE_CODING` reports 115200 8N1, and
`SET_CONTROL_LINE_STATE` is accepted.

The tee only exists after the host configures the gadget; if it never
enumerates, output stays on the UART unchanged.  Input over ACM is queued by
the interrupt handler and consumed by the polled console read.

## v26.11.29.2220 — Bootable bundle and the hardware runbook

**Date:** 2026-11-29
**Status:** the bundle boots to a shell in `qemu-system-arm`; nothing has run
on the iPad.

Three pieces were missing between "the payload exists" and "try it on the
device safely":

- **`tools/a5-boot-loader.S`** — a small loader that replaces Cascadia's GPL
  one for NetBSD: parks the secondary core, arms the watchdog, prints
  `A5BOOT netbsd` on the UART iBoot left running, and enters the trampoline
  with `r0 = 0`, `r1 = ~0`, `r2 = DTB`.  Its UART wait is bounded, so a wrong
  UART cannot stop the hand-off.
- **`tools/build-a5-bundle.py`** — assembles
  loader + pad to `0x8000` + payload + pad to `0x81000000` + DTB, refuses
  overlap, a loader over 32 KB, a DTB without the FDT magic, and any
  relocation left in the flat loader section.  `build-a5-ramdisk.sh --bundle`
  drives it with the initrd-patched DTB.
- **`docs/netbsd-a5-hardware-bringup.md`** — probe bundle first, check that
  the 30-second watchdog returns to iOS, then the NetBSD bundle, what the
  UART should show, the 120-second deadline, and recovery.

`tools/test-a5-qemu.py --bundle` enters the bundle at `0x80000000` as iBEC
would.  It has to break at the trampoline's scratch copy before breaking at
`0x80000040`, because that address is also an instruction inside the loader
and the first version stopped on a watchdog store.  The run reports the entry
registers, a byte-exact relocated kernel, the shell banner and the framebuffer
check, then PASS.

The emulator also caught a real bug in the loader: `bl puts` is a relocation
in a flat binary and was left unresolved, and the fix (the probe's `adr lr` /
`b` form) is now enforced by the builder.

## v26.11.29.2211 — Arm a boot deadline instead of disarming the A5 watchdog

**Date:** 2026-11-29
**Status:** builds and the emulator gate PASSes; the deadline and the reset it
triggers are hardware-only.

`apple_a5_wdog_attach()` used to disable the counter, which cancelled any
watchdog the loader had armed.  On a device with no serial cable and no
keyboard that left a hang unrecoverable without holding Home+Power.  The driver
now registers with `sysmon_wdog` and arms a 120-second deadline in
`WDOG_MODE_UTICKLE`: sysmon records it as armed, nothing pets it, so a boot
that has not reached a shell by then resets the SoC back to iOS.  A boot that
has can disarm it with `wdogctl -d`.

The register sequence (disable, clear, reload, interrupt off, enable with a 1:1
divider) is the one `tools/a5-loader-probe.S` and Cascadia's loader already
use.  QEMU does not model the counter, so the emulator run proves the attach
line and the writes, not the reset.

## v26.11.29.2202 — Framebuffer console on the loader's panel

**Date:** 2026-11-29
**Status:** attaches and renders in `qemu-system-arm`; the panel has not been
driven from NetBSD on hardware.

The bundle loader leaves 1024x768x32 at `0x9f6fc000` scanning out, so the
kernel can put a console there without a display-controller driver.  The DTS
gains a `simple-framebuffer` node and `APPLE_A5` gains `genfb`, `wsdisplay`,
`WSEMUL_VT100` and `WSDISPLAY_MULTICONS`.

`format` is `x8r8g8b8`, not the panel's real `a8r8g8b8`: NetBSD 10.2's
`simplefb` has no case for the latter, and the two name the same byte order in
memory (B, G, R plus one byte the panel ignores).  Multicons is what keeps the
serial console: `wsdisplay_cnattach()` makes the framebuffer `cn_tab` and halts
the old console, but forwards every byte to it as well.

Verified in QEMU: `genfb0 ... Simple Framebuffer (1024x768 32-bpp @
0x9f6fc000)`, `wsdisplay0 at genfb0: console`, the serial log continues to the
shell, and the first 32 KB of the region holds 1093 non-zero words in two
values -- text on a cleared background.  `tools/test-a5-qemu.py` now finds the
node in the DTB and fails the gate if the framebuffer was never drawn; it reads
with the gdb stub's physical-memory mode because the kernel maps the panel into
its own I/O window.

Still output only: there is no keyboard path yet, and `genfb` attaches during
autoconf, so early boot and panics stay on the serial console.  The hand-off
document now records the geometry, and the multi-boot notes record the input
options (USB host keyboard, Zephyr2 touch, or serial only).

## v26.11.29.2153 — Build-time boot -v for the payload DTB

**Date:** 2026-11-29
**Status:** verified in `qemu-system-arm`.

`tools/build-a5-ramdisk.sh --verbose` passes `--bootargs=-v` to
`tools/make-a5-payload.py`, which adds `bootargs = "-v"` to the `/chosen`
node of the DTB copy it hands the kernel -- the same rewrite that adds the
initrd range -- and records the value in the manifest.  The board DTS is not
modified.

Checked: the generated DTB decompiles to `bootargs = "-v";` with the flag
and has no `bootargs` property without it; the gate passes with `--verbose`
and the kernel prints its verbose-only timecounter lines.  One limitation is
worth knowing: messages emitted from `ap_bootstrap()`, such as the platform
glue's PMU charger line, still cannot appear, because the FDT platform calls
`plat->ap_bootstrap()` before it parses `/chosen/bootargs`.  The REG_ON
report from the SDIO attach happens later and does print.

## v26.11.29.2148 — Report the REG_ON register under boot -v

**Date:** 2026-11-29
**Status:** builds and the emulator gate PASSes; the line has not been seen on
hardware.

`apple_a5_pmu_wifi_power()` now logs what the D1946 held and what the
read-back says, so the first hardware boot answers whether the release took
instead of only whether CMD5 later failed:

```text
apple_a5: PMU 0x64 REG_ON 0x09 -> 0x0b
```

When bit 1 is already set it prints the value it found; an unreadable
register or a failed write prints the register and the error.  All of it is
`aprint_verbose`, so a normal boot stays quiet, and the SDIO driver no longer
prints its own line for the same failure.

## v26.11.29.2147 — Release the BCM4329 from reset before probing SDIO

**Date:** 2026-11-29
**Status:** builds and the emulator gate still PASSes; the reset release is
hardware-only.

The Linux boot log from the iPad showed a step the NetBSD probe was missing.
Linux allocates an `mmc-pwrseq`, and the PMU dump from the same boot reads
register `0x64 = 0x09` -- bit 1, the BCM4329's REG_ON (PMU GPIO 3), clear --
so the chip sits in reset until the host releases it.  The NetBSD driver
never touched it, which would have produced `no card answered CMD5` on
hardware however the host was clocked.

`apple_a5_sdhc_card_probe()` now calls `apple_a5_pmu_wifi_power()` after bus
power is applied, waits 100 ms for the chip's boot ROM, then clocks the bus
at 400 kHz and sends CMD5, the order the pwrseq gives Linux.  The helper
lives in the platform glue because that is where the polled I2C0 path to the
D1946 already is; `tools/apple_a5_pmu.h` is its one-function interface.
NetBSD's `fdtbus_register_mmc_pwrseq()` exists, but nothing in `dev/sdmmc`
calls it, so there is no generic path to attach to.

Also checked against the log: the SDHCI base clock (48 MHz) and the 25 MHz
card speed match the driver's constants, and the DAT-reset realignment Linux
logs on this boot is the quirk the driver's CMD53 hook implements.

## v26.11.29.2141 — Capture the iPad USB console to a timestamped log

**Date:** 2026-11-29
**Status:** tested against a local pty and against the tethered iPad.

`tools/a5-console-log.py` copies the iPad's CDC-ACM console (`/dev/cuaU0` on
the FreeBSD tether host, `/dev/cu.usbmodem*` on macOS) to stdout and appends
it to `ipad-console-<UTC>.log`.  One run can cover a whole bring-up session:
the device is reopened when a boot re-enumerates it, and each open, loss and
stop is marked with a `# capture:` line in the log.  `--send ''` writes a
bare CR to jog a prompt into the log, `--duration` bounds an unattended run,
and Ctrl-C ends it cleanly.

Tested two ways: a pty fed known bytes produced the exact stream plus the
open and stop markers, and a four-second run on the tethered iPad wrote the
Linux root prompt (`~ # `) with its cursor-position escape intact.  This is
the Linux gadget console; the NetBSD UDC driver is CDC-ECM only, so a NetBSD
boot still needs the 30-pin UART cable.

## v26.11.29.2137 — SDIO gate and charger observed on the iPad (Linux side)

**Date:** 2026-11-29
**Status:** observation only; the device was running Linux, not NetBSD.

The tethered iPad 2 was up under the Cascadia Linux 6.12 port, so its clock
framework, SDIO driver and PMU driver could be read directly.  The board
identifies as `iPad2,1` (`apple,k93ap`), not the `K94AP` target, but the SoC
and both blocks are the same.

- `sdhci-apple-s5l 30000000.sdio: SDHC version 0x0002, capabilities
  0x69a530b0`, then `mmc0: new SDIO card at address 0001` and the BCM4329
  answering at `0x18000000`; `data buffer one word late after an error:
  realigned (1)` shows the DAT-reset realignment quirk in use.
- `clk_summary` lists `sdio-ps` at 24 MHz, enable count 1, consumer
  `30000000.sdio`, id `gate` -- the node, rate and `clock-names` the NetBSD
  tree now uses.
- `apple-pmu-charger ... charger@3d: 0x3d = 0x02 (100 mA) at probe, VBUS on,
  armed`, the iBEC default the platform glue now raises.  The driver had
  taken the limit to 1000 mA and the battery still read `Discharging` with
  `online` 0, so 500 mA will not stop the drain on a host port either.

No NetBSD dmesg lines exist for this yet: the 30-pin UART breakout is not
attached, no NetBSD boot chain is staged on the device, and the NetBSD UDC
driver offers no serial console over USB.

## v26.11.29.2128 — SDIO clock gate, PMU charger arming, hand-off check

**Date:** 2026-11-29
**Status:** builds and the emulator boot still PASSes; the gate write and the
charger write are hardware-only.

Three open items from the network bring-up are now handled in the tree.

- **SDIO clock gate.** The SDHCI block's PMGR gate is SDIO-WIFI at
  `0x3f1010b8`: bits 3:0 are the requested mode, bits 7:4 the actual mode, and
  `0xf` in both means running. `tools/apple_a5_clk.c` is a small `clk(9)`
  backend for `apple,s5l8940x-pmgr-clk-gate` nodes; the K94AP DTS declares
  `sdio_ps` at that register and gives `sdio@0` `clocks = <&sdio_ps>` with
  `clock-names = "gate"`, so `apple_a5_sdhc` enables the clock before it maps
  and probes the block. iBEC resets the clocks it does not use, so this
  cannot be assumed on.
- **PMU charger.** The platform glue now writes the D1946's USB input limit,
  register `0x3d`, at bootstrap. iBEC leaves it at `0x02` (about 100 mA) while
  a tethered iPad 2 draws 500-750 mA; if the register reads lower it is set to
  `0x22` (500 mA, a USB host port's guaranteed current) and read back, and
  both values are logged. The encoding is 12.5 mA a step from 75 mA,
  `code = (8 * mA - 600) / 100`. The I2C write is three bytes,
  START/register/value+STOP, followed by a 2 ms settle, because this polled
  path has no completion interrupt.
- **Loader hand-off.** The rebuilt 15,695,872-byte payload loads at
  `0x80008000`, stages the 2,965,440-byte kernel at `0x80009000`, relocates it
  to `0x80000040`, uses `0x80400000` for stage 2, puts the 10 MB initrd at
  `0x80500000`-`0x80f00000` and the DTB at `0x81000000`. The ranges do not
  overlap, and `tools/test-a5-trampoline.py` reports the relocated image
  matching and `r0=0x0 r1=0xffffffff r2=0x81000000`. What the loader does
  with those addresses is still unverified.

The full gate (`tools/build-a5-ramdisk.sh --dts
 tools/dts/apple-a5-ipad2-net.dts --test`) exits 0 and the log shows
`applea5clk0 at simplebus1: PMGR clock gate sdio_ps (on, 0xffffffff)`,
`sdhc0: no controller at 0x30000000; not attaching`, `root on md0a` and the
`# ` prompt. QEMU has neither the PMGR, the SDHCI block nor the D1946, so it
exercises the all-ones gate read and the failed charger read only.

## v26.11.29.2124 — A5 SDIO attach no longer wedges boot

**Date:** 2026-11-29
**Status:** both bail-out paths verified in `qemu-system-arm`; the
card-present path is still hardware-only.

`apple_a5_sdhc` handed the block at `0x30000000` straight to `sdhc(4)`.
There is no card-detect pin, and `sdmmc(4)` keeps `config_pending` raised
until its probe of the card completes; `mountroot` waits for that with no
timeout.  A block that reads all ones, or a chip that never answers, therefore
stopped boot dead: the console ended at `exuart0: interrupting on irq 21` and
the PC sat in `armv7_cpu_sleep`, with each command timing out after three
seconds and nothing printed to explain it.

The driver now probes the block and the card before attaching.  An all-ones
`SDHC_HOST_CTL_VERSION` means the block is absent or unclocked, so it reports
that and leaves the bus alone.  Otherwise it puts 3.3 V on the bus, clocks it
at 400 kHz, and asks CMD5 for the SDIO OCR with a 200 ms bound; only a
response hands the host to `sdhc(4)`.  `sdmmc_delay()` takes microseconds, so
the old 10 µs waits in the DAT-reset realignment were 100× too short; they are
now 100 µs, and the state wait is 1 ms.

`tools/build-a5-ramdisk.sh` also carries the fixes the first full build
needed: the duplicate `dev/sdmmc/files.sdmmc` include is removed instead of
added, `applea5udc` attaches `with apple_a5_udc` so the config and the
`cfattach` agree, `pseudo-device loop` is present, `../compile/APPLE_A5` is
created before `nbconfig`, and `nbmake MAKEOBJDIR=.` keeps the kernel build
in the config directory instead of `/usr/obj`.

With the production K94AP DTS the emulator now prints `sdhc0: no controller
at 0x30000000; not attaching` and still reaches `root on md0a` and the `# `
prompt; with the SDIO block mapped but silent it prints `sdhc0: no card
answered CMD5; leaving the bus idle` and also reaches the prompt.  The
card-present path (`CMD5 answered`, then `sdhc_host_found`) has not run.

## v26.11.29.1204 — A5 network paths: SDIO/BCM4329 and DWC2 CDC-ECM

**Date:** 2026-11-29
**Status:** first-pass drivers, build wiring and DTS added; not yet compiled on
the `d13` builder or run on the iPad.

The two network paths now have source in the tree. Neither is claimed to work
on hardware yet.

- `tools/apple_a5_sdhc.c` attaches the SDHCI block at `0x30000000` through the
existing `sdhc(4)` and `bwfm(4)` stack. The A5 reports SDHCI 3.00 but behaves
as 2.00, so the build applies an `SDHC_FLAG_FORCE_V2`; a vendor hook issues two
stable 4-byte CMD53 reads after a DAT reset to realign the dual-bank data
buffer. `patch-apple-a5-net.py` also adds the BCM4329 product entry to
`if_bwfm_sdio.c` and ports the `minioctl` host workarounds: scan-time ioctls
may fail, and `wsec`, `auth` and `wpa_auth` fall back to their legacy ioctls.
- `tools/apple_a5_udc.c` is a standalone DWC2 device-mode CDC-ECM function. It
answers standard and CDC control requests, uses EP0 control, EP1 interrupt IN,
EP2 bulk OUT and EP3 bulk IN, and exposes `ue0` with the locally administered  locally administered Ethernet address. NetBSD has no production USB gadget
  stack, so this is a self-contained function rather than an attachment to
  `dwctwo(4)`.
- `tools/dts/apple-a5-ipad2-net.dts` adds the SDIO, BCM4329, DWC2, OTG PHY and
USB-complex nodes. `tools/build-a5-ramdisk.sh --dts` compiles it and uses the
result as the payload DTB; the same script copies the drivers and applies the
idempotent upstream patch.

Remaining blockers are explicit: Apple's BCM4329 firmware is still needed and
uses the `minioctl`/`wl_bss_info` v108 format; the compatibility changes cover
the known host-side ioctls but have not been exercised against the blob. The
CIS quirks still need validation against the Apple CIS, and the DWC2 PHY is
left in the state iBoot configured for the USB boot. The kernel has not been
built with these files yet.

## v26.11.29.1102 — A5 watchdog reset and sysmon watchdog

**Date:** 2026-11-29
**Status:** kernel builds and the watchdog attaches in QEMU; reset is not
verified on hardware.

The A5 DTB's `timer@f103020` node is now claimed by `apple_a5_wdog.c`. The
driver disables the 24 MHz counter at attach and registers it with
`sysmon_wdog`; a timeout resets the SoC back toward iOS. The platform reset
path arms the same counter for a one-second reset, so the ramdisk's `reboot`
command no longer stops at "reset not implemented".

QEMU boots kernel `#5` to the shell with `applea5wdog0 at simplebus1: Apple A5
watchdog (30 s default)`. QEMU does not model the A5 reset timer, so the actual
reset and a sysmon timeout remain hardware-only tests.

The serial console (`exuart0`) remains the only interactive path. No network
driver is present: Wi-Fi needs an Apple SDIO/BCM4329 port, and USB Ethernet
needs a DWC2 gadget stack.

## v26.11.29.1031 — Prefer the A5 PMU RTC with a synthetic fallback

**Date:** 2026-11-29
**Status:** PMU code compiles and the fallback boots in `qemu-system-arm`;
still not run on the iPad.

The platform glue now maps I2C0 at `0x33200000` and reads the Dialog D1946's
seconds counter at register `0x5d` from the boot path. Because the counter's
byte order and epoch are not documented, the four plausible interpretations
are compared with the payload's `netbsd,boottime`; only one within ten years
is accepted. A failed, timed-out or implausible read falls back to the
synthetic TODR, so a dead battery cannot put the date decades out.

QEMU models neither the A5 I2C controller nor the D1946. Kernel `#4` boots to
the ramdisk shell with no entropy, TOD, filesystem-time or date-check warning,
which exercises the fallback only; the real PMU read, its byte order and its
epoch remain unverified until the iPad is attached. The DTB is still K93AP.

Details: [A5 boot payload](docs/netbsd-a5-boot-payload.md).

## v26.11.29.0918 — Job control, ramdisk utilities and a quiet boot

**Date:** 2026-11-29
**Status:** shell, job control, utilities and boot warnings verified in
`qemu-system-arm`; still not run on the iPad.

The ramdisk now reaches a shell with job control. `/dev/tty` was pointing at
the old major-1 ctty; on this kernel `cons` is cdevsw major 2, so both
`/dev/console` and `/dev/tty` are `c 2 0`. The init is split in two: the
assembly wrapper opens the console and execs a C init; the C init forks (PID 1
cannot `setsid()` itself), starts a session, takes the console with
`TIOCSCTTY`, reopens it so the vnode layer records the controlling tty, and
runs `/bin/sh -i`. The `can't access tty; job control turned off` warning is
gone.

The image also carries a crunched `/bin/ramdisk-tools` with `dmesg`, `uname`,
`date`, `pwd`, `sleep`, `sync`, `mount`, `umount`, `fsck_ffs` and `reboot`,
plus the existing `sh`, `ls`, `cat`, `echo`, `ps`, `df`, `mkdir` and `rm`.
The staged tree is 9.4 MB in a 10 MB FFS image (built with `-f 512`; the
default inode count was too small).

The four boot warnings are fixed at the payload/platform boundary: the DTB's
`/chosen` carries a 32-byte `rng-seed` and a `netbsd,boottime` timestamp; the
platform bootstrap feeds the first to `rnd_add_data()` and installs a
synthetic TODR backed by `getnanouptime()`. No entropy, TOD, filesystem-time
or date-check warning appears.

Limits: the stock NetBSD init still idles at `0x8000b610` even with its PID 1
`setsid()` warning suppressed and `ALTSHELL` removed, so the image uses the C
init; the DTB is still K93AP and nothing was run on the iPad.

Details: [A5 boot payload](docs/netbsd-a5-boot-payload.md).

## v26.11.29.0807 — Console tty and a static ramdisk shell

**Date:** 2026-11-29
**Status:** shell and utilities boot in `qemu-system-arm`; still not run on the
iPad.

The ramdisk now boots to an interactive shell. `/dev/console` was opening the
wrong cdevsw: this kernel registers `cons` at major 2 (`mem` 0, `ctty` 1), so
the node is `c 2 0`; `/dev/null` is `c 0 2`, `/dev/zero` `c 0 3` and
`/dev/tty` `c 1 0`. A minimal init (`tools/a5-ramdisk-init.S`) opens the
console on fds 0-2 and execs `/bin/sh -i`.

The userland is static (`nbmake-evbarm MKPIE=no LDSTATIC=-static`): the dynamic
loader hangs after mapping libc. The image carries `sh`, `ls`, `cat`, `echo`,
`ps`, `df`, `mkdir` and `rm` (8.3 MB) in a 10 MB FFS image at `0x80500000`;
it must stay below the DTB at `0x81000000`.

`tools/build-a5-ramdisk.sh` now does kernel, init, FFS image and payload in one
run (`--test` adds the QEMU console check). `tools/test-a5-qemu.py --console`
captures the banner and the `# ` prompt (2331 bytes, PASS) and no longer aborts
on an idle guest: its gdb packet parser is buffer-based, so an ack read while
the guest is running no longer turns into a timeout.

Limits: the stock NetBSD `/sbin/init` idles in a `namei` before opening the
console under this kernel, so the image uses the minimal init; the shell
reports "can't access tty; job control turned off" because init does not
create a session or controlling tty; and the DTB is still K93AP, not the K94AP
target.

Details: [A5 boot payload](docs/netbsd-a5-boot-payload.md).

## v26.11.29.0155 — A5 payload embeds an FFS ramdisk root

**Date:** 2026-11-29
**Status:** root mount and init exec verified in `qemu-system-arm`; still not
run on the iPad.

`tools/make-a5-payload.py --initrd` embeds an FFS image at `0x80500000`, and
`--dtb-out` writes a copy of the DTB with `/chosen/linux,initrd-start` and
`linux,initrd-end`. `APPLE_A5` already selects `MEMORY_DISK_DYNAMIC` and
`MEMORY_DISK_IS_ROOT`, so the kernel builds `md0a` from the initrd.

The trampoline payload now boots to `root on md0a dumps on md0b` and
`root file system type: ffs`, and executes the minimal static `/sbin/init`
from the image. The init is a NetBSD-branded ELF (`.note.netbsd.ident`,
`EI_OSABI=2`, EABI5 flags) linked at `0x10000`. Its console banner is not yet
emitted: the minimal kernel's `/dev/console` tty write returns `ENOSYS`, which
is the next fix. `tools/test-a5-qemu.py --console` passes on the root mount.

Details: [A5 boot payload](docs/netbsd-a5-boot-payload.md).

## v26.11.29.0053 — A5 UART attaches and takes interrupts

**Date:** 2026-11-29
**Status:** executed in an emulator; still not run on the iPad.

`exuart0` attached before the AIC and the DTB's fixed clock, so its interrupt
decode failed and the console tty never attached. The driver now stores its
phandle and defers the clock lookup/enable and the interrupt decode/establish
to `config_interrupts()`, keeping RX interrupts off until a handler exists.
`APPLE_A5` also configures the fixed clock with `fclock* at fdt?`.

The trampoline payload boots with `exuart0 at simplebus1: console`,
`fclock0 at simplebus0: 24000000 Hz fixed clock (refclk24mhz)` and
`exuart0: interrupting on irq 21`, captures 2203 bytes to the root prompt and
passes under `qemu-system-arm` (kernel SHA-256
`5f1d8c10f5b7e7734b55d7eec2a385f3b1d723b021ace4e51ddeb4411f014cc5`). The DTB
is still K93AP; the iPad 2,2 has not been run.

Details: [A5 boot payload](docs/netbsd-a5-boot-payload.md).

## v26.11.29.0030 — iBEC hand-off disassembled; loader probe added

**Date:** 2026-11-29
**Status:** probe checked in an emulator; disassembly from the K93 iBEC; not
run on the iPad.

The K93 autogo hook at `0x9ff2366c` branches to a trampoline at `0x9ff45c80`
that `blx`es the USB transfer buffer after a cache flush, with the MMU and
caches still on and no Linux registers set. Cascadia's bundle loader then
flushes L1/L2, clears SCTLR M/C/I/Z and enters `0x80008000` with `r0 = 0`,
`r1 = ~0` and `r2` set to the DTB appended to the image, not the manifest's
`0x81000000`.

`tools/a5-loader-probe.S` reports that state over the A5 UART, including
SCTLR, TTBR0, CPSR, MIDR and the FDT magic at `r2`, and arms a 30-second
watchdog reset. `tools/test-a5-probe.py` checks it under `qemu-system-arm`
(PASS). The kernel still boots through the trampoline with the UART stub to
the root prompt (2232 bytes, PASS).

Details: [iBEC and the A5 loader hand-off](docs/netbsd-a5-loader-handoff.md).

## v26.11.29.0007 — Console captured live through a UART watchpoint

**Date:** 2026-11-29
**Status:** executed in an emulator; still not run on the iPad.

`--console` sets a write watchpoint on the stand-in UART's transmit register
and prints bytes as the kernel writes them. Because QEMU traps a watchpoint
before the store, the driver disables it, single-steps the store, reads the
byte and re-arms. The run captures 2232 bytes, from the
`NetBSD/evbarm (fdt) booting ...` banner through the CPU, AIC and 24 MHz timer
messages to `root device (default md0a):`, and stops there.

The capture covers the same boot sequence as the `msgbuf` dump in the previous
entry, but the two are not identical byte streams (2457 bytes in `msgbuf`).

Details: [A5 boot payload](docs/netbsd-a5-boot-payload.md).

## v26.11.29.0004 — Stand-in UART: the kernel boots to the root prompt

**Date:** 2026-11-29
**Status:** executed in an emulator; still not run on the iPad.

`--uart` points the DTB's console UART at a zeroed RAM page, where the FIFO
status reads "not full" and transmit writes are discarded. With it the plain
payload finishes console output and boots: FDT, simplebus, CPU, the exynos UART
(its interrupt decode fails), `appleintc0`, and the 24 MHz AIC timer at 100 Hz.
It then finds no file system for `md0`, cannot mount root, and waits at the
`root device (default md0a):` prompt in `cngetsn`/`cngetc` — the expected end
for a payload with no ramdisk, and not a panic.

The boot log came from the kernel's `msgbuf`, since the stub discards the
console bytes. QEMU's Cortex-A7 model, not the A5, supplies the CPU and cache
lines; the AIC reports 65535 IRQs because its registers read back all ones.

Details and the excerpt: [A5 boot payload](docs/netbsd-a5-boot-payload.md).

## v26.11.28.2356 — Where the payload stops in the emulator

**Date:** 2026-11-29
**Status:** executed in an emulator; still not run on the iPad.

`tools/test-a5-qemu.py --run SECONDS` now keeps the payload executing past the
entry checks, samples the PC, and reports QEMU's first exception. On the plain
payload the PC never moves: it sits at `0x80008a7c`, in `generic_bs_r_4+0x8`,
called from `exynos_uart_cnputc`. The console driver polls
`0xf0000000 + 0x18` for a bit in mask `0x200`; the read returns `0xffffffff`
because `virt` has no A5 UART there, so the loop never ends.

The kernel therefore runs its early start, the FDT path and platform/console
setup, then blocks in its first console write. It reaches neither the AIC nor
the timer, and it does not fault.

Details and the disassembly: [A5 boot payload](docs/netbsd-a5-boot-payload.md).

## v26.11.28.2350 — Plain payload in the emulator

**Date:** 2026-11-29
**Status:** executed in an emulator; still not run on the iPad.

`tools/test-a5-qemu.py --plain` enters the kernel payload at its final address
instead of going through the trampoline. The harness now takes its entry
address from an assembly define, and this mode skips the parameter-block
checks.

Both layouts pass the same check under `qemu-system-arm`: entry registers
`r0=0x0 r1=0xffffffff r2=0x81000000` at `0x80000040`, all 2,359,232 bytes
matching (SHA-256 `7abf822e...e869e51a`), and one instruction executed from the
entry. The plain image is the trampoline's staged kernel, so the two hashes are
identical by construction.

QEMU has no cache model in either run, so the cache-maintenance limit is
unchanged.

Details: [A5 boot payload](docs/netbsd-a5-boot-payload.md).

## v26.11.28.2348 — Trampoline run under qemu-system-arm

**Date:** 2026-11-29
**Status:** executed in an emulator; still not run on the iPad.

### Summary

`tools/test-a5-qemu.py` loads the composite payload at `0x80008000` in
`qemu-system-arm` and uses `tools/a5-emu-harness.S` to turn the MMU, D-cache
and I-cache on before entering it with the loader's registers. A gdb-stub
driver stops on the first instruction of the relocated kernel, checks
`r0`/`r1`/`r2`, and reads all 2,359,232 bytes at `0x80000040` back out.

The run passes: the trampoline executes with caches enabled, the relocated
image matches the staged kernel byte for byte (SHA-256
`7abf822e...e869e51a`, the manifest's image hash), and execution continues into
it one instruction. Because `virt` puts RAM at `0x40000000`, `0x80008000` is
only memory with 2 GiB of low RAM, and the CPU model is Cortex-A7 because
`virt` has no Cortex-A9.

### Limits

QEMU does not model the caches. The maintenance instructions are decoded and
executed without fault, but there are no lines to clean or invalidate, so a
stale-line or write-back bug would not appear here. That still needs hardware
or a cache-modelling emulator. The loader contract (load at `0x80008000`,
branch there with `r2`) is exercised by a stand-in harness, not observed.

### Verification

Driver exit status 0, with the checks above; details and the full output are in
[A5 boot payload](docs/netbsd-a5-boot-payload.md).

## v26.11.28.2332 — Cache maintenance in the trampoline

**Date:** 2026-11-28
**Status:** assembled and exercised in the host interpreter; not run on the
iPad.

### Summary

Both trampoline stages now clean and invalidate the D-cache lines they wrote
(32-byte stride) and invalidate the I-cache before branching. Stage 1 does
this for the copied stage 2 at `0x80400000`; stage 2 does it for the
relocated kernel at `0x80000040`. Without it, a loader that hands over with
caches enabled could execute stale instructions or leave dirty lines that
write back over the relocated image.

The maintenance is by virtual address, so it assumes the loader leaves the
MMU off or identity-mapped. That assumption is recorded with the other open
risks in the payload notes.

### Verification

The host interpreter test still passes on the rebuilt 2,363,328-byte payload:
the relocated image matches byte for byte, the entry registers are correct,
and the new instructions are decoded rather than skipped. The interpreter
models the cache operations as no-ops, so this checks their encoding and
placement, not their effect on a real cache.

Details: [A5 boot payload](docs/netbsd-a5-boot-payload.md).

## v26.11.28.2330 — Relocating trampoline for the 0x80008000 loader

**Date:** 2026-11-28
**Status:** trampoline written, assembled and executed in a host interpreter;
not run on the iPad.

### Summary

A two-stage ARMv7 trampoline lets the existing loader, which places the payload
at `0x80008000`, start a NetBSD kernel that must run at `0x80000040`. Stage 1
copies stage 2 to scratch RAM at `0x80400000` and jumps there; stage 2 copies
the staged kernel down (destination below source, ascending copy), restores
`r0 = 0`, `r1 = ~0`, `r2 = DTB` and branches to the entry.

The composite payload is 2,363,328 bytes and loads at `0x80008000`; the kernel
is staged at `0x80009000` and relocated to `0x80000040`.

### Verification

`tools/test-a5-trampoline.py` runs the real instruction bytes against the real
kernel image in a minimal ARMv7 interpreter: the relocated image matches byte
for byte and the entry registers are correct. It also caught the entry address
being re-read from the parameter block after that block had been copied over.
This is not hardware evidence; cache/MMU state at hand-off remains untested.

Details: [A5 boot payload](docs/netbsd-a5-boot-payload.md).

## v26.11.28.2322 — A5 boot payload: flat kernel image and DTB

**Date:** 2026-11-28
**Status:** payload built and verified on the host; not loaded on the iPad.

### Summary

A flat, loadable image of the `APPLE_A5` kernel plus the K93AP DTB, with a
manifest of load address, entry point, segments and hashes. The kernel must be
loaded at `0x80000040` (DRAM base plus the `KERNEL_BASE_PHYS` offset of
`0x40`) and entered at its first byte; the DTB goes in `r2`.

The image is 2,359,232 bytes and the DTB 1,288 bytes; both hashes are in the
manifest. `tools/make-a5-payload.py` regenerates them from the ELF and checks
the link addresses, entry point and DTB/image overlap.

### Not solved

The existing Linux boot chain loads at `0x80008000` and NetBSD does not
self-relocate, so the loader's destination and entry have to change, or a
relocating trampoline has to be added. Neither is done. There is also no root
filesystem in the payload: it should reach console, AIC and timer
initialisation and then stop at root mount.

Details, evidence and risks: [A5 boot payload](docs/netbsd-a5-boot-payload.md).

## v26.11.28.2312 — AIC1 and A5 timer: findings and kernel changes

**Date:** 2026-11-28
**Status:** both kernel milestones compile for `earmv7hf`; nothing has been
booted on the hardware.

### Correction

The first snapshot said NetBSD's `apple_intc.c` targeted the M1's AIC2 layout
and that the A5's AIC1 needed a new driver. That was wrong. The existing driver
is an AIC1 driver (event `0x2004`, affinity `0x3000`, masks `0x4100`/`0x4180`);
it was only excluded from 32-bit ARM because `files.apple` is included from
`files.generic64`. The stale claim above is left in place because it was
published.

### What changed

- APPLE_A5 now builds NetBSD's existing Apple AIC driver instead of a
  board-local duplicate, matched as `aic,1`, registering as a PIC and supplying
  `pic_splfuncs`.
- Three arm32 accommodations in the shared driver: the `aic,1` compatible, an
  `I32_bit` interrupt mask instead of the arm64 `DAIF_I|DAIF_F`, and compiling
  the generic-timer FIQ hooks only for `aarch64` (the A5 has no generic timer).
- The tick comes from the AIC1's own 24 MHz timebase and per-CPU one-shot
  countdown, with the one-shot expiry arriving as AIC event type 7. The
  timecounter is `apple-aic-timer`; `hardclock()` runs from the event handler.

### Why not the watchdog

The watchdog counter at `0x3f103020` runs at 24 MHz and its reset works, but its
interrupt half never latches on this block: `IRQ_STATUS` stays clear and AIC
hardware line 4 never fires, across every control/value combination tried by
the Linux A5 port. It cannot be the tick source.

### Verification

- `APPLE_A5` (`earmv7hf`) builds clean: 2,002,404 bytes, SHA-256
  `c87010b3353d45651c0578d269e8686215d3d1e5101cc7eb15a7b35f7fafc434`.
- `GENERIC64` (`aarch64`) also builds clean, so the shared driver edits are not
  arm32-only breakage.
- The image contains `": Apple AIC (%u IRQs, 1 FIQ)"`, `apple-aic-timer` and
  `apple_a5: 24 MHz AIC timer, %d Hz tick`.

### Still not done

No hardware boot, no proof that the AIC attaches on device or that event type 7
is delivered, no TODR, no SMP, and the `kloader`/`iBEC` hand-off is still
unexercised. Details and open risks: [AIC1 and the A5
timer](docs/netbsd-a5-aic-and-timer.md).

## v26.11.28.2056 — NetBSD `evbarm` on iPad 2: feasibility snapshot

**Date:** 2026-11-28
**Status:** research notes only — there is no bootable NetBSD port yet.

### Summary

These are the first public notes from an effort to run NetBSD on the Apple A5-based
iPad 2. They record what has been verified on the hardware, the boot path that should
work unchanged, and the kernel work that is actually required. No kernel code is
included in this release.

### Target hardware

- iPad 2 (Wi-Fi + 3G), model `A1396`, identifier `iPad2,2`, board `K94AP`
- Apple A5 `S5L8940X`: dual-core Cortex-A9 at 1 GHz, 512 MB RAM, 1024×768 display
- Stock iOS 9.3.5, jailbroken; the BootROM is never modified

### Why NetBSD

NetBSD still treats 32-bit ARMv7 (`earmv7hf`) as a first-class FDT platform, with a
clean MI/MD split. FreeBSD is winding down 32-bit `armv7`, and OpenBSD has no A5
platform support, so NetBSD is the only BSD where an A5 port is a realistic target.
It also already has `sys/arch/arm/apple/`, written for M1 (`aarch64`) but
conceptually aligned with FDT-driven Apple SoCs.

### Boot path

The chain is the same one already proven for Linux on this hardware:

```text
iOS (jailbroken)
  └─► kloader ─► signature-patched iBEC ─► NetBSD evbarm kernel + DTB
```

- The patched `iBEC` already contains Apple's NAND, FTL and HFS+ code, so it can load
  a NetBSD kernel from iOS's own partition straight into RAM. NetBSD needs no Apple
  storage driver just to boot.
- A RAM root (`md(4)`) is enough for Stage 1, so a root filesystem is not a blocker.
- Any panic or hang ends in a watchdog reset back to iOS, which makes kernel
  development on the device low-risk.
- Selection between Linux and NetBSD is a matter of which `iBEC`/kernel payload
  `kloader` is pointed at, or of pushing either kernel over USB via `kDFU`.

### Stage 1 — boot to `/bin/sh` on the framebuffer (feasible)

Reusable from NetBSD as-is:

- `simplefb` — 1024×768 console driven from the FDT framebuffer node
- `arml2cc` — PL310 L2 cache controller
- `md(4)` — embedded RAM root filesystem

Still to write:

1. **FDT platform glue** for `apple,s5l8940x` (memory map, early console).
2. **AIC1 interrupt controller + 24 MHz timer.** The existing
   `sys/arch/arm/apple/apple_intc.c` targets the M1's AIC2 register layout; A5's
   AIC1 is 32-bit with an integrated timer.
3. **Watchdog / clocksource** at `0x3f103020` (24 MHz counter). It doubles as a
   clean `reboot` back into iOS.
4. **Dialog D1946 PMU charger init** on I2C0 (`0x3c`). `iBEC` leaves the USB current
   limit at 100 mA while the tablet draws roughly 500–750 mA, so the charger has to
   be armed early or a tethered unit slowly drains even while plugged in.

### Stage 2 — I/O is the hard part

On Linux, `dwc2` in peripheral mode plus CDC-ACM/CDC-ECM gives a serial console and
Ethernet over the 30-pin cable. **NetBSD's `dwctwo` is host-mode only**, and NetBSD
has no production USB peripheral/gadget stack, so the Linux workflow does not carry
over. The three options, best first:

1. **A5 Wi-Fi** (`sdhci-apple-s5l` + `bwfm`). NetBSD ships `sdhc(4)` and `bwfm(4)`,
   but Apple's SDIO host and BCM4329 firmware need four quirks: the host reports
   SDHCI v3.00 while behaving as v2.00 (Host Control 2 kills the card clock); the
   SDIO CIS omits `FUNCE` and function tuples; the dual-bank data buffer is not
   reset by DAT reset or PMGR power cycling and drifts one word out of sync after
   read errors; and the firmware is a `minioctl` build using `wl_bss_info` v108.
2. **USB host mode** through a Camera Connection Kit — needs a `phy-apple-s5l-usb`
   driver for a keyboard or USB Ethernet adapter. USB host mode is not finished on
   the Linux side either.
3. **30-pin UART** breakout for early `printf`/DDB, before any network driver works.

### Later stages

Not present in NetBSD today, all requiring new drivers: multi-touch (Zephyr2 over
SPI1, including Apple's touch property/calibration blobs), audio (CS42L63 over
I2S0/CDMA), internal NAND (H2FMI with VSVFL/YAFTL or PPN/SFTL), and GPU
acceleration (PowerVR SGX543MP2 — `simplefb` is the realistic target).

### Not in this release

- No kernel patches or binaries, and nothing to flash.
- No touch, network, audio or storage drivers.
- No performance or stability claims — the port does not boot yet.

### Next

1. FDT glue plus AIC1 timer, enough to reach a console.
2. Watchdog and PMU charger init for reliable tethered sessions.
3. A 30-pin UART console to debug the above.
4. Wi-Fi or USB host, whichever comes first, for a network root filesystem.
