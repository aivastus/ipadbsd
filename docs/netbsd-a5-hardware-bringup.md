# First NetBSD boot on a real iPad

Verified on real Apple A5 hardware (`iPad2,2` / `K94AP`, iOS `9.3.5` `13G36`)
on 2026-12-01 via the PC-less `kloader -> iBEC.upgrade -> System:/kernelcache`
route: NetBSD 10.2_STABLE (`APPLE_A5`) booted cleanly to `# ` with a
black-background portrait NetBSD boot splash, full-height portrait (`rotate-cw`,
Home button at bottom) `genfb0`/`wsdisplay0` console output from line 1,
`appleintc0` 100 Hz AIC timer, interactive USB CDC-ACM shell (`/dev/ttyU0` <->
`/dev/cuaU0`), bidirectional USB CDC-ECM Ethernet `ue0` (`0.33-0.45 ms` RTT),
live BCM4329 SDIO Wi-Fi (`bwfm0` 2.4/5 GHz scan and WPA2-PSK association), and
automatic 120-second hardware watchdog return to iOS.

This document records the recovery-safe workflow and hardware quirks discovered
during bring-up.

## Before anything

- Jailbroken iOS with `kloader`, and the Cascadia bootchain that lets a patched
  iBEC read a bundle from iOS's System partition.  A working Linux bundle on
  the same device is the control: if iOS auto-boots Linux, a watchdog reset
  comes back to Linux by itself after about two minutes; if it does not, a
  reset lands on the iOS home screen and needs a manual relaunch.
- The 120-second deadline NetBSD arms only covers hangs after the watchdog
  attaches.  Whatever the loader/iBEC arms before that is the outer safety net.
- Do not start with the NetBSD bundle.  Start with the probe.
- For the PC-less route in step 3: a previous Cascadia PC-less install on the
  iPad's iOS — `/usr/local/cascadia/kloader`, `iBEC.upgrade`, `/usr/bin/linux`,
  and `patch-ibec-upgrade.py` applied to iBEC — plus the Cascadia checkout and
  IPSW that built it.  The device must be in iOS to start this; if it is in
  Linux, its `reboot` returns to iOS.

## Step 1: probe bundle

The default probe build polls the real UART and arms a 30-second watchdog:

```sh
clang --target=armv7-none-eabi -march=armv7-a -mfloat-abi=soft \
  -c tools/a5-loader-probe.S -o a5-loader-probe.o
python3 tools/elf-section.py .text.start a5-loader-probe.o a5-loader-probe.bin
```

Stage that where the Linux kernel bundle goes and boot.  Expected on the UART:

```text
A5PROBE @80000000
 r0=... r1=...
cpsr=... sctlr=...
ttbr0=... ttbcr=...
midr=... mpidr=...
dtb=...
```

Record `sctlr`: the NetBSD loader and trampoline assume the MMU and caches are
off and that VA equals PA.  If `M` or `C` is set here, stop and revisit the
trampoline's cache maintenance before continuing.

Then do nothing.  The watchdog should reset the iPad after 30 seconds.  If it
does not, the reset path is broken and step 2 is unsafe.

## Step 2: NetBSD bundle

```sh
tools/build-a5-ramdisk.sh --dts tools/dts/apple-a5-ipad2-net.dts --bundle
```

That writes `build/a5/netbsd-a5-bundle.bin` plus `...bin.json` with the loader,
payload and DTB addresses and hashes.  The bundle's DTB must be the
initrd-patched `ipad2-initrd.dtb`; assembling one by hand from the plain board
tree boots to `cannot mount root` because `/chosen` has no initrd range.

The layout is the one `tools/build-a5-bundle.py` checks:

| Address | Contents |
| --- | --- |
| `0x80000000` | loader (`tools/a5-boot-loader.S`, at most 32 KB) |
| `0x80008000` | composite payload (trampoline + kernel + initrd) |
| `0x81000000` | DTB, placed by padding the payload range |

Stage the bundle where iBEC reads the Linux kernel and boot.  Expected on the
UART:

