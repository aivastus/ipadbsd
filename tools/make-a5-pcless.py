#!/usr/bin/env python3
"""Wrap the built A5 bundle for iBEC's PC-less upgrade boot, then re-check it.

iBEC's upgrade path reads /kernelcache and expects an img3 ``krnl`` whose
payload is a ``complzss``-wrapped Mach-O with one segment holding the bundle
at 0x80000000, entered at 0x80000000.  Project Cascadia's make-pcless.py
builds that container; this script finds the pieces, runs it, and then parses
what it wrote instead of trusting it -- a container that is wrong fails on the
iPad, at the far end of a kloader sleep and a watchdog reset.

  tools/make-a5-pcless.py --cascadia ~/Project-Cascadia \
      --ipsw ~/iPad2,1_8.4.1_12H321_Restore.ipsw

  tools/make-a5-pcless.py --verify-only    re-check an existing outdir

The IPSW and device tree default to the ones a Cascadia K93 firmware build
leaves behind; CASCADIA can stand in for --cascadia.

The wrapper itself is GPL-2.0 and stays in the Cascadia checkout; nothing from
it is copied here.
"""

from __future__ import annotations

import argparse
import os
import struct
import subprocess
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BUNDLE = ROOT / "build/a5/netbsd-a5-bundle.bin"
DEFAULT_OUT = ROOT / "build/a5/pcless-netbsd"

BUNDLE_BASE = 0x80000000
LOAD_MAX = 0x3F00000  # iBEC loads at most this much
HEAP_ROOM = 40 << 20  # of the 48 MiB chunk, the rest is iBEC's
MACHO_END_LIMIT = 0x84000000  # iBEC's own load buffer starts here
IMG3_HEADER = 20
SEG_FILEOFF = 0x1000
COMP_DATA_OFF = 0x180

MH_MAGIC = 0xFEEDFACE
CPU_TYPE_ARM = 12
CPU_SUBTYPE_ARM_V7 = 9
MH_EXECUTE = 2
MH_NOUNDEFS = 1
LC_SEGMENT = 1
LC_UNIXTHREAD = 5
ARM_THREAD_STATE = 1
ARM_THREAD_STATE_COUNT = 17
PC_INDEX = 15

FDT_MAGIC = 0xD00DFEED

ok_count = 0


def ok(msg: str) -> None:
    global ok_count
    ok_count += 1
    print(f"  ok   {msg}")


def fail(msg: str):
    print(f"  FAIL {msg}", file=sys.stderr)
    raise SystemExit(1)


def expect(got, want, what: str) -> None:
    if got != want:
        fail(f"{what}: got {got!r}, want {want!r}")
    ok(f"{what}: {got!r}")


def parse_img3(data: bytes):
    if data[:4] != b"3gmI":
        fail("kernelcache is not an img3 (no '3gmI' magic)")
    if len(data) < IMG3_HEADER:
        fail("kernelcache is shorter than an img3 header")
    magic, full, nopack, sig, ident = struct.unpack_from("<4sIII4s", data, 0)
    tags = []
    off = IMG3_HEADER
    while off + 12 <= len(data):
        tag, total, dlen = struct.unpack_from("<4sII", data, off)
        if total < 12 or off + total > len(data):
            fail(f"malformed img3 tag at {off:#x}: {tag[::-1]!r}")
        tags.append((off, tag, total, dlen))
        off += total
    return (full, nopack, sig, ident), tags


def find_tag(tags, name: bytes):
    for off, tag, total, dlen in tags:
        if tag == name:
            return off, total, dlen
    return None


def literal_lzss(body: bytes, plain_len: int) -> bytes:
    """Decode the all-literal LZSS make-pcless writes and demand it stays so."""
    out = bytearray()
    i = 0
    while i < len(body):
        flags = body[i]
        i += 1
        if flags != 0xFF:
            fail(f"LZSS stream is not all-literal (flag {flags:#x} at {i - 1})")
        chunk = body[i : i + 8]
        i += len(chunk)
        out += chunk
    if len(out) < plain_len:
        fail(f"LZSS decoded {len(out)} bytes, header says {plain_len}")
    if len(out) != plain_len:
        fail(f"LZSS decoded {len(out)} bytes past the header's {plain_len}")
    return bytes(out)


