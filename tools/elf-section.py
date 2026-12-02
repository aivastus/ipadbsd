#!/usr/bin/env python3
"""Extract one section from an ELF32/ELF64 file: elf-section.py NAME FILE OUT."""

import struct
import sys


def main():
    name, path, out = sys.argv[1], sys.argv[2], sys.argv[3]
    data = open(path, "rb").read()
    is64 = data[4] == 2
    end = "<" if data[5] == 1 else ">"
    if is64:
        shoff = struct.unpack_from(end + "Q", data, 0x28)[0]
        shentsize, shnum, shstrndx = struct.unpack_from(end + "HHH", data, 0x3A)
        fmt = end + "IIQQQQIIQQ"
    else:
        shoff = struct.unpack_from(end + "I", data, 0x20)[0]
        shentsize, shnum, shstrndx = struct.unpack_from(end + "HHH", data, 0x2E)
        fmt = end + "10I"
    sections = [
        struct.unpack_from(fmt, data, shoff + i * shentsize) for i in range(shnum)
    ]
    strtab = sections[shstrndx]
    stroff = strtab[4] if not is64 else strtab[4]
    for sec in sections:
        n = sec[0]
        endname = data.index(b"\0", stroff + n)
        if data[stroff + n : endname].decode() == name:
            off, size = sec[4], sec[5]
            open(out, "wb").write(data[off : off + size])
            print(f"{name}: {size} bytes -> {out}")
            return
    sys.exit(f"section {name} not found")


if __name__ == "__main__":
    main()