1. `A5BOOT netbsd` from the loader, within a second.
2. `NetBSD/evbarm (fdt) booting ...` and the device list.
3. `ramdisk: root mounted, init running`, then `# `.  Run `wdogctl -d` there
   unless you want the 120-second deadline to reset the iPad.

If the banner appears but the kernel does not, suspect the hand-off
(`tools/test-a5-qemu.py --bundle` exercises it in the emulator).  If nothing
appears at all, the bundle was not loaded, or the UART is not where iBoot left
it — the loader's banner write is bounded so that a wrong UART cannot stop the
hand-off, but that also means silence is ambiguous.

## Host-side console over USB

The gadget declares two functions, CDC ECM and CDC ACM, and `apple_a5_udc`
installs its console tee only when the host sends `SET_CONFIGURATION`.  So the
USB host must be attached and enumerating before the ACM port shows anything;
until then every kernel line stays on the 30-pin UART alone.  The tee then
duplicates output to both, so keep the UART capture if you have one.

On Linux the kernel driver binds both interfaces by itself:

```sh
dmesg | grep -E 'cdc_acm|cdc_ether|ttyACM'
# cdc_acm 1-1:1.2: ttyACM0: USB ACM device
cu -l /dev/ttyACM0 -s 115200
```

`picocom -b 115200 /dev/ttyACM0` works the same way.  Use 8N1 with no flow
control; the baud rate is only bookkeeping, because the data path is USB bulk.
The driver answers `GET_LINE_CODING` with 115200 8N1 and accepts
`SET_LINE_CODING`, but neither value changes how bytes move.

On macOS the same interface appears as a `usbmodem` device:

```sh
ls /dev/cu.usbmodem*
screen /dev/cu.usbmodem14201 115200
```

Pick the entry that disappears when the iPad is unplugged.  `screen` leaves
the port open across the 120-second reset, which is what makes an unattended
watch practical.

The ACM function sends no notification packets (EP4 is configured but NAKed),
and `SET_CONTROL_LINE_STATE` is accepted without doing anything, so DTR/RTS
are not used for flow control.  Output is one-way in this design: the console
tee inherits `cn_dev` from the UART, `/dev/console` still opens the UART's tty,
and bytes typed into the ACM endpoint are not consumed by the shell.  Treat
the USB console as a monitor until the ACM endpoint gets a tty of its own.

Inside NetBSD there is no separate ACM device node: the endpoints serve the
console only, and `/dev/console` still resolves to the UART, which is why the
framebuffer console keeps working alongside it.  Do not look for a `ttyACM0`
in the iPad's `/dev`.

If `/dev/ttyACM0` exists but no kernel output arrives, check that the running
kernel is the one with `Apple A5 DWC2 (CDC-ECM + CDC-ACM console)` in its
`dmesg`; an older kernel still enumerates only ECM.  If the port does not
appear at all, the host saw the device before the ACM descriptors were in
place, and a re-plug fixes the binding.

## Step 3: boot it from iOS, without a computer

The iPad's own iOS can start the bundle with `kloader`, provided a Cascadia
PC-less install is already there: `/usr/local/cascadia/kloader`,
`/usr/local/cascadia/iBEC.upgrade` and `/usr/bin/linux`, with iBEC patched so
it boots by itself through its `upgrade` path, reading `/kernelcache`,
`/ramdisk` and `/devicetree` from the System partition.  That is how the
Linux install on this device boots.

`/kernelcache` is not the raw bundle.  The upgrade path wants an img3 `krnl`
containing a `complzss` Mach-O whose single segment is the bundle at
`0x80000000`, entered at `0x80000000`.  The NetBSD bundle has the same shape —
loader at 0, payload at `0x80008000`, DTB at `0x81000000` — so it goes in
unchanged.  The container is built with Cascadia's own script, used from a
Cascadia checkout rather than copied into this tree (it is GPL-2.0):

```sh
tools/build-a5-ramdisk.sh --dts tools/dts/apple-a5-ipad2-net.dts --bundle

CASCADIA=~/Project-Cascadia tools/make-a5-pcless.py \
  --ipsw ~/iPad2,1_8.4.1_12H321_Restore.ipsw \
  --out build/a5/pcless-netbsd
```

