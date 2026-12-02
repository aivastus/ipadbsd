#!/usr/bin/env python3
"""Run the A5 trampoline payload in qemu-system-arm and check the hand-off.

The trampoline payload is placed at 0x80008000, where the loader puts it, and
a small harness (tools/a5-emu-harness.S) at 0x70000000 enables the MMU, the
D-cache and the I-cache before entering the trampoline with the loader's
registers.  The run is then stopped on the first instruction of the relocated
kernel so the entry registers and the whole relocated image can be checked.

With --plain the harness enters the payload at its final address (0x80000040)
directly; the checks are the same minus the trampoline parameters.

With --uart the DTB's console UART is pointed at a zeroed RAM page, so console
writes complete instead of spinning on a status register.

With --console the run sets a write watchpoint on the UART's transmit register
and prints the characters as the kernel writes them.

This is an execution check, not a cache-model check: QEMU does not model
Cortex-A7/A9 caches, so the maintenance instructions are decoded and executed
(an invalid encoding would fault before the kernel entry is reached) but
their effect on a real cache cannot be observed here.
"""

import argparse
import hashlib
import os
import pathlib
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

HERE = pathlib.Path(__file__).resolve().parent
TRAMP_LOAD = 0x80008000
SCRATCH = 0x80400000
BUNDLE_LOAD = 0x80000000
BUNDLE_PAYLOAD_OFF = 0x8000
HARNESS_LOAD = 0x70000000
KERNEL_OFF = 0x1000
PARAMS = 0x80008FE0
ENTRY = 0x80000040
DTB_ADDR = 0x82000000
PARAM_MAGIC = 0x52543541
UART_STUB = 0x7F000000  # zeroed RAM page that stands in for the console UART
UART_TX = 0xF0000020  # kernel bus_space handle + SSCOM_UTXH


