# First NetBSD boot on a real iPad

Nothing in this repository has run on an iPad yet.  This is the order that
keeps a failure recoverable, given two constraints: NetBSD only gets a console
when the 30-pin UART is attached, or when a USB host enumerates the CDC-ACM
interface `apple_a5_udc` now exposes and the kernel tees its console there;
and a hung kernel cannot be typed at.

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
The current bundle is 16,779,789 bytes, so the segment ends at `0x81001000`,
well below iBEC's `0x84000000` load buffer, and the all-literal LZSS makes a
kernelcache of about 18.9 MB — inside the 63 MB load limit and the 40 MB heap
allowance.  `--board k93` only selects which IPSW images supply the
containers' tags; the K94 device runs the same iBoot build and the K93 device
tree is not consumed.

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

- The loader's `A5BOOT netbsd` banner, and everything before the UDC attaches,
  goes to the UART only.  Without the 30-pin breakout the first visible output
  is the ACM port, which appears when `apple_a5_udc` is configured.
- On the Mac: `ls /dev/cu.usbmodem*`, then `screen /dev/cu.usbmodemXXXX
  115200`.  The port exists only from enumeration onward, so the earliest
  lines on it are the ones after `applea5udc0`; `dmesg` replays the rest once
  a shell exists.
- The 120-second watchdog returns the iPad to iOS if the boot stops after the
  kernel attaches.  Before that the loader's deadline, and Home+Power if
  kloader never handed over, are the ways back.

Put the Linux kernelcache back before booting Linux again:

```sh
cp -p /private/var/root/netbsd-backup/kernelcache /kernelcache
cp -p /private/var/root/netbsd-backup/ramdisk /ramdisk
cp -p /private/var/root/netbsd-backup/devicetree /devicetree
sync; sleep 40; sync
```

Unverified: no real `make-pcless.py` output was available here, so the
container has not been built by Cascadia's script or booted; the verifier was
exercised against a container built from the same layout, and rejects a
corrupted one.  The two assumptions are that iBEC's upgrade entry needs the
same MMU and cache teardown as Cascadia's bundle entry (the loader now
performs it itself) and that the three files fit the free space on the System
partition.  The
USB/`kDFU` route, with the Mac pushing the bundle, stays the fallback and
needs no System-partition staging.

## Without the 30-pin UART

The probe reports its register dump on the UART, so without a breakout it has
nothing to say.  Start with the NetBSD bundle instead and use observations
that need no cable:

- **The panel.**  The loader fills the bottom 384 rows of the display with
dark teal (`0x00008080`, `x8r8g8b8`) before it jumps.  A changed screen means
the bundle ran; an unchanged one means it was not loaded, or the loader died
first, or its writes went to the wrong framebuffer.
- **Text on the glass.**  At the top left it prints two lines in white, in a
5x7 font at 3x3 pixels a dot:

  ```text
  R2=... R3=...
  R0=... R1=...
  ```

  Those are what iBEC handed over, before the loader touched anything.  The
  lines are drawn within the first milliseconds and the loader then holds the
  frame for about five seconds: the panel stops scanning shortly after the
  hand-off, so anything drawn later is never shown.
- **The framebuffer console, and why the panel stops.**  NetBSD's
  `arm_simplefb` only looks for a `simple-framebuffer` node under `/chosen`,
  and `/chosen` needs `#address-cells`/`#size-cells` for its `reg` to decode.
  With both in place the kernel reports `genfb0 at simplebus2` and
  `wsdisplay0 at genfb0: console` and draws to the panel -- in QEMU.  On the
  iPad the panel is not scanned after the hand-off: a probe that repainted the
  whole framebuffer red after a five-second hold showed nothing.  The loader's
  frame is the last one the display ever scans, so no output written after the
  jump (genfb included) is visible until NetBSD has a display-controller
  driver that initialises the panel itself.  The controller is the CLCD at
  `0xa104000`: layer 0's base is at `+0x44`, the scanned line at `+0x54`, and
  its clock is behind a `clock-gates` entry in the ADT.  The loader reads those
  registers for its report but no longer writes them -- a write from the
  loader was still in effect when iOS next booted, which showed a column of
  loader text on the iOS screen and ended in a restart.
- **USB CDC-ACM.**  From `applea5udc0` onward the same messages also reach the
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
