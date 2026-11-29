# Bring-Up Log

## Host Environment

### FreeBSD Tether Host

- **OS:** FreeBSD 15.1 (`amd64`, `GENERIC`)
- **Storage:** ZFS pool with ample free space for NFS roots for Linux and NetBSD
- **Virtualization / Compat:** `bhyve`, `linux.ko` / `linux64.ko`
- **iOS USB tooling:** `libimobiledevice` (`idevice_id`, `ideviceinfo`,
  `idevicepair`, `iproxy`), `libusbmuxd`, `libplist`, and `usbmuxd`
- `libirecovery` is not in the default FreeBSD package set; build it from source
  if DFU/recovery transfers are needed directly from the tether host.
- USB note: when `usbmuxd` first switches the iPad from `cfg=0` to `cfg=3`, an
  immediate `idevicepair` call can return `lockdownd error -8`; waiting about
  two seconds after `usbmuxd` starts resolves it.

### macOS Workstation

- **OS:** macOS (`arm64`)
- **Tooling:** Homebrew, Xcode, `git`, `python3`, `libimobiledevice`
- **Containers:** `podman`/`colima` available for the Project Cascadia Linux
  build container.

---

## Bring-Up Milestones

1. **USB communication verified:** `usbmuxd` was started on the FreeBSD tether
   host, the iPad was paired, and live `ideviceinfo` / disk / battery / baseband
   status was captured. Unique device identifiers are omitted from this log.
2. **macOS workstation setup:** pairing was validated on the Mac; `idevicedate`
   matched current time.
3. **iOS 9.3.5 profile verification note:** standard developer-profile online
   verification failed on iOS 9.3.5 with an "Unable to Verify ... A network
   connection is required" message, a common legacy-TLS / verification issue on
   iOS 9.
4. **On-device setup completed:** Cydia and **OpenSSH** are installed on the
   iPad.
5. **USB SSH verified — root shell working:** with `iproxy 2222 22` running on
   the workstation, SSH through the forwarded local port logs in as `root` on
   the iPad. Authentication initially used the jailbreak default credentials;
   replace them before exposing the device. iOS 9 ships OpenSSH 6.7p1, which
   offers only `ssh-rsa`/`ssh-dss` host keys and DH group14/1, so a modern client
   must opt into those legacy algorithms. The tunnel is an ordinary foreground
   `iproxy` process — closing it drops access, and the iPad must stay on the
   30-pin cable.
6. **Device userland inventory over SSH:** Cydia, OpenSSH, bash, coreutils, and
   the iOS firmware package are present. The userland is sparse — no `id`,
   `awk`, `head`, or `wc`, and `grep`/`sed` live in `/bin` rather than `/usr/bin`,
   so remote commands need an explicit `PATH=/usr/bin:/bin:/usr/sbin:/sbin`.
   The root partition was nearly full while `/private/var` had free space.
   Wi-Fi was on a hotspot subnet that the workstation could not route to, so USB
   remained the only SSH transport.
7. **Cascadia build on macOS:** `podman machine` did not come up, so the build
   used `colima` with a Docker client/server pair; `./cascadia k93 doctor`
   reported a reachable daemon. 32-bit emulation needed
   `docker run --privileged tonistiigi/binfmt --install arm,arm64` before
   `linux/arm/v7` containers would run. A matching iPad 2 IPSW was downloaded
   and its checksum verified. The chain built end to end: patched `iBSS`/`iBEC`,
   `K93.mtprops`, Wi-Fi/NVRAM, `BCM4329C0.hcd`, ISP files from iOS 9.3.5,
   touch calibration, a minimal armhf initramfs, Linux 6.12 `zImage`, and a
   staging bundle.
8. **Linux 6.12 runs on the `iPad2,2`:** the first `flash --kdfu` attempt jumped
   via `kloader` but its DFU wait expected a `PWND:` serial and timed out even
   though the device was in DFU. A `--skip-pwn` path with a plaintext iBEC
   uploaded the iBEC and bundle successfully and brought up USB Ethernet on a
   private /24. Device: Linux 6.12, ~480 MB RAM, 2 CPUs, `/dev/fb0`, four
   `/dev/input/event*`, `wlan0`, and `usb0`. Wi-Fi firmware loads; only optional
   board-suffixed firmware, `clm_blob` and `regulatory.db` were missing. The
   cosmetic hostname and DT model still identified the `k93` board because the
   build used that board.
