#!/usr/bin/env python3
"""Build an Apple A5 boot payload from a NetBSD evbarm kernel ELF.

Two layouts are supported:

  * plain:  the flat kernel image, to be loaded at its physical link address
    (0x80000040) and entered at offset 0.
  * trampoline: a stub placed at 0x80008000 for the existing loader, with the
    kernel staged at 0x80009000 and a parameter block at 0x80008fe0.  The
    stub relocates the kernel to 0x80000040 and enters it.

Inputs are the NetBSD kernel, the board DTB and (optionally) the assembled
trampoline; no Apple code is involved.
"""

import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

PT_LOAD = 1
A5_DRAM_BASE = 0x80000000
A5_DTB_DEFAULT = 0x82000000
A5_INITRD_DEFAULT = 0x80500000
TRAMP_LOAD = 0x80008000
TRAMP_SCRATCH = 0x80400000
TRAMP_PARAMS = 0x80008FE0
KERNEL_OFFSET = 0x1000
PARAM_OFFSET = 0xFE0
PARAM_MAGIC = 0x52543541  # "A5TR"


def die(message):
    sys.exit(f"make-a5-payload: {message}")


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def parse_kernel(data):
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        die("kernel is not a 32-bit little-endian ELF")
    if struct.unpack_from("<H", data, 18)[0] != 40:
        die("kernel is not for EM_ARM")
    entry = struct.unpack_from("<I", data, 24)[0]
    phoff = struct.unpack_from("<I", data, 28)[0]
    phentsize = struct.unpack_from("<H", data, 42)[0]
    phnum = struct.unpack_from("<H", data, 44)[0]
    segments = []
    for index in range(phnum):
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, _, _ = (
            struct.unpack_from("<8I", data, phoff + index * phentsize)
        )
        if p_type != PT_LOAD:
            continue
        if p_filesz > p_memsz or p_offset + p_filesz > len(data):
            die(f"segment {index} is inconsistent")
        segments.append((p_offset, p_vaddr, p_paddr, p_filesz, p_memsz))
    if not segments:
        die("kernel has no PT_LOAD segments")
    return entry, segments


def dts_string(text):
    return text.replace("\\", "\\\\").replace('"', '\\"')


