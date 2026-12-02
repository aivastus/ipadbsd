# NetBSD on Apple iPad 2 (A5): Direct Boot, Cold Display Bring-Up, and Tooling

This document records the complete technical architecture, hardware register
sequences, bootloader contracts, iOS Home Screen launcher setup, and
framebuffer screenshot tooling for direct iOS 9.3.5 → NetBSD (`APPLE_A5`) boot
on the Apple iPad 2 (`iPad2,2` / `K94AP`, Apple A5 `S5L8940X`).

Unlike the legacy `kloader → iBEC.upgrade → IMG3` path, direct boot eliminates
`iBEC.upgrade`, IMG3 packaging, and long HFS+ filesystem flushes, bringing up
the display and NetBSD logo inside a 35 KB bare-metal XZ stub so every line of
`dmesg` scrolls live from line 1.

---

## 1. End-to-End Boot Chain

1. **iOS Home Screen (`NetBSD.app`)**: Tapping the **NetBSD** icon displays the
   crisp 480×368 NetBSD flag splash (`Default-Portrait.png` /
   `Default-Landscape.png`), touches `/private/var/tmp/netbsd-boot-trigger`,
   and holds the splash screen.
2. **`launchd` daemon (`org.netbsd.ipad.bootd`)**: Watches
   `/private/var/tmp/netbsd-boot-trigger`, raises its Jetsam limit to 64 MiB
   (`SYS_memorystatus_control = 440`), removes the trigger file, and execs
   `/bin/sh /usr/bin/netbsd`.
3. **Native launcher (`/usr/local/netbsd/ios-netbsd-direct`)** — the whole
   iOS-side boot chain in one signed binary, with no `kloader`:
   - Reads `a5-xz-stub.bin` (35 KB) and `netbsd-a5-bundle.bin.xz` (~4.89 MiB).
   - Splits the XZ stream into 4080-byte chunks inside `mlock()`'d 4 KB pages
     tagged with `{SG_MAGIC0, SG_MAGIC1, page_idx, session_id}` and patches
     `a5_xz_hdr` at `+0x20` in the stub in memory (no staged file).
   - Takes the kernel task with `task_for_pid(0)`, finds the kernel Mach-O at
     the 1 GB physmap region, copies 13 MiB of kernel text, and locates
     `larm_init_tramp` (`LDR LR, [PC, LR]; B .; CPSID IF`, or the
     `LDR LR, [PC, #imm]` form).
   - Writes the stub to physical `0x9f000000` (kernel VA
     `kernel_base - 0x80000000 + 0x9f000000`) and patches the trampoline with
     `{LDR PC, [PC, #-4], 0x9f000000}`. Both writes are read back and
     verified, and the original trampoline bytes are restored if anything
     fails, so a failed run leaves iOS able to sleep normally.
   - Schedules a `+8.0 s` `WakeRelativeToSleep` RTC auto-wake, re-arms `+6.0 s`
     from `com.apple.powermanagement.systempowerstate` as iOS enters
     Suspend-to-RAM (S2R), then sleeps. The next wake enters the stub instead
     of returning to iOS.

4. **Bare-metal XZ stub (`tools/a5-xz-stub.S` + `tools/a5-xz-main.c`)** at
   physical `0x9f000000`:
   - Parks secondary CPU cores (`MPIDR & 0xff != 0`), cleans/disables caches,
     sanitizes `SCTLR`, arms the 120 s A5 PMGR watchdog (`0x3f103020`), and
     enables an identity-mapped L1 MMU (Inner WB-WA / Outer Non-Cacheable for
     DRAM `0x80000000..0x9f5fffff`, Device for MMIO and the framebuffer
     `0x9f6fc000`).
   - Runs a 2-pass collision-free scatter-gather scan across all XNU DRAM
     (`0x80000000..0x9effffff`) to reassemble the contiguous XZ stream into a
     safe 8 MiB slot in `0x84000000..0x9e800000`.
   - Brings up `DISP0` / `MIPI-DSIM` / `Pinot` + 10-bit linear RGB gamma LUT +
     Dialog `D1946` WLED backlight (`1536/2047`), filling `0x9f6fc000` with
     `LOGO_BG_COLOR` (`0xff000000`) and drawing the 480×368 NetBSD boot flag
     *before* enabling the backlight.
   - Decompresses the ~32 MiB `netbsd-a5-bundle.bin` to `0x80000000` while the
     NetBSD logo stays on screen.
   - Disables the MMU and jumps to `0x80000000` (`a5-boot-loader.S`).
