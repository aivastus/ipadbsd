# A5 port provenance

The NetBSD A5 port in this repository is the tree from the `d13` build host,
recorded against upstream NetBSD `src`:

```
b48e4fe986a501472d677fd79c0feaf04f1c7f19   2026-11-27  "Tickets #1424 and #1425"
```

It is kept as a patch set plus files, not as a fork. `tools/` holds the whole
change:

| Here | Lands in the NetBSD tree |
|---|---|
| `tools/apple_a5_*.c`, `apple_a5_mpstart.S`, `apple_a5_pmu.h`, `apple_clcd.c`, `apple_intc.c` | `sys/arch/arm/apple/` |
| `tools/conf/{APPLE_A5,files.apple_a5_boot,std.apple_a5}` | `sys/arch/evbarm/conf/` |
| `tools/dts/apple-a5-ipad2-net.dts` | `sys/arch/evbarm/dts/` |
| `tools/patch-apple-a5-net.py` | 12 upstream files: `sdhcvar.h`, `sdhc.c`, `sdmmc_cis.c`, `sdmmc_io.c`, `if_bwfm_sdio.c`, `bwfm.c`, `bwfmreg.h`, `simplefb.c`, `arm_simplefb.c`, `genfb.c`, `rasops.c`, `exynos_uart.c` |
| `tools/a5-ramdisk-tools.{mk,list}` | `ramdisk-tools/Makefile` and `ramdisk-tools/list` |

`tools/build-a5-ramdisk.sh` performs those copies and runs the patcher, then
builds `kernel=APPLE_A5` on `d13`.

## Recorded state

`tools/netbsd-a5-port.manifest` pins the upstream commit and the SHA-256 of all
29 files as they exist *after* the patcher runs — 17 shipped files and 12
patched upstream files. `tools/verify-a5-port.py` compares a tree (or this
repository) against it:

```sh
tools/verify-a5-port.py --repo                      # the tools/ copies here
tools/verify-a5-port.py --src /usr/src/netbsd       # the build host
tools/verify-a5-port.py --write --src /usr/src/netbsd   # after an intended change
```

`--src` also fails when the tree is at another commit and when
`sys/arch/arm/apple/` contains an `apple_a5_*`/`apple_clcd` file the manifest
does not know about, so unrecorded work is reported rather than lost.

## What was verified, and how

On 2026-12-02 the patcher in this repository was applied to a pristine
`git archive` of `b48e4fe98` and the result compared with the `d13` working
tree: all 12 patched files matched byte for byte, and the 17 shipped files were
identical to their copies in `tools/`. The manifest hashes above are the
verified values.

This is the tree that built kernel `#51` (2026-12-02 07:24 UTC), the one the
iPad 2 was running with `appleclcd0` already scanning out `0x9f6fc000`.

## Not recorded

- Build output: `sys/arch/evbarm/compile/APPLE_A5/`, `ramdisk-tools/*.cro`,
  `ramdisk-tools/*.o`, `ramdisk-tools/ramdisk-tools{,.c,.mk}`, `.depend` and
  per-program directories. `build.sh`, `nbmake` and `crunchgen` regenerate
  them.
- `tools/dts/apple-s5l8940x-ipad2.dts` is `d13`'s original milestone-1
  `K93AP` tree (CPUs, memory, console UART, AIC1, watchdog). It is kept for
  history only; `tools/dts/apple-a5-ipad2-net.dts` is the live one.
- The iOS-side boot chain (`ios-netbsd-direct`, the `a5-xz` stub) and the
  host tooling are ordinary repository files, not part of this snapshot.
