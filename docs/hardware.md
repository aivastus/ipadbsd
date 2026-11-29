# Target Hardware & Bootchain

## Device Identification

| Property | Value |
| --- | --- |
| Model Identifier | `iPad2,2` |
| Board Configuration | `K94AP` |
| Regulatory Model | `A1396` (EMC 2416) |
| Installed OS | iOS 9.3.5 (`13G36`) *(final official for cellular A5 is 9.3.6 for GPS rollover)* |
| SoC | Apple A5 (`S5L8940X`, 45 nm, CPID `0x8940`) |
| CPU | Dual-core 32-bit ARM Cortex-A9 @ 1.0 GHz (ARMv7-A, 1 MB PL310 L2 cache) |
| GPU | Imagination PowerVR SGX543MP2 |
| RAM | 512 MB DDR2 |
| Storage | Internal NAND *(iPad 2 units shipped with either raw NAND under VSVFL/YAFTL or PPN flash — verify on-device)* |
| Display | 9.7" IPS, 1024×768 (landscape scanout, stride 4096 bytes @ 32 bpp) |
| External Port | Apple 30-pin dock connector (USB 2.0 OTG + UART pins) + 3.5 mm TRRS jack |
| USB Vendor / Product ID | `0x05ac:0x12a2` |
| Bootloader Version | `iBoot-2817.60.2` (`BoardId: 6`, `CPUArchitecture: armv7f`) |

Unique device identifiers, serial numbers, MAC addresses and network addresses are
deliberately not recorded in this document.

## Device Notes

- The unit is an `iPad2,2` / `K94AP` with 16 GB of internal storage. iOS 9.3.5 is
  installed and activated.
- Cellular hardware is 2G (GSM/EDGE) + 3G (UMTS/HSPA) only; there is no LTE.
  Many European 3G networks have already been shut down, leaving only 2G where
  still active.
- Under Linux, the `XMM6180` SPI2 driver and `n_gsm` mux respond to AT commands
  on `/dev/gsmttyN`, but mobile data is not yet functional. Use Wi-Fi
  (`BCM4329`) or USB CDC-ECM Ethernet for networking.

## Peripheral Map (`S5L8940X` / `K93AP` & `K94AP`)

Hardware blocks shared between `K93AP` (`iPad2,1`) and `K94AP` (`iPad2,2`) as
documented by Project Cascadia's ADT extraction:

- **Core SoC:** Apple Interrupt Controller v1 (`AIC1`) with 24 MHz timer, PMGR
  clocks (one gate register per peripheral; the SDIO-WIFI gate is `0x3f1010b8`,
  bits 3:0 requested mode, 7:4 actual mode, `0xf` both = running), watchdog
  counter (`0x3f103020`, 24 MHz), PL310 L2 + CIF, Synopsys DWC2 USB OTG, H2FMI
  NAND controller, H4 camera ISP.
- **PMU:** Dialog `D1946` on I2C0 (`0x3c`) — handles WLED backlight, power
  rails, battery charging control, GPIO expander, and battery-backed RTC seconds
  counter (`0x5d..0x60`). The USB input current limit is register `0x3d`
  (`code = (8 * mA - 600) / 100`, 12.5 mA a step; iBEC leaves it at `0x02`,
  about 100 mA, and the platform glue raises it to `0x22`, 500 mA).
- **Battery Fuel Gauge:** TI `bq27540` over HDQ.
- **Wi-Fi:** Broadcom `BCM4329` on SDIO (`arm-io/sdio`, `0x30000000`, IRQ 39;
  Apple module CIS reports `P=K94`).
- **Bluetooth:** Broadcom `BCM4329C0` (classic BT, no BLE) on UART3
  (`0x32800000`, IRQ 24).
- **Touch Digitizer:** Apple Zephyr2 `Z2F13,2` on SPI1.
- **Audio Codec:** Cirrus Logic `CS42L63` at I2C0 (`0x4a`) on I2S0 + CDMA
  (internal speaker, auto-switching headphone jack, internal mic + CTIA/OMTP
  headset mic).
