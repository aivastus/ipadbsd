# iBEC and the A5 loader hand-off

What the patched iBEC and Cascadia's bundle loader actually do with the
payload, read from the instructions rather than from the README. Target:
iPad 2 (`iPad2,2`/K94AP), A5 `S5L8940X`, NetBSD `evbarm`/`earmv7hf`.

This is disassembly of the K93 build of iOS 8.4.1 iBEC (iBoot-2261.30.37),
the image Cascadia's A5 chain uses on the iPad 2. The offsets are specific to
that iBEC build; a K94 IPSW iBEC would have to be checked again.

## Image and patch points

- Stock iBEC payload: 290,816 bytes of mixed ARM/Thumb code. It is linked at
  `0x9ff00000`; the reset vector at offset 0 is `b 0x9ff00040`, and the
  handler literals are `0x9ff21114`, `0x9ff2114c`, `0x9ff21184`, ... so the
  image runs near the top of the A5's 512 MiB of DRAM.
- The kDFU file `iBEC.patched.autogo.plain.dfu` is an IMG3 container: 291,036
  bytes, with the 290,816-byte code at file offset `0x40`. Its payload hash is
  the one in `bootchain-v2/manifest.json`.
- Cascadia's K93 autogo patch (`tools/k93-build-bootchain.py`) writes two
  places, and iBoot32Patcher changes two signature-check sites:

  | File offset | Content |
  | --- | --- |
  | `0x19ede`, `0x1aa02` | iBoot32Patcher signature-check patches |
  | `0x2366c` | `b.w 0x9ff45c80` (replaces `ldr r0,[pc,#0x68]; movs r1,#1`) |
  | `0x45c80` | Thumb trampoline, inside the text alignment padding |

  The patch changes 52 bytes in total. The trampoline location is checked
  against the stock startup relocation and BSS-clear ranges, so it survives
  iBEC's own startup.

## What the iBEC hook does

The hook sits in the ep4 USB completion tail. Stock code at `0x9ff2366c`:

```text
9ff2366c  ldr   r0, [pc, #0x68]
9ff2366e  movs  r1, #1
9ff23670  strb  r1, [r0]        @ set the done flag
9ff23672  add.w r0, r5, #8
9ff23676  pop.w {r4, r5, r7, lr}
9ff2367a  b.w   0x9ff200e0      @ resume the stock USB path
```

Patched hook and trampoline:

```text
9ff2366c  b.w   0x9ff45c80

9ff45c80  ldr   r1, [r4, #0x10]  @ bytes in this transfer
9ff45c82  cmp.w r1, #0x8000
9ff45c86  bhs   0x9ff45c92       @ mid-chunk: take the stock path
9ff45c88  ldr   r6, [r5, #4]      @ transfer buffer address
9ff45c8a  bl    0x9ff20f84       @ cache maintenance
9ff45c8e  mov   r1, r6
9ff45c90  blx   r1               @ run the payload
9ff45c92  movw  r0, #0xb2b0
9ff45c96  movt  r0, #0x9ff4
9ff45c9a  movs  r1, #1
9ff45c9c  strb  r1, [r0]         @ done flag
9ff45c9e  add.w r0, r5, #8
9ff45ca2  pop.w {r4, r5, r7, lr}
9ff45ca6  b.w   0x9ff200e0       @ only if the payload returns
```

So iBEC hands control to the **upload buffer** with `blx`, from the USB
completion callback, after cleaning the caches, with the MMU and caches still
on. It sets none of the ARM Linux registers: `r0`-`r3` at that point are USB
callback leftovers, and no DTB pointer is passed. Completions that are still
full-size (`>= 0x8000` bytes) fall through, so only the short final packet
triggers the jump.

The transfer buffer is where the host put the bundle. For the kDFU path that
is `0x80000000`, the base of Cascadia's staging bundle; the first word of the
bundle is the first instruction of its loader.

## What the bundle loader does

Cascadia's bundle starts with `_start` from `pongo/linux_boot_start.S`, linked
at `0x80000000`:

- parks the secondary core by reading `MPIDR` (the loader was observed to run
  twice over itself otherwise),
- disables the watchdog at `0x3f103020`, and arms it when the build asks for a
  timeout,
- sets `sp = 0x80007000`, calls `main()`, which draws to the framebuffer and
  returns the DTB physical address,
- `v7_flush_dcache_all`, `l2x0_flush_all`,
- clears SCTLR bits M, C, I and Z, invalidates the I-cache and BTB,
- sets `r0 = 0`, `r1 = ~0`, `r2 = DTB`, and branches to `0x80008000`.

By the time the NetBSD trampoline at `0x80008000` runs, the CPU is therefore
in the register convention the trampoline assumes, with the MMU, D-cache and
I-cache off. The DTB address is whatever `main()` returns; in the K93 build it
is `0x80008000` plus the offset of the DTB appended to the zImage, **not**
`0x81000000`. The trampoline preserves `r2`, so the NetBSD bundle has to put
its DTB where the loader's `DTB_PHYS` says. The `0x81000000` in the payload
manifest is a convention chosen by `tools/make-a5-payload.py`, not something
the loader passes.

