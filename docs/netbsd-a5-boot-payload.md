# NetBSD A5 boot payload

A flat image of the `APPLE_A5` kernel plus the board DTB, with a manifest of the
addresses and hashes a loader needs. This is the payload only: **it has not been
loaded on the iPad**, and nothing here makes NetBSD boot yet.

## Contents

| File | Bytes | Load address | Notes |
| --- | --- | --- | --- |
| `netbsd-a5.bin` | 2,359,232 (`0x240000 - 0x40`) | `0x80000040` | entry at offset 0 |
| `ipad2.dtb` | 1,288 | `0x81000000` | passed to the kernel in `r2` |
| `netbsd-a5.bin.json` | — | — | addresses, segments, SHA-256 of both |

Built from `netbsd-APPLE_A5` (SHA-256
`c87010b3353d45651c0578d269e8686215d3d1e5101cc7eb15a7b35f7fafc434`) and the
K93AP-derived DTB (SHA-256
`4ab9a2a54c82c64f87b2b1399be92a03a48b37818244a3b1b6c608161409bc77`). The image
hash is in the manifest; it changes whenever the kernel is rebuilt.

`tools/make-a5-payload.py` regenerates it:

```sh
python3 tools/make-a5-payload.py \
  --kernel netbsd-APPLE_A5 --dtb ipad2.dtb --out netbsd-a5.bin
```

The script parses the ELF itself (no `objcopy` needed), refuses a kernel whose
segments are not linked at DRAM base, refuses an entry point outside a loaded
segment, and refuses a DTB that overlaps the image.

## Where the load address comes from

It is not a guess. For `earmv7hf`, `std.generic` sets:

```text
makeoptions KERNEL_BASE_PHYS="0x00000040"
makeoptions KERNEL_BASE_VIRT="0x80000040"
```

`KERNEL_BASE_PHYS` is an **offset from DRAM base**, not an absolute address.
The built kernel confirms it:

- ELF entry `0x80000040`
- segment 1: `vaddr 0x80000040`, `paddr 0x40`, `filesz 0x16d4f4`
- segment 2: `vaddr 0x80170000`, `paddr 0x170000`, `filesz 0x11a0c`, `memsz 0xd0000`
- linked `KERNEL_BASE_phys` symbol = `0x40`

So absolute physical load is `0x80000000 + 0x40 = 0x80000040`, and the entry is
the first byte of the image. Loading at `0x80000000` (a natural but wrong
reading of `p_paddr`) would put the entry 0x40 bytes into the image and branch
into the middle of the first instructions.

## How the DTB reaches the kernel

`std.apple_a5` has `options FDT`, and `sys/dev/fdt/files.fdt` defines
`FDT: FDTBASE`, so the generic ARM start code is built with the FDT path
enabled. In `sys/arch/arm/arm/armv6_start.S`:

```text
str r4, [uboot_args, #0]   ... r0-r3 saved for diagnostics
/* ARM boot protocol has FDT address in r2 which is now in r6 */
str r6, [fdt_addr_r]
```

`initarm()` then checks the header (`panic("fdt_check_header failed")` if it is
wrong), copies the blob into a static 512 KB `fdt_data` buffer with
`fdt_open_into`, and calls `fdtbus_init()`. Boot arguments come from
`/chosen/bootargs`; the `APPLE_A5` kernel does not need any for the console.

Hence the hand-off contract in the manifest: `r0 = 0`, `r1 = 0xffffffff`,
`r2 = DTB physical address`, branch to `0x80000040`.

## The 0x80008000 problem

The proven Linux boot chain for this hardware loads its kernel at
`0x80008000` (the zImage convention) and jumps there. NetBSD's image must be at
`0x80000040`, 0x7fc0 bytes lower, and it does not relocate itself.

So `netbsd-a5.bin` cannot simply replace the Linux kernel inside an existing
Cascadia bundle. Both halves now exist: the trampoline (below) and a loader of
our own, `tools/a5-boot-loader.S`, which replaces Cascadia's GPL loader in a
NetBSD bundle. Either could be used on its own:

1. Point the loader at `0x80000040`, with entry `0x80000040` — a change to
   whatever staging loader/iBEC patch currently hardcodes `0x80008000`.
2. Put a small position-independent trampoline at the loader's entry that
   relocates the image down to `0x80000040` and branches. Because the source
   (`0x80008000`) is above the destination (`0x80000040`), an ascending copy is
   safe against overlap; a descending one would corrupt the source.

## Intended kloader/iBEC route, and what is unverified

The Linux route this would ride on: jailbroken iOS, `kloader` starts a
signature-patched `iBEC` whose OTA/`upgrade` path reads a kernel, an optional
ramdisk and a device tree from iOS's System partition, then starts the kernel
with the ARM boot registers. For NetBSD the same three slots would hold
`netbsd-a5.bin`, the FFS ramdisk image, and `ipad2.dtb`, with the kernel
destination and entry set to `0x80000040`.

### Triggering `kloader` on the iPad

`kloader` arms on the iOS sleep transition, not on the command returning, so the
device has to actually go to sleep:

- **Unplug the dock/USB cable first.** An iPad connected to USB, even while the
  shell is over Wi-Fi, keeps a power assertion and never deep-sleeps, so the
  screen stays lit and `kloader` waits forever. This is the usual cause of "the
  screen doesn't sleep" and it looks like a hung loader.
- Run `kloader` in the foreground; a backgrounded one is killed with the SSH
  session:
  `cd /usr/local/cascadia && ./kloader /var/cascadia/kernelcache`
- Press the top **power** button once. The screen going dark *is* the trigger;
  do not wait for the auto-lock timer.
- Press **Home** to wake into the payload.

Every part of that after "the files are produced" is untested here: the staging
loader's address handling, whether it relocates or copies, how it passes `r2`,
and whether `iBEC` leaves the AIC and UART in the state NetBSD expects. None of
it has been run on the iPad.

## Ramdisk root

`APPLE_A5` sets `MEMORY_DISK_IS_ROOT`, and the kernel's FDT path already reads
`linux,initrd-start`/`linux,initrd-end` from `/chosen` and hands the range to
`md_root_setconf()`. `tools/build-a5-ramdisk.sh` runs the whole chain:

```sh
tools/build-a5-ramdisk.sh --dtb ipad2.dtb --test
```

It builds the `APPLE_A5` kernel, the static userland, both init stages and the
crunched utilities, then packs a 10 MB FFS image on the `d13` builder and
calls `make-a5-payload.py` locally. `--skip-kernel` reuses
`OUT/netbsd-APPLE_A5`. The image is built with `-f 512` free inodes; the
default inode count is too small once `/sbin/init.real` and
`/bin/ramdisk-tools` are added.

The image contains `/sbin/init` (the assembly wrapper), `/sbin/init.real` (the
C init), `sh`, `ls`, `cat`, `echo`, `ps`, `df`, `mkdir`, `rm`, and
`/bin/ramdisk-tools`, a crunched binary whose applets are `dmesg`, `uname`,
`date`, `pwd`, `sleep`, `sync`, `mount`, `umount`, `fsck_ffs` and `reboot`
(symlinked into `/bin`). Everything is static (`MKPIE=no LDSTATIC=-static`);
the dynamic loader hangs after mapping libc. The staged tree is about 9.4 MB,
within the 10 MB image, which ends at `0x80f00000`, below the DTB at
`0x81000000`.

`/dev/console` is `c 2 0`, not `c 0 0`: this kernel registers `cons` at cdevsw
major 2 (`mem` 0, `ctty` 1). Opening major 0 returned a device whose `d_write`
discarded the data. `/dev/null` is `c 0 2`, `/dev/zero` `c 0 3`; `/dev/tty`
is also `c 2 0`, the ctty alias, not the old major-1 node.

The two init stages exist because the kernel starts PID 1 with an empty
descriptor table and a static libc process cannot be the first exec target
here (it stalls before `main`). `tools/a5-ramdisk-init.S` is the 5 KB wrapper
linked at `0x10000`: it opens `/dev/console` three times, writes
`ramdisk: root mounted, init running`, and `execve`s `/sbin/init.real`.
`tools/a5-ramdisk-init-real.c` then forks a child (PID 1 cannot `setsid()`
itself, being a process-group leader); the child calls `setsid()`,
`TIOCSCTTY`, reopens the console, `dup2`s it onto fds 0-2 and `exec`s
`/bin/sh -i`; the parent waits and starts another shell if it exits. Both
binaries carry the NetBSD-branded ELF note and use the SWI-immediate syscall
ABI.

The stock NetBSD `/sbin/init` is still not in this image. Patched to ignore
its PID 1 `setsid()` warning and built without `ALTSHELL` (so it does not wait
at the single-user shell prompt), it still idles at `0x8000b610` after the
wrapper's banner, before it reaches the console; the cause has not been
isolated. The C init avoids that path.

In QEMU the kernel reports `root on md0a dumps on md0b` and
`root file system type: ffs`, then:

```text
ramdisk: root mounted, init running
child: fd=3 errno=0
#
```

`tools/test-a5-qemu.py --console` captures the banner and prompt (2094 bytes
for the debug build, PASS), and the shell no longer prints
`can't access tty; job control turned off`: the session, controlling tty and
`/dev/tty` alias are now in place. The final C init drops the `child:` line.

## Entropy and the TOD clock

The earlier log carried `WARNING: system needs entropy for security`,
`WARNING: no TOD clock present`, `WARNING: using filesystem time` and
`WARNING: CHECK AND RESET THE DATE!`. The payload adds two properties to
`/chosen`: `rng-seed` (32 random bytes) and `netbsd,boottime` (a 64-bit Unix
time). The platform glue (`tools/apple_a5_platform.c`) seeds the kernel RNG
with `rnd_add_data()` and prefers the Dialog D1946 PMU's battery-backed
seconds counter. It maps I2C0 at `0x33200000` in the slot above the console
UART, reads register `0x5d` with a polled transaction, and accepts the result
only if one of the plausible byte orders or epochs is within ten years of
`netbsd,boottime`. The TODR advances that base with `getnanouptime()`.

