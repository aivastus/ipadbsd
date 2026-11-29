# NetBSD `evbarm` Feasibility & Multi-Boot Architecture

## Feasibility Comparison: NetBSD vs Other BSDs vs Linux

- **Why NetBSD over FreeBSD/OpenBSD:**
  - FreeBSD is actively phasing out 32-bit `armv7` support.
  - **NetBSD (`evbarm` / `earmv7hf`)** retains first-class 32-bit ARMv7 FDT
    support, clean MI/MD separation, and already has an Apple Silicon directory
    (`sys/arch/arm/apple/` — written for M1 `aarch64`, though conceptually
    aligned with FDT-driven Apple SoCs).
- **NetBSD vs Project Cascadia Linux:**
  - **Linux** is already working on this hardware (CPU, GPU, touch, Wi-Fi, BT,
    audio, cameras, USB gadget, charging).
  - **NetBSD** has **no existing A5 port**. Getting NetBSD to boot to a
    framebuffer shell is a realistic, fun kernel-hacking project now that
    Project Cascadia has mapped the hardware registers and quirks; getting
    daily-driver peripherals working is substantial driver work.

---

## NetBSD `evbarm` Bring-Up Breakdown (`S5L8940X` / `K94AP`)

### Stage 1 — Minimal Boot to `/bin/sh` on Screen (Feasible)

1. **Bootloader:** Reuse Cascadia's `kloader` → patched 8.4.1 `iBEC` chain. It
   enters the kernel using the standard Linux ARMv7 + Flattened Device Tree
   (FDT) convention, which `NetBSD/evbarm` already supports.
2. **Existing NetBSD components you can reuse:**
   - `simplefb` — 1024×768 framebuffer console directly from the FDT
     framebuffer node.
   - `arml2cc` — PL310 L2 cache controller.
   - `md(4)` — Embedded RAM disk root filesystem (`MEMORY_DISK_ROOT_SIZE`).
3. **New A5 platform code required:**
   - `evbarm` FDT platform glue for `apple,s5l8940x` (memory map, early console,
     SMP secondary spin-up later).
   - **AIC1 interrupt controller + 24 MHz timer driver:** NetBSD's existing
     `sys/arch/arm/apple/apple_intc.c` targets M1/t8103; A5's AIC1 has its own
     32-bit register layout and integrated timer.
   - **Watchdog / reset (implemented):** `apple_a5_wdog.c` claims the
     `apple,s5l8940x-wdt-timer` node and exposes it through `sysmon_wdog`;
     `apple_a5_platform_reset()` arms the same counter for `reboot`.
   - **Dialog D1946 PMU charger init (I2C0 `0x3c`) — implemented:** *Critical
     for tethered runs.* `iBEC` leaves the USB input limit (register `0x3d`) at
     **100 mA** while the iPad draws ~500–750 mA. The platform glue now raises
     it to 500 mA at bootstrap, the current a USB host port guarantees; larger
     sources need the charger detection iBEC runs on the PMU's ADC. The write
     and its read-back are hardware-unverified.

### Stage 2 — The Key Architectural Catch: I/O & Networking

On Linux, the 30-pin cable immediately gives serial console + Ethernet + NFS
root via **USB gadget (peripheral) mode** (`dwc2` + `CDC-ACM` / `CDC-ECM`).

**In NetBSD, `dwctwo` (`dwc2`) is host-mode only** — NetBSD does not have a
production-ready USB peripheral/gadget stack (`cdcef` / `usbp` never became
mainline production infrastructure).

To interact with NetBSD on the iPad, there are three options. The two network
paths now have first-pass implementations in this tree, but neither has been
built or run on hardware; the serial console is the only verified interactive
path.

1. **Port A5 Wi-Fi (`sdhci-apple-s5l` + `bwfm` quirks) — Best cable-free path:**
   - `tools/apple_a5_sdhc.c` now attaches the A5 host to NetBSD's `sdhc(4)` and
     enables `bwfm(4)` matching for the BCM4329. It implements the v2.00 force
     and DAT-reset realignment quirks; the firmware and CIS quirks still need
     hardware validation.
   - Apple's A5 SDIO host + BCM4329 firmware require four specific quirks
     discovered in Project Cascadia:
     1. Host reports SDHCI v3.00 but behaves as v2.00 (writing Host Control 2
        kills the card clock).
     2. Apple's SDIO CIS omits `FUNCE` and function CIS tuples (needs explicit
        default bus frequency and byte-mode block-size quirk).
     3. Dual-bank data buffer is not reset by DAT reset / reset-all / PMGR power
        cycling and drifts 1 word out of sync after read errors (needs dummy
        CMD53 realignment after DAT reset).
     4. Apple's BCM4329 firmware (`4.221.122`) is a `minioctl` build missing
        several standard ioctls and using `wl_bss_info` v108. The NetBSD patch
        now treats the scan-time ioctls as optional and retries `wsec`, `auth`
        and `wpa_auth` as legacy ioctls; the firmware blob is still required.