5. **Boot loader (`tools/a5-boot-loader.S`)** at `0x80000000`:
   - Checks pixel `(0, 0)` at `0x9f6fc000`: if already `LOGO_BG_COLOR`
     (`0xff000000`), skips its uncached 3 MiB clear+redraw so the logo holds
     rock-steady with zero blank pause.
   - Jumps to `0x80008000` (`a5-trampoline.S`), which relocates the NetBSD
     `APPLE_A5` kernel to `0x80000040` with DTB at `0x82000000` and ramdisk at
     `0x80500000..0x81f00000`.
6. **NetBSD `APPLE_A5` kernel**:
   - `arm_simplefb` begins printing `dmesg` from line 1 directly onto the
     already-lit `0x9f6fc000` framebuffer.
   - `appleclcd0` (`tools/apple_clcd.c`) detects `layer 0 base 0x9f6fc000
     (ctrl 0x1)` already active, preserves it without flicker, reports the
     live scanline, and exposes `machdep.backlight.level` (`0..2047`).

### Native S2R handoff

`ios-netbsd-direct` contains the handoff kloader used to provide, restricted
to `S5L8940X` (`iPad2,1`/`iPad2,2`) because the stub is linked at
`0x9f000000` and assumes A5 DRAM at `0x80000000`. It needs the
`task_for_pid-allow` and `run-unsigned-code` entitlements on the signed
binary. Unlike kloader it writes the payload and hooks the resume path
*before* sleeping, so nothing depends on a write finishing inside the sleep
notification window; the stub is rewritten once more from the sleep
notification, and if `IOPMSleepSystem` fails ten times the trampoline is
restored and the tool exits non-zero.

---

## 2. Bare-Metal Stub Memory Map & Handoff Contract

All stub runtime state lives inside the unused 2 MiB `iBootIm` carveout
(`0x9f000000..0x9f1fffff`), below the 4 MiB framebuffer carveout at
`0x9f6fc000..0x9fafbfff`, so the stub never touches XNU's allocatable DRAM
(`0x80000000..0x9effffff`) before its read-only pass-1 scan completes:

| Physical Range | Size | Purpose |
|---|---|---|
| `0x9f000000..0x9f00ffff` | 64 KB | Stub code, ARM vectors, `a5_xz_hdr`, RLE NetBSD logo (`~35 KB` used) |
| `0x9f010000..0x9f01ffff` | 64 KB | Stub SVC stack (`sp = 0x9f020000`) |
| `0x9f020000..0x9f023fff` | 16 KB | Identity-mapped L1 `TTBR0` page table |
| `0x9f024000..0x9f02ffff` | 48 KB | `.bss` (`page_pa[2048]`, `page_seen[256]`) |
| `0x9f030000..0x9f07ffff` | 320 KB | `xz_dec` bump allocator heap |
| `0x9f080000..0x9f1fffff` | 1.5 MiB | Collision-evacuation scratch (384 × 4 KB pages) |
| `0x9f6fc000..0x9f9fbfff` | 3 MiB | Active 1024×768 32-bpp (`x8r8g8b8`) framebuffer |

### `a5_xz_hdr` Layout (`0x9f000020`)

```c
struct a5_xz_header {
    uint32_t compressed_size;    /* +0x20: XZ stream byte length */
    uint32_t uncompressed_size;  /* +0x24: output bundle size (33,558,528) */
    uint32_t dest_addr;          /* +0x28: output load address (0x80000000) */
    uint32_t total_image_size;   /* +0x2c: stub image byte length */
    uint32_t sg_page_count;      /* +0x30: number of 4 KB tagged pages (>0) */
    uint32_t sg_session_id;      /* +0x34: per-boot 32-bit nonce */
};
```

### Tagged 4 KB Scatter-Gather Page Format

Each wired 4 KB page in RAM has a 16-byte header followed by 4080 bytes of XZ
payload (zero-padded on the final page):

```c
uint32_t magic0;      /* +0x00: 0x4e425344 ("NBSD") */
uint32_t magic1;      /* +0x04: 0x585a5047 ("XZPG") */
uint32_t page_idx;    /* +0x08: 0 .. sg_page_count - 1 */
uint32_t session_id;  /* +0x0c: matches a5_xz_hdr.sg_session_id */
uint8_t  data[4080];  /* +0x10: XZ stream slice */
```

### 2-Pass Collision-Free Gather Algorithm

1. **Pass 1 (read-only)**: Scan every 4 KB page from `0x80000000` to
   `0x9effffff`, recording `page_pa[page_idx] = pa` for every unique matching
   page until `found == sg_page_count`.