def patch_initrd_dtb(src, dst, start, end, bootargs=None):
    """Add the initrd range to /chosen, compiling through dtc.

    The flat image has no room for new properties, so decompile to DTS,
    insert the two 32-bit properties into /chosen and compile back.
    """
    dtc = shutil.which("dtc")
    if dtc is None:
        die("dtc is required for --dtb-out; install device-tree-compiler")
    with tempfile.TemporaryDirectory() as tmp:
        dts = pathlib.Path(tmp) / "payload.dts"
        subprocess.run(
            [dtc, "-q", "-I", "dtb", "-O", "dts", "-o", str(dts), str(src)],
            check=True,
        )
        text = dts.read_text()
        match = re.search(r"\n([ \t]*)chosen\s*\{", text)
        if match is None:
            die("DTB has no /chosen node")
        depth = 0
        close = -1
        for index in range(match.end() - 1, len(text)):
            if text[index] == "{":
                depth += 1
            elif text[index] == "}":
                depth -= 1
                if depth == 0:
                    close = index
                    break
        if close < 0:
            die("unterminated /chosen node")
        indent = match.group(1) + "\t"
        boottime = int(time.time())
        seed = os.urandom(32)
        seed_text = " ".join(f"{byte:02x}" for byte in seed)
        props = (
            f"\n{indent}linux,initrd-start = <0x{start:x}>;"
            f"\n{indent}linux,initrd-end = <0x{end:x}>;"
            f"\n{indent}netbsd,boottime = <0x{boottime >> 32:x} 0x{boottime & 0xFFFFFFFF:x}>;"
            f"\n{indent}rng-seed = [{seed_text}];"
        )
        if bootargs:
            props += f'\n{indent}bootargs = "{dts_string(bootargs)}";'
        # Properties must precede subnodes in a DTS node, and /chosen
        # now has the simple-framebuffer child, so insert right after
        # the opening brace instead of before the closing one.
        cut = match.end()
        dts.write_text(text[:cut] + props + text[cut:])
        subprocess.run(
            [dtc, "-q", "-I", "dts", "-O", "dtb", "-o", str(dst), str(dts)],
            check=True,
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", required=True)
    parser.add_argument("--dtb")
    parser.add_argument("--initrd", help="FFS image to embed as the memory-disk root")
    parser.add_argument(
        "--initrd-addr",
        type=lambda v: int(v, 0),
        default=A5_INITRD_DEFAULT,
        help="load address for --initrd (default 0x80500000)",
    )
    parser.add_argument(
        "--dtb-out", help="write a copy of --dtb with /chosen initrd properties"
    )
    parser.add_argument("--bootargs", help="bootargs for the --dtb-out /chosen node")
    parser.add_argument("--trampoline", help="assembled stub for the 0x80008000 loader")
    parser.add_argument("--dram-base", type=lambda v: int(v, 0), default=A5_DRAM_BASE)
    parser.add_argument("--dtb-addr", type=lambda v: int(v, 0), default=A5_DTB_DEFAULT)
    parser.add_argument("--out", required=True)
    args = parser.parse_args()

    kernel = pathlib.Path(args.kernel).read_bytes()
    entry, segments = parse_kernel(kernel)

    offsets = {vaddr - paddr for _, vaddr, paddr, _, _ in segments}
    if offsets != {args.dram_base}:
        die("segments are not linked at DRAM base %#x" % args.dram_base)

    first = min(paddr for _, _, paddr, _, _ in segments)
    load_address = args.dram_base + first
    image_size = max(paddr + memsz for _, _, paddr, _, memsz in segments) - first
    image = bytearray(image_size)
    for off, _, paddr, filesz, _ in segments:
        start = paddr - first
        image[start : start + filesz] = kernel[off : off + filesz]

    entry_offset = entry - load_address
    if not 0 <= entry_offset < image_size:
        die("entry %#x is outside the image" % entry)

    if args.trampoline:
        tramp = pathlib.Path(args.trampoline).read_bytes()
        if len(tramp) > PARAM_OFFSET:
            die("trampoline is larger than the %#x-byte header" % PARAM_OFFSET)
        if load_address + image_size > TRAMP_SCRATCH:
            die(
                f"relocated kernel ({load_address:#x}-{load_address + image_size:#x}) "
                f"overlaps trampoline scratch at {TRAMP_SCRATCH:#x}"
            )
        if TRAMP_LOAD + KERNEL_OFFSET + image_size > TRAMP_SCRATCH:
            die(
                f"staged kernel ({TRAMP_LOAD + KERNEL_OFFSET:#x}-"
                f"{TRAMP_LOAD + KERNEL_OFFSET + image_size:#x}) "
                f"overlaps trampoline scratch at {TRAMP_SCRATCH:#x}"
            )
        payload = bytearray(KERNEL_OFFSET + image_size)
        payload[: len(tramp)] = tramp
        struct.pack_into(
            "<IIII",
            payload,
            PARAM_OFFSET,
            PARAM_MAGIC,
            TRAMP_LOAD + KERNEL_OFFSET,
            load_address,
            image_size,
        )
        payload[KERNEL_OFFSET:] = image
        payload_load = TRAMP_LOAD
        layout = "trampoline"
    else:
        payload = image
        payload_load = load_address
        layout = "plain"

    initrd = None
    initrd_end = None
    if args.initrd:
        if not 0 < args.initrd_addr:
            die("--initrd-addr must be positive")
        initrd = pathlib.Path(args.initrd).read_bytes()
        initrd_end = args.initrd_addr + len(initrd)
        if args.initrd_addr < payload_load + len(payload):
            die("initrd address overlaps the payload")
        offset = args.initrd_addr - payload_load
        payload += b"\0" * (offset - len(payload))
        payload += initrd

    dtb = None
    if args.dtb:
        dtb = pathlib.Path(args.dtb).read_bytes()
        if dtb[:4] != b"\xd0\r\xfe\xed":
            die("DTB does not start with the FDT magic")
        if args.dtb_addr < payload_load + len(payload):
            die("DTB address overlaps the payload")
        if initrd_end is not None and initrd_end > args.dtb_addr:
            die("initrd overlaps the DTB")
    if args.bootargs and not args.dtb_out:
        die("--bootargs requires --dtb-out")
    if args.dtb_out:
        if dtb is None:
            die("--dtb-out requires --dtb")
        if initrd_end is None:
            die("--dtb-out requires --initrd")
        patch_initrd_dtb(
            args.dtb, args.dtb_out, args.initrd_addr, initrd_end, args.bootargs
        )

    out = pathlib.Path(args.out)
    out.write_bytes(payload)

    manifest = {
        "layout": layout,
        "kernel": {
            "source": pathlib.Path(args.kernel).name,
            "sha256": sha256(kernel),
            "load_address": load_address,
            "entry": entry,
            "entry_offset": entry_offset,
            "image_bytes": image_size,
            "image_sha256": sha256(bytes(image)),
        },
        "payload": {
            "bytes": len(payload),
            "load_address": payload_load,
            "sha256": sha256(bytes(payload)),
        },
        "initrd": None
        if initrd is None
        else {
            "source": pathlib.Path(args.initrd).name,
            "load_address": args.initrd_addr,
            "end_address": initrd_end,
            "bytes": len(initrd),
            "sha256": sha256(initrd),
        },
        "trampoline": None
        if not args.trampoline
        else {
            "source": pathlib.Path(args.trampoline).name,
            "bytes": len(tramp),
            "load_address": TRAMP_LOAD,
            "scratch": TRAMP_SCRATCH,
            "params": TRAMP_PARAMS,
            "kernel_staged_at": TRAMP_LOAD + KERNEL_OFFSET,
        },
        "dtb": None
        if dtb is None
        else {
            "source": pathlib.Path(args.dtb).name,
            "load_address": args.dtb_addr,
            "bytes": len(dtb),
            "sha256": sha256(dtb),
        },
        "bootargs": args.bootargs or None,
        "handoff": {
            "load": "copy payload to load_address; branch to load_address (trampoline) "
            "or load_address + entry_offset (plain)",
            "registers": {
                "r0": "0",
                "r1": "0xffffffff",
                "r2": "physical address of the DTB",
            },
        },
    }
    out.with_suffix(out.suffix + ".json").write_text(
        json.dumps(manifest, indent=2) + "\n"
    )
    print(
        f"payload  {out} ({len(payload)} bytes, sha256 {manifest['payload']['sha256']})"
    )
    print(f"load     {payload_load:#x}  layout {layout}")
    print(
        f"kernel   {load_address:#x} entry {entry:#x} offset {entry_offset:#x} ({image_size} bytes)"
    )
    if initrd is not None:
        print(f"initrd   {args.initrd_addr:#x}-{initrd_end:#x} ({len(initrd)} bytes)")
    if dtb is not None:
        print(f"dtb      {args.dtb_addr:#x} ({len(dtb)} bytes)")
    if args.dtb_out:
        print(f"dtb out  {args.dtb_out}")


if __name__ == "__main__":
    main()