def verify_macho(image: bytes, bundle: bytes) -> None:
    if len(image) < 28:
        fail("Mach-O image is truncated")
    magic, cputype, cpusub, filetype, ncmds, sizeofcmds, flags = struct.unpack_from(
        "<IIIIIII", image, 0
    )
    expect(magic, MH_MAGIC, "Mach-O magic")
    expect(cputype, CPU_TYPE_ARM, "Mach-O cputype")
    expect(cpusub, CPU_SUBTYPE_ARM_V7, "Mach-O cpusubtype")
    expect(filetype, MH_EXECUTE, "Mach-O filetype")
    expect(flags & MH_NOUNDEFS, MH_NOUNDEFS, "Mach-O MH_NOUNDEFS")

    off = 28
    end = 28 + sizeofcmds
    if end > len(image):
        fail("Mach-O load commands run past the image")
    seen_segment = seen_thread = False
    seg = None
    pc = None
    for _ in range(ncmds):
        if off + 8 > end:
            fail("Mach-O load command overruns sizeofcmds")
        cmd, cmdsize = struct.unpack_from("<II", image, off)
        if cmdsize < 8 or off + cmdsize > end:
            fail(f"Mach-O command {cmd} has bad size {cmdsize}")
        if cmd == LC_SEGMENT:
            if cmdsize != 56:
                fail(f"LC_SEGMENT size {cmdsize}, want 56")
            (
                segname,
                vmaddr,
                vmsize,
                fileoff,
                filesize,
                maxprot,
                initprot,
                nsects,
                segflags,
            ) = struct.unpack_from("<16sIIIIIIII", image, off + 8)
            seen_segment = True
            seg = (segname, vmaddr, vmsize, fileoff, filesize, maxprot, initprot)
        elif cmd == LC_UNIXTHREAD:
            flavor, count = struct.unpack_from("<II", image, off + 8)
            if flavor != ARM_THREAD_STATE or count != ARM_THREAD_STATE_COUNT:
                fail(f"thread state flavor/count {flavor}/{count}")
            state = struct.unpack_from(f"<{count}I", image, off + 16)
            pc = state[PC_INDEX]
            seen_thread = True
        off += cmdsize

    if not seen_segment:
        fail("Mach-O has no LC_SEGMENT")
    if not seen_thread:
        fail("Mach-O has no LC_UNIXTHREAD")

    segname, vmaddr, vmsize, fileoff, filesize, maxprot, initprot = seg
    expect(segname.rstrip(b"\0"), b"__TEXT", "segment name")
    expect(vmaddr, BUNDLE_BASE, "segment vmaddr")
    want_vmsize = (len(bundle) + 0xFFF) & ~0xFFF
    expect(vmsize, want_vmsize, "segment vmsize")
    expect(fileoff, SEG_FILEOFF, "segment fileoff")
    expect(filesize, len(bundle), "segment filesize")
    expect(maxprot, 7, "segment maxprot")
    expect(initprot, 5, "segment initprot")
    expect(pc, BUNDLE_BASE, "entry pc")

    if vmaddr + vmsize > MACHO_END_LIMIT:
        fail(
            f"segment ends at {vmaddr + vmsize:#x}, past iBEC's "
            f"{MACHO_END_LIMIT:#x} load buffer"
        )
    ok(f"segment ends at {vmaddr + vmsize:#x}, below {MACHO_END_LIMIT:#x}")

    start = fileoff
    stop = fileoff + filesize
    if stop > len(image):
        fail("segment data runs past the Mach-O image")
    if image[start:stop] != bundle:
        fail("segment payload is not the bundle byte for byte")
    ok("segment payload matches the bundle byte for byte")


def verify_bundle(bundle_path: Path, bundle: bytes) -> None:
    manifest_path = Path(str(bundle_path) + ".json")
    if not manifest_path.exists():
        print("  skip bundle manifest checks (no .json beside the bundle)")
        return
    import json

    man = json.loads(manifest_path.read_text())
    loader = man["loader"]
    payload = man["payload"]
    dtb = man["dtb"]
    expect(man["load_addr"], BUNDLE_BASE, "manifest load address")
    if loader["offset"] != 0:
        fail("manifest loader is not at offset 0")
    if loader["size"] > 0x8000:
        fail(f"loader is {loader['size']} bytes, over the 0x8000 slot")
    expect(payload["offset"], 0x8000, "manifest payload offset")
    expect(dtb["offset"], 0x82000000 - BUNDLE_BASE, "manifest DTB offset")
    expect(dtb["addr"], 0x82000000, "manifest DTB address")
    if dtb["offset"] + dtb["size"] > len(bundle):
        fail("manifest DTB ends past the bundle")
    if bundle[dtb["offset"] : dtb["offset"] + 4] != struct.pack(">I", FDT_MAGIC):
        fail("no FDT magic at the manifest DTB offset")
    ok(f"bundle carries the DTB at {dtb['addr']:#x} ({dtb['size']} bytes)")