## Consequences for a NetBSD bundle

- iBEC loads the bundle at `0x80000000`; the loader is linked there and must
  be the first thing in the bundle.
- The NetBSD payload can occupy the zImage slot at `0x80008000`. The
  trampoline relocates it to `0x80000040` and preserves `r2`.
- `tools/k93-build-bundle.py` is zImage-specific: it requires the ARM zImage
  magic at offset `0x24`, appends the DTB to the kernel and derives
  `DTB_PHYS` from the last FDT magic. A NetBSD bundle needs a variant that
  compiles `linux-boot` with `DTB_PHYS`/`DTB_SIZE` for the chosen DTB address
  and concatenates loader + pad to `0x8000` + payload + DTB, skipping the
  zImage checks.
- The loader reads an overlay header at `BUNDLE_BASE + 0x7f00`; it must not
  contain `OVL1`, and it does not collide with the trampoline's parameter
  block at `0x80008fe0`.
- The NetBSD loader paints only the lower 384 rows of the K93 framebuffer at
  `0x9f6fc000` and leaves the top alone, because the console writes its first
  lines there and the emulator's framebuffer check samples that area.  A wrong
  framebuffer address on another board would send the fill into DRAM, making
  the checkpoint invisible rather than fatal.
- That region is 4 MiB (`0x9f6fc000`-`0x9fafbfff`), 1024x768 at 32 bpp with a
  4096-byte stride and `a8r8g8b8` pixels; Linux reserves it `nomap` and
  non-reusable. It lies just above the RAM the memory node declares
  (`0x80000000 + 0x1f6fc000`), so NetBSD's `simple-framebuffer` node needs no
  reserved-memory carveout. Because the loader already drew there, a NetBSD
  `genfb` console can reuse the panel without touching the display
  controller -- provided the loader does not blank it and the backlight stays
  on. On a board whose framebuffer is elsewhere, the node's `reg` is wrong and
  the console writes go to unused memory instead of the panel.

## The probe

`tools/a5-loader-probe.S` reports the hand-off on hardware. It prints the
entry address, `r0`-`r3`, CPSR, SCTLR, TTBR0, TTBCR, MIDR and MPIDR, plus the
first word at `r2` when `r2` is an aligned DRAM address (an FDT magic means the
loader passed a real DTB). It polls the A5 UART at `0x32500000` without
reconfiguring it, so it is safe inside iBEC's USB callback.

Two placements answer different questions:

- **At `0x80000000`, in place of the bundle** -- observes what iBEC itself
  leaves: MMU/caches, CPSR, leftover registers. This is the state the bundle
  loader has to cope with.
- **At `0x80008000`, in the zImage slot** -- observes what Cascadia's loader
  leaves the kernel: SCTLR M/C/I clear, `r0 = 0`, `r1 = ~0`, `r2` = DTB, and
  the FDT magic at `r2`.

Build the hardware image:

```sh
clang --target=armv7-none-eabi -march=armv7-a -mfloat-abi=soft \
  -c tools/a5-loader-probe.S -o a5-loader-probe.o
python3 tools/elf-section.py .text.start a5-loader-probe.o a5-loader-probe.bin
```

The default build polls the real UART and arms the watchdog for a 30-second
reset, so a bad experiment returns to iOS. The emulator build
(`tools/test-a5-probe.py`) redirects the UART and a RAM log to `0x7f000000` and
`0x7f001000`, and disables the watchdog.

In the emulator, with the harness standing in for the loader (MMU, D-cache and
I-cache on, `r0 = 0`, `r1 = ~0`, `r2 = 0x81000000`, `r3 = 0x80000000`), the
probe reports:

```text
A5PROBE @80000000
 r0=00000000 r1=ffffffff
 r2=81000000 r3=80000000
cpsr=000001d3 sctlr=00c5107d
ttbr0=70100000 ttbcr=00000000
midr=410fc075 mpidr=80000000
dtb=edfe0dd0
```

`dtb=edfe0dd0` is the FDT magic `0xd00dfeed` read as a little-endian word.
`cpsr=...1d3` is SVC with IRQ, FIQ and abort masked; `sctlr=...107d` has MMU,
D-cache and I-cache set by the harness.

## Still unverified

- Whether iBEC really leaves the MMU and caches on for the bundle hand-off, and
  which registers survive. The probe answers this on the iPad.
- That the upload really lands at `0x80000000` for the kDFU path.
- The K94AP framebuffer address, and whether a K94 iBEC build has the same
  hook and trampoline offsets.
- The whole bundle-loader step, on hardware. The emulator harness reproduces
  its register and cache state, not its flash access or watchdog behaviour.