That runs Cascadia's `make-pcless.py` and then re-parses the container it
wrote: img3 header and tags, no surviving KBAG, the complzss sizes and its
all-literal stream, the single Mach-O segment at `0x80000000` with entry at
`0x80000000`, iBEC's load and heap limits, byte-for-byte equality with the
bundle, and the bundle's own DTB at `0x81000000`.  A mismatch stops here rather
than on the iPad; `--verify-only` re-checks a container that was
already built, and `--cascadia`/`CASCADIA` can point at any checkout.

No decrypted Apple device tree is needed.  `--devicetree` also accepts a raw
ADT, and the container only needs *an* img3 `dtre` for iBEC to fill in, so
`--devicetree build/a5/ipad2-net.dtb` works and skips the wrapper's default `<cascadia>/build/k93/.../DeviceTree.k93ap.img3.dec`,
which only Cascadia's Docker build produces.  The IPSW supplies nothing but
the containers' tags, so one download of `iPad2,1_8.4.1_12H321_Restore.ipsw`
(1.39 GB, from `api.ipsw.me`) serves every bundle; a shallow Cascadia clone
at `build/cascadia` (gitignored) is enough to run the script.

It writes `kernelcache`, `ramdisk` (4 KiB of zeroes; iBEC refuses to go on
without one) and `devicetree` (iBEC fills it in; neither kernel reads it).
`tools/build-a5-bundle.py` pads the bundle to a 4096-byte boundary
(16,781,312 bytes, `vmsize == filesize`), so the Mach-O segment ends at
`0x81001000`, well below iBEC's `0x84000000` load buffer, and the all-literal
LZSS makes a kernelcache of about 18.9 MB — inside the 63 MB load limit and
the 40 MB heap allowance.  `--board k93` only selects which IPSW images supply
the containers' tags; the K94 device runs the same iBoot build and the K93
device tree is not consumed.

**Critical iBEC quirk (`0x80000090..0x8000009f`).**  `iBEC.upgrade`
(`iBoot-2261.30.37`, `0x9ff1bade -> 0x9ff204b4`) writes 16 bytes of an
AES-derived random seed to `0x80000090..0x8000009f` after loading the Mach-O
segment and immediately before jumping to `0x80000000`.  `tools/a5-boot-loader.S`
keeps the vector table, secondary-core park loop, and reset/MPIDR entry below
`0x40`, branches at `0x40` to `0x100`, and reserves `0x44..0xff` as zero
padding so `iBEC`'s overwrite never touches loader code or literals.

**System partition staging rule.**  `/kernelcache`, `/ramdisk`, and
`/devicetree` must be real regular files directly on `/` (`System`,
`/dev/disk0s1s1`), never symlinks pointing into `/var/...` (the encrypted Data
partition `/dev/disk0s1s2`, which `iBEC.upgrade` does not mount).  After
renaming `*.new` into place, run `sync; sleep 40; sync` so iOS checkpoints
its HFS+ journal before `kloader` runs, and keep the SSH session running
`/usr/bin/netbsd` (or `/usr/bin/linux`) alive until sleep/wake completes so
`kloader`'s in-memory `iBEC.upgrade` image is not freed.

On the iPad's iOS, over the same USB SSH the Cascadia install used:

```sh
df -k /; ls -l /usr/local/cascadia /usr/bin/linux
mkdir -p /private/var/root/netbsd-backup
cp -p /kernelcache /ramdisk /devicetree /private/var/root/netbsd-backup/
mount -uw / 2>/dev/null   # only if System is mounted read-only
```

Then push the three files as `*.new`, compare sizes, rename them and sync
twice with 40 seconds in between: iBEC does not replay the HFS+ journal, so a
file that is only in the cache is a boot that reads stale data.  The System
root needs about 19 MB free once the old Linux kernelcache is replaced.

Boot from a terminal on the iPad, or over SSH with hangups ignored:

```sh
/usr/bin/linux
```