If the PMU read fails, times out, or returns an implausible value, the code
falls back to `netbsd,boottime` and advances that with `getnanouptime()`; a
dead battery therefore cannot put the date decades out. QEMU models neither
the A5 I2C controller nor the D1946, so the emulator boot exercises the
fallback path only. No entropy, TOD, filesystem-time or date-check warning
appears in the QEMU boot.

## Power: SDIO gate and PMU charger

Two power details sit in the boot path because iBEC does not leave them the
way a tethered NetBSD run needs them.

- **SDIO-WIFI clock gate.** iBEC resets the peripheral clocks it does not use,
  and an unclocked SDHCI block reads all ones. PMGR holds one register per
  gate: bits 3:0 are the requested mode, bits 7:4 the actual mode, and `0xf`
  in both means running. The SDIO gate is `0x3f1010b8` (id 56).
  `tools/apple_a5_clk.c` is a `clk(9)` backend for
  `apple,s5l8940x-pmgr-clk-gate` nodes; `tools/dts/apple-a5-ipad2-net.dts`
  declares `sdio_ps` at that register and gives `sdio@0`
  `clocks = <&sdio_ps>` and `clock-names = "gate"`. The sdhc attachment
  enables it before it maps the block, so a closed gate now produces
  `no controller at 0x30000000` rather than a wedge.
- **BCM4329 REG_ON.** The Wi-Fi chip has its own reset, PMU GPIO 3
  (register `0x64`, bit 1, high to run).  iBEC leaves it deasserted: the PMU
  dump early in a Linux boot reads `0x64 = 0x09`, bit 1 clear, and Linux
  allocates an `mmc-pwrseq` and raises it before the card probe.  NetBSD's
  sdmmc layer has the `fdtbus_register_mmc_pwrseq()` plumbing but nothing in
  `dev/sdmmc` calls it, so `apple_a5_sdhc_card_probe()` calls
  `apple_a5_pmu_wifi_power()` (exported by the platform glue) after bus power
  is applied, waits 100 ms for the chip's boot ROM, then clocks the bus at
  400 kHz and sends CMD5.  Under `boot -v` (build with `--verbose`) the
  helper reports the register before and after, e.g.
  `apple_a5: PMU 0x64 REG_ON 0x09 -> 0x0b`, and says so when the bit was
  already set or the read or write failed.  The charger's failure message
  cannot appear: the FDT platform runs `ap_bootstrap()` before it parses
  `/chosen/bootargs`, so `verbose` is still clear there; the SDIO attach is
  later and its message does print.
- **D1946 USB input limit.** Register `0x3d` is the input current limit;
  iBEC hands over with it at `0x02`, about 100 mA, while a tethered iPad 2
  draws 500-750 mA. The encoding is 12.5 mA a step from 75 mA
  (`code = (8 * mA - 600) / 100`), so 500 mA is `0x22` and 1000 mA is
  `0x48`. The platform glue reads the register at bootstrap and, if it is
  lower, writes `0x22` and reads it back, logging both values. 500 mA is what
  a USB host port guarantees; a larger source needs the charger detection
  iBEC runs on the PMU's ADC, which this does not attempt. The write is a
  three-byte START/register/value+STOP transaction followed by a 2 ms settle,
  because this polled path has no completion interrupt.

QEMU models neither the PMGR, the SDHCI block nor the D1946. There the gate
register reads all ones (so it looks already on) and the charger read times
out, so nothing is written; only the read paths and the boot continue are
exercised.

### Observed on hardware, from the Linux side

The tethered iPad 2 was running the Cascadia Linux 6.12 port when these were
read, so they are evidence about the hardware, not about the NetBSD drivers.
The board identifies as `iPad2,1` / `apple,k93ap`, not the `K94AP` target.

- `sdhci-apple-s5l 30000000.sdio: SDHC version 0x0002, capabilities
  0x69a530b0`, then `mmc0: new SDIO card at address 0001` and the BCM4329
  answering at `0x18000000`; `data buffer one word late after an error:
  realigned (1)` shows the DAT-reset realignment quirk in use.
- `clk_summary` lists `sdio-ps` at 24 MHz, enable count 1, consumer
  `30000000.sdio`, id `gate` -- the same node, rate and `clock-names` this
  tree uses.
- `allocated mmc-pwrseq` before the host registers, and the PMU dump shows
  `0x64 = 0x09` (REG_ON bit clear) before the probe -- the register the
  NetBSD probe now sets.
- `apple-pmu-charger ... charger@3d: 0x3d = 0x02 (100 mA) at probe, VBUS on,
  armed`, which is the iBEC default the platform glue now raises.  The
  driver had already taken the limit to 1000 mA, and the battery still read
  `Discharging` with `online` 0, so even that is not enough on this port.

The NetBSD gate and charger writes have still not run: no 30-pin UART
breakout is attached and no NetBSD boot chain is staged on the device.  The
UDC now exposes a CDC-ACM console, but it is output-only until the ACM
endpoint gets a tty of its own.

## Framebuffer console

