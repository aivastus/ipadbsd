#!/usr/bin/env python3
"""Assemble a bootable A5 bundle: loader, NetBSD payload and DTB.

The bundle is what iBEC loads at 0x80000000:

    offset 0x0000  0x80000000  loader (must be <= 0x8000 bytes)
    offset 0x8000  0x80008000  composite payload (trampoline + kernel + initrd)
    offset ...     0x81000000  DTB, padded to a fixed address the loader bakes in

The loader sets r2 to the DTB and enters the payload at 0x80008000; the
trampoline relocates the kernel to 0x80000040.  Everything after the load is
the same contract tools/test-a5-qemu.py exercises.

The builder refuses layouts that would overlap, a loader that does not fit,
and a DTB without the FDT magic.
"""

import argparse
import hashlib
import json
import pathlib
import struct
import subprocess
import sys
import tempfile

LOAD_ADDR = 0x80000000
PAYLOAD_OFF = 0x8000
DTB_ADDR = 0x82000000
FDT_MAGIC = b"\xd0\x0d\xfe\xed"


def die(message):
    print(f"build-a5-bundle: {message}", file=sys.stderr)
    sys.exit(1)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def check_no_relocations(obj):
    """A flat section cannot carry relocations; an unresolved bl would be 0."""
    data = obj.read_bytes()
    if data[:4] != b"\x7fELF" or data[4] != 1:
        die("loader object is not a 32-bit ELF file")
    shoff = struct.unpack_from("<I", data, 0x20)[0]
    shentsize = struct.unpack_from("<H", data, 0x2E)[0]
    shnum = struct.unpack_from("<H", data, 0x30)[0]
    shstrndx = struct.unpack_from("<H", data, 0x32)[0]

    def header(index):
        base = shoff + index * shentsize
        return {
            "name": struct.unpack_from("<I", data, base)[0],
            "type": struct.unpack_from("<I", data, base + 4)[0],
            "offset": struct.unpack_from("<I", data, base + 16)[0],
            "size": struct.unpack_from("<I", data, base + 20)[0],
        }

    strings = header(shstrndx)
    names = data[strings["offset"] : strings["offset"] + strings["size"]]

    def section_name(offset):
        end = names.find(b"\0", offset)
        return names[offset:end].decode()

    for index in range(shnum):
        entry = header(index)
        if not entry["size"]:
            continue
        name = section_name(entry["name"])
        if name.startswith((".rel", ".rela")) and "text.start" in name:
            die(f"loader has relocations in {name}; use adr/branch, not bl")


def assemble_loader(source, workdir, dtb_addr, wdt_seconds, uart_base):
    """Compile the loader and extract its .text.start section."""
    obj = workdir / "loader.o"
    binary = workdir / "loader.bin"
    elf_section = pathlib.Path(__file__).with_name("elf-section.py")
    subprocess.run(
        [
            "clang",
            "--target=armv7-none-eabi",
            "-march=armv7-a",
            "-mfloat-abi=soft",
            f"-DLOADER_WDT_SECONDS={wdt_seconds}",
            f"-DLOADER_DTB={dtb_addr:#x}",
            f"-DUART_BASE={uart_base:#x}",
            "-c",
            str(source),
            "-o",
            str(obj),
        ],
        check=True,
    )
    check_no_relocations(obj)
    subprocess.run(
        [sys.executable, str(elf_section), ".text.start", str(obj), str(binary)],
        check=True,
    )
    return binary.read_bytes()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--payload", required=True, help="composite payload from make-a5-payload.py"
    )
    parser.add_argument("--dtb", required=True, help="board DTB")
    parser.add_argument("--out", required=True, help="bundle to write")
    parser.add_argument(
        "--loader",
        default=None,
        help="prebuilt loader (default: assemble a5-boot-loader.S)",
    )
    parser.add_argument(
        "--dtb-addr",
        type=lambda s: int(s, 0),
        default=DTB_ADDR,
        help="address of the DTB inside the bundle",
    )
    parser.add_argument(
        "--wdt-seconds", type=int, default=120, help="watchdog timeout the loader arms"
    )
    parser.add_argument(
        "--uart-base",
        type=lambda s: int(s, 0),
        default=0x32500000,
        help="UART the loader prints its banner on",
    )
    args = parser.parse_args()

    payload = pathlib.Path(args.payload).read_bytes()
    dtb = pathlib.Path(args.dtb).read_bytes()
    # The composite payload starts with the trampoline's code, so the
    # parameter block is the reliable marker.
    if payload[0xFE0:0xFE4] != b"A5TR":
        die("payload has no A5TR parameter block; wrong file?")
    if dtb[:4] != FDT_MAGIC:
        die("DTB does not start with the FDT magic")
    if args.dtb_addr <= LOAD_ADDR + PAYLOAD_OFF:
        die("DTB address is below the payload")
    if args.dtb_addr % 0x1000:
        die("DTB address must be page aligned")

    with tempfile.TemporaryDirectory(prefix="a5-bundle-") as tmp:
        workdir = pathlib.Path(tmp)
        if args.loader:
            loader = pathlib.Path(args.loader).read_bytes()
        else:
            loader = assemble_loader(
                pathlib.Path(__file__).with_name("a5-boot-loader.S"),
                workdir,
                args.dtb_addr,
                args.wdt_seconds,
                args.uart_base,
            )

    if len(loader) > PAYLOAD_OFF:
        die(f"loader is {len(loader)} bytes, does not fit in {PAYLOAD_OFF:#x}")

    payload_end = LOAD_ADDR + PAYLOAD_OFF + len(payload)
    if payload_end > args.dtb_addr:
        die(f"payload ends at {payload_end:#x}, past the DTB at {args.dtb_addr:#x}")

    bundle = bytearray(args.dtb_addr - LOAD_ADDR)
    bundle[: len(loader)] = loader
    bundle[PAYLOAD_OFF : PAYLOAD_OFF + len(payload)] = payload
    bundle += dtb
    pad = (-len(bundle)) & 0xFFF
    if pad:
        bundle += b"\x00" * pad

    pathlib.Path(args.out).write_bytes(bundle)
    manifest = {
        "load_addr": LOAD_ADDR,
        "loader": {
            "offset": 0,
            "addr": LOAD_ADDR,
            "size": len(loader),
            "sha256": sha256(loader),
            "watchdog_seconds": args.wdt_seconds,
        },
        "payload": {
            "offset": PAYLOAD_OFF,
            "addr": LOAD_ADDR + PAYLOAD_OFF,
            "size": len(payload),
            "sha256": sha256(payload),
        },
        "dtb": {
            "offset": args.dtb_addr - LOAD_ADDR,
            "addr": args.dtb_addr,
            "size": len(dtb),
            "sha256": sha256(dtb),
        },
        "bundle": {
            "size": len(bundle),
            "sha256": sha256(bytes(bundle)),
        },
        "entry": {
            "pc": LOAD_ADDR,
            "r0": 0,
            "r1": 0xFFFFFFFF,
            "r2": args.dtb_addr,
        },
    }
    pathlib.Path(args.out + ".json").write_text(json.dumps(manifest, indent=2) + "\n")

    print(f"bundle  {len(bundle)} bytes at {LOAD_ADDR:#x}")
    print(
        f"loader  {len(loader)} bytes at {LOAD_ADDR:#x} (watchdog {args.wdt_seconds} s)"
    )
    print(f"payload {len(payload)} bytes at {LOAD_ADDR + PAYLOAD_OFF:#x}")
    print(f"dtb     {len(dtb)} bytes at {args.dtb_addr:#x}")
    print(f"sha256  {manifest['bundle']['sha256']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