`kloader` puts iOS to sleep and iBEC runs on the next wake; the screen may
stay dark for minutes until Home is pressed.  Then:

- The loader clears the 1024x768 panel to black (`#000000`) and blits a
  centered portrait NetBSD flag splash (`tools/a5-boot-logo.inc`, generated by
  `tools/make-netbsd-logo.py`), then hands off to the kernel.  On `iPad2,2`
  (`K94AP`) the panel stays actively scanned across the hand-off, so
  `arm_simplefb` and `genfb0`/`wsdisplay0` draw the full portrait kernel boot
  log (Home button at bottom, `rotate-cw` in the DTS) and `# ` prompt directly
  on the glass.
- From `applea5udc0` onward the USB gadget (`0525:a4aa`, `<NetBSD A5 CDC
  ECM+ACM>`) enumerates at 480 Mbps High-Speed with a CDC-ECM interface (`ue0`
  / `cdce0`) and a CDC-ACM serial port (`/dev/cuaU0` on FreeBSD,
  `/dev/cu.usbmodem*` on macOS).
- The 120-second watchdog returns the iPad to iOS if the boot stops or is left
  unattended after the kernel attaches.  Before that the loader's 30-second
  deadline, and Home+Power if `kloader` never handed over, are the ways back.
- Keep the SSH session that runs `/usr/bin/netbsd` (or `kloader`) open while
  iOS sleeps and wakes: `kloader` holds `iBEC.upgrade` in its user address
  space until wake, so terminating SSH early tears down `kloader` and hangs on
  a dark screen.

Put the Linux kernelcache back before booting Linux again:

```sh
cp -p /var/cascadia/kernelcache.linux /kernelcache
sync && sleep 45 && sync
```

## Verified first boot on `iPad2,2` (`K94AP`)

Observed on real hardware (2026-12-01) via `/usr/bin/netbsd` (`kloader` ->
`iBEC.upgrade` -> `System:/kernelcache`):

- **CPU & memory**: `cpu0: Cortex-A9 r2p5`, L1 32 KB I/D caches, NEON (`vfp0`),
  `total memory = 502 MB`, `avail memory = 471 MB`.
- **Interrupts & timer**: `appleintc0: Apple AIC (192 IRQs, 1 FIQ)`,
  `apple_a5: 24 MHz AIC timer, 100 Hz tick`.
- **Display & console**: `appleclcd0: layer 0 base 0x9f6fc000 (ctrl 0x1)`;
  `arm_simplefb` + `genfb0` (1024x768 32-bpp at `0x9f6fc000`, stride 4096,
  `rotate-cw`) and `wsdisplay0` rendered the portrait NetBSD splash followed by
  the full portrait kernel boot log (`rasops.c` rotated erase bug fixed),
  `ramdisk: root mounted, init running`, and `# ` directly on the glass.
- **USB gadget (ACM shell + ECM Ethernet)**: `applea5udc0: DWC2 core
  0x4f54272a, Ethernet address 02:00:00:00:00:01, ACM tty major 113,
  interrupting on irq 11` enumerated on the FreeBSD tether host at 480 Mbps
  High-Speed as `<NetBSD A5 CDC ECM+ACM>` (`cdce0`/`ue0` and
  `umodem0`/`/dev/cuaU0`).  Interactive `/bin/sh -i` on `/dev/ttyU0` (with
  `/dev/tty` on `ctty` major 3) and bidirectional `ue0` IPv4 ping
  (`10.55.0.1` <-> `10.55.0.2`, `0.33-0.45 ms` RTT, 0% loss) both verified live.