The loader fills the lower half of a 4 MiB region at `0x9f6fc000` with a dark
teal checkpoint before it jumps, and iBEC leaves the panel and its backlight
running, so a console needs no display-controller driver. `tools/dts/apple-a5-ipad2-net.dts` describes it:

```dts
framebuffer@9f6fc000 {
	compatible = "simple-framebuffer";
	reg = <0x9f6fc000 0x400000>;
	width = <1024>;
	height = <768>;
	stride = <4096>;
	format = "x8r8g8b8";
};
```

The scanout format is `a8r8g8b8` (from the Linux boot log), which NetBSD
10.2's `simplefb` does not name. `x8r8g8b8` is the same byte order in memory
-- B, G, R, then a byte the panel ignores -- so declaring that one gives the
right colours and leaves only the unused alpha byte written as zero.

`APPLE_A5` now builds `genfb* at fdt?`, `wsdisplay* at wsemuldisplaydev?`,
`options WSEMUL_VT100`, one default screen and `options
WSDISPLAY_MULTICONS`. Multicons is what keeps both consoles: the attach path
makes the framebuffer `cn_tab` and halts the old console, but with
MULTICONS it also forwards every byte to `wsdisplay_ocn->cn_putc`, so the
serial console keeps producing output.

In the emulator the gate reports:

```text
genfb0 at simplebus0: Simple Framebuffer (1024x768 32-bpp @ 0x9f6fc000)
wsdisplay0 at genfb0: console (default, vt100 emulation)
framebuffer 0x9f6fc000: 1093/8192 non-zero words, 2 distinct
```

`tools/test-a5-qemu.py` finds the node by compatible string, samples the
first 32 KB and fails the gate if the region was never drawn. The read uses
the gdb stub's physical-memory mode (`Qqemu.PhyMemMode:1`); virtual mode
faults, because the kernel maps the panel into its own I/O window.

Two limits. It is output-only: nothing in the tree provides a keyboard, so
the prompt on the panel cannot be typed at (see the input-path note in
[`netbsd-and-multiboot.md`](netbsd-and-multiboot.md)). And `genfb` attaches
during autoconf, so early boot and panics remain on the serial console; the
screen only starts at the first message after `wsdisplay0` attaches. The
panel state at hand-off is also unproven -- if a loader blanks the display or
kills the backlight, these writes land in memory that nothing scans out.

## Reset and watchdog

The A5 DTB's `timer@f103020` node (`apple,s5l8940x-wdt-timer`) is claimed by
`tools/apple_a5_wdog.c`. The driver does **not** disable the counter at attach:
on a device with no console cable and no keyboard, a hang would otherwise park
the iPad until someone holds Home+Power. Instead it registers with NetBSD's
`sysmon_wdog` API and arms a 120-second bring-up deadline in user-tickle mode,
so sysmon records it as armed while nothing pets it. A boot that has not
reached a shell by then resets the SoC and returns to iOS; a boot that has can
disarm it with `wdogctl -d` (or re-arm a different period with
`wdogctl -e -p N`; the driver caps the period at 120 s).  The ramdisk carries
`wdogctl(8)` and creates `/dev/watchdog` (and `/dev/sysmon`) as char 101,
minor 1, the sysmon major evbarm's generated `devsw.c` assigns.
The deadline covers hangs with interrupts off, which a kernel callout would
not. `apple_a5_platform_reset()` arms the same counter for a one-second reset
and waits, so the ramdisk's `reboot` command now has a hardware path instead of
the previous "reset not implemented" stub. Both the deadline and the reset are
hardware-only: QEMU does not model the A5 counter, so it proves the attach and
the register writes only.

QEMU does not model the A5 watchdog, so the emulator boot proves only that the
driver attaches and registers with `sysmon_wdog`; the actual reset is
hardware-only and has not been run on the iPad.

## Serial console and network

`exuart0` is the console (`exuart0 at simplebus1: console`), and the QEMU test
captures it through the UART stub. On the iPad this is the UART left configured
by iBoot; use the 30-pin UART breakout/DCSD/Kanzi cable. The current kernel
reaches a shell over that console.

While the iPad runs a payload that exposes one, the USB gadget also carries a
CDC-ACM console: `/dev/cuaU0` on the FreeBSD tether host, and `/dev/cu.usbmodem*`
on macOS. `tools/a5-console-log.py` copies that stream to stdout and appends it
to `ipad-console-<UTC>.log`, reopens the device when a boot re-enumerates it,
and marks each open, loss and stop with a `# capture:` line so a whole bring-up
session fits in one file. It is not a NetBSD console: the NetBSD UDC driver
implements CDC-ECM only, with no serial function, so a NetBSD boot still needs
the UART cable.

Two first-pass network paths are in the tree and build with the kernel; neither
has run on the iPad, so the serial console remains the only verified
interactive path.

