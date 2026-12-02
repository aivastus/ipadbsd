#!/usr/bin/env python3
"""Build a self-extracting ARMv7 direct kloader image (0x9f000000 -> 0x80000000).

Compresses netbsd-a5-bundle.bin with `xz -9e --check=crc32 --arm
--lzma2=preset=9e,dict=32MiB`, links the bare-metal xz-embedded stub at
0x9f000000, appends the compressed stream, and checks that the result fits inside the
7 MiB 0x9f000000..0x9f6fc000 iBootIm carveout window below the framebuffer.
"""

import argparse
import pathlib
import struct
import subprocess
import tempfile

MAX_DIRECT_SIZE = 0x006FC000  # 0x9f000000..0x9f6fc000 (below framebuffer)
DEST_ADDR = 0x80000000


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bundle", default="build/a5/netbsd-a5-bundle.bin")
    ap.add_argument("--out", default="build/a5/netbsd-a5-direct.bin")
    ap.add_argument("--preset", default="9e", help="xz preset (default: 9e)")
    args = ap.parse_args()

    tools = pathlib.Path(__file__).resolve().parent
    bundle_path = pathlib.Path(args.bundle)
    out_path = pathlib.Path(args.out)
    raw_size = bundle_path.stat().st_size

    with tempfile.TemporaryDirectory() as td:
        td_path = pathlib.Path(td)
        xz_path = td_path / "bundle.xz"
        print(
            f"compressing {bundle_path} ({raw_size} bytes) with xz -{args.preset} --arm ..."
        )
        with bundle_path.open("rb") as fin, xz_path.open("wb") as fout:
            subprocess.run(
                [
                    "xz",
                    f"-{args.preset}",
                    "--check=crc32",
                    "--arm",
                    f"--lzma2=preset={args.preset},dict=32MiB",
                    "-c",
                ],
                stdin=fin,
                stdout=fout,
                check=True,
            )
        xz_data = xz_path.read_bytes()

        elf_path = td_path / "stub.elf"
        stub_bin = td_path / "stub.bin"
        srcs = [
            tools / "a5-xz-stub.S",
            tools / "a5-xz-main.c",
            tools / "xz-embedded" / "xz_crc32.c",
            tools / "xz-embedded" / "xz_dec_bcj.c",
            tools / "xz-embedded" / "xz_dec_lzma2.c",
            tools / "xz-embedded" / "xz_dec_stream.c",
        ]
        subprocess.run(
            [
                "arm-none-eabi-gcc",
                "-mcpu=cortex-a9",
                "-marm",
                "-mfloat-abi=soft",
                "-mno-unaligned-access",
                "-O2",
                "-ffreestanding",
                "-fno-builtin",
                "-nostdlib",
                "-Wall",
                "-Wextra",
                "-Wno-unused-parameter",
                f"-I{tools / 'xz-embedded'}",
                "-T",
                str(tools / "a5-xz.ld"),
                *[str(s) for s in srcs],
                "-lgcc",
                "-o",
                str(elf_path),
            ],
            check=True,
        )
        subprocess.run(
            ["arm-none-eabi-objcopy", "-O", "binary", str(elf_path), str(stub_bin)],
            check=True,
        )
        stub = bytearray(stub_bin.read_bytes())

    # Pad stub to 16-byte alignment to match _payload_start in a5-xz.ld
    pad = (16 - (len(stub) % 16)) % 16
    stub.extend(b"\x00" * pad)

    # Save standalone 10 KB stub and raw .xz stream for scatter-gather direct boot
    out_path.parent.mkdir(parents=True, exist_ok=True)
    stub_out = out_path.parent / "a5-xz-stub.bin"
    xz_out = out_path.parent / "netbsd-a5-bundle.bin.xz"
    stub_sg = bytearray(stub)
    # a5_xz_hdr sits at +0x20 (after 8-entry ARM exception vector table)
    struct.pack_into(
        "<IIIIII", stub_sg, 0x20, len(xz_data), raw_size, DEST_ADDR, len(stub), 0, 0
    )
    stub_out.write_bytes(bytes(stub_sg))
    xz_out.write_bytes(xz_data)

    # Patch a5_xz_hdr at +0x20 for QEMU inline verification image
    total_size = len(stub) + len(xz_data)
    struct.pack_into(
        "<IIIIII", stub, 0x20, len(xz_data), raw_size, DEST_ADDR, total_size, 0, 0
    )

    final = bytes(stub) + xz_data
    out_path.write_bytes(final)

    print(f"stub     {len(stub)} bytes at 0x9f000000")
    print(
        f"xz       {len(xz_data)} bytes ({len(xz_data) / 1048576:.2f} MiB, ratio {100.0 * len(xz_data) / raw_size:.1f}%)"
    )
    print(f"direct   {out_path} ({len(final)} bytes, {len(final) / 1048576:.2f} MiB)")
    if len(final) > MAX_DIRECT_SIZE:
        raise SystemExit(
            f"ERROR: direct image {len(final)} exceeds 0x9f000000..0x9f6fc000 limit ({MAX_DIRECT_SIZE})"
        )
    print(f"headroom {MAX_DIRECT_SIZE - len(final)} bytes below 0x9f6fc000")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
