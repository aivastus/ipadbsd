# AIC1 and the A5 timer

Notes from the second and third increments of the NetBSD `evbarm` port to the
Apple A5 (`S5L8940X`, iPad 2). Both increments compile; neither has been run on
the hardware.

- Target: NetBSD 10.2 (`netbsd-10`), `earmv7hf`, kernel config `APPLE_A5`
- Board: `iPad2,2` / `K94AP`, same SoC and peripherals as `K93AP`
- State: kernel builds, links and contains the drivers; no boot attempted

## Correction to the first snapshot

The first release notes stated that NetBSD's `sys/arch/arm/apple/apple_intc.c`
"targets the M1's AIC2 register layout" and that A5's AIC1 would need a new
driver. That was wrong, and the earlier claim is left in place above only
because it was published.

The existing driver **is** an AIC1 driver:

| Register | Offset | AIC1 use |
| --- | --- | --- |
| `AIC_INFO` | `0x0004` | number of IRQs, low 16 bits |
| `AIC_EVENT` | `0x2004` | event pop, type in 31:16, data in 15:0 |
| `AIC_IPI_SEND` / `ACK` | `0x2008` / `0x200c` | IPI |
| `AIC_AFFINITY(n)` | `0x3000 + 4n` | target CPU per line |
| `AIC_SW_SET` / `CLR` | `0x4000` / `0x4080` | software interrupt |
| `AIC_MASK_SET` / `CLR` | `0x4100` / `0x4180` | per-32-line masks |

Those are the M1 AIC1 offsets, and the same source builds for `aarch64`
`GENERIC64`. The only reason it was absent from 32-bit ARM is build plumbing:
`sys/arch/arm/apple/files.apple` is included from `files.generic64`, never from
the `evbarm` 32-bit configs.

## Enabling it for arm32

`APPLE_A5` now builds the driver instead of a board-local duplicate:

- `files.apple_a5_boot`: `device appleintc: pic, pic_splfuncs`,
  `attach appleintc at fdt with apple_intc`,
  `file arch/arm/apple/apple_intc.c appleintc`
- `APPLE_A5`: `appleintc* at fdt?`
- Device tree: the AIC node is matched as `"aic,1"`, which is what Apple's own
  trees use for this controller (the driver previously knew only
  `"apple,aic"`).

Three code changes were needed in the shared driver, all of them small:

1. `"aic,1"` added to `compat_data[]`.
2. `pic_do_pending_ints()` took `DAIF_I|DAIF_F`, which do not exist on arm32.
   A local `APPLE_AIC_INTR_MASK` is `DAIF_I|DAIF_F` on `aarch64` and `I32_bit`
   on arm32.
3. The local PIC's FIQ timer hooks poke the ARM generic timer
   (`gtmr_cntv_ctl_read/write`). The A5 has no ARM generic timer, and those
   hooks are only reachable from a timer FIQ, which A5 never establishes, so
   they are compiled only for `aarch64`.

With the PIC present, `pic_splfuncs` supplies `_splraise`/`_spllower`/`splx`
properly; the hand-written stubs from the first increment are gone.

### Interrupt specifier mismatch

NetBSD's AIC FDT glue decodes three cells (`type`, `number`, `flags`). Apple's
ADT for this board declares `#interrupt-cells = <1>` and puts a raw AIC line
number in the single cell. A DTB used with this driver therefore has to speak
the three-cell form; the bring-up tree sets `#interrupt-cells = <3>` and, for
example, the console as `interrupts = <0 21 4>` (IRQ type, line 21, level-high).

That is a deliberate divergence from Apple's tree, not a hardware fact. A
future driver revision that decodes one cell, or a translating shim, would let
the port consume Apple's tree unmodified.

## The timer: not the watchdog

The obvious candidate, the 24 MHz watchdog counter at `0x3f103020` with IRQ 4,
cannot provide the tick. Its counter and comparator work, and `RESET_EN`
reboots the device on schedule, but its interrupt half is not wired on this
revision of the block: every combination of `{+0x04, +0x08} x CTRL {0x1, 0x8,
0x9, 0xc}` was tried by the Linux A5 port, `IRQ_STATUS` never latched, and AIC
hardware line 4 never fired. The PMGR gate for clock id 4 reads `0x2ff` (on),
so it is not a clock-gating problem either.

The usable tick is inside the interrupt controller itself. Project Cascadia
recovered it by reading iBoot rather than XNU, because iBoot uses literal
addresses where XNU goes through IOKit and never names a register:

```text
timer_get_ticks  hi=[AIC+0x28]; lo=[AIC+0x20]; retry while hi != hi2
tick_rate        24000000
deadline_enter   [+0x2014]=~0; [+0x2010]|=1; [+0x2018]=1; [+0x2014]=deadline-now
timer ISR        [+0x2010]&=~1; [+0x2018]|=1
IRQ dispatch     EVENT 0x00070001 -> the timer
```

Linux drives the per-CPU copy of that block at `AIC+0x5010`; the `+0x2010`
alias iBoot uses reads as zeros from Linux, which is why the per-CPU window is
the one implemented here.

### Registers implemented

| Register | Offset | Meaning |
| --- | --- | --- |
| `AIC_TMR_LO` | `0x0020` | low 32 bits of the free-running 24 MHz counter |
| `AIC_TMR_HI` | `0x0028` | high 32 bits of the same counter |
| `AIC_TMR_CTL` | `0x5010` | per-CPU timer control, bit 0 enable |
| `AIC_TMR_COUNT` | `0x5014` | one-shot countdown, in 24 MHz ticks |
| `AIC_TMR_ACK` | `0x5018` | write 1 to acknowledge expiry |
| timer event | type `7` | arrives through `AIC_EVENT` as `0x00070001` |

The arm sequence is replayed exactly as iBoot does it: write `0xffffffff` to the
countdown, set the enable bit, acknowledge, then write the delta.

## Kernel integration

All of it lives in `sys/arch/arm/apple/apple_intc.c`, guarded by
`#ifndef __aarch64__` so the arm64 path (generic timer, FIQ) is untouched:

- `apple_intc_get_timecount()` exposes the counter's low 32 bits as a
  `timecounter` named `apple-aic-timer`, 24 MHz, quality 400, mask `~0u`.
  The low word wraps every ~179 seconds; the timecounter delta logic handles
  that, at the cost of relying on the mask rather than on the 64-bit read.
- The event loop recognises `AIC_EVENT_TYPE_TIMER`, disables the countdown,
  acknowledges it, calls `hardclock()`, and re-arms for the next `hz` interval.
- `apple_intc_timer_init()` registers the timecounter and arms the first shot.
- `sys/arch/arm/apple/apple_a5_intr.c` now only provides
  `cpu_initclocks()` (a call into the above) and `setstatclockrate()`.

Ordering matters and works out: NetBSD's `configure()` runs device attachment
first, then calls `cpu_initclocks()`, so the AIC softc and its mapped registers
exist by the time the timer is armed.

## Verification performed

- `./build.sh -U -u -m evbarm -a earmv7hf -j12 -O /usr/obj kernel=APPLE_A5`
  exits 0 with no errors or warnings.
- Resulting `netbsd`: 2,002,404 bytes, ELF 32-bit ARM EABI5 for NetBSD 10.2,
  SHA-256 `c87010b3353d45651c0578d269e8686215d3d1e5101cc7eb15a7b35f7fafc434`.
  It contains `": Apple AIC (%u IRQs, 1 FIQ)"`, both `aic,1` and `apple,aic`,
  `apple-aic-timer`, and `apple_a5: 24 MHz AIC timer, %d Hz tick`.
- `./build.sh -U -u -m evbarm -a aarch64 -j12 -O /usr/obj64 kernel=GENERIC64`
  exits 0, confirming the shared driver edits still compile for arm64.
- Device tree compiles with `dtc`, exit 0.
- Patch set (driver diff, new files, config and DTS): driver diff SHA-256
  `39be37c645591a9d2a132dc0619120288ebfbaa86798f25373b12154d1041cc7`,
  combined tar SHA-256
  `4ff7ec1828ace22c1f5698555e764973b868eb5ff6d082166f38d13f975b641f`.

## Open risks

- Nothing here has run on hardware. Compiling and containing the driver strings
  is not evidence that the AIC attaches, that the counter counts, or that event
  type 7 is ever delivered.
- The per-CPU timer window offset (`0x5000` for CPU0) is taken from the Linux
  port; whether the 32-bit AIC revision on this board exposes the same window
  as the M1 generation is untested here.
- The timecounter sees only the low 32 bits of a 64-bit counter.
- `cpu_initclocks()` asserts that the AIC attached; a DTB mismatch panics at
  boot rather than printing a diagnostic.
- No TODR, no SMP, no secondary CPU start, and the `kloader`/`iBEC` hand-off
  remains unexercised.

## References

- NetBSD: `sys/arch/arm/apple/apple_intc.c`, `sys/arch/arm/fdt/arm_fdt.c`
- Project Cascadia, `devices/a5/README.md` (the timer problem, negative
  results table, AIC problem) and `devices/a5/docs/k93-bringup.md`
- Project Cascadia, `devices/a5/dts/k93ap.dts` for the A5 register map