- **Wi-Fi:** `tools/apple_a5_sdhc.c` attaches the A5 SDHCI block at
  `0x30000000` through `sdhc(4)` and `bwfm(4)`. It forces the 2.00 register
  model (`SDHC_FLAG_FORCE_V2`) because writing Host Control 2 stops the card
  clock, and a vendor hook issues two 4-byte CMD53 reads after a DAT reset to
  realign the dual-bank data buffer. `tools/patch-apple-a5-net.py` adds the
  BCM4329 product entry to `if_bwfm_sdio.c` and ports the host-side `minioctl`
  workarounds: the scan-time ioctls are optional, and `wsec`, `auth` and
  `wpa_auth` retry as their legacy ioctls when the firmware rejects the iovar.
    The Apple CIS/FUNCE quirks and the firmware itself remain unproven; this is a
  compatibility shim, not a replacement for Apple's blob.
  The host's PMGR gate (SDIO-WIFI, `0x3f1010b8`) is an
  `apple,s5l8940x-pmgr-clk-gate` node enabled by `tools/apple_a5_clk.c`
  before the host is handed to `sdhc(4)`. Attach is skipped, with a console
  message, when the version register reads all ones or when no card answers
  CMD5 within 200 ms.  The BCM4329's REG_ON is PMU GPIO 3 (register `0x64`,
  bit 1); iBEC leaves it deasserted, so the probe releases it and waits
  100 ms before CMD5.
- **USB Ethernet:** `tools/apple_a5_udc.c` is a standalone DWC2 device-mode
  CDC-ECM function. It answers standard and CDC control requests, uses EP0
  control, EP1 interrupt IN, EP2 bulk OUT and EP3 bulk IN, and creates `ue0`
  with a locally administered Ethernet address. It deliberately does not use
  NetBSD's
  host-only `dwctwo(4)`. The OTG PHY is left as iBoot configured it for the USB
  boot; the K93/K94 ADT tuning values are recorded in the new DTS but are not
  programmed.

`tools/dts/apple-a5-ipad2-net.dts` carries the SDIO, BCM4329, DWC2, OTG PHY and
USB-complex nodes. Build it with:

```sh
tools/build-a5-ramdisk.sh \
  --dts tools/dts/apple-a5-ipad2-net.dts --test
```

Add `--verbose` to put `bootargs = "-v"` in the DTB copy the kernel is
handed, so a bring-up boot prints the verbose lines (timecounters, the
`apple_a5: PMU 0x64 ...` REG_ON report) without editing the board DTS.

```sh
tools/build-a5-ramdisk.sh \
  --dts tools/dts/apple-a5-ipad2-net.dts --verbose --test
```

The script copies both drivers, runs the idempotent `patch-apple-a5-net.py`,
adds the `sdhc`/`sdmmc`/`bwfm`/`applea5udc` attachments to `APPLE_A5`, and
compiles the DTS before making the payload. SSH and telnet are not available on
the iPad yet.

## UART and clock attach ordering

The console UART is a child of the `soc@30000000` simple bus, which
`simplebus` attaches recursively before it reaches the sibling `/refclk24mhz`
node. At `exuart0` attach time neither the AIC nor the fixed-clock driver has
attached, so `fdtbus_intr_str()` cannot decode the interrupt and
`fdtbus_clock_get()` returns no clock. The first showed up as `failed to
decode interrupt`; once that was deferred, the second appeared as `failed to
enable uart clock`.

`APPLE_A5` now configures the fixed clock (`fclock* at fdt?`), and
`exynos_uart_attach()` stores the phandle and defers the clock lookup/enable,
`sc_freq`, and both the interrupt decode and establishment to a
`config_interrupts()` callback. Until then it leaves RX interrupts out of
`UCON`; the callback enables them once a handler exists. A console boot now
reports:

```text
exuart0 at simplebus1: console
fclock0 at simplebus0: 24000000 Hz fixed clock (refclk24mhz)
exuart0: interrupting on irq 21
```

`tools/test-a5-qemu.py --console` captures 2077 bytes to the root prompt
(PASS) with kernel SHA-256
`28490e45d470860d1319f5e3055b0313f6336bbd4090b9e69ccc0ee6ef26c409` and
trampoline payload SHA-256
`5b43bee1fc7e2950126898a7c67e79724151995448c5acccc30d1e17887cc7b2`.
Still emulator-only, the PMU read and watchdog reset are not exercised, and the
DTB is K93AP (`iPad2,1`), not the K94AP target.

## Verification actually performed

- The builder ran against the built kernel and DTB and reported load
  `0x80000040`, entry `0x80000040`, offset `0x0`, image 2,359,232 bytes.
- The ELF entry, both program headers and the `KERNEL_BASE_phys` symbol were read
  from the binary, not assumed.
- The DTB compiles with `dtc`, exit 0, and starts with the FDT magic.
- The image contains both segments at the offsets the manifest records, and the
  manifest's DTB address lies above the image and below the framebuffer
  (`0x9f6fc000`).
- The initrd payload boots in QEMU to `root on md0a` and
  `root file system type: ffs`, runs the init, prints the banner and reaches
  the `# ` shell prompt; `tools/test-a5-qemu.py --console` reports PASS.
- `tools/build-a5-ramdisk.sh --test` completed with status 0 on the rebuilt
  10 MB image with kernel `#5`; the 2,145,656-byte `netbsd` is at
  `/usr/src/netbsd/sys/arch/evbarm/compile/APPLE_A5/netbsd` on `d13`.
