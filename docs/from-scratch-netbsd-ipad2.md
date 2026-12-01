# NetBSD 10.2 on an Apple iPad 2 (A5) — From-Scratch Guide

This guide documents the complete, reproducible procedure for building,
verifying, and booting NetBSD 10.2 (`earmv7hf`, `APPLE_A5`) on a real Apple A5
iPad 2 (`iPad2,2` / `K94AP` or `iPad2,1` / `K93AP`, iOS `9.3.5`) with:

- Black-background portrait NetBSD boot splash and full-height portrait console
  (Home button at the bottom) from the very first kernel line
- Interactive USB CDC-ACM serial shell (`/dev/ttyU0` <-> `/dev/cuaU0`)
- Bidirectional USB CDC-ECM Ethernet (`ue0`, `10.55.0.2/24`)
- Live Broadcom BCM4329 SDIO Wi-Fi (`bwfm0`, 2.4/5 GHz, WPA2-CCMP, `dhcpcd`)
- Static OpenSSH 9.6 (`sshd`, `ssh`, `scp`, `ssh-keygen`) and Apple
  mDNSResponder (`mdnsd`), so macOS connects directly via `ssh root@netbsd.local`
- Automatic 120-second hardware watchdog return to iOS if anything hangs

It is written specifically so another developer or AI agent can reproduce the
entire setup from a clean NetBSD 10.2 source tree without hitting the hardware,
toolchain, or iOS traps discovered during bring-up.

---

## 1. Boot Chain & Memory Map

```text
iOS 9.3.5 (jailbroken)
  └─ /usr/bin/netbsd -> kloader /usr/local/cascadia/iBEC.upgrade
       └─ iBEC.upgrade reads System:/kernelcache (IMG3 -> complzss -> Mach-O)
            └─ loads __TEXT to 0x80000000 and jumps to 0x80000000
                 ├─ 0x80000000..0x80007fff : tools/a5-boot-loader.S (+ a5-boot-logo.inc)
                 │    • skips iBEC's 0x80000090..0x800000cf random-seed window
                 │    • arms 30 s loader watchdog, relocates high, draws portrait NetBSD splash
                 │    • flushes/invalidates caches, jumps to 0x80008000 with MMU off
                 ├─ 0x80008000..0x804fffff : tools/a5-trampoline.S + NetBSD APPLE_A5 kernel
                 │    • trampoline copies kernel to 0x80000040 and enters generic_start(0, ~0, 0x82000000)
                 ├─ 0x80500000..0x81efffff : 26 MB FFS ramdisk (md0a, initrd)
                 └─ 0x82000000..0x82001000 : initrd-patched board DTB (ipad2-initrd.dtb)
```

Key limits to preserve:
- `iBEC.upgrade`'s load limit is `0x3f00000` (~63 MB), and `make-a5-pcless.py`
  asserts the Mach-O `__TEXT` segment ends below `0x84000000`.
- `LOADER_STACK_TOP` is `0x80007000`; keep the compiled loader binary
  (`a5-boot-loader.S` + `a5-boot-logo.inc`) below `0x7000` (currently ~21 KB).
- `ramdisk-a5.img` sits at `0x80500000` and must end at or before `DTB_ADDR`
  (`0x82000000`, giving 27 MB of ramdisk headroom; default is `26m`).

---

## 2. Prerequisites & Local-Only Inputs

### Machines
1. **Workstation (macOS or Linux)** with `python3` (plus `Pillow`), `clang`
   with `armv7-none-eabi` target, `dtc` (device tree compiler), `qemu-system-arm`,
   and this repository checked out.
2. **NetBSD cross-build host** (`D13`, e.g. `root@d13.local`, Debian arm64/amd64)
   holding a clean NetBSD `netbsd-10` source checkout at `/usr/src/netbsd` and
   object tree at `/usr/obj`.
3. **Jailbroken iPad 2** on iOS `9.3.5` with OpenSSH, Cascadia's PC-less
   `kloader` + `iBEC.upgrade` under `/usr/local/cascadia/`, and a backup of any
   existing Linux kernelcache at `/var/cascadia/kernelcache.linux`.