- **Cameras:** Rear sensor `0x9726` (720p) and front sensor `0x7739` (VGA)
  behind the A5 H4 ISP + IOMMU.
- **Sensors:** `LIS331DLH` accelerometer (I2C2 `0x19`), `L3G4200D` gyro
  (`ap3gdl`, I2C2 `0x68`), `AK8975` compass (I2C1 `0x0e`), `TSL2581` ambient
  light sensor (I2C2 `0x39`).
- **Buttons:** Home (GPIO 0), Hold/Power (GPIO 1), Volume Up/Down (GPIO 57/59),
  Side/Mute switch (GPIO 50), Smart Cover sensor (PMU GPIO 14).

### `K94AP` (`iPad2,2` GSM) Additions vs `K93AP` (`iPad2,1` Wi-Fi)

- **Cellular Baseband:** Infineon `XMM6180` connected over **SPI2** (IFX v2
  framing, `MRDY` GPIO 169, `SRDY` GPIO 12, `bb_rst` GPIO 49, 3GPP TS 27.010
  mux).
- **GPS:** Broadcom `BCM4750` on **UART4**, switched on through the cellular
  baseband.

## iOS 9.3.5 (`13G36`) Jailbreak, Downgrade & Bootchain Options

Apple's SecureROM on A5 is read-only and cannot be overwritten, so custom OS
kernels are chainloaded rather than permanently flashed over the BootROM.

### Path A: Software Jailbreak → `kloader` / `kDFU` (Recommended — No Extra Hardware)

1. **Jailbreak iOS 9.3.5 (`13G36`):**
   - **EverPwnage** (uses `oob_entry`, supports 32-bit iOS 7.0–9.3.6) plus the
     **`iocaste` untether** package for a fully untethered jailbreak.
   - Alternative: **Phoenix** (semi-untethered 32-bit 9.3.5/9.3.6 jailbreak;
     can also install `iocaste` afterward).
   - Initial IPA sideloading is easiest from macOS/Linux/Windows (Sideloadly,
     PlumeImpactor, AltServer, or Legacy iOS Kit).
2. **Chainload unsigned bootloaders (`kloader`):**
   - Once jailbroken with SSH, `kloader` (winocm) loads a signature-patched
     32-bit `iBSS` (for tethered `kDFU` over USB) or patched `iBEC` (for
     standalone boot from iOS's System partition) directly from running iOS.
   - Note: `kloader` triggers execution through iOS sleep/wake
     (`IOPMSleepSystem`), so on standalone boot the screen goes dark and wakes
     into `iBEC` on a Home button press or scheduled/natural wake.
3. **Optional Untethered Downgrade (`iPad2,2` supports both):**
   - Using **Legacy iOS Kit** via `kDFU` (no SHSH blobs required), `iPad2,2` can
     be downgraded untethered to **iOS 8.4.1** (signed OTA) or **iOS 6.1.3**
     (note: only `iPad2,4` cannot run iOS 6).
   - Staying on **iOS 9.3.5** is also proven to work for booting Linux on
     `iPad2,2` (see [`linux-cascadia.md`](linux-cascadia.md)).

### Path B: Hardware BootROM Exploit (`checkm8-a5`) — Recovery Fallback

- The A5 BootROM is permanently vulnerable to **`checkm8`**, which allows
  entering pwned DFU even without a working iOS jailbreak.
- **Hardware requirement on A5:** Software-only USB hosts cannot trigger
  `checkm8-a5` reliably; it requires a microcontroller such as a **Raspberry Pi
  Pico (RP2040)** flashed with the `8940` UF2 image from Legacy iOS Kit, or an
  Arduino + USB Host Shield.
- Only needed if iOS is unjailbreakable or stuck in recovery/bootloop during
  low-level experimentation.
