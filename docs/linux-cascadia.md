# Native Linux on iPad 2 — Project Cascadia Research

As of **2026-11-28**, **[Project Cascadia](https://github.com/rzxvx/Project-Cascadia)**
(GPL-2.0, started May 2026) provides an active, working **mainline Linux 6.12**
port for 32-bit Apple A5 iPads (`iPad2,5` iPad mini 1 and `iPad2,1` / `iPad2,2`
iPad 2).

## What Works on iPad 2 (`K93AP` — Merged in PR #40, 2026-11-10)

From `devices/a5/docs/k93-bringup.md` in Project Cascadia:

| Subsystem | Status | Notes |
| --- | --- | --- |
| **Kernel** | Working | Mainline Linux 6.12 (ARMv7, Alpine Linux or Debian `armhf`) |
| **CPUs & Cache** | Working | Both Cortex-A9 cores (MPIDR `0x900`/`0x901`), power-down idle, 1 MB PL310 L2 + CIF prefetch |
| **Timers & Reboot** | Working | AIC1 24 MHz timer + watchdog clocksource; `reboot` triggers watchdog reset cleanly back to iOS |
| **Display & Console** | Working | `simplefb` 1024×768 framebuffer console + Dialog D1946 WLED backlight over I2C |
| **GPU Acceleration** | Working | PowerVR SGX543MP2 via `apple-sgx` DRM driver + custom Mesa Gallium driver (OpenGL ES 2.0 / OpenGL 2.1, Xorg `glamor` / XFCE / Wayland) |
| **Multi-touch** | Working | Zephyr2 `Z2F13,2` over SPI1 (uses iOS `K93.mtprops` firmware + device `syscfg` calibration `mtcal.bin`) |
| **USB Gadget** | Working | Synopsys DWC2 peripheral mode: CDC-ACM serial console + CDC-ECM Ethernet with locally administered addresses |
| **Wi-Fi** | Working | BCM4329 over SDIO (`sdhci-apple-s5l` + `brcmfmac` with Apple `minioctl` patch, 2–3.5 MB/s tested, uses iOS firmware/NVRAM) |
| **Bluetooth** | Working | BCM4329C0 over UART3 (classic BT only, no BLE; uses patchram extracted from iOS `BlueTool`) |
| **Audio** | Working | Cirrus `CS42L63` on I2S0 + CDMA: speaker, auto-switching headphones, built-in mic, and CTIA/OMTP headset mic |
| **Cameras** | Working | Rear (`/dev/video0`, 720p) and front (`/dev/video1`, VGA) via V4L2 (`apple-h4isp.c` + iOS 8.4.1 ISP firmware) |
| **Battery & Charging** | Working | `bq27540` HDQ fuel gauge + PMU charger armed from boot (+340..470 mA instead of iBEC's 100 mA default) |
| **Buttons & Sensors** | Working | Home, Hold, Volume, Mute switch, accel (`LIS331DLH`, autorotate), gyro (`L3G4200D`), compass (`AK8975`), ambient light (`TSL2581`) |
| **PC-less Boot** | Working | `kloader` + patched 8.4.1 `iBEC` (`tools/k93-pcless.sh`) reads `/kernelcache`, `/ramdisk`, `/devicetree` from iOS's System partition |
| **USB Host Mode** | Not yet | Waiting on 30-pin Camera Connection Kit adapter testing |
| **Internal NAND Storage** | In progress | PR #45 (open 2026-11-18) adds raw NAND access through iOS's FTL on iPad 2; currently `main` uses RAM root or NFS over USB/Wi-Fi |

## Specifics for `iPad2,2` (`K94AP` GSM) — Issue #50

In [Project Cascadia Issue #50](https://github.com/rzxvx/Project-Cascadia/issues/50)
(opened 2026-11-20, maintainer reply 2026-11-22):

- A contributor has **Linux (Debian 13 `armhf`) running continuously on an
  `iPad2,2` (`K94AP`)**, booted automatically from **iOS 9.3.5** via a
  `launchd` `kloader` job (~2 minute boot delay; Mute switch acts as an
  abort-to-iOS override) with a hardware watchdog.
- **Hardware compatibility:** `K94AP` uses the exact same SoC and base
  peripherals as `K93AP` (`iPad2,1`).
- **Upstream plan:** the maintainer agreed to add `./cascadia k94` as its own
  board (matching `ios uname -m` → `iPad2,2`, with `dts/k94ap.dts`) sharing the
  `k93` kernel/rootfs base.
- **Current gap on `main` (2026-11-28):** The `k94` PR has not been
  submitted/merged yet. `tools/k93-firmware.sh` still has a strict
  `[ "$model" = iPad2,1 ]` check and derives the bootchain from the
  `iPad2,1_8.4.1_12H321_Restore.ipsw` (the bootchain is board-independent, so
  that part needs no change).
- **Workaround that boots (verified 2026-11-28):** two edits in a local clone
  are enough — `ios_check_model` accepts `iPad2,2` for the `k93` board, and
  `k93-firmware.sh` accepts `iPad2,2` and reads `K94.mtprops` when iOS ships
  it. Result: `Linux 6.12.0-dirty armv7l` on `iPad2,2` with both cores, 480 MB
  RAM, framebuffer, touch, Wi-Fi and USB Ethernet; only the cosmetic hostname
  and DT model still identify the `k93` board. See
  [`session-log.md`](session-log.md) milestones 7–8.
- **Cellular & GPS status:**
  - Issue #50 implements a `k94-bb` SPI2 tty driver for the Infineon `XMM6180`
    + `n_gsm` 3GPP 27.010 mux fix (`k94mux`), giving working AT command
    channels on `/dev/gsmttyN`.
  - **No cellular data/SMS yet:** under Linux the modem reports
    `+CPIN: PH-NET PIN` because iOS unlocks it on each boot with Apple's
    activation ticket; replaying that sequence is not yet solved.
  - GPS (`BCM4750` on UART4) is powered on through the baseband.
- **RTC bonus:** Issue #50 also notes a read-only PMU RTC driver
  (`rtc-apple-pmu`, D1946 registers `0x5d..0x60`) that keeps accurate wall
  clock time from boot without NTP.

## X (Xorg) on the iPad 2 — Tested 2026-11-28

The `k93` RAM bundle carries a 15 MB busybox initramfs with no X, but the
kernel already provides what X needs: `simplefb` at 1024×768×32 and
`apple-sgx` as `card0`/`renderD128`. X runs from a separate Alpine 3.24 armhf
tree chrooted at `/x`:

- **Overlay (host, one-off):** `docker run --platform linux/arm/v7 alpine:3.24`,
  then `apk add xorg-server xf86-video-fbdev xf86-input-evdev twm xterm xauth
  font-misc-misc mkfontscale`. It packs to a 202 MiB tar once
  `/usr/share/{doc,man,i18n,zoneinfo}`, `/usr/include` and the apk cache are
  dropped; `x11-apps` (so `xclock`, `xeyes`) is not in Alpine 3.24's armhf
  repositories.
- **Device:** copy the tarball to the device over USB Ethernet, bind-mount
  `/dev`, `/proc`, `/sys`, and mount **devpts at `/x/dev/pts`** — without that,
  xterm dies with `get_pty: not enough ptys`. Then
  `chroot /x /usr/libexec/Xorg :0 -config /etc/X11/xorg.conf -ac -nolisten tcp
  -noreset vt1`.
- **Config:** `fbdev` on `/dev/fb0` at depth 24 with `ShadowFB "true"`; **one**
  `evdev` device for the touchscreen, listed with only
  `Option "Device" "/dev/input/event0"`. Two silent traps: adding
  `Option "Name"` makes evdev's PreInit fail without any error in the log, and
  listing `event3` (`fbkeyboard`'s virtual keyboard, gone once the console
  keyboard is stopped) leaves the server with XTEST devices only. `glx`,
  `glamoregl`, `dri` and `dri2` disabled.
- **Result:** Xorg 21 + svkbd + xterm at 1024×768 with no window manager; a
  read-only framebuffer capture shows the full-width keyboard and the shell
  prompt above it. Server and clients use ~35 MB of the 469 MB RAM.
- **This is software rendering.** Accelerated X needs the project's patched
  `modesetting` driver plus its SGX Mesa (`devices/a5/mesa`) built for
  armhf/glamor; a full XFCE session belongs on the NFS root, not the RAM root.
- **On-screen keyboard:** `fbkeyboard` cannot coexist with X (paints fb0,
  grabs `/dev/input/event0`), so it is stopped and
  `svkbd-mobile-intl -g 1024x360 -fn "DejaVu Sans Mono-16"` runs inside X,
  typing through XTEST. `matchbox-keyboard` also works but renders only ~440 px
  wide — too small for fingers. With no WM the input focus is PointerRoot, so
  the session focuses xterm explicitly
  (`xdotool search --class xterm windowfocus`); only then do key taps land in
  the terminal. `twm` still cannot be used: it erases client contents on this
  fbdev server. The chroot setup, config and focus can be scripted locally.

## Practical Constraints on the 16 GB Model

- **512 MB RAM:** Well suited for CLI, SSH, lightweight daemons,
  dashboards/kiosks, lightweight Xorg/XFCE or Wayland (`labwc`), retro/SDL/GL2
  apps. Too tight for modern Chromium/Firefox.
- **Power & Sleep:** No deep suspend yet. Measured idle draw on `K94AP`:
  ~460 mA screen on, ~440 mA backlight off, +~130 mA per busy CPU core. Best
  operated plugged in while tethered.
- **16 GB Flash vs NFS:** Issue #50's "shrunk iOS FTL + UBI/UBIFS raw NAND"
  trick used a 64 GB unit leaving ~16 GB for iOS. On the 16 GB model, running
  the Linux root over **NFS from the FreeBSD tether host** or waiting for PR
  #45's shared-FTL storage is far more practical.

## Host Architecture Split: macOS Workstation vs FreeBSD Tether Host

| Role | Best Host | Why |
| --- | --- | --- |
| **Initial jailbreak & firmware extraction** | **macOS** (or Linux) | Sideloading EverPwnage/Phoenix, `Legacy-iOS-Kit`, and Cascadia's Docker build container (`./cascadia k93 firmware` / `build`) target macOS & Linux natively, not FreeBSD. |
| **Runtime tether, console, SSH & NFS root** | **FreeBSD tether host** | Once Linux boots, the iPad exposes standard USB **CDC-ACM** (`umodem` → `/dev/cuaU*`) and **CDC-ECM** (`cdce` → `ue0`). FreeBSD can natively SSH over link-local IPv6 and serve a ZFS-backed **NFS root** over the 30-pin cable. |
| **Optional `kDFU` / iOS SSH** | **FreeBSD tether host** | FreeBSD packages include `usbmuxd`, `libimobiledevice`, and `libirecovery`, so pushing prebuilt images or triggering `kloader` over USB is also feasible once images are built. |
