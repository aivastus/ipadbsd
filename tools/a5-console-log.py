#!/usr/bin/env python3
"""Capture the iPad's USB serial console to a timestamped log.

Once Linux (or a future NetBSD payload) is running, the iPad presents a
CDC-ACM console through its USB gadget.  On the FreeBSD tether host that is
`/dev/cuaU0`; on macOS a CDC-ACM gadget is `/dev/cu.usbmodem*`.  This script
opens the device in raw mode, copies every byte to stdout and appends it to a
log file named after the UTC start time.  It keeps the file open and reopens
the device when a boot re-enumerates it, marking the gap in the log with a
`# capture:` line, so one run can cover an entire bring-up session.

Run it where the device node lives.  From a workstation, copy it over first:

    scp tools/a5-console-log.py root@f.local:/tmp/
    ssh -t root@f.local python3 /tmp/a5-console-log.py

Useful options:

    --duration 60        stop after a minute instead of waiting for Ctrl-C
    --send ''            write a bare CR once, to jog a prompt into the log
    --log PATH           exact log path instead of ipad-console-<UTC>.log
    --quiet              do not echo the stream to stdout

Ctrl-C ends the capture cleanly and prints the byte count and log path.  The
log is written as it arrives, so it survives a killed terminal.
"""

import argparse
import errno
import os
import select
import sys
import termios
import time

LOST_ERRORS = (errno.EIO, errno.ENXIO, errno.ENODEV, errno.EBADF, errno.EPIPE)


def stamp():
    return time.strftime("%Y%m%d-%H%M%SZ", time.gmtime())


def unique(path):
    if not os.path.exists(path):
        return path
    root, ext = os.path.splitext(path)
    serial = 1
    while os.path.exists("%s-%d%s" % (root, serial, ext)):
        serial += 1
    return "%s-%d%s" % (root, serial, ext)


def open_raw(device, baud):
    fd = os.open(device, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0                      # iflag: no CR/NL or flow translation
    attrs[1] = 0                      # oflag: no output post-processing
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0                      # lflag: raw, no echo, no signals
    speed = getattr(termios, "B%d" % baud, termios.B115200)
    attrs[4] = attrs[5] = speed
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return fd


def write_all(fd, data):
    while data:
        try:
            written = os.write(fd, data)
        except BlockingIOError:
            select.select([], [fd], [], 0.5)
            continue
        data = data[written:]


def main():
    parser = argparse.ArgumentParser(
        description="Capture the iPad USB console to a timestamped log.")
    parser.add_argument("device", nargs="?", default="/dev/cuaU0",
                        help="serial device (default /dev/cuaU0)")
    parser.add_argument("--baud", type=int, default=115200,
                        help="line speed for the tty (default 115200; a "
                             "CDC-ACM link ignores it)")
    parser.add_argument("--log",
                        help="log file (default ipad-console-<UTC>.log)")
    parser.add_argument("--duration", type=float,
                        help="stop after this many seconds")
    parser.add_argument("--send", metavar="TEXT",
                        help="write TEXT and CR once after opening; an empty "
                             "TEXT sends only the CR")
    parser.add_argument("--quiet", action="store_true",
                        help="do not echo the stream to stdout")
    args = parser.parse_args()

    logpath = unique(args.log or "ipad-console-%s.log" % stamp())
    log = open(logpath, "ab", buffering=0)
    deadline = time.monotonic() + args.duration if args.duration else None
    total = 0
    fd = None
    seen = False
    sent = False
    tail = b""

    def note(text):
        nonlocal tail
        # Keep markers on their own line even when the device stream does
        # not end with a newline (a shell prompt, for instance).
        lead = b"\n" if tail and tail != b"\n" else b""
        line = lead + ("# capture: %s\n" % text).encode()
        tail = b"\n"
        log.write(line)
        if not args.quiet:
            sys.stderr.write("# capture: %s\n" % text)
            sys.stderr.flush()

    def expired():
        return deadline is not None and time.monotonic() >= deadline

    try:
        while not expired():
            if fd is None:
                try:
                    fd = open_raw(args.device, args.baud)
                except OSError as error:
                    if not seen:
                        sys.stderr.write("cannot open %s: %s\n"
                                         % (args.device, error))
                        return 1
                    time.sleep(1.0)
                    continue
                note("opened %s at %s" % (args.device, stamp()))
                seen = True
                if args.send is not None and not sent:
                    write_all(fd, args.send.encode() + b"\r")
                    sent = True

            try:
                ready, _, _ = select.select([fd], [], [], 0.5)
                if not ready:
                    continue
                data = os.read(fd, 65536)
            except OSError as error:
                if error.errno not in LOST_ERRORS:
                    raise
                data = b""

            if not data:
                note("device lost at %s; waiting for it to come back"
                     % stamp())
                os.close(fd)
                fd = None
                time.sleep(0.5)
                continue

            total += len(data)
            tail = data[-1:]
            log.write(data)
            if not args.quiet:
                sys.stdout.buffer.write(data)
                sys.stdout.buffer.flush()
    except KeyboardInterrupt:
        pass
    finally:
        if fd is not None:
            os.close(fd)
        note("stopped after %d bytes" % total)
        log.close()

    sys.stderr.write("captured %d bytes to %s\n" % (total, logpath))
    return 0


if __name__ == "__main__":
    sys.exit(main())