2. **Slot selection**: Evaluate 8 MiB-aligned slots across
   `0x84000000..0x9e800000` (54 slots, above `0x80000000..0x82001000` output
   destination) and pick the slot containing the fewest source pages (by
   pigeonhole, at most ~23 pages for a 5 MiB stream).
3. **Evacuation**: Copy any colliding pages inside the chosen slot into
   `0x9f080000..0x9f1fffff` (up to 384 pages) and update `page_pa[idx]`.
4. **Gather**: Copy all `sg_page_count` × 4080-byte payloads sequentially into
   the chosen slot and run `xz_dec_run()` directly to `0x80000000`.

### Bare-Metal Handoff Contract (for any loader replacing `kloader`)

Any handoff tool invoking `a5-xz-stub.bin` must:
1. Keep the `sg_page_count` tagged 4 KB pages resident in physical DRAM
   (`0x80000000..0x9effffff`) until handoff.
2. Load the patched `a5-xz-stub.bin` (`<= 64 KB`) to physical `0x9f000000`.
3. Enter `0x9f000000` in ARMv7 mode (the stub handles cache clean/disable,
   secondary-core parking, and MMU setup itself).
4. If using S2R sleep/wake, schedule an RTC wake event (`IOPMSchedulePowerEvent`
   with `"WakeRelativeToSleep"`) so the device wakes automatically without a
   manual Home button press.

---

## 3. Apple A5 (`S5L8940X`) Cold Display Bring-Up (`K93AP`/`K94AP`, `lcd,pinot`)

When booted directly via S2R wake without iBEC, `DISP0` (`PMGR 0x3f101054`) is
power-gated and `CLCD` (`0x3a104040` / `0x3a104044`) reads `0x000000f0`. Both
`tools/a5-xz-main.c` (early boot) and `tools/apple_clcd.c` (kernel fallback)
implement the exact hardware-verified cold bring-up sequence below.

### MMIO Windows

| Block | Physical Base | Notes |
|---|---|---|
| `I2C0` | `0x33200000` | Dialog `D1946` PMU at 7-bit address `0x3c` |
| `DPL0` | `0x39200000` | Display pipe timing, scanline counter (`+0x54 >> 9`), 10-bit RGB gamma LUT |
| `LVDS` / `RGBOUT` | `0x39300000` | Output formatter (`+0x04 = 0x42`, `+0x00 = 1`) |
| `MIPI-DSIM` | `0x39500000` | Samsung 4-lane MIPI DSI master driving `lcd,pinot` |
| `ADBE` | `0x3a100000` | Display backend mixer / FIFO |
| `CLCD` Layer 0 | `0x3a104000` | Framebuffer DMA (`+0x40` ctrl, `+0x44` base, `+0x48` stride, etc.) |
| `PMGR` | `0x3f100000` | `VCLK0` (`+0x0060`), power gates (`+0x1044..0x1064`), 24 MHz WDT (`+0x3020`) |
| `MIPI D-PHY` | `0x3f110000` | External MIPI D-PHY PLL & lane analog control (`+0x0000 = 0x88000202`) |
| `GPIO` | `0x3fa00000` | Pin 143 (`+0x23c`) `LCD_RST`, Pin 145 (`+0x244`) `LCD_LDO` |

### Ordered Bring-Up Sequence

1. **Framebuffer preparation**:
   - Fill `0x9f6fc000..0x9f9fbfff` (3 MiB) with `LOGO_BG_COLOR` (`0xff000000`)
     and decode `tools/a5-boot-logo.inc` into the centered 480×368 portrait box
     (`raw_x0=328, raw_y0=144, raw_w=368, raw_h=480`) before lighting the panel.
2. **Panel power & reset (`GPIO 0x3fa00000`)**:
   - Drive `LCD_RST` (pin 143, `+0x23c`) LOW (`0x00000602`) and `LCD_LDO`
     (pin 145, `+0x244`) HIGH (`0x00000603`). Wait **15 ms**.
3. **Pixel clock & power domains (`PMGR 0x3f100000`)**:
   - Write `VCLK0` (`+0x0060`) = `0xa000000f`.
   - Ungate `0x1044` (`HPERF-RT`), `0x1054` (`DISP0`), `0x105c`, `0x1060`, and
     `0x1064` by clearing `TARGET | AUTO` (`0x10f`) and setting `TARGET = 0xf`,
     polling `(val & 0xff) == 0xff`.
     *(Hardware note: `0x1044` has a sticky `AUTO` bit 8 that reads back `0x3ff`;
     poll `ACTUAL | TARGET == 0xff`, not `AUTO == 0`.)*
   - Wait **1 ms**.
