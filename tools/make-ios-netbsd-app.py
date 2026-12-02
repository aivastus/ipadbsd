#!/usr/bin/env python3
"""Build a jailbroken iOS 9 (ARMv7) Home Screen app bundle (NetBSD.app).

Tapping the NetBSD icon on the iPad 2 Home Screen runs a tiny standalone
ARMv7 PIE Mach-O launcher (installed setuid-root with ldid -S) that
elevates to uid/gid 0, forks a session-detached child (so SpringBoard's
app-launch watchdog cannot kill the boot chain), and execs /usr/bin/netbsd.
"""

import argparse
import pathlib
import re
import struct
import subprocess
import tempfile

from PIL import Image, ImageDraw, ImageFont

LAUNCHER_ASM = r"""
    .syntax unified
    .arch armv7-a
    .arm
    .section .text.start, "ax"
    .globl _start
_start:
    @ Touch /private/var/tmp/netbsd-boot-trigger so launchd's WatchPaths
    @ daemon (org.netbsd.ipad.bootd) runs /usr/bin/netbsd as root outside
    @ SpringBoard's app sandbox and launch watchdog.
    adr r0, s_trigger
    movw r1, #0x0201        @ O_WRONLY (0x1) | O_CREAT (0x200)
    movw r2, #0x01b6        @ 0666
    mov r12, #5             @ SYS_open
    svc #0x80
    bcs .Ldone
    mov r12, #6             @ SYS_close
    svc #0x80
    @ Hold the iOS launch splash screen (NetBSD logo) visible for 45 s while
    @ org.netbsd.ipad.bootd -> ios-netbsd-direct takes over.
    @ select(0, NULL, NULL, NULL, {45, 0}) (SYS_select = 93)
    sub sp, sp, #16
    mov r0, #45
    mov r1, #0
    str r0, [sp, #0]
    str r1, [sp, #4]
    mov r0, #0
    mov r1, #0
    mov r2, #0
    mov r3, #0
    mov r4, sp
    mov r12, #93
    svc #0x80
    add sp, sp, #16
.Ldone:
    mov r0, #0
    mov r12, #1             @ SYS_exit
    svc #0x80

    .balign 4
s_trigger:
    .asciz "/private/var/tmp/netbsd-boot-trigger"
"""

BOOTD_ASM = r"""
    .syntax unified
    .arch armv7-a
    .arm
    .section .text.start, "ax"
    .globl _start
_start:
    @ pid = getpid() (SYS_getpid = 20)
    mov r12, #20
    svc #0x80
    mov r6, r0

    @ Raise Jetsam task limit to 64 MB so the launcher is not killed at 5 MB
    @ SYS_memorystatus_control = 440, MEMORYSTATUS_CMD_SET_JETSAM_TASK_LIMIT = 6
    mov r0, #6
    mov r1, r6
    mov r2, #64
    mov r3, #0
    mov r4, #0
    movw r12, #440
    svc #0x80

    @ Clear Jetsam high-water mark (MEMORYSTATUS_CMD_SET_JETSAM_HIGH_WATER_MARK = 5, -1)
    mov r0, #5
    mov r1, r6
    mvn r2, #0
    mov r3, #0
    mov r4, #0
    movw r12, #440
    svc #0x80

    @ Remove trigger file: unlink("/private/var/tmp/netbsd-boot-trigger") (SYS_unlink = 10)
    adr r0, s_trigger
    mov r12, #10
    svc #0x80

    @ execve("/bin/sh", {"/bin/sh", "/usr/bin/netbsd", NULL}, {"PATH=...", NULL})
    adr r0, s_sh
    adr r1, s_netbsd
    adr r2, s_path
    mov r3, #0
    sub sp, sp, #32
    str r0, [sp, #0]
    str r1, [sp, #4]
    str r3, [sp, #8]
    str r2, [sp, #16]
    str r3, [sp, #20]
    add r1, sp, #0
    add r2, sp, #16
    mov r12, #59            @ SYS_execve
    svc #0x80

    mov r0, #1
    mov r12, #1             @ SYS_exit
    svc #0x80

    .balign 4
s_trigger:
    .asciz "/private/var/tmp/netbsd-boot-trigger"
    .balign 4
s_sh:
    .asciz "/bin/sh"
    .balign 4
s_netbsd:
    .asciz "/usr/bin/netbsd"
    .balign 4
s_path:
    .asciz "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
"""