def verify(kernelcache: Path, bundle: Path) -> None:
    data = kernelcache.read_bytes()
    blob = bundle.read_bytes()

    print(f"checking {kernelcache} ({len(data)} bytes)")
    (full, nopack, sig, ident), tags = parse_img3(data)
    expect(full, len(data), "img3 full size")
    expect(nopack, len(data) - IMG3_HEADER, "img3 sizeNoPack")
    expect(sig, 0, "img3 sigCheckArea")
    expect(ident, b"lnrk", "img3 ident (krnl)")

    if find_tag(tags, b"GABK"):
        fail("a KBAG survived: iBEC cannot decrypt it after kloader")
    ok("no KBAG")

    atad = find_tag(tags, b"ATAD")
    if atad is None:
        fail("no ATAD payload tag")
    off, total, dlen = atad
    comp = data[off + 12 : off + 12 + dlen]

    if len(data) > LOAD_MAX:
        fail(f"{len(data)} bytes, over iBEC's {LOAD_MAX:#x} load limit")
    ok(f"container inside iBEC's {LOAD_MAX:#x} load limit")

    if len(comp) < COMP_DATA_OFF + 8:
        fail("complzss payload is truncated")
    magic, method, adler, plain_len, body_len = struct.unpack_from(">4s4sIII", comp, 0)
    expect(magic, b"comp", "complzss magic")
    expect(method, b"lzss", "complzss method")
    want_plain = SEG_FILEOFF + len(blob)
    expect(plain_len, want_plain, "complzss uncompressed size")
    expect(len(comp), COMP_DATA_OFF + body_len, "complzss total size")
    if body_len > HEAP_ROOM:
        fail(f"{body_len >> 20} MiB body, over the {HEAP_ROOM >> 20} MiB heap room")
    ok(f"body {body_len} bytes inside iBEC's heap room")

    body = comp[COMP_DATA_OFF : COMP_DATA_OFF + body_len]
    image = literal_lzss(body, plain_len)
    expect(zlib.adler32(image) & 0xFFFFFFFF, adler, "adler32 of the Mach-O")
    ok("complzss reconstructs the Mach-O")

    verify_macho(image, blob)
    verify_bundle(bundle, blob)
    print(f"PASS ({ok_count} checks)")


def wrap(args) -> None:
    cascadia = Path(args.cascadia).expanduser() if args.cascadia else None
    if cascadia is None:
        fail("no Cascadia checkout: pass --cascadia or set CASCADIA")
    script = cascadia / "devices/a5/scripts/make-pcless.py"
    if not script.exists():
        fail(f"{script} is missing: is {cascadia} a Cascadia checkout?")

    ipsw = (
        Path(args.ipsw).expanduser()
        if args.ipsw
        else cascadia / "iPad2,1_8.4.1_12H321_Restore.ipsw"
    )
    if not ipsw.exists():
        fail(f"no IPSW at {ipsw}: pass --ipsw")

    dt = (
        Path(args.devicetree).expanduser()
        if args.devicetree
        else cascadia / "build/k93/firmware-12H321/DeviceTree.k93ap.img3.dec"
    )
    if not dt.exists():
        fail(f"no decrypted device tree at {dt}: pass --devicetree")

    bundle = Path(args.bundle).expanduser()
    if not bundle.exists():
        fail(f"no bundle at {bundle}: run tools/build-a5-ramdisk.sh --bundle")

    out = Path(args.out).expanduser()
    cmd = [
        sys.executable,
        str(script),
        "--board",
        args.board,
        "--ipsw",
        str(ipsw),
        "--bundle",
        str(bundle),
        "--devicetree",
        str(dt),
        "--out",
        str(out),
    ]
    print("wrapping with", " ".join(cmd))
    subprocess.run(cmd, check=True)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument(
        "--bundle",
        default=str(DEFAULT_BUNDLE),
        help=f"built bundle (default {DEFAULT_BUNDLE})",
    )
    ap.add_argument(
        "--out",
        default=str(DEFAULT_OUT),
        help=f"container output directory (default {DEFAULT_OUT})",
    )
    ap.add_argument(
        "--cascadia",
        default=os.environ.get("CASCADIA"),
        help="Cascadia checkout holding devices/a5/scripts (default $CASCADIA)",
    )
    ap.add_argument(
        "--ipsw",
        default=None,
        help="IPSW supplying the container tags "
        "(default <cascadia>/iPad2,1_8.4.1_12H321_Restore.ipsw)",
    )
    ap.add_argument(
        "--devicetree",
        default=None,
        help="plaintext dtre to ship as /devicetree "
        "(default <cascadia>/build/k93/firmware-12H321/"
        "DeviceTree.k93ap.img3.dec)",
    )
    ap.add_argument(
        "--board",
        default="k93",
        choices=("k93", "p105"),
        help="whose IPSW tags to reuse (default k93)",
    )
    ap.add_argument(
        "--verify-only",
        action="store_true",
        help="do not wrap; only check <out>/kernelcache",
    )
    a = ap.parse_args(argv)

    bundle = Path(a.bundle).expanduser()
    if not bundle.exists():
        fail(f"no bundle at {bundle}")
    if not a.verify_only:
        wrap(a)

    kernelcache = Path(a.out).expanduser() / "kernelcache"
    if not kernelcache.exists():
        fail(f"no {kernelcache}: the wrapper did not write it")
    verify(kernelcache, bundle)
    return 0


if __name__ == "__main__":
    sys.exit(main())
