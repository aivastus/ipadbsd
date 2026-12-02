#!/usr/bin/env python3
"""Capture a PNG screenshot from NetBSD's framebuffer on the iPad 2 over SSH.

Runs `fbshot` on the target (compressed with gzip if available), decodes the
1024x768 x8r8g8b8 framebuffer, and rotates 90 degrees clockwise to portrait
768x1024 (matching the iPad 2's RI_ROTATE_CW console orientation).
"""

import argparse
import gzip
import pathlib
import struct
import subprocess
import sys

from PIL import Image


def capture_raw(host: str, dev: str, via_host: str | None) -> bytes:
    remote_cmd = f"fbshot {dev} | gzip -1"
    cmd = [
        "ssh",
        "-o",
        "ConnectTimeout=10",
        "-o",
        "BatchMode=yes",
        "-o",
        "StrictHostKeyChecking=no",
        "-o",
        "UserKnownHostsFile=/dev/null",
        "-o",
        "LogLevel=ERROR",
    ]
    if via_host:
        cmd.extend(["-J", via_host])
    cmd.extend([host, remote_cmd])
    proc = subprocess.run(cmd, capture_output=True)
    if proc.returncode != 0:
        sys.stderr.write(proc.stderr.decode("utf-8", "replace"))
        raise SystemExit(f"fbshot failed (exit {proc.returncode})")
    return gzip.decompress(proc.stdout)


def decode_fb(raw: bytes, rotate: str) -> Image.Image:
    if len(raw) < 16:
        raise SystemExit(f"short fbshot stream ({len(raw)} bytes)")
    magic, width, height, stride = struct.unpack_from("<4sIII", raw, 0)
    if magic != b"FBSH":
        raise SystemExit(f"bad fbshot magic {magic!r}")
    need = 16 + height * stride
    if len(raw) < need:
        raise SystemExit(f"truncated fbshot stream ({len(raw)} < {need})")
    fb = memoryview(raw)[16:need]
    # NetBSD simplefb on iPad 2 is little-endian x8r8g8b8 -> memory bytes B, G, R, X.
    im = Image.frombuffer("RGB", (width, height), fb, "raw", "BGRX", stride, 1).copy()
    if rotate == "cw":
        # Match RI_ROTATE_CW: visual top is raw x=width-1, visual bottom is raw x=0.
        im = im.transpose(Image.Transpose.ROTATE_90)
    elif rotate == "ccw":
        im = im.transpose(Image.Transpose.ROTATE_270)
    elif rotate == "180":
        im = im.transpose(Image.Transpose.ROTATE_180)
    return im


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--host",
        default="root@10.0.0.179",
        help="NetBSD SSH target (default: root@10.0.0.179)",
    )
    ap.add_argument(
        "--via",
        default=None,
        help="Optional jump host (e.g. root@f when using USB 10.55.0.2)",
    )
    ap.add_argument(
        "--dev",
        default="/dev/ttyE0",
        help="wsdisplay device on target (default: /dev/ttyE0)",
    )
    ap.add_argument(
        "--rotate",
        choices=("cw", "ccw", "180", "none"),
        default="cw",
        help="Rotation to apply (default: cw -> portrait 768x1024)",
    )
    ap.add_argument(
        "-o",
        "--out",
        default="fbshot.png",
        help="Output PNG path (default: fbshot.png)",
    )
    args = ap.parse_args()

    raw = capture_raw(args.host, args.dev, args.via)
    im = decode_fb(raw, args.rotate)
    out = pathlib.Path(args.out)
    im.save(out)
    print(f"Saved {out} ({im.width}x{im.height})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