2. **USB Host Mode via 30-pin Camera Connection Kit:**
   - Implement `phy-apple-s5l-usb` + enable `dwctwo` host mode for a physical
     USB keyboard and/or USB Ethernet adapter (note: even Cascadia has not
     finished USB host mode on iPad 2 yet).
3. **30-pin UART Serial Cable (breakout / DCSD / Kanzi):**
   - Ideal for early kernel `printf` / DDB debugging before any network or USB
     driver works.

### Stage 3 — Heavy / Optional Peripherals on NetBSD

None of these exist in NetBSD today and would require custom drivers:
- **Multi-touch:** Zephyr2 `Z2F13,2` over SPI1 (plus loading Apple's
  `K93.mtprops` + `mtcal.bin`).
- **Audio:** `CS42L63` I2C/I2S0 codec replay sequences + CDMA.
- **Persistent Internal NAND:** Apple H2FMI raw NAND (VSVFL/YAFTL) or PPN + SFTL.
- **GPU Acceleration:** PowerVR SGX543MP2 DRM + Mesa driver (huge undertaking;
  stick to `simplefb` on NetBSD).

### Input for a framebuffer console

The framebuffer console (see
[`netbsd-a5-boot-payload.md`](netbsd-a5-boot-payload.md)) draws text but has
nothing to type at it with. NetBSD 10.2 does not ship a GPIO keyboard driver:
`dev/gpio` has `gpiobutton(4)`, which turns a GPIO into power-button events,
but no `gpiokeys(4)`, and there is no A5 GPIO controller driver either. Home,
Hold, Volume and Mute are GPIO/PMU lines today, so they cannot become a
keyboard without two new drivers.

The realistic options, smallest first:

1. **USB host mode with a keyboard.** Needs the OTG PHY driver
   (`phy-apple-s5l-usb`) and `dwctwo(4)` in host mode, then `uhub`/`ukbd` and
   `wskbd` come for free -- along with mass storage. This is the same gap
   Cascadia still lists as unfinished, and the A5 ADT tuning values are
   already recorded in the DTS for it.
2. **Zephyr2 touch over SPI1.** The correct long-term answer and what Linux
   uses: an SPI driver, the interrupt, Apple's `K93.mtprops`/`K94.mtprops`
   firmware and per-device `mtcal.bin` calibration, then a `wsmouse` device.
   More work than a keyboard and useless for a shell without a soft keyboard.
3. **No local input.** Keep the serial console for typing and the screen for
   reading. Acceptable for bring-up, not for a usable machine.

Until one of these lands, the framebuffer console is a display, not a
terminal.

### Licensing Note (Clean-Room Care)

- **Project Cascadia** is licensed under **GPL-2.0**.
- If you ever intend to upstream an A5 port to BSD-licensed **NetBSD**, write
  clean-room BSD-licensed drivers using the documented hardware register
  specifications and ADT dumps rather than copying Cascadia C source files.

---

## Multi-Boot Architecture (iOS + Linux + NetBSD)

Because Apple's BootROM is read-only and iOS remains installed on internal
flash, **triple-booting is safer and cleaner than dual-booting a standard PC**:

```text
Power On / Watchdog Reset
  └─► iOS 9.3.5 (unbrickable fallback + boot selector)
        ├─► `linux`  ──► kloader ─► patched iBEC ─► Linux 6.12 + k94ap/k93ap DTB
        └─► `netbsd` ──► kloader ─► patched iBEC ─► NetBSD evbarm + s5l8940x DTB
```

### Why This Works So Well

1. **Unbrickable kernel development:** Any NetBSD kernel panic or hang triggers
   a watchdog reset (or manual Home + Power reset) straight back into iOS.
2. **Standalone NetBSD without a NetBSD NAND driver:**
   - Apple's patched `iBEC` carries Apple's own NAND, FTL, and HFS+ driver inside
     the bootloader.
   - Placing a NetBSD kernel (with an embedded `md(4)` RAM root) on iOS's HFS+
     partition lets `iBEC` load NetBSD into RAM directly from flash — NetBSD
     doesn't need an Apple NAND driver just to boot standalone.
   - Selecting between Linux and NetBSD is simply two commands/app triggers in
     jailbroken iOS (either swapping symlinks before `kloader` or maintaining
     two patched `iBEC` binaries pointing to different paths), or pushing either
     kernel over USB via `kDFU`.
3. **Shared FreeBSD NFS Root Storage:**
   - Export separate datasets on the tether host (e.g. `/export/ipad-linux` and
     `/export/ipad-netbsd`) backed by ZFS snapshots — unlimited rootfs space for
     a 16 GB tablet, zero flash wear, and instant rollback.
4. **Future direct switching:** Once Linux is running reliably, ARMv7 `kexec`
   from a minimal Linux initramfs could even jump directly into NetBSD without
   rebooting through iOS.
5. **Recommended order of work:** Bring up **Project Cascadia Linux first** to
   prove the jailbreak, `kloader`/`kDFU` pipeline, and exact `K94AP` hardware
   inventory (NAND type, DTB, PMU), then drop NetBSD kernels into the exact same
   boot pipeline.