- With the clock gate and charger in the tree, `tools/build-a5-ramdisk.sh
  --dts tools/dts/apple-a5-ipad2-net.dts --test` exits 0; the log shows
  `applea5clk0 at simplebus1: PMGR clock gate sdio_ps (on, 0xffffffff)`,
  `sdhc0: no controller at 0x30000000; not attaching`, then `root on md0a`
  and the `# ` prompt (PASS).
- The rebuilt 15,695,872-byte payload was checked for overlapping ranges:
  it loads at `0x80008000`, stages the 2,965,440-byte kernel at `0x80009000`
  (end `0x802dcfc0`), relocates it to `0x80000040`, uses `0x80400000` for
  stage 2, puts the initrd at `0x80500000`-`0x80f00000` and the DTB at
  `0x81000000`. `tools/test-a5-trampoline.py` reports `relocated image
  matches: True` and `r0=0x0 r1=0xffffffff r2=0x81000000` (PASS).
- The bundle path was exercised as well.  `tools/build-a5-bundle.py` builds
  `loader + pad to 0x8000 + payload + pad to 0x81000000 + DTB`; the emulator
  driver's `--bundle` mode enters it at `0x80000000` as iBEC would and stops
  at the trampoline's scratch copy, then at the kernel entry.  It reported
  `entry registers: r0=0x0 r1=0xffffffff r2=0x81000000`, `image matches the
  staged kernel`, `ramdisk: root mounted`, the framebuffer check and PASS.
  Assembling the bundle from the plain board DTB instead of the initrd-patched
  one boots to `cannot mount root`, so that is the failure mode to watch.
- Nothing was loaded, executed, or written to a device.

## Open risks

- Load address and entry are correct only if the loader honours them; see the
  `0x80008000` section.
- `0x81000000` for the DTB is a convention chosen here (above the 2.25 MB
  image), not something NetBSD requires. The kernel copies the blob into its own
  buffer early, so the address only has to be valid, readable RAM at entry.
- The kernel's first bytes assume DRAM at `0x80000000`; the DTB's memory node
  declares `0x80000000 + 0x1f6fc000`, matching the A5.
- The SDIO gate write, the REG_ON release and the charger write have never
  run on hardware.  The gate register and its 0xf/0xf encoding come from the
  A5 device tree, the charger register and encoding from the A5 PMU
  research, and the REG_ON register and bit from the K93 device tree rather
  than a datasheet.  Only the read paths are exercised in QEMU; a wrong
  charger transaction would be caught by the read-back log line, and a wrong
  REG_ON poke only by the CMD5 probe failing.
- The PMU path has never run on hardware. The D1946 register address comes
  from the A5 I2C driver, but the RTC byte order and epoch are not documented;
  the sanity check chooses between the plausible combinations using the
  payload time. QEMU cannot exercise the read, so only the fallback is tested.
- The watchdog driver attaches in QEMU, but QEMU does not model the A5 reset
  timer. `reboot(2)` and a sysmon watchdog timeout remain unverified on the
  iPad.
- The network drivers are source-complete first passes, not verified drivers.
  The SDIO path still has to get past the Apple CIS and the `minioctl` BCM4329
  firmware, and the DWC2 CDC-ECM path has not run its control or bulk
  endpoints. The serial console is the only interactive path.
- The synthetic fallback is not a real clock: it starts at the payload's
  build-time timestamp and advances from `getnanouptime()`, so it is wrong
  after a resume and only as good as that timestamp.
- No SMP, and the AIC/timer code has still never executed on hardware. The
  ramdisk root, the console tty, job control and the shell are verified only
  in QEMU; the stock init still idles at `0x8000b610` before the console.

## The trampoline layout

`tools/a5-trampoline.S` implements option 2 above. It is assembled for ARMv7,
run through `tools/elf-section.py .text.start`, and passed to the builder:

```sh
python3 tools/make-a5-payload.py \
  --kernel netbsd-APPLE_A5 --dtb ipad2.dtb \
  --trampoline a5-trampoline.bin --out netbsd-a5-trampoline.bin
```

Layout of the composite payload, loaded at `0x80008000`:

| Offset | Address | Contents |
| --- | --- | --- |
| `0x000` | `0x80008000` | stage 1 (runs here) |
| `0x0fe0` | `0x80008fe0` | parameters: magic `A5TR`, source, destination, length |
| `0x1000` | `0x80009000` | kernel image (staged, not yet at its final address) |
| `0x4f8000` | `0x80500000` | optional FFS initrd (`--initrd`) |

Stage 1 saves `r2` (the DTB), copies stage 2 to scratch RAM at `0x80400000`
and branches there. Stage 2 reads the parameter block, keeps the entry address
in a register (the block lies inside the copied range and is overwritten),
copies the kernel from `0x80009000` down to `0x80000040`, restores `r0 = 0`,
`r1 = 0xffffffff`, `r2 = DTB`, and branches to `0x80000040`.

