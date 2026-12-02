#!/usr/bin/env python3
"""Run the loader hand-off probe under qemu-system-arm and check its report.

The probe (tools/a5-loader-probe.S) is entered where the hand-off puts it:
0x80000000 when it stands in for the iBEC bundle, or 0x80008000 after
Cascadia's bundle loader.  A small harness (tools/a5-emu-harness.S) stands in
for the loader: it identity-maps 4 GiB, turns the MMU, D-cache and I-cache on,
sets r0=0, r1=~0, r2=DTB and r3=entry, then branches to the probe.

The probe writes its report to the UART and to a RAM log page.  This driver
reads the log back through the gdb stub and checks every field against the
state the harness established, including that the probe could see the FDT
magic at r2.
"""

import argparse
import importlib.util
import pathlib
import struct
import subprocess
import sys
import tempfile
import time

HERE = pathlib.Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location("a5q", HERE / "test-a5-qemu.py")
a5q = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(a5q)

HARNESS_LOAD = 0x70000000
DTB_ADDR = 0x81000000
PROBE_LOG = 0x7F001000
PROBE_MAGIC = 0x424F5250  # "PROB"
# The FDT magic is big-endian 0xd00dfeed; the probe reads the first word at r2
# as a little-endian load, so the same bytes read back as 0xedfe0dd0.
FDT_MAGIC = 0xEDFE0DD0


def build_probe(workdir):
    obj = workdir / "a5-loader-probe.o"
    binary = workdir / "a5-loader-probe.bin"
    subprocess.run(
        [
            "clang",
            "--target=armv7-none-eabi",
            "-march=armv7-a",
            "-mfloat-abi=soft",
            "-DUART_BASE=0x7F000000",
            f"-DPROBE_LOG_BASE={PROBE_LOG:#x}",
            "-DPROBE_WDT_SECONDS=0",
            "-c",
            str(HERE / "a5-loader-probe.S"),
            "-o",
            str(obj),
        ],
        check=True,
    )
    subprocess.run(
        [
            sys.executable,
            str(HERE / "elf-section.py"),
            ".text.start",
            str(obj),
            str(binary),
        ],
        check=True,
    )
    return binary


def field(text, name):
    marker = name.encode() + b"="
    start = text.index(marker) + len(marker)
    return int(text[start : start + 8], 16)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dtb", required=True, help="DTB to place at 0x81000000")
    parser.add_argument(
        "--entry",
        type=lambda s: int(s, 0),
        default=0x80000000,
        help="probe entry address (default 0x80000000)",
    )
    parser.add_argument("--qemu", default="qemu-system-arm")
    parser.add_argument("--cpu", default="cortex-a7")
    parser.add_argument("--timeout", type=float, default=20.0)
    parser.add_argument("--log")
    args = parser.parse_args()

    workdir = pathlib.Path(tempfile.mkdtemp(prefix="a5-probe-"))
    probe = build_probe(workdir)
    harness = a5q.build_harness(workdir, args.entry)
    dtb = pathlib.Path(args.dtb).resolve()
    port = a5q.free_port()
    log_path = pathlib.Path(args.log) if args.log else workdir / "qemu.log"

    command = [
        args.qemu,
        "-M",
        "virt,highmem=off",
        "-cpu",
        args.cpu,
        "-m",
        "2048",
        "-nographic",
        "-no-reboot",
        "-semihosting-config",
        "enable=on,target=native",
        "-gdb",
        f"tcp:127.0.0.1:{port}",
        "-S",
        "-device",
        f"loader,file={probe},addr={args.entry:#x},force-raw=on",
        "-device",
        f"loader,file={harness},addr={HARNESS_LOAD:#x},force-raw=on",
        "-device",
        f"loader,file={dtb},addr={DTB_ADDR:#x},force-raw=on",
    ]
    print("running:", " ".join(command))
    log = open(log_path, "wb")
    process = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT)
    failure = None
    rsp = None
    try:
        sock = a5q.connect(port, time.monotonic() + 30, process)
        sock.settimeout(args.timeout)
        rsp = a5q.Rsp(sock)

        rsp.cmd("Pf=00000070")  # PC = harness
        rsp.send_only("c")

        text = None
        deadline = time.monotonic() + args.timeout
        while time.monotonic() < deadline:
            time.sleep(0.2)
            rsp.interrupt()
            count, magic = struct.unpack("<II", rsp.read(PROBE_LOG, 8))
            if magic == PROBE_MAGIC and 0 < count < 4096:
                text = rsp.read(PROBE_LOG + 8, count)
                break
            rsp.send_only("c")
        if text is None:
            raise TimeoutError("the probe never published a complete report")

        print(text.decode(errors="replace").replace("\r", ""))
        assert text.startswith(b"A5PROBE @"), "wrong banner"
        assert field(text, "r0") == 0
        assert field(text, "r1") == 0xFFFFFFFF
        assert field(text, "r2") == DTB_ADDR
        assert field(text, "r3") == args.entry
        assert field(text, "ttbr0") == 0x70100000
        assert field(text, "ttbcr") == 0
        sctlr = field(text, "sctlr")
        assert sctlr & 0x1005 == 0x1005, (
            f"MMU/D-cache/I-cache not on in SCTLR {sctlr:#x}"
        )
        cpsr = field(text, "cpsr")
        assert cpsr & 0x1F == 0x13, f"CPSR mode is not SVC: {cpsr:#x}"
        assert cpsr & 0xC0 == 0xC0, f"IRQ/FIQ not masked in CPSR {cpsr:#x}"
        midr = field(text, "midr")
        assert midr >> 24 == 0x41, f"MIDR implementer is not ARM: {midr:#x}"
        assert field(text, "mpidr") & 3 == 0, "not CPU 0"
        assert field(text, "dtb") == FDT_MAGIC, (
            "the probe did not read the FDT magic at r2"
        )
        print(
            f"probe reports MMU/caches on, SCTLR={sctlr:#010x}, DTB magic at {DTB_ADDR:#x}"
        )
    except Exception as exc:  # noqa: BLE001 - report the reason
        failure = exc
    finally:
        if rsp is not None:
            try:
                rsp.cmd("k")
            except Exception:  # noqa: BLE001 - shutdown is best effort
                pass
        try:
            process.terminate()
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        log.close()

    if log_path.stat().st_size:
        print("--- emulator log ---")
        print(log_path.read_text(errors="replace").rstrip())
        print("--------------------")
    if failure is not None:
        print(f"FAIL: {failure}")
        return 1
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