4. **MIPI D-PHY (`0x3f110000`)**:
   - Write `+0x0000 = 0x88000202`. Wait **2 ms**.
5. **Samsung `MIPI-DSIM` (`0x39500000`) PLL & ULPS lane calibration**:
   - **Critical ordering**: Write `DSIM_CLKCTRL` (`+0x08`) = `0x1bf80004`
     (selects external D-PHY PLL + byte clock) and `DSIM_PLLCTRL` (`+0x4c`) =
     `0x06000000`, `DSIM_PLLTMR` (`+0x50`) = `0xffffffff`, `DSIM_MEMACCHR`
     (`+0x48`) = `0x4040`, `DSIM_MISC` (`+0x7c`) = `0x00010017` **before**
     pulsing `DSIM_SWRST` (`+0x04`: `1` → 1 ms → `0`) and polling
     `DSIM_STATUS & 0x00100000` (`PLL_STABLE`).
   - Program 1024×768 4-lane video timing:
     `MDRESOL=0x03000400`, `MVPORCH=0xd00a000a`, `MHPORCH=0x000f000e`,
     `MSYNC=0x03000001`, `SDRESOL=0x0000000a`, `TIMEOUT=0x00ffffff`,
     `INTMSK=0xb337ffff`, `CONFIG=0x0780507f`, `FIFOCTRL=0x1f`,
     `FIFOTHLD=0x1ff`.
   - **D-PHY ULPS lane calibration** (`DSIM_ESCMODE` `+0x14`, `DSIM_STATUS` `+0x00`):
     - `FORCE_STOP_STATE`: `0x00100080` → 1 ms → `0x80` → poll `(STATUS & 0x10f) == 0x10f`.
     - `ULPS ENTRY`: `0x8a` → poll `(STATUS & 0x2f0) == 0x2f0`.
     - `ULPS EXIT`: `0x8f` → poll `(STATUS & 0x2f0) == 0` → `0x8a` → 1 ms → `0x80` → poll `(STATUS & 0x10f) == 0x10f`.
6. **Pinot wake (`SLPOUT` → HS clock)**:
   - Release `LCD_RST` (pin 143) HIGH (`0x00000603`). Wait **7 ms**.
   - Send standard MIPI-DCS Short Write `0x11` (`SLPOUT`): write
     `0x05 | (0x11 << 8)` to `DSIM_PKTHDR` (`+0x34`), wait 20 us, poll
     `(FIFOCTRL & 0x00500000) == 0x00500000`.
   - Wait 12 us, enable MIPI HS clock (`DSIM_CLKCTRL = 0x1bf80004 | 0x80000000`),
     poll `DSIM_STATUS & 0x400` (`HS_CLK_RDY`). Wait **120 ms**.
7. **`ADBE`, `CLCD`, `DPL0` + 10-bit RGB Gamma LUT, and `LVDS`**:
   - Program `ADBE` (`0x3a100000`) mixer/FIFO registers and `CLCD` Layer 0
     (`0x3a104000`: `BASE=0x9f6fc000`, `STRIDE=0x1000`, `SIZE/DISP_SIZE/WIN_SIZE=0x04000300`,
     `FMT=1`, `SCALE_X/Y=0x00100000`, `CTRL=1`).
   - Program `DPL0` (`0x39200000`) timing registers and `DPL_ENABLE (+0x50) = 1`.
   - **Program the 3×256-entry 10-bit linear RGB Gamma LUT** (if `DPL_GAMMA_EN`
     is enabled without initializing these SRAMs, power-on SRAM garbage shifts
     grayscale `(0,0,0) → grey`, `(192,192,192) → dark yellow`, and
     `(255,255,255) → cyan`):
     - For each channel `ch ∈ {4 (Red), 5 (Green), 6 (Blue)}`:
       - Write `DPL_GAMMA_CTRL (+0x34) = 0x00010000 | (ch << 12)`.
       - For `i = 0..255`: let `cur = (i << 2) | (i >> 6)` and
         `nxt = (min(i + 1, 255) << 2) | (min(i + 1, 255) >> 6)`, and write
         `DPL_GAMMA_DATA (+0x38) = 0x80000000 | (cur << 10) | nxt`.
       - Write `DPL_GAMMA_CTRL (+0x34) = 0`.
     - Write `DPL_GAMMA_EN (+0x2c) = 1`.
   - Enable `LVDS/RGBOUT` (`0x39300000`: `+0x04 = 0x42`, `+0x00 = 1`).