- **SDIO / BCM4329 Wi-Fi (`bwfm0`)**:
  - `apple_a5: PMU 0x64 REG_ON 0x0b -> 0x09 -> 0x0b` power-cycled the BCM4329;
    `sdhc0` (SDHCI 2.0, PIO, 48 MHz base, 4-bit 25 MHz) answered `CMD5`
    (`OCR 0x30ffff00`) and attached `sdmmc0` on IRQ 39.
  - `bwfm0` attached via the BCM4329 Sonics Silicon Backplane (`SB`)
    interconnect, loaded `brcmfmac4329-sdio.bin` + `brcmfmac4329-sdio.txt`
    (with `macaddr=` appended when omitted by Apple's NVRAM), enabled SDIO
    Function 2, and came up cleanly (`address 02:93:00:00:00:03`,
    `wl0: Mar 18 2014 00:58:55 version 4.221.139`,
    `nvram file version 4.221.139.0`).
  - `ifconfig bwfm0 up && ifconfig bwfm0 list scan` returned 22 live 2.4 GHz
    and 5 GHz APs; `wpa_supplicant` (using rw ramdisk `/tmp`, `/dev/bpf`, and
    `/dev/urandom`) completed WPA2-PSK association (`OFDM54 mode 11g`,
    `status: active`, 179 RX / 11 TX frames observed).
- **Watchdog & reboot**: `applea5wdog0: Apple A5 watchdog (120 s boot deadline)`
  resets the iPad cleanly back to iOS after 120 s unattended, disarms via
  `wdogctl -d` over `/dev/cuaU0`, and `reboot` returns cleanly to iOS.
- **Reproducible NetBSD tree**: all A5 drivers (`tools/apple_*.c`,
  `tools/apple_a5_pmu.h`), kernel configs (`tools/conf/APPLE_A5`,
  `files.apple_a5_boot`, `std.apple_a5`), and upstream NetBSD 10.2 subsystem
  patches (`tools/patch-apple-a5-net.py`, idempotent) are stored in this
  repository.

## Without the 30-pin UART

The probe reports its register dump on the UART, so without a breakout it has
nothing to say.  Start with the NetBSD bundle instead and use observations
that need no cable:

- **The panel.**  The loader clears the 1024x768 framebuffer to opaque black
  (`0xff000000`, `a8r8g8b8`) and blits the centered portrait NetBSD flag logo
  before jumping to the kernel.  (The top byte must be `0xFF` because CLCD
  layer 0 blends alpha.)  Seeing the splash means the loader ran past
  `iBEC.upgrade`'s `0x80000090` random-seed patch; live portrait NetBSD kernel
  text scrolling on top confirms `arm_simplefb` and `genfb0`/`wsdisplay0` took
  over the framebuffer.  Note: the loader does not write CLCD registers.
- **USB CDC-ECM + CDC-ACM.**  When `applea5udc0` attaches, the host sees
  `0525:a4aa` (`<NetBSD A5 CDC ECM+ACM>`) at 480 Mbps High-Speed even without
  a 30-pin serial cable.

## The deadline

The kernel arms a 120-second watchdog deadline at attach and nothing pets it,
so a boot that reaches `# ` still resets after two minutes.  That is the
intended bring-up behaviour: an unattended iPad always comes back.  The
ramdisk carries `wdogctl(8)` and the `/dev/watchdog` node it opens (char 101,
minor 1; evbarm's `devsw.c` puts sysmon at 101, and `/dev/sysmon` is the same
node), so at `# ` disarm the timer before the two minutes are up:

```sh
wdogctl -d
```

`wdogctl -e -p 120` re-arms it at the driver's maximum.  Disarming removes
the only automatic way back to iOS, so keep another route (the UART, or a
planned Home+Power) within reach before doing it.

## Recovery

| Symptom | Action |
| --- | --- |
| No output, stays dark | Wait for the loader's watchdog (30 s) or the kernel's (120 s). |
| Still nothing after minutes | Hold Home+Power to force a reset. |
| Boots, then resets after 120 s | The boot deadline; run `wdogctl -d` at `# ` in time. |
| Reaches `# ` but wifi/sdio lines look wrong | Expected on the first run; capture the whole boot with `tools/a5-console-log.py` if the CDC-ACM console is up. |

## What to record

- the probe's `sctlr`, `ttbr0` and `ttbcr` values,
- the loader banner and the first kernel lines,
- whether the kernel reaches `# `, and the last line before any reset,
- `dmesg` once a shell exists: it replays everything printed before the
  console was attached, including the PMU, gate and SDIO messages.