4. **Optional USB tether host** (e.g. FreeBSD or Linux) for `/dev/cuaU0`
   (CDC-ACM serial) and `ue0` (`10.55.0.1/24` <-> `10.55.0.2/24` CDC-ECM).

### Untracked local files under `build/` (NEVER commit these)
`build/` is `.gitignore`d. Before building, stage these locally:

| Path | Contents |
| --- | --- |
| `build/cascadia/` | Project Cascadia checkout (used by `tools/make-a5-pcless.py`) |
| `build/cascadia/ipsw/iPad2,1_8.4.1_12H321_Restore.ipsw` | Reference IPSW for IMG3 packaging |
| `build/a5/pcless/devicetree` | Device's iOS IMG3 devicetree |
| `build/firmware/if_bwfm/brcmfmac4329-sdio.bin` | BCM4329 Wi-Fi firmware extracted from iOS (`C-4329__s-C0/second.trx` or equivalent) |
| `build/firmware/if_bwfm/brcmfmac4329-sdio.txt` | BCM4329 NVRAM extracted from iOS (`C-4329__s-C0/second.txt`) |
| `build/a5/authorized_keys` | Your SSH public key(s) for `/root/.ssh/authorized_keys` |
| `build/a5/wpa_supplicant.conf` | Your local Wi-Fi config (use a 64-hex PBKDF2 PSK, mode `0600`) |

Example `build/a5/wpa_supplicant.conf` (generate the hex PSK with `wpa_passphrase`
or Python `hashlib.pbkdf2_hmac('sha1', pw, ssid, 4096, 32).hex()`):

```text
ap_scan=1
network={
	ssid="YOUR_SSID"
	scan_ssid=1
	psk=<64-hex-char-psk>
}
```

---

## 3. Step 1 — Prepare the NetBSD 10.2 Cross-Build Tree

On the NetBSD builder (`d13.local`), start from a clean `netbsd-10` checkout at
`/usr/src/netbsd`:

```sh
cd /usr/src/netbsd
./build.sh -U -m evbarm -a earmv7hf -O /usr/obj -j$(nproc) tools
./build.sh -U -m evbarm -a earmv7hf -O /usr/obj -j$(nproc) distribution
```

Then copy every Apple A5 driver and kernel config from this repository into
`/usr/src/netbsd`, and apply the idempotent NetBSD 10.2 subsystem patcher:

```sh
# From your workstation in the ipadbsd repo root:
scp tools/apple_a5_clk.c \
    tools/apple_a5_intr.c \
    tools/apple_a5_platform.c \
    tools/apple_a5_pmu.h \
    tools/apple_a5_sdhc.c \
    tools/apple_a5_udc.c \
    tools/apple_a5_wdog.c \
    tools/apple_clcd.c \
    tools/apple_intc.c \
    root@d13.local:/usr/src/netbsd/sys/arch/arm/apple/

scp tools/conf/APPLE_A5 \
    tools/conf/files.apple_a5_boot \
    tools/conf/std.apple_a5 \
    root@d13.local:/usr/src/netbsd/sys/arch/evbarm/conf/

scp tools/patch-apple-a5-net.py root@d13.local:/tmp/patch-apple-a5-net.py

ssh root@d13.local 'set -eu
python3 /tmp/patch-apple-a5-net.py --src /usr/src/netbsd
# Running a second time MUST report "0 file(s) changed" (idempotency check):
python3 /tmp/patch-apple-a5-net.py --src /usr/src/netbsd

T=$(echo /usr/obj/tooldir.*/bin)
"$T/nbconfig" -s /usr/src/netbsd/sys \
  -b /usr/obj/sys/arch/evbarm/compile/APPLE_A5 \
  /usr/src/netbsd/sys/arch/evbarm/conf/APPLE_A5
cd /usr/obj/sys/arch/evbarm/compile/APPLE_A5
"$T/nbmake-evbarm" depend
"$T/nbmake-evbarm" -j$(nproc)
'
```

