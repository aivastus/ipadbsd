#!/usr/bin/env python3
"""Build a flat Apple A5 boot image from a NetBSD evbarm kernel ELF.

NetBSD/evbarm is not a self-relocating Linux zImage: the kernel runs from its
physical link address with the MMU off.  On this platform KERNEL_BASE_PHYS is
an offset from DRAM base (0x40) and KERNEL_BASE_VIRT is absolute (0x80000040),
so the image must be loaded at DRAM base + 0x40 and entered at its first byte.

This script emits that flat image and a JSON manifest with the addresses and
hashes a loader needs.  Inputs are only the NetBSD kernel and the board DTB;
no Apple code is involved.
"""

import argparse
import hashlib
import json
import pathlib
import struct
import sys

PT_LOAD = 1
ELFCLASS32 = 1
ELFDATA2LSB = 1

A5_DRAM_BASE = 0x80000000
A5_DTB_DEFAULT = 0x81000000


def die(message):
    sys.exit(f"make-a5-payload: {message}")


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def parse_load_segments(data):
    if data[:4] != b"\x7fELF":
        die("kernel is not an ELF file")
    if data[4] != ELFCLASS32 or data[5] != ELFDATA2LSB:
        die("kernel is not a 32-bit little-endian ELF")
    if struct.unpack_from("<H", data, 18)[0] != 40:
        die("kernel is not for EM_ARM")

    entry = struct.unpack_from("<I", data, 24)[0]
    phoff = struct.unpack_from("<I", data, 28)[0]
    phentsize = struct.unpack_from("<H", data, 42)[0]
    phnum = struct.unpack_from("<H", data, 44)[0]

    segments = []
    for index in range(phnum):
        offset = phoff + index * phentsize
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, _, _ = (
            struct.unpack_from("<8I", data, offset)
        )
        if p_type != PT_LOAD:
            continue
        if p_filesz > p_memsz:
            die(f"segment {index} has filesz > memsz")
        if p_offset + p_filesz > len(data):
            die(f"segment {index} runs past the end of the file")
        segments.append(
            {
                "offset": p_offset,
                "vaddr": p_vaddr,
                "paddr": p_paddr,
                "filesz": p_filesz,
                "memsz": p_memsz,
            }
        )

    if not segments:
        die("kernel has no PT_LOAD segments")
    return entry, segments


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", required=True, help="NetBSD kernel ELF")
    parser.add_argument("--dtb", help="device tree blob to record in the manifest")
    parser.add_argument(
        "--dram-base",
        type=lambda value: int(value, 0),
        default=A5_DRAM_BASE,
        help="DRAM base; p_paddr values are offsets from it (default 0x80000000)",
    )
    parser.add_argument(
        "--dtb-addr",
        type=lambda value: int(value, 0),
        default=A5_DTB_DEFAULT,
        help="physical address the loader places the DTB at (default 0x81000000)",
    )
    parser.add_argument("--out", required=True, help="flat image to write")
    args = parser.parse_args()

    kernel = pathlib.Path(args.kernel).read_bytes()
    entry, segments = parse_load_segments(kernel)

    # vaddr - paddr is the kernel's virtual-to-physical offset, which must be
    # the DRAM base on this platform (the kernel runs identity-mapped at boot).
    link_offsets = {s["vaddr"] - s["paddr"] for s in segments}
    if link_offsets != {args.dram_base}:
        die(
            "segments are not linked at DRAM base %#x: vaddr-paddr offsets are %s"
            % (args.dram_base, ", ".join("%#x" % o for o in sorted(link_offsets)))
        )

    first = min(s["paddr"] for s in segments)
    load_address = args.dram_base + first
    image_size = max(s["paddr"] + s["memsz"] for s in segments) - first
    image = bytearray(image_size)
    for segment in segments:
        start = segment["paddr"] - first
        end = start + segment["filesz"]
        image[start:end] = kernel[segment["offset"] : segment["offset"] + segment["filesz"]]

    entry_offset = entry - load_address
    if not 0 <= entry_offset < image_size:
        die("entry point %#x is outside the image" % entry)
    if not any(
        s["paddr"] - first <= entry_offset < s["paddr"] - first + s["filesz"]
        for s in segments
    ):
        die("entry point %#x is not inside a loaded segment" % entry)

    dtb = None
    if args.dtb:
        dtb = pathlib.Path(args.dtb).read_bytes()
        if dtb[:4] != b"\xd0\r\xfe\xed":
            die("DTB does not start with the FDT magic")
        if args.dtb_addr < load_address + image_size:
            die("DTB address overlaps the kernel image")

    out = pathlib.Path(args.out)
    out.write_bytes(image)

    manifest = {
        "kernel": {
            "source": pathlib.Path(args.kernel).name,
            "sha256": sha256(kernel),
            "dram_base": args.dram_base,
            "load_address": load_address,
            "entry": entry,
            "entry_offset": entry_offset,
            "image_bytes": image_size,
            "image_sha256": sha256(bytes(image)),
            "segments": [
                {
                    "load_address": args.dram_base + s["paddr"],
                    "file_offset": s["paddr"] - first,
                    "filesz": s["filesz"],
                    "memsz": s["memsz"],
                }
                for s in segments
            ],
        },
        "dtb": None
        if dtb is None
        else {
            "source": pathlib.Path(args.dtb).name,
            "load_address": args.dtb_addr,
            "bytes": len(dtb),
            "sha256": sha256(dtb),
        },
        "handoff": {
            "load": "copy image to load_address, then branch to load_address + entry_offset",
            "registers": {
                "r0": "0",
                "r1": "0xffffffff",
                "r2": "physical address of the DTB",
            },
            "note": "NetBSD/evbarm runs from its physical link address with the MMU off; "
            "it is not a self-relocating Linux zImage. armv6_start.S saves r2 into "
            "fdt_addr_r when FDTBASE is defined (options FDT).",
        },
    }
    out.with_suffix(out.suffix + ".json").write_text(
        json.dumps(manifest, indent=2) + "\n"
    )

    print(f"image    {out} ({image_size} bytes, sha256 {manifest['kernel']['image_sha256']})")
    print(f"load     {load_address:#x}  entry {entry:#x}  (offset {entry_offset:#x})")
    if dtb is not None:
        print(f"dtb      {args.dtb_addr:#x} ({len(dtb)} bytes)")


if __name__ == "__main__":
    main()