LAUNCHD_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>org.netbsd.ipad.bootd</string>
    <key>ProgramArguments</key>
    <array>
        <string>/usr/local/bin/netbsd-bootd</string>
    </array>
    <key>WatchPaths</key>
    <array>
        <string>/private/var/tmp/netbsd-boot-trigger</string>
    </array>
    <key>SessionCreate</key>
    <true/>
    <key>AbandonProcessGroup</key>
    <true/>
    <key>EnablePressuredExit</key>
    <false/>
    <key>StandardErrorPath</key>
    <string>/var/log/netbsd-bootd.err</string>
    <key>RunAtLoad</key>
    <false/>
</dict>
</plist>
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


ENTITLEMENTS_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>platform-application</key>
    <true/>
    <key>com.apple.private.security.no-container</key>
    <true/>
    <key>com.apple.private.security.container-required</key>
    <false/>
    <key>get-task-allow</key>
    <true/>
    <key>task_for_pid-allow</key>
    <true/>
    <key>run-unsigned-code</key>
    <true/>
    <key>com.apple.private.memorystatus</key>
    <true/>
</dict>
</plist>
"""


def pad4(data: bytes) -> bytes:
    return data + b"\x00" * ((4 - len(data) % 4) % 4)


def build_macho(elf_section_py: pathlib.Path, asm_src: str) -> bytes:
    with tempfile.TemporaryDirectory() as td:
        td_path = pathlib.Path(td)
        src = td_path / "launcher.S"
        obj = td_path / "launcher.o"
        raw = td_path / "code.bin"
        src.write_text(asm_src)
        subprocess.run(
            [
                "clang",
                "--target=armv7-none-eabi",
                "-march=armv7-a",
                "-mfloat-abi=soft",
                "-c",
                str(src),
                "-o",
                str(obj),
            ],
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
        1,
        56 + 68,
        b"__TEXT",
        text_vmaddr,
        text_vmsize,
        0,
        text_vmsize,
        5,
        5,
        1,
        0,
    )
    sec_text = struct.pack(
        "<16s16sIIIIIIIII",
        b"__text",
        b"__TEXT",
        text_vmaddr + code_off,
        len(code),
        code_off,
        2,
        0,
        0,
        0x80000400,
        0,
        0,
    )
    lc_linkedit = struct.pack(
        "<II16sIIIIIIII",
        1,
        56,
        b"__LINKEDIT",
        text_vmaddr + text_vmsize,
        0x4000,
        linkedit_off,
        0,
        1,
        1,
        0,
        0,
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
        lc_pagezero
        + lc_text
        + sec_text
        + lc_linkedit
        + lc_dylinker
        + lc_dylib
        + lc_main
        + lc_ver
        + lc_symtab
        + lc_dysymtab
    )
    hdr = struct.pack("<IIIIIII", 0xFEEDFACE, 12, 9, 2, 9, len(cmds), 0x00200085)
    out = bytearray(0x4000)
    out[0 : len(hdr)] = hdr
    out[len(hdr) : len(hdr) + len(cmds)] = cmds
    out[code_off : code_off + len(code)] = code
    return bytes(out)


def decode_logo_inc(inc_path: pathlib.Path) -> Image.Image:
    """Decode the 480x368 RLE NetBSD flag from tools/a5-boot-logo.inc as RGBA."""
    txt = inc_path.read_text()
    raw_w = int(re.search(r"LOGO_RAW_W\s+(\d+)", txt).group(1))
    raw_h = int(re.search(r"LOGO_RAW_H\s+(\d+)", txt).group(1))
    bg_hex = int(re.search(r"LOGO_BG_COLOR\s+(0x[0-9a-fA-F]+)", txt).group(1), 16)
    pal = [int(x, 16) for x in re.findall(r"\.word\s+(0x[0-9a-fA-F]+)", txt)]
    rle = [
        int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]{2}", txt.split("logo_rle:")[1])
    ]
    pix: list[int] = []
    i = 0
    while i < len(rle):
        b = rle[i]
        i += 1
        c = b & 0xF
        if b < 0x80:
            run = ((b >> 4) & 7) + 1
        else:
            run = rle[i]
            i += 1
        pix.extend([c] * run)
    pw, ph = raw_h, raw_w
    im = Image.new("RGBA", (pw, ph), (0, 0, 0, 0))
    px = im.load()
    for ry in range(raw_h):
        for rx in range(raw_w):
            c = pal[pix[ry * raw_w + rx]]
            if c == bg_hex:
                px[ry, ph - 1 - rx] = (0, 0, 0, 0)
            else:
                px[ry, ph - 1 - rx] = ((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF, 255)
    return im


def render_centered(
    logo: Image.Image,
    w: int,
    h: int,
    pad_frac: float,
    bg_rgb: tuple[int, int, int],
    subtitle: str | None = None,
    fg_rgb: tuple[int, int, int] = (204, 204, 204),
    allow_upscale: bool = True,
) -> Image.Image:
    canvas = Image.new("RGB", (w, h), bg_rgb)
    max_w = max(1, round(w * (1.0 - 2.0 * pad_frac)))
    max_h = max(1, round(h * (1.0 - 2.0 * pad_frac)))
    scale = min(max_w / logo.width, max_h / logo.height)
    if not allow_upscale:
        scale = min(1.0, scale)
    nw = max(1, round(logo.width * scale))
    nh = max(1, round(logo.height * scale))
    resized = (
        logo
        if (nw == logo.width and nh == logo.height)
        else logo.resize((nw, nh), Image.Resampling.LANCZOS)
    )
    ly = (h - nh) // 2 - (36 if subtitle else 0)
    canvas.paste(resized, ((w - nw) // 2, max(0, ly)))
    if subtitle:
        draw = ImageDraw.Draw(canvas)
        font = None
        for fp in (
            "/System/Library/Fonts/Helvetica.ttc",
            "/System/Library/Fonts/SFNS.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        ):
            try:
                font = ImageFont.truetype(fp, 28)
                break
            except OSError:
                continue
        if font is None:
            font = ImageFont.load_default()
        bbox = draw.textbbox((0, 0), subtitle, font=font)
        tw = bbox[2] - bbox[0]
        ty = min(h - 64, max(0, ly) + nh + 36)
        draw.text(((w - tw) // 2, ty), subtitle, fill=fg_rgb, font=font)
    return canvas


def main() -> int:
    repo_tools = pathlib.Path(__file__).resolve().parent
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "--logo",
        default=str(repo_tools / "a5-boot-logo.inc"),
        help="Source NetBSD logo PNG or a5-boot-logo.inc (default: tools/a5-boot-logo.inc)",
    )
    ap.add_argument(
        "--bg",
        default="ffffff",
        help="Hex RGB background color (default: ffffff for iOS 9 light theme)",
    )
    ap.add_argument(
        "--out",
        default="build/ios/NetBSD.app",
        help="Output .app directory (default: build/ios/NetBSD.app)",
    )
    args = ap.parse_args()

    bg_val = int(args.bg.removeprefix("0x").removeprefix("#"), 16)
    bg_rgb = ((bg_val >> 16) & 0xFF, (bg_val >> 8) & 0xFF, bg_val & 0xFF)

    out = pathlib.Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    logo_path = pathlib.Path(args.logo)
    if logo_path.suffix == ".inc":
        im = decode_logo_inc(logo_path)
    else:
        im = Image.open(logo_path).convert("RGBA")
    bg = Image.new("RGBA", im.size, (*bg_rgb, 255))
    logo = Image.alpha_composite(bg, im).convert("RGB")

    (out / "Info.plist").write_text(INFO_PLIST)
    (out / "entitlements.plist").write_text(ENTITLEMENTS_PLIST)
    (out.parent / "org.netbsd.ipad.bootd.plist").write_text(LAUNCHD_PLIST)
    exe = out / "NetBSD"
    exe.write_bytes(build_macho(repo_tools / "elf-section.py", LAUNCHER_ASM))
    exe.chmod(0o755)
    bootd = out.parent / "netbsd-bootd"
    bootd.write_bytes(build_macho(repo_tools / "elf-section.py", BOOTD_ASM))
    bootd.chmod(0o755)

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
        render_centered(logo, sz, sz, 0.10, bg_rgb).save(out / name)

    splash_bg = (0, 0, 0)
    splash_logo = Image.alpha_composite(
        Image.new("RGBA", im.size, (*splash_bg, 255)), im
    ).convert("RGB")
    sub = "Booting NetBSD..."
    render_centered(
        splash_logo, 768, 1024, 0.18, splash_bg, sub, allow_upscale=False
    ).save(out / "Default-Portrait.png")
    render_centered(
        splash_logo, 1024, 768, 0.20, splash_bg, sub, allow_upscale=False
    ).save(out / "Default-Landscape.png")

    print(f"Built {out} ({len(list(out.iterdir()))} files)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