### What `tools/patch-apple-a5-net.py` patches (12 files)
- `sys/dev/sdmmc/sdhcvar.h`, `sdhc.c`, `sdmmc_cis.c`, `sdmmc_io.c`: A5 SDHCI
  v2.00 quirks (`SDHC_FLAG_FORCE_V2`, RMW clock control, stale PIO interrupt
  clearing, two-bank data-buffer resync hook, 25 MHz CIS default for BCM4329).
- `sys/dev/sdmmc/if_bwfm_sdio.c`, `sys/dev/ic/bwfm.c`, `sys/dev/ic/bwfmreg.h`:
  BCM4329 product match, Sonics Silicon Backplane (`SB`) interconnect, F2 128-byte
  blocklen + watermarks, compact NVRAM conversion headroom + space preservation,
  `CHIPACTIVE` IRQ-storm masking, and legacy minioctl fallbacks.
- `sys/arch/arm/fdt/arm_simplefb.c`, `sys/dev/fdt/simplefb.c`,
  `sys/dev/wsfb/genfb.c`, `sys/dev/rasops/rasops.c`: `rotate-cw` portrait console
  from line 1 + fix for upstream `rasops_eraserows_rotated_cw` /
  `rasops_erasecols_rotated_cw` corrupting `vcons` backing storage.
- `sys/arch/arm/samsung/exynos_uart.c`: defer clock/IRQ establish to
  `config_interrupts()` so `exuart0` attaches cleanly as console.

---

## 4. Step 2 — Build Ramdisk, Bundle, and PC-less `kernelcache`

From the repository root on your workstation:

```sh
# 1. Fetch the built APPLE_A5 ELF kernel from d13
mkdir -p build/a5
scp root@d13.local:/usr/obj/sys/arch/evbarm/compile/APPLE_A5/netbsd build/a5/netbsd-APPLE_A5

# 2. Build static userland (ramdisk-tools, wpa_supplicant, OpenSSH, mdnsd, dhcpcd),
#    26 MB FFS ramdisk, trampoline payload, and iBEC bundle
tools/build-a5-ramdisk.sh \
  --dts tools/dts/apple-a5-ipad2-net.dts \
  --skip-kernel \
  --bundle

# 3. MANDATORY GATE 1: Verify the bundle boots to `# ` in QEMU with zero errors
#    (always redirect stdout to a file on macOS to avoid non-blocking pty EAGAIN)
python3 tools/test-a5-qemu.py \
  --bundle \
  --payload build/a5/netbsd-a5-bundle.bin \
  --console --run 8 >/tmp/qemu.log 2>&1
tail -n 12 /tmp/qemu.log
rm -f /tmp/qemu.log

# 4. MANDATORY GATE 2: Wrap into PC-less IMG3 kernelcache and verify all 33 checks
python3 tools/make-a5-pcless.py \
  --cascadia build/cascadia \
  --ipsw build/cascadia/ipsw/iPad2,1_8.4.1_12H321_Restore.ipsw \
  --devicetree build/a5/pcless/devicetree \
  --bundle build/a5/netbsd-a5-bundle.bin \
  --out build/a5/pcless
```

Do **not** stage `/kernelcache` onto real hardware unless **both** QEMU prints
`ramdisk: root mounted, init running`, `# `, `PASS` (with no daemon errors)
**and** `make-a5-pcless.py` prints `PASS (33 checks)`.

---

## 5. Step 3 — Stage and Boot on Real iPad 2 Hardware

iOS 9.3.5 uses older SSH algorithms (`ssh-rsa`). Use:

```sh
SSH_OPTS=(-o BatchMode=yes -o ConnectTimeout=5 -o StrictHostKeyChecking=no \
  -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa,ssh-ed25519)
IPAD_IP=10.0.0.180   # your iPad's iOS IP
```