The two-stage split is required, not stylistic: the copy overwrites
`0x80008000` partway through, so the code performing it cannot live there. The
copy is ascending with the destination below the source, which is safe for
overlapping ranges -- each write lands `0x8fc0` bytes below the word being read.

Both stages then clean and invalidate the words they wrote in the D-cache
(32-byte lines, by virtual address), execute `dsb`, invalidate the I-cache
with `iciallu`, and `dsb`/`isb` before branching. This is what makes the
relocated kernel and the relocated stage 2 executable when the loader hands
over with caches enabled.

Scratch at `0x80400000` is above the destination end (`0x80240000`) and above
the staged kernel end (`0x8024a000`), inside DRAM and below the DTB address.

### How it was checked

`tools/test-a5-trampoline.py` is a small ARMv7 interpreter that executes the
trampoline's actual instruction bytes with the real kernel image staged in
memory. On the composite payload it reports:

```text
payload 2363328 bytes; params magic=0x52543541 src=0x80009000 dst=0x80000040 len=2359232
relocated image matches: True
entry regs: r0=0x0 r1=0xffffffff r2=0x81000000
PASS
```

That is evidence for the relocation arithmetic, the overlap direction and the
register hand-off. It is not hardware evidence, and the interpreter implements
only the encodings this trampoline uses. It also caught a real bug during
development: the first version re-read the entry address from the parameter
block after the copy, which by then contained kernel bytes.

### How it was checked in an emulator

`tools/test-a5-qemu.py` runs the composite payload in `qemu-system-arm`. A
small harness (`tools/a5-emu-harness.S`) stands in for the loader: it
identity-maps 4 GiB, turns the MMU, D-cache and I-cache on, reads SCTLR back
to confirm they stayed on, sets `r0 = 0`, `r1 = 0xffffffff`, `r2 = 0x81000000`
and enters `0x80008000`. The driver then uses QEMU's gdb stub to stop on the
first instruction of the relocated kernel, check the entry registers, and read
the 2,359,232 bytes at `0x80000040` back out to compare with the staged image.

The run uses `-M virt,highmem=off -m 2048` because `virt` puts RAM at
`0x40000000`, so 2 GiB of low RAM is what makes `0x80008000` real memory. The
CPU model is Cortex-A7; `virt` does not offer the A5's Cortex-A9, and the
maintenance instructions are the same.

```text
trampoline payload 2363328 bytes at 0x80008000, kernel staged at 0x80009000
stopped at pc=0x80000040
entry registers: r0=0x0 r1=0xffffffff r2=0x81000000
image 2359232 bytes at 0x80000040: sha256 7abf822e...e869e51a
image matches the staged kernel
one step from entry: T05thread:01; pc=0x80000044
PASS
```

This is stronger than the interpreter: QEMU decodes the instructions instead
of a hand-written decoder, the trampoline runs with the MMU and caches
enabled, and execution continues into the relocated kernel. It still does not
exercise a cache: QEMU does not model Cortex-A7/A9 caches, so `DCCIMVAC` and
`ICIALLU` execute but have no lines to act on. A stale-line or write-back bug
would not show up here.

The same driver runs the plain payload with `--plain`. It places
`netbsd-a5.bin` at `0x80000040`, enters it directly instead of through the
trampoline, and checks the same registers and all 2,359,232 bytes:

```text
plain payload 2359232 bytes at 0x80000040, entered directly
stopped at pc=0x80000040
entry registers: r0=0x0 r1=0xffffffff r2=0x81000000
image 2359232 bytes at 0x80000040: sha256 7abf822e...e869e51a
image matches the payload
one step from entry: T05thread:01; pc=0x80000044
PASS
```

The hash is the same as the trampoline run's staged kernel and the manifest's
`image_sha256`, as it should be: the two runs differ only in who put the bytes
at `0x80000040`.

### Where the kernel stops in the emulator

`--run SECONDS` keeps the payload executing past the entry checks, samples the
PC every 250 ms and enables QEMU's exception log:

```sh
python3 tools/test-a5-qemu.py --payload netbsd-a5.bin --plain \
  --dtb ipad2.dtb --run 3
```

The samples do not move:

```text
   0.26s pc=0x80008a7c
   1.02s pc=0x80008a7c
   2.04s pc=0x80008a7c
   3.06s pc=0x80008a7c
first exception:
  Taking exception 16 [Semihosting call] on CPU 0
  ...handling as semihosting call 0x4
```

The only exception is the harness's own semihosting write; the kernel does not
fault. Resolving `0x80008a7c` against the kernel's symbol table puts it in
`generic_bs_r_4+0x8`, the `bx lr` of a four-byte bus-space read, and the saved
`lr = 0x80001380` puts the caller inside `exynos_uart_cnputc`
(`0x8000134c`-`0x800013b8`). That loop is:

```text
0x80001368  ldr r3, [r4, #0xc]
0x8000136c  mov r2, #0x18
0x80001370  ldr r1, [r4, #0x10]
0x80001374  ldr r5, [r3, #0x34]
0x80001378  ldr r0, [r3]
0x8000137c  blx r5                      @ generic_bs_r_4(base, 0x18)
0x80001380  ldr r3, [r4, #0x30]         @ exynos_uart_apple
0x80001384  ldr r3, [r3, #8]            @ mask = 0x200
0x80001388  tst r0, r3
0x8000138c  bne 0x80001368
```

