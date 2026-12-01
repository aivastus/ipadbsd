#!/usr/bin/env python3
"""Build a jailbroken iOS 9 (ARMv7) Home Screen app bundle (NetBSD.app).

Tapping the NetBSD icon on the iPad 2 Home Screen runs a tiny standalone
ARMv7 PIE Mach-O launcher (installed setuid-root with ldid -S) that
elevates to uid/gid 0, forks a session-detached child (so SpringBoard's
app-launch watchdog cannot kill kloader), and execs /usr/bin/netbsd.
"""

import argparse
import pathlib
import struct
import subprocess
import tempfile
from PIL import Image

LAUNCHER_ASM = r"""
    .syntax unified
    .arch armv7-a
    .arm
    .section .text.start, "ax"
    .globl _start
_start:
    mov r0, #0
    mov r12, #23            @ SYS_setuid
    svc #0x80
    mov r0, #0
    mov r12, #181           @ SYS_setgid
    svc #0x80

    @ Darwin ARM32 fork(): returns r1 == 0 in parent, r1 == 1 in child.
    mov r12, #2             @ SYS_fork
    svc #0x80
    bcs .Lfail
    cmp r1, #0
    beq .Lparent

    @ Child: detach from SpringBoard's process group/session so kloader
    @ stays resident in memory until sleep/wake finishes.
    mov r12, #147           @ SYS_setsid
    svc #0x80

    adr r0, s_netbsd
    mov r3, #0
    sub sp, sp, #32
    str r0, [sp, #0]        @ argv[0] = "/usr/bin/netbsd"
    str r3, [sp, #4]        @ argv[1] = NULL
    adr r4, s_path
    str r4, [sp, #16]       @ envp[0] = "PATH=..."
    str r3, [sp, #20]       @ envp[1] = NULL

    mov r1, sp              @ argv
    add r2, sp, #16         @ envp
    mov r12, #59            @ SYS_execve
    svc #0x80

.Lfail:
    mov r0, #1
    mov r12, #1             @ SYS_exit
    svc #0x80

.Lparent:
    mov r0, #0
    mov r12, #1             @ SYS_exit
    svc #0x80

    .balign 4
s_netbsd:
    .asciz "/usr/bin/netbsd"
    .balign 4
s_path:
    .asciz "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
"""

INFO_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
    <key>CFBundleDisplayName</key>
    <string>NetBSD</string>
    <key>CFBundleExecutable</key>
    <string>NetBSD</string>
    <key>CFBundleIdentifier</key>
    <string>org.netbsd.ipad.launcher</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>NetBSD</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleSignature</key>
    <string>????</string>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>MinimumOSVersion</key>
    <string>7.0</string>
    <key>UIDeviceFamily</key>
    <array>
        <integer>1</integer>
        <integer>2</integer>
    </array>
    <key>CFBundleIconFile</key>
    <string>Icon-76~ipad.png</string>
    <key>CFBundleIconFiles</key>
    <array>
        <string>Icon-76~ipad.png</string>
        <string>Icon-76@2x~ipad.png</string>
        <string>icon-72.png</string>
        <string>icon-72@2x.png</string>
        <string>Icon-60.png</string>
        <string>Icon-60@2x.png</string>
        <string>Icon-Small-40.png</string>
    </array>
    <key>UILaunchImages~ipad</key>
    <array>
        <dict>
            <key>UILaunchImageName</key>
            <string>Default-Portrait</string>
            <key>UILaunchImageMinimumOSVersion</key>
            <string>7.0</string>
            <key>UILaunchImageOrientation</key>
            <string>Portrait</string>
            <key>UILaunchImageSize</key>
            <string>{768, 1024}</string>
        </dict>
        <dict>
            <key>UILaunchImageName</key>
            <string>Default-Landscape</string>
            <key>UILaunchImageMinimumOSVersion</key>
            <string>7.0</string>
            <key>UILaunchImageOrientation</key>
            <string>Landscape</string>
            <key>UILaunchImageSize</key>
            <string>{768, 1024}</string>
        </dict>
    </array>