### Critical HFS+ rules (do NOT skip)
1. `/kernelcache`, `/ramdisk`, and `/devicetree` **must** be regular files
   directly on `/` (`System`, `/dev/disk0s1s1`) — never symlinks into `/var`
   (the encrypted Data partition, which `iBEC.upgrade` cannot mount).
2. Always upload as `/kernelcache.new`, atomically `mv`, verify the SHA-1, and
   run **`sync && sleep 45 && sync`** so iOS checkpoints its HFS+ journal before
   `kloader` runs (`iBEC.upgrade` does not replay the HFS+ journal).
3. Keep the SSH session running `/usr/bin/netbsd` open until boot completes —
   `kloader` holds `iBEC.upgrade` in its process memory until sleep/wake.

```sh
LOCAL_SHA=$(shasum -a 1 build/a5/pcless/kernelcache | awk '{print $1}')
scp -O "${SSH_OPTS[@]}" build/a5/pcless/kernelcache root@"$IPAD_IP":/kernelcache.new
ssh "${SSH_OPTS[@]}" root@"$IPAD_IP" \
  "set -e; mv /kernelcache.new /kernelcache; sync; openssl sha1 /kernelcache; sleep 45; sync"
# Confirm remote SHA1 equals $LOCAL_SHA, then boot:
ssh "${SSH_OPTS[@]}" root@"$IPAD_IP" '/usr/bin/netbsd'
```

If the screen goes dark and stays dark, press the **Home button once** to wake
into `iBEC.upgrade` -> NetBSD.

### Connecting to NetBSD
- **Direct over Wi-Fi (mDNS)**:
  ```sh
  ssh root@netbsd.local
  ```
- **Over USB Ethernet (`ue0`, via tether host `f`)**:
  ```sh
  # On tether host: ifconfig ue0 10.55.0.1/24 up
  ssh -J root@f root@10.55.0.2
  ```
- **Over USB serial (`cuaU0`, via tether host `f`)**:
  ```sh
  cu -l /dev/cuaU0 -s 115200
  ```
- **Disarm the 120 s boot watchdog** once logged in if you want NetBSD to stay
  running indefinitely:
  ```sh
  wdogctl -d
  ```
- **Return to iOS**: run `reboot` inside NetBSD (or let the 120 s watchdog fire).

### Restoring Linux (if dual-booting with Cascadia)
```sh
ssh "${SSH_OPTS[@]}" root@"$IPAD_IP" 'cp -p /var/cascadia/kernelcache.linux /kernelcache && sync && sleep 45 && sync'
```

---

## 6. Optional — Regenerating the Boot Splash or iOS Home Screen Icon

- **Portrait boot splash** (`tools/a5-boot-logo.inc`):
  ```sh
  python3 tools/make-netbsd-logo.py --src path/to/NetBSD.png --bg 000000 --out tools/a5-boot-logo.inc
  ```
- **iOS 9 Home Screen icon (`NetBSD.app`)**:
  ```sh
  python3 tools/make-ios-netbsd-app.py --logo path/to/NetBSD.png --bg ffffff --out build/ios/NetBSD.app
  ```
  Copy `build/ios/NetBSD.app` to `/Applications/NetBSD.app` and
  `build/ios/org.netbsd.ipad.bootd.plist` to `/Library/LaunchDaemons/`, sign
  `NetBSD` with `ldid -S/Applications/NetBSD.app/entitlements.plist`, load the
  `WatchPaths` daemon with `launchctl load -w`, and run `su mobile -c uicache`.

---

## 7. Hardware & Software Pitfalls Catalog (Read Before Changing Code)

Every item below was hit and solved on real hardware. Do not regress them:

| Area | Trap / Failure Mode | Fix Already in Repo |
| --- | --- | --- |
| **iBEC hand-off** | `iBEC.upgrade` overwrites 64 bytes at `0x80000090` with random seed after loading `__TEXT`. | `tools/a5-boot-loader.S` jumps over reserved `0x80000080..0x80000100`. |
| **Portrait console** | Console starts landscape then flips mid-boot, or top half is blank / scroll lines garble. | `rotate-cw;` in DTS wired into **both** `arm_simplefb.c` and `simplefb.c`/`genfb.c`; `rasops.c` rotated erase calls `rasops_putchar_rotated_cw` directly instead of `ri->ri_ops.putchar` (`vcons_putchar`). |
| **A5 SDHCI PIO** | `sdhc0: timeout waiting for mask 0x800` on first 64-byte read. | Fast 4-byte PIO reads leave stale `SDHC_BUFFER_READ_READY` in `hp->intr_status`; cleared before `sdhc_start_command()` in `sdhc.c`. |
| **BCM4329 `CAPABILITIES_EXT`** | `sdhc0: data crc error` on `0x180000ac`. | Only read `CAPABILITIES_EXT` when `core->co_rev >= 35` in `bwfm.c`. |
| **BCM4329 NVRAM** | `bwfm_nvram_convert` fails (`892 > 890`) or mangles `RAW1=80 02 fe ff`. | Copy NVRAM into `kmem_alloc(nvlen + 8)` with 8 trailing `\n`s and only strip `\r`, not spaces. |
| **BCM4329 `err: 21`** | `cannot enable function 2`; firmware log prints `Failed to init wireless side, err: 21`. | Apple's `brcmfmac4329-sdio.txt` omits `macaddr=`. `build-a5-ramdisk.sh` appends `macaddr=${WIFI_MAC:-02:93:00:00:00:03}` when missing. |
| **BCM4329 `CHIPACTIVE`** | Infinite `bwfm0: CHIPACTIVE` storm hangs boot until 120 s watchdog fires. | On BCM4329 (SDIO core rev 2), `CHIPACTIVE` stays asserted while active; omitted from `SDPCMD_HOSTINTMASK` and masked in `bwfm_sdio_task1`. |
| **`patch-apple-a5-net.py` markers** | Two hunks sharing a `replace_once` marker (`"firmware default kept"`) silently skip the second hunk on a clean tree. | Every `replace_once` marker in a file must be unique and not appear in any earlier replacement. |
| **USB `/dev/tty` job control** | `sh: can't access tty; job control turned off` on `/dev/ttyU0`. | On `evbarm`, `cons` is major `2` and `ctty` is major `3`; `/dev/tty` must be `mknod /dev/tty c 3 0`. |
| **Read-only ramdisk root** | `wpa_supplicant` / `/tmp` writes fail (`read-only file system`) and `mount_ffs` is absent. | `a5-ramdisk-init-real.c` remounts `/` read-write (`mount(MOUNT_FFS, "/", MNT_UPDATE, ...)`) and mounts `PTYFS` on `/dev/pts`. |
| **`wpa_supplicant` BPF** | `pcap_open_live: bwfm0: (there are no BPF devices)`. | Create `/dev/bpf` (`c 32 0`), `bpf0 -> bpf`, `/dev/random` (`c 52 0`), `/dev/urandom` (`c 52 1`). |
| **`sshd` login shell** | `ramdisk-tools: -sh not compiled in` on interactive `ssh`. | `tools/a5-ramdisk-tools.list` must use `PROG bin/sh bin/-sh` so crunchgen accepts `argv[0] == "-sh"`. |
| **Static `sshd` / `mdnsd`** | `Unsupported option UsePAM`; `Invalid user root`; `bind /var/run/mdnsd/mdnsd: ENOENT`; daemons killed on `/etc/rc` exit. | Omit `UsePAM` when built with `MKPAM=no`, run `nbpwd_mkdb -L -p`, create `/var/run/mdnsd` (`1777`) and `/var/log`, set `AddressFamily inet`, and put `trap '' HUP` in `/etc/rc`. |
| **FreeBSD tether host shell** | `ssh root@f "if ...; then ..."` fails with csh syntax errors. | FreeBSD's `root` login shell is `csh`/`tcsh`; always pipe `/bin/sh` via stdin (`ssh -A root@f /bin/sh <<'EOF'`). |