At the sample, `*(r4+0x10) = 0xf0000000`, the register window's base, and the
read of `0xf0000018` returns `0xffffffff`. The 0x200 bit in the status word
never clears, so the ready-wait loops forever.

So the kernel gets as far as writing console output: it enters at
`0x80000040`, runs the early start and FDT path, brings up the platform and the
console, and blocks in `exynos_uart_cnputc`. It never reaches the AIC or the
timer. `0xf0000000` is covered by the harness's identity map, but `virt` has no
A5 UART there, so the read returns all ones instead of aborting.

That is a limit of the emulator, not a verdict on the kernel: QEMU has no
A5/Samsung UART model, so the first console write cannot complete. The next
subsection puts a stand-in in its place.

### Running past the console

`--uart` patches the console UART's `reg` property in a copy of the DTB so it
points at `0x7f000000`, a zeroed page of the 2 GiB low RAM. The kernel still
maps that address through `bus_space_map` at its usual `0xf0000000` window,
but the FIFO status register (`UFSTAT`, offset `0x18`) now reads zero, so the
transmitter never looks full, and writes to `UTXH` (offset `0x20`) are
discarded. The harness cannot do this by remapping the MMU itself:
`armv6_start` installs the kernel's own tables, and the address comes from the
DTB.

```sh
python3 tools/test-a5-qemu.py --payload netbsd-a5.bin --plain \
  --dtb ipad2.dtb --uart --run 5
```

With the stub the kernel finishes console output and boots to the point where
it needs a root device. The writes are discarded, so the log was read from the
kernel's message buffer (`msgbufp` at `0x80255000`, 2457 bytes) through the gdb
stub:

```text
NetBSD 10.2_STABLE (APPLE_A5) #6: Sat Nov 28 12:08:44 SST 2026
total memory = 502 MB
armfdt0 (root)
simplebus0 at armfdt0: Apple iPad 2 (iPad2,1, K93AP)
cpu0 at cpus0: Cortex-A7 r0p5 (Cortex V7A core)
...
exuart0 at simplebus1autoconfiguration error: : failed to decode interrupt
appleintc0 at simplebus1: Apple AIC (65535 IRQs, 1 FIQ)
apple_a5: 24 MHz AIC timer, 100 Hz tick
...
md0: internal 0 image area
no file system for md0 (dev 0x1200)
cannot mount root, error = 79
root device (default md0a):
```

The new stopping point is that prompt: `cngetsn()` calls `cngetc()`, which
polls the same UART for a key forever because the stub returns no receive
data. That is the expected end for a payload with no ramdisk and no file
system modules, and it is reached without a panic.

Read the log with care:

- The CPU line and the cache sizes are QEMU's Cortex-A7 model, not the A5's
  Cortex-A9.
- `appleintc0` attaches as "65535 IRQs" because its registers read back all
  ones where `virt` has no device. The 24 MHz timer is set up, but no tick can
  arrive without the AIC's one-shot.
- The model string says iPad2,1/K93AP because that is the DTB being used; the
  target is iPad2,2/K94AP.

### Capturing the console live

`--console` (which implies `--uart`) puts a write watchpoint on the transmit
register at `0xf0000020` and prints each byte as the kernel writes it:

```sh
python3 tools/test-a5-qemu.py --payload netbsd-a5.bin --plain \
  --dtb ipad2.dtb --console
```

QEMU traps a watchpoint before the store executes, so the driver removes the
watchpoint, single-steps the store, reads the word that landed, re-arms it and
continues. It stops once `root device (default md0a):` has been written. The
2232 bytes captured that way cover the same boot sequence as the `msgbuf` dump
above -- from the `NetBSD/evbarm (fdt) booting ...` line through the console,
CPU, AIC and timer messages to the root prompt -- though the two are not
identical byte streams (2457 in `msgbuf`), so they cover slightly different
windows of the log.

The watchpoint address is the kernel's fixed I/O window plus `SSCOM_UTXH`
(`0x20`). If the kernel's devmap base changed, the watchpoint would not fire
and no characters would be captured.

### Still unverified for the trampoline

- Whether the loader really loads at `0x80008000` and branches there with `r2`
  set; the whole design assumes that contract.
- Cache and MMU state at hand-off. Both stages clean and invalidate the
  D-cache lines they wrote (32-byte stride, the Cortex-A9 line size) and
  invalidate the I-cache before branching, so a loader that hands over with
  caches on still sees the copied stage 2 and the relocated kernel. The
  maintenance is by virtual address, which assumes the loader leaves the MMU
  off or identity-mapped so VA equals PA; a non-identity mapping in place at
  hand-off would defeat it. The emulator run above executes this path with the
  MMU and caches enabled, but with no cache model behind those bits.
- Whether `0x80400000` is free in the loader's memory map; it is unused by the
  payload and above everything the trampoline writes.