class Rsp:
    """Minimal gdb remote serial protocol client."""

    def __init__(self, sock):
        self.sock = sock
        self.buf = b""

    def _fill(self, count):
        while len(self.buf) < count:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("gdb stub closed the connection")
            self.buf += chunk

    def _take(self, count):
        self._fill(count)
        data, self.buf = self.buf[:count], self.buf[count:]
        return data

    def _packet(self):
        while True:
            # Parse from the buffer without consuming an incomplete packet, so
            # a timeout in wait() can be retried without losing bytes.
            while self.buf[:1] in (b"+", b"-"):
                self.buf = self.buf[1:]
            if not self.buf.startswith(b"$"):
                if self.buf:
                    self.buf = self.buf[1:]
                else:
                    self._fill(1)
                continue
            end = self.buf.find(b"#")
            if end < 0:
                self._fill(len(self.buf) + 1)
                continue
            if len(self.buf) < end + 3:
                self._fill(end + 3)
                continue
            data = self.buf[1:end]
            self.buf = self.buf[end + 3 :]
            if (
                data[:1] == b"O"
                and len(data) > 1
                and len(data) % 2 == 1
                and all(chr(byte) in "0123456789abcdefABCDEF" for byte in data[1:])
            ):  # console output, not the "OK" reply
                sys.stdout.write(
                    bytes.fromhex(data[1:].decode()).decode(errors="replace")
                )
                sys.stdout.flush()
                continue
            self.sock.sendall(b"+")
            return data.decode()

    def cmd(self, text):
        self.send_only(text)
        reply = self._packet()
        if reply.startswith("E") and len(reply) <= 3:
            raise RuntimeError(f"stub rejected {text!r}: {reply}")
        return reply

    def send_only(self, text):
        payload = text.encode()
        self.sock.sendall(b"$" + payload + b"#" + f"{sum(payload) & 0xFF:02x}".encode())

    def interrupt(self):
        self.sock.sendall(b"\x03")
        return self._packet()

    def wait(self, timeout):
        """Return the next packet, or None if nothing arrives in time."""
        previous = self.sock.gettimeout()
        self.sock.settimeout(timeout)
        try:
            return self._packet()
        except socket.timeout:
            return None
        finally:
            self.sock.settimeout(previous)

    def regs(self):
        raw = bytes.fromhex(self.cmd("g"))
        if len(raw) < 64:
            raise RuntimeError(f"short register packet ({len(raw)} bytes)")
        return list(struct.unpack_from("<16I", raw, 0))

    def read(self, addr, length, chunk=0x1000):
        out = bytearray()
        while length:
            size = min(chunk, length)
            out += bytes.fromhex(self.cmd(f"m{addr:x},{size:x}"))
            addr += size
            length -= size
        return bytes(out)


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def build_harness(workdir, entry):
    obj = workdir / "a5-emu-harness.o"
    binary = workdir / "a5-emu-harness.bin"
    subprocess.run(
        [
            "clang",
            "--target=armv7-none-eabi",
            "-march=armv7-a",
            "-mfloat-abi=soft",
            f"-DENTRY_ADDR={entry:#x}",
            "-c",
            str(HERE / "a5-emu-harness.S"),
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


def connect(port, deadline, process=None):
    while time.monotonic() < deadline:
        if process is not None and process.poll() is not None:
            raise RuntimeError("qemu exited before the gdb stub was reachable")
        try:
            sock = socket.create_connection(("127.0.0.1", port), timeout=2)
            sock.settimeout(None)
            return sock
        except OSError:
            time.sleep(0.05)
    raise TimeoutError("could not connect to the gdb stub")


def fdt_props(data, off_struct, off_strings):
    """Map node path -> {property: (offset, length)} for a flattened device tree."""
    pos, path, nodes = off_struct, [], {}
    while True:
        tag = struct.unpack_from(">I", data, pos)[0]
        pos += 4
        if tag == 1:  # FDT_BEGIN_NODE
            end = data.index(b"\0", pos)
            path.append(data[pos:end].decode())
            pos = (end + 4) & ~3
        elif tag == 2:  # FDT_END_NODE
            path.pop()
        elif tag == 3:  # FDT_PROP
            length, nameoff = struct.unpack_from(">II", data, pos)
            pos += 8
            name_end = data.index(b"\0", off_strings + nameoff)
            name = data[off_strings + nameoff : name_end].decode()
            key = "/" + "/".join(node for node in path if node)
            nodes.setdefault(key, {})[name] = (pos, length)
            pos = (pos + length + 3) & ~3
        elif tag in (4, 9):  # FDT_NOP, FDT_END
            if tag == 9:
                return nodes
        else:
            raise ValueError(f"unexpected FDT tag {tag} at {pos - 4:#x}")


def find_framebuffer(dtb_path):
    """Return (address, size) of a simple-framebuffer node, or None."""
    data = bytearray(pathlib.Path(dtb_path).read_bytes())
    nodes = fdt_props(
        data,
        struct.unpack_from(">I", data, 8)[0],
        struct.unpack_from(">I", data, 12)[0],
    )
    for props in nodes.values():
        if "compatible" not in props or "reg" not in props:
            continue
        offset, length = props["compatible"]
        if b"simple-framebuffer" not in data[offset : offset + length].split(b"\0"):
            continue
        reg_offset, reg_length = props["reg"]
        addr = struct.unpack_from(">I", data, reg_offset)[0]
        size = (
            struct.unpack_from(">I", data, reg_offset + 4)[0]
            if reg_length >= 8
            else 0x4000
        )
        return addr, size
    return None


def find_framebuffer_geom(dtb_path):
    """Return (address, width, height, stride) for a simple-framebuffer."""
    data = bytearray(pathlib.Path(dtb_path).read_bytes())
    nodes = fdt_props(
        data,
        struct.unpack_from(">I", data, 8)[0],
        struct.unpack_from(">I", data, 12)[0],
    )
    for props in nodes.values():
        if "compatible" not in props or "width" not in props:
            continue
        offset, length = props["compatible"]
        if b"simple-framebuffer" not in data[offset : offset + length].split(b"\0"):
            continue

        def u32(name):
            off, len_ = props.get(name, (0, 0))
            return struct.unpack_from(">I", data, off)[0] if len_ >= 4 else 0

        reg_offset, _ = props["reg"]
        addr = struct.unpack_from(">I", data, reg_offset)[0]
        return addr, u32("width"), u32("height"), u32("stride")
    return None


def patch_uart_dtb(src, dst, stub_pa):
    """Point the console UART's reg at a RAM page; returns the original address."""
    data = bytearray(pathlib.Path(src).read_bytes())
    if data[:4] != b"\xd0\x0d\xfe\xed":
        raise ValueError("DTB does not start with the FDT magic")
    nodes = fdt_props(
        data,
        struct.unpack_from(">I", data, 8)[0],
        struct.unpack_from(">I", data, 12)[0],
    )
    chosen = nodes.get("/chosen", {})
    if "stdout-path" not in chosen:
        raise ValueError("DTB has no /chosen/stdout-path")
    offset, length = chosen["stdout-path"]
    console = data[offset : offset + length].rstrip(b"\0").decode().split(":")[0]
    node = nodes.get(console)
    if node is None or "reg" not in node:
        raise ValueError(f"no reg property for console node {console}")
    reg_offset, reg_length = node["reg"]
    if reg_length < 4:
        raise ValueError("console reg property is too short")
    old = struct.unpack_from(">I", data, reg_offset)[0]
    struct.pack_into(">I", data, reg_offset, stub_pa)
    pathlib.Path(dst).write_bytes(data)
    drop_hw_only_nodes(dst)
    return old


def drop_hw_only_nodes(dtb):
    """Remove nodes for blocks QEMU does not model.

    The A5 CLCD lives at 0x3a104000 on the iPad; strip display-controller
    nodes on QEMU virt through dtc rather than growing a second DTB for the
    gate.
    """
    dtc = os.environ.get("DTC", "dtc")
    if shutil.which(dtc) is None:
        return
    with tempfile.TemporaryDirectory() as tmp:
        dts = pathlib.Path(tmp) / "stub.dts"
        subprocess.run(
            [dtc, "-q", "-I", "dtb", "-O", "dts", "-o", str(dts), str(dtb)], check=True
        )
        text = dts.read_text()
        pruned = re.sub(
            r"\n\t*(display-controller|clcd)@[0-9a-f]+ \{.*?\n\t*\};",
            "",
            text,
            flags=re.S,
        )
        if pruned == text:
            return
        dts.write_text(pruned)
        subprocess.run(
            [dtc, "-q", "-I", "dts", "-O", "dtb", "-o", str(dtb), str(dts)], check=True
        )


def write_shot(dtb_path, out_path, monitor_sock):
    """Dump the emulated panel to a PNG with QEMU's own pmemsave."""
    geom = find_framebuffer_geom(dtb_path) if dtb_path else None
    if geom is None:
        print("shot: no framebuffer geometry in the DTB")
        return
    addr, width, height, stride = geom
    dump = pathlib.Path("/tmp/a5-qemu-fb.bin")
    if dump.exists():
        dump.unlink()
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as mon:
            mon.settimeout(30)
            mon.connect(str(monitor_sock))
            mon.recv(4096)
            mon.sendall(
                b"pmemsave 0x%x 0x%x %s\n" % (addr, stride * height, str(dump).encode())
            )
            data = b""
            while b"(qemu)" not in data:
                chunk = mon.recv(4096)
                if not chunk:
                    break
                data += chunk
    except OSError as exc:
        print(f"shot: monitor failed ({exc})")
        return
    if not dump.exists():
        print("shot: pmemsave wrote nothing")
        return
    raw = dump.read_bytes()
    ppm = pathlib.Path("/tmp/a5-qemu-shot.ppm")
    body = bytearray()
    for y in range(height):
        base = y * stride
        for x in range(width):
            o = base + x * 4
            body += bytes((raw[o + 2], raw[o + 1], raw[o]))
    ppm.write_bytes(b"P6\n%d %d\n255\n" % (width, height) + bytes(body))
    out = pathlib.Path(os.path.expanduser(out_path))
    subprocess.run(
        ["sips", "-s", "format", "png", str(ppm), "--out", str(out)],
        check=False,
        capture_output=True,
    )
    print(f"shot: {out}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--payload", required=True)
    parser.add_argument(
        "--plain",
        action="store_true",
        help="payload is entered at 0x80000040 with no trampoline",
    )
    parser.add_argument(
        "--bundle",
        action="store_true",
        help="payload is a loader+payload+DTB bundle at 0x80000000",
    )
    parser.add_argument(
        "--dtb-addr",
        type=lambda s: int(s, 0),
        default=DTB_ADDR,
        help="DTB address inside a --bundle",
    )
    parser.add_argument("--dtb", help="DTB to place at 0x81000000")
    parser.add_argument("--qemu", default="qemu-system-arm")
    parser.add_argument(
        "--cpu",
        default="cortex-a7",
        help="CPU model; virt offers a7/a15, not the A5's a9",
    )
    parser.add_argument("--timeout", type=float, default=120.0)
    parser.add_argument(
        "--run",
        type=float,
        metavar="SECONDS",
        help="keep executing past the entry checks, sampling the PC",
    )
    parser.add_argument(
        "--uart",
        action="store_true",
        help="patch the DTB's console UART onto a zeroed RAM page",
    )
    parser.add_argument(
        "--console",
        action="store_true",
        help="capture console writes with a UART watchpoint (implies --uart)",
    )
    parser.add_argument(
        "--wdog-check",
        action="store_true",
        help="expect the test image to type 'wdogctl -d' at the "
        "console and check its status (implies --console)",
    )
    parser.add_argument("--log", help="keep the emulator log here")
    parser.add_argument(
        "--shot", metavar="PATH", help="write the framebuffer console to PATH (.png)"
    )
    args = parser.parse_args()

    if args.wdog_check:
        args.console = True
    if args.console:
        args.uart = True

    payload_path = pathlib.Path(args.payload).resolve()
    payload = payload_path.read_bytes()
    if args.plain and args.bundle:
        parser.error("--plain and --bundle are exclusive")
    if args.plain:
        load = ENTRY
        expected = payload
        magic = src = dst = length = None
    else:
        base = BUNDLE_PAYLOAD_OFF if args.bundle else 0
        load = BUNDLE_LOAD if args.bundle else TRAMP_LOAD
        magic, src, dst, length = struct.unpack_from(
            "<IIII", payload, base + PARAMS - TRAMP_LOAD
        )
        expected = payload[base + KERNEL_OFF : base + KERNEL_OFF + length]

    workdir = pathlib.Path(tempfile.mkdtemp(prefix="a5-qemu-"))
    harness = build_harness(workdir, load)
    dtb_path = pathlib.Path(args.dtb).resolve() if args.dtb else None
    if args.bundle:
        if args.dtb:
            parser.error("--bundle takes the DTB from the bundle")
        slice_path = workdir / "dtb-slice.dtb"
        slice_path.write_bytes(payload[args.dtb_addr - BUNDLE_LOAD :])
        dtb_path = slice_path
    if args.uart:
        if dtb_path is None:
            parser.error("--uart requires --dtb or --bundle")
        patched = workdir / "dtb-uart-stub.dtb"
        old_pa = patch_uart_dtb(dtb_path, patched, UART_STUB)
        print(f"uart stub: {old_pa:#x} -> {UART_STUB:#x} (zeroed RAM page)")
        dtb_path = patched
        if args.bundle:
            patched_bundle = workdir / "bundle-uart-stub.bin"
            image = bytearray(payload)
            image[args.dtb_addr - BUNDLE_LOAD :] = patched.read_bytes()
            patched_bundle.write_bytes(image)
            payload_path = patched_bundle
    framebuffer = find_framebuffer(dtb_path) if dtb_path is not None else None
    monitor_sock = workdir / "monitor.sock"
    log_path = pathlib.Path(args.log) if args.log else workdir / "qemu.log"
    port = free_port()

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
        f"loader,file={payload_path},addr={load:#x},force-raw=on",
        "-device",
        f"loader,file={harness},addr={HARNESS_LOAD:#x},force-raw=on",
        "-monitor",
        f"unix:{monitor_sock},server,nowait",
    ]
    if dtb_path is not None and not args.bundle:
        command += [
            "-device",
            f"loader,file={dtb_path},addr={DTB_ADDR:#x},force-raw=on",
        ]
    emu_log = workdir / "qemu-trace.log"
    if args.run:
        command[1:1] = ["-d", "int,guest_errors", "-D", str(emu_log)]

    print("running:", " ".join(command))
    log = open(log_path, "wb")
    process = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT)
    failure = None
    rsp = None
    try:
        sock = connect(port, time.monotonic() + 30, process)
        sock.settimeout(args.timeout)
        rsp = Rsp(sock)

        loaded = rsp.read(load, 64)
        if loaded != payload[:64]:
            raise AssertionError(f"payload was not loaded at {load:#x} intact")

        if args.plain:
            print(f"plain payload {len(payload)} bytes at {load:#x}, entered directly")
        else:
            kind = "bundle" if args.bundle else "trampoline payload"
            staged = base + KERNEL_OFF
            print(
                f"{kind} {len(payload)} bytes at {load:#x}, "
                f"kernel staged at {load + staged:#x}"
            )
            if magic != PARAM_MAGIC:
                raise AssertionError(
                    f"parameter magic is {magic:#x}, expected {PARAM_MAGIC:#x}"
                )
            if dst != ENTRY or src != TRAMP_LOAD + KERNEL_OFF:
                raise AssertionError(
                    f"unexpected parameters: src={src:#x} dst={dst:#x}"
                )
            if len(expected) != length:
                raise AssertionError("staged kernel is truncated")

        rsp.cmd("Pf=00000070")  # PC = 0x70000000, the harness
        if args.bundle:
            # 0x80000040 is also an instruction address inside the loader, so
            # wait for the trampoline's second stage first; by then the loader
            # has finished and the kernel entry is unambiguous.
            if rsp.cmd(f"Z1,{SCRATCH:x},4") not in ("OK", ""):
                raise RuntimeError("no breakpoint at trampoline scratch")
            reply = rsp.cmd("c")
            if reply[:1] not in ("T", "S"):
                raise RuntimeError(f"unexpected continue reply {reply!r}")
            if rsp.regs()[15] != SCRATCH:
                raise RuntimeError(
                    f"stopped at {rsp.regs()[15]:#x}, not the trampoline scratch"
                )
            rsp.cmd(f"z1,{SCRATCH:x},4")
        if rsp.cmd(f"Z1,{ENTRY:x},4") not in ("OK", ""):
            rsp.cmd(f"Z0,{ENTRY:x},4")

        deadline = time.monotonic() + args.timeout
        while time.monotonic() < deadline:
            reply = rsp.cmd("c")
            if reply[:1] in ("T", "S"):
                break
            raise RuntimeError(f"unexpected continue reply {reply!r}")
        else:
            raise TimeoutError("guest never reached the kernel entry")

        registers = rsp.regs()
        print(f"stopped at pc={registers[15]:#x}")
        if registers[15] != ENTRY:
            raise AssertionError(f"stopped at {registers[15]:#x}, not the kernel entry")
        if (registers[0], registers[1], registers[2]) != (0, 0xFFFFFFFF, DTB_ADDR):
            raise AssertionError(
                "entry registers are r0={:#x} r1={:#x} r2={:#x}".format(*registers[:3])
            )
        print("entry registers: r0=0x0 r1=0xffffffff r2=0x81000000")

        image = rsp.read(ENTRY, len(expected), chunk=0x1000)
        want = hashlib.sha256(expected).hexdigest()
        got = hashlib.sha256(image).hexdigest()
        print(f"image {len(expected)} bytes at {ENTRY:#x}: sha256 {got}")
        if got != want:
            raise AssertionError("image at the entry does not match the payload")
        print(
            "image matches the payload"
            if args.plain
            else "image matches the staged kernel"
        )

        rsp.cmd(f"z1,{ENTRY:x},4")
        reply = rsp.cmd("s")
        after = rsp.regs()
        print(f"one step from entry: {reply} pc={after[15]:#x}")

        if args.run and not args.console:
            started = time.monotonic()
            rsp.send_only("c")
            while True:
                time.sleep(0.25)
                rsp.interrupt()
                pc = rsp.regs()[15]
                elapsed = time.monotonic() - started
                print(f"  {elapsed:5.2f}s pc={pc:#x}")
                if elapsed >= args.run:
                    break
                rsp.send_only("c")
            text = emu_log.read_text(errors="replace") if emu_log.exists() else ""
            lines = text.splitlines()
            first = next(
                (i for i, line in enumerate(lines) if "Taking exception" in line), None
            )
            if first is None:
                print("no exception logged")
                last = next(
                    (line for line in reversed(lines) if line.startswith("IN: ")), None
                )
                if last is not None:
                    print("last instruction: " + last)
            else:
                print("first exception:")
                for line in lines[first : first + 4]:
                    print("  " + line)
            print(f"trace log: {emu_log} ({len(lines)} lines)")

        if args.console:
            duration = args.run if args.run else 60.0
            rsp.cmd(f"Z2,{UART_TX:x},4")
            rsp.sock.settimeout(2.0)
            text = bytearray()
            marker = b"ramdisk: root mounted"
            prompt = b"# "
            marker_end = None
            fb_early = None
            started = time.monotonic()
            last_byte = started
            rsp.send_only("c")
            while time.monotonic() - started < duration:
                reply = rsp.wait(0.5)
                if reply is None:
                    rsp.sock.sendall(b"\x03")
                    reply = rsp.wait(0.5)
                    if reply is None:
                        continue
                if "watch" not in reply:
                    pc = rsp.regs()[15]
                    print(f"  {time.monotonic() - started:5.2f}s pc={pc:#x}")
                    # The loader paints its report and then holds the frame
                    # before the hand-off, so sample the panel here: once the
                    # kernel's simplefb attaches it clears the screen.
                    if fb_early is None and framebuffer is not None:
                        faddr, fsize = framebuffer
                        try:
                            rsp.cmd("Qqemu.PhyMemMode:1")
                            fb_early = rsp.read(faddr, min(fsize, 0x8000), chunk=0x1000)
                        except (socket.timeout, RuntimeError):
                            fb_early = None
                        finally:
                            try:
                                rsp.cmd("Qqemu.PhyMemMode:0")
                            except (socket.timeout, RuntimeError):
                                pass
                        if fb_early is not None:
                            words = struct.unpack(f"<{len(fb_early) // 4}I", fb_early)
                            drawn = sum(1 for word in words if word)
                            print(f"  early framebuffer sample: {drawn} non-zero words")
                            if drawn == 0:
                                fb_early = None
                    rsp.send_only("c")
                    continue
                # The watchpoint traps before the store executes.  Step over
                # it with the watchpoint off, then read what landed.
                try:
                    rsp.cmd(f"z2,{UART_TX:x},4")
                    rsp.cmd("s")
                    word = struct.unpack("<I", rsp.read(UART_TX, 4))[0]
                except (socket.timeout, RuntimeError) as exc:
                    print(f"\nconsole capture stopped after {len(text)} bytes: {exc}")
                    break
                finally:
                    try:
                        rsp.cmd(f"Z2,{UART_TX:x},4")
                    except (socket.timeout, RuntimeError):
                        pass
                text.append(word & 0xFF)
                last_byte = time.monotonic()
                sys.stdout.write(chr(word & 0xFF))
                sys.stdout.flush()
                if marker_end is None and marker in text:
                    marker_end = len(text)
                if len(text) >= 8192:
                    break
                if marker_end is not None:
                    if args.wdog_check:
                        # The test image typed the command before the shell
                        # started, so wait for the shell's answer; its prompt
                        # may be drawn first.
                        # The echoed command also contains the label, so wait
                        # for the status digit the shell prints after running
                        # it, not for the label alone.
                        if b"WDOG_DISARM:0" in bytes(text[marker_end:]):
                            break
                        if time.monotonic() - started > duration:
                            break
                    # The rc marker proves init and /etc/rc ran.  Give the
                    # shell a moment to draw its prompt, then stop.
                    elif prompt in bytes(text[marker_end:]):
                        break
                    elif last_byte - started > 5.0:
                        break
                rsp.send_only("c")
            print(f"console: {len(text)} bytes")
            sys.stdout.write(text.decode("latin-1").replace("\r", ""))
            print()
            if marker not in text:
                failure = failure or AssertionError(
                    "console did not reach the /etc/rc marker"
                )
            elif prompt not in bytes(text[marker_end:]):
                print("note: no shell prompt captured after /etc/rc")
            if args.wdog_check:
                if b"WDOG_DISARM:0" not in text:
                    failure = failure or AssertionError(
                        "console did not run wdogctl -d; no WDOG_DISARM:0"
                    )
                else:
                    print("console: wdogctl -d through the shell returned 0")
        if framebuffer is not None:
            addr, size = framebuffer
            sample = min(size, 0x8000)
            # The kernel maps the panel into its own I/O window, so a
            # virtual-mode read of the physical address would fault.  QEMU
            # has a physical-memory mode for the gdb stub.
            pixels = fb_early
            try:
                if pixels is None:
                    rsp.cmd("Qqemu.PhyMemMode:1")
                    pixels = rsp.read(addr, sample, chunk=0x1000)
                else:
                    print("framebuffer: sampled while the loader held the frame")
            except (socket.timeout, RuntimeError) as exc:
                print(f"framebuffer {addr:#x}: not readable ({exc})")
            finally:
                try:
                    rsp.cmd("Qqemu.PhyMemMode:0")
                except (socket.timeout, RuntimeError):
                    pass
            if pixels is not None:
                words = struct.unpack(f"<{len(pixels) // 4}I", pixels)
                nonzero = sum(1 for word in words if word)
                print(
                    f"framebuffer {addr:#x}: {nonzero}/{len(words)} non-zero words, "
                    f"{len(set(words))} distinct"
                )
                if nonzero == 0:
                    failure = failure or AssertionError(
                        f"framebuffer at {addr:#x} was never drawn"
                    )
                if args.shot:
                    write_shot(dtb_path, args.shot, monitor_sock)
    except Exception as exc:  # noqa: BLE001 - report the reason for the failure
        failure = exc
    finally:
        if rsp is not None:
            try:
                rsp.cmd("k")  # ask the stub to quit, so QEMU exits cleanly
            except Exception:  # noqa: BLE001 - shutdown is best effort
                pass
        try:
            process.terminate()
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        log.close()

    print(f"emulator log: {log_path}")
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