</dict>
</plist>
"""


def pad4(data: bytes) -> bytes:
    return data + b"\x00" * ((4 - len(data) % 4) % 4)


def build_macho(elf_section_py: pathlib.Path) -> bytes:
    with tempfile.TemporaryDirectory() as td:
        td_path = pathlib.Path(td)
        src = td_path / "launcher.S"
        obj = td_path / "launcher.o"
        raw = td_path / "code.bin"
        src.write_text(LAUNCHER_ASM)
        subprocess.run(
            ["clang", "--target=armv7-none-eabi", "-march=armv7-a",
             "-mfloat-abi=soft", "-c", str(src), "-o", str(obj)],
            check=True,
        )
        subprocess.run(
            ["python3", str(elf_section_py), ".text.start", str(obj), str(raw)],
            check=True,
        )
        code = raw.read_bytes()

    text_vmaddr = 0x4000
    code_off = 0x1000
    text_vmsize = 0x4000
    linkedit_off = 0x4000

    lc_pagezero = struct.pack(
        "<II16sIIIIIIII", 1, 56, b"__PAGEZERO", 0, 0x4000, 0, 0, 0, 0, 0, 0
    )
    lc_text = struct.pack(
        "<II16sIIIIIIII",
        1, 56 + 68, b"__TEXT", text_vmaddr, text_vmsize, 0, text_vmsize,
        5, 5, 1, 0,
    )
    sec_text = struct.pack(
        "<16s16sIIIIIIIII",
        b"__text", b"__TEXT", text_vmaddr + code_off, len(code), code_off,
        2, 0, 0, 0x80000400, 0, 0,
    )
    lc_linkedit = struct.pack(
        "<II16sIIIIIIII",
        1, 56, b"__LINKEDIT", text_vmaddr + text_vmsize, 0x4000, linkedit_off,
        0, 1, 1, 0, 0,
    )
    dyld_name = pad4(b"/usr/lib/dyld\x00")
    lc_dylinker = struct.pack("<III", 0xE, 12 + len(dyld_name), 12) + dyld_name
    lib_name = pad4(b"/usr/lib/libSystem.B.dylib\x00")
    lc_dylib = (
        struct.pack("<IIIIII", 0xC, 24 + len(lib_name), 24, 2, 0x04C90000, 0x00010000)
        + lib_name
    )
    lc_main = struct.pack("<IIQQ", 0x80000028, 24, code_off, 0)
    lc_ver = struct.pack("<IIII", 0x25, 16, 0x00070000, 0x00090000)
    lc_symtab = struct.pack("<IIIIII", 2, 24, linkedit_off, 0, linkedit_off, 0)
    lc_dysymtab = struct.pack("<20I", 0xB, 80, *([0] * 18))

    cmds = (
        lc_pagezero + lc_text + sec_text + lc_linkedit +
        lc_dylinker + lc_dylib + lc_main + lc_ver + lc_symtab + lc_dysymtab
    )
    hdr = struct.pack("<IIIIIII", 0xFEEDFACE, 12, 9, 2, 9, len(cmds), 0x00200085)
    out = bytearray(0x4000)
    out[0:len(hdr)] = hdr
    out[len(hdr):len(hdr) + len(cmds)] = cmds
    out[code_off:code_off + len(code)] = code
    return bytes(out)


def render_centered(logo: Image.Image, w: int, h: int, pad_frac: float) -> Image.Image:
    canvas = Image.new("RGB", (w, h), (0, 0, 0))
    max_w = max(1, round(w * (1.0 - 2.0 * pad_frac)))
    max_h = max(1, round(h * (1.0 - 2.0 * pad_frac)))
    scale = min(max_w / logo.width, max_h / logo.height)
    nw = max(1, round(logo.width * scale))
    nh = max(1, round(logo.height * scale))
    resized = logo.resize((nw, nh), Image.Resampling.LANCZOS)
    canvas.paste(resized, ((w - nw) // 2, (h - nh) // 2))
    return canvas


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--logo", required=True, help="Source NetBSD logo PNG")
    ap.add_argument("--out", default="build/ios/NetBSD.app",
                    help="Output .app directory (default: build/ios/NetBSD.app)")
    args = ap.parse_args()

    repo_tools = pathlib.Path(__file__).resolve().parent
    out = pathlib.Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    im = Image.open(args.logo).convert("RGBA")
    bg = Image.new("RGBA", im.size, (0, 0, 0, 255))
    logo = Image.alpha_composite(bg, im).convert("RGB")

    (out / "Info.plist").write_text(INFO_PLIST)
    exe = out / "NetBSD"
    exe.write_bytes(build_macho(repo_tools / "elf-section.py"))
    exe.chmod(0o755)

    icons = {
        "Icon-76~ipad.png": 76,
        "Icon-76@2x~ipad.png": 152,
        "icon-72.png": 72,
        "icon-72@2x.png": 144,
        "Icon-60.png": 60,
        "Icon-60@2x.png": 120,
        "Icon-Small-40.png": 40,
    }
    for name, sz in icons.items():
        render_centered(logo, sz, sz, 0.10).save(out / name)

    render_centered(logo, 768, 1024, 0.18).save(out / "Default-Portrait.png")
    render_centered(logo, 1024, 768, 0.22).save(out / "Default-Landscape.png")

    print(f"Built {out} ({len(list(out.iterdir()))} files)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