8. **Display ON & Backlight (`DISPON` + Dialog `D1946` WLED)**:
   - Send MIPI-DCS `0x29` (`DISPON`) via `DSIM_PKTHDR`, then set
     `DSIM_MDRESOL = 0x03000400 | 0x80000000` (`MAIN_STAND_BY`). Wait **20 ms**.
   - Program Dialog `D1946` PMU (I2C0 `0x33200000`, addr `0x3c`) WLED registers:
     - `0xd0` = `(level >> 3) & 0xff` (bits 10:3)
     - `0xd1` = `level & 0x07` (bits 2:0)
     - `0xd3` = `0x14` (WLED control)
     - `0xd2` = `0x3f` (enable all 6 WLED strings; `0x00` disables backlight)
   - Default level is **`1536`** (`0x600` = `11000000000b`, 75% of 11-bit DAC
     `0..2047`), adjustable at runtime in NetBSD via:
     ```sh
     sysctl -w machdep.backlight.level=1536
     ```

---

## 4. Building & Installing

### NetBSD Kernel, Ramdisk, Bundle, and Direct XZ Artifacts

```sh
# Build APPLE_A5 kernel + FFS ramdisk (including /usr/bin/fbshot and /dev/ttyE0) + bundle
bash tools/build-a5-ramdisk.sh --dts tools/dts/apple-a5-ipad2-net.dts --bundle

# QEMU boot & watchdog gate
python3 tools/test-a5-qemu.py --bundle --payload build/a5/netbsd-a5-bundle.bin \
    --dtb-addr 0x82000000 --console --wdog-check

# Build a5-xz-stub.bin (35 KB) and netbsd-a5-bundle.bin.xz (~4.89 MiB)
python3 tools/build-a5-direct.py --bundle build/a5/netbsd-a5-bundle.bin \
    --out build/a5/netbsd-a5-direct.bin
```

### iOS 9.3.5 Home Screen App & Direct Launcher

```sh
# Build NetBSD.app (crisp 480x368 splash decoded from tools/a5-boot-logo.inc) + netbsd-bootd
python3 tools/make-ios-netbsd-app.py

# Compile ios-netbsd-direct in pure ARMv7 mode (-mno-thumb avoids Xcode ld-prime LC_MAIN Thumb-bit bug)
xcrun clang -arch armv7 -mno-thumb -isysroot build/ios/sdk/iPhoneOS9.3.sdk \
    -miphoneos-version-min=9.0 -O2 -fno-builtin -Wall -Werror \
    -framework CoreFoundation -framework IOKit \
    tools/ios-netbsd-direct.c build/ios/kloader-compat.c \
    -o build/ios/ios-netbsd-direct
```

On the iPad 2 (iOS 9.3.5), install:
- `/Applications/NetBSD.app` (signed with `ldid -S/Applications/NetBSD.app/entitlements.plist`)
- `/usr/local/bin/netbsd-bootd` and `/Library/LaunchDaemons/org.netbsd.ipad.bootd.plist`
- `/usr/local/netbsd/ios-netbsd-direct` (signed with `ldid` and an
  entitlements plist carrying `task_for_pid-allow` and `run-unsigned-code`),
  `/usr/local/netbsd/a5-xz-stub.bin`, and `/usr/local/netbsd/netbsd-a5-bundle.bin.xz`
- `/usr/bin/netbsd` pointing to `exec /usr/local/netbsd/ios-netbsd-direct /usr/local/netbsd/a5-xz-stub.bin /usr/local/netbsd/netbsd-a5-bundle.bin.xz`

---

## 5. Framebuffer Screenshots (`fbshot` + `tools/grab-a5-fb.py`)

The NetBSD ramdisk includes `/usr/bin/fbshot` (`tools/a5-fbshot.c`) and
`/dev/ttyE0` (`c 60 0`) / `/dev/ttyEcfg` (`c 60 255`). `fbshot` queries
`WSDISPLAYIO_GET_FBINFO`, `mmap()`s `/dev/ttyE0` (briefly switching to
`WSDISPLAYIO_MODE_DUMBFB` only if needed and restoring immediately), and
streams a 16-byte header (`"FBSH"`, `width`, `height`, `stride`) plus the raw
3 MiB framebuffer to stdout.

Capture a portrait 768×1024 PNG from the host over Wi-Fi or USB CDC-ECM:

```sh
# Over Wi-Fi
python3 tools/grab-a5-fb.py --host root@10.0.0.179 -o fbshot.png

# Over USB Ethernet via jump host (e.g., FreeBSD tether host f -> 10.55.0.2)
python3 tools/grab-a5-fb.py --via root@f --host root@10.55.0.2 -o fbshot.png
```