9. **X (Xorg) on the iPad framebuffer:** the booted root had no X, so a minimal
   Alpine 3.24 armhf tree (xorg-server, `xf86-video-fbdev`,
   `xf86-input-evdev`, twm, xterm, `xauth`, `font-misc-misc`) was packed and
   streamed to `/x` over USB Ethernet. X came up on `fbdev` at 1024×768 depth
   24, with evdev for the touchscreen and `fbkeyboard`; twm + xterm rendered,
   confirmed by a read-only framebuffer capture. Two traps: xterm needs devpts
   mounted at `/x/dev/pts`, and `xclock`/`xeyes` are unavailable because
   `x11-apps` is missing from Alpine 3.24's armhf repositories. Memory after
   extraction was ~469 MiB total, with X + twm + xterm using ~30 MiB. This is
   **software rendering**; the SGX path needs the project's patched
   `modesetting` and its Mesa tree built for armhf.
10. **Touch input and on-screen keyboard inside X:** `fbkeyboard` cannot
    coexist with X (it paints fb0 and holds the touchscreen event device), so it
    is stopped. Two silent failures then left the server with XTEST devices
    only: `Option "Name"` on the touchscreen's `InputDevice` makes evdev's
    PreInit fail without writing to the log, and the config also listed the
    now-missing `fbkeyboard` event device. Using only
    `Option "Device" "/dev/input/event0"` fixes the touchscreen. For typing,
    `matchbox-keyboard` is too small and, with no WM, its key taps never reached
    xterm; `svkbd-mobile-intl -g 1024x360 -fn "DejaVu Sans Mono-16"` gives
    finger-sized keys over the bottom 360 px and injects through XTEST. With no
    WM, input focus stays PointerRoot, so the session explicitly focuses xterm
    with `xdotool`; clicking keycaps then types into it. `twm` remains unusable
    on this fbdev server. Physical taps on the glass were not exercised from the
    workstation.

### Local `iPad2,2` Patch

Two files in a local, gitignored clone were changed:

- `devices/a5/tools/ios-ssh.sh` — `ios_check_model` accepts `iPad2,2` when the
  `k93` board (`BOARD_MODEL=iPad2,1`) is selected.
- `devices/a5/tools/k93-firmware.sh` — same model acceptance, and the digitizer
  firmware is read as `K94.mtprops` when iOS ships it (kept on disk as
  `K93.mtprops`, the name the DT/driver open).

This is the minimum form of the `k94` board upstream agreed to in Issue #50; the
clone is untracked, so upstream `main` is untouched.

---

## Next Steps

1. **Boot reliability and hardening:**
   - Replace the iOS default account credentials and install a durable SSH key.
   - Boot to Linux in one command: `kloader` works, but `flash --kdfu` gives up
     on the `PWND:` serial check; teach it (or the `k94` board) that a DFU
     device that left iOS *is* the kDFU state, or persist the
     `--skip-pwn --ibec …plain.dfu` fallback in `docs/`.
   - Verify `reboot` from Linux lands back in iOS, then re-flash to confirm
     repeatability.
2. **Runtime root over NFS from the FreeBSD tether host:**
   - Export a dedicated dataset (the 16 GB flash makes the RAM root a test
     vehicle only) and bootstrap the rootfs into it.
   - Then use `tools/k93-pcless.sh` for cable-free boot from the iOS System
     partition.
   - With the root off-RAM: XFCE, and accelerated X via the project's patched
     `modesetting` + SGX Mesa (`devices/a5/mesa`, armhf glamor).
3. **Connect back to the FreeBSD tether host as permanent host:**
   - Export ZFS dataset(s) over NFS (e.g. `/export/ipad-linux`, later
     `/export/ipad-netbsd`).
   - Use FreeBSD's native USB `umodem` (CDC-ACM console) and `cdce`
     (`ue0`, CDC-ECM Ethernet / link-local IPv6 SSH + NFS) over the 30-pin cable.
4. **Future multi-boot exploration (NetBSD `evbarm`):**
   - Once Linux boots reliably via `kloader` + patched `iBEC`, use the same
     ARMv7 + FDT boot path to experiment with a minimal NetBSD `earmv7hf`
     kernel (see [`netbsd-and-multiboot.md`](netbsd-and-multiboot.md)).
