#!/usr/bin/env python3
"""Run the trampoline payload in a minimal ARMv7 interpreter.

Loads the composite payload at 0x80008000 and executes until the kernel entry
(0x80000040) is reached, then checks that the destination matches the staged
kernel and that r0/r1/r2 survived.  This tests the relocation arithmetic and
overlap direction without hardware.
"""

import struct
import sys

BASE, SIZE = 0x80000000, 0x00600000
LOAD, KERNEL_OFF, PARAMS, DTB = 0x80008000, 0x1000, 0x80008FE0, 0x81000000
ENTRY = 0x80000040

mem = bytearray(SIZE)
reg = [0] * 16
pc = LOAD
flags = {"Z": 0, "C": 0}


def idx(a):
    if not BASE <= a < BASE + SIZE:
        raise SystemExit(f"access outside test RAM: {a:#x}")
    return a - BASE


def r32(a):
    return struct.unpack_from("<I", mem, idx(a))[0]


def w32(a, v):
    struct.pack_into("<I", mem, idx(a), v & 0xFFFFFFFF)


def setflags(res, carry):
    res &= 0xFFFFFFFF
    flags["Z"] = int(res == 0)
    flags["C"] = int(carry)
    return res


def cond_ok(c):
    if c == 0xE:
        return True
    if c == 0x1:
        return not flags["Z"]
    if c == 0x3:
        return not flags["C"]
    raise SystemExit(f"unsupported condition {c:#x}")


def step():
    global pc
    insn = r32(pc)
    if insn == 0xF10C00C0:  # cpsid if
        pc += 4
        return
    if insn in (0xF57FF04F, 0xF57FF06F):  # dsb, isb
        pc += 4
        return
    if (insn & 0x0F100010) == 0x0E000010:  # mcr (cache maintenance, no state here)
        pc += 4
        return
    if not cond_ok(insn >> 28):
        pc += 4
        return
    if (insn & 0x0FFF0000) == 0x01A00000:  # mov rd, rm
        reg[(insn >> 12) & 15] = reg[insn & 15]
    elif (insn & 0x0FFF0000) == 0x028F0000:  # add rd, pc, #imm
        reg[(insn >> 12) & 15] = pc + 8 + (insn & 0xFF)
    elif (insn & 0x0FE00000) == 0x03C00000:  # bic rd, rn, #imm
        rn, rd, imm = (insn >> 16) & 15, (insn >> 12) & 15, insn & 0xFF
        reg[rd] = reg[rn] & ~imm
    elif (insn & 0x0FE00000) == 0x02800000:  # add rd, rn, #imm
        rn, rd, imm = (insn >> 16) & 15, (insn >> 12) & 15, insn & 0xFF
        reg[rd] = ((pc + 8 if rn == 15 else reg[rn]) + imm) & 0xFFFFFFFF
    elif (insn & 0x0FE00FF0) == 0x00800000:  # add rd, rn, rm
        rn, rd, rm = (insn >> 16) & 15, (insn >> 12) & 15, insn & 15
        reg[rd] = (reg[rn] + reg[rm]) & 0xFFFFFFFF
    elif (insn & 0x0FF00000) in (0x03000000, 0x03400000):  # movw / movt
        rd = (insn >> 12) & 15
        imm = (((insn >> 16) & 0xF) << 12) | (insn & 0xFFF)
        if (insn & 0x0FF00000) == 0x03000000:
            reg[rd] = imm
        else:
            reg[rd] = (reg[rd] & 0xFFFF) | (imm << 16)
    elif (insn & 0x0C000000) == 0x04000000:  # ldr/str, immediate
        P, U, W, L = (
            (insn >> 24) & 1,
            (insn >> 23) & 1,
            (insn >> 21) & 1,
            (insn >> 20) & 1,
        )
        rn, rd, off = (insn >> 16) & 15, (insn >> 12) & 15, insn & 0xFFF
        offset_addr = (reg[rn] + off if U else reg[rn] - off) & 0xFFFFFFFF
        access_addr = offset_addr if P else reg[rn]
        if L:
            reg[rd] = r32(access_addr)
        else:
            w32(access_addr, reg[rd])
        if not P or W:
            reg[rn] = offset_addr
    elif (insn & 0x0E000000) == 0x08000000:  # ldm/stm ia
        L, rn, wb = (insn >> 20) & 1, (insn >> 16) & 15, (insn >> 21) & 1
        addr, regs = reg[rn], insn & 0xFFFF
        for i in range(16):
            if regs & (1 << i):
                if L:
                    reg[i] = r32(addr)
                else:
                    w32(addr, reg[i])
                addr += 4
        if wb:
            reg[rn] = addr
    elif (insn & 0x0FF0F000) == 0x01500000:  # cmp rn, rm
        rn, rm = (insn >> 16) & 15, insn & 15
        setflags(reg[rn] - reg[rm], reg[rn] >= reg[rm])
    elif (insn & 0x0FF00000) == 0x02500000:  # subs rd, rn, #imm
        rn, rd, imm = (insn >> 16) & 15, (insn >> 12) & 15, insn & 0xFF
        reg[rd] = setflags(reg[rn] - imm, reg[rn] >= imm)
    elif (insn & 0x0E000000) == 0x0A000000:  # b
        off = insn & 0xFFFFFF
        if off & 0x800000:
            off -= 0x1000000
        pc = (pc + 8 + (off << 2)) & 0xFFFFFFFF
        return
    elif (insn & 0x0FFFFFF0) == 0x012FFF10:  # bx rm
        pc = reg[insn & 15] & ~1
        return
    else:
        raise SystemExit(f"unsupported instruction {insn:#010x} at {pc:#x}")
    pc += 4


def main():
    payload = open(sys.argv[1], "rb").read()
    mem[idx(LOAD) : idx(LOAD) + len(payload)] = payload
    magic, src, dst, length = struct.unpack_from("<IIII", mem, idx(PARAMS))
    kernel = bytes(payload[KERNEL_OFF : KERNEL_OFF + length])
    reg[0], reg[1], reg[2] = 0, 0xFFFFFFFF, DTB
    history = []
    for _ in range(4_000_000):
        if pc == ENTRY:
            break
        history.append((pc, r32(pc)))
        del history[:-12]
        step()
        if not (
            0x80008000 <= pc < 0x80008080
            or 0x80400000 <= pc < 0x80400080
            or pc == ENTRY
        ):
            print("left known code ranges, last steps:")
            for hpc, hinsn in history:
                print(f"  pc={hpc:#010x} insn={hinsn:#010x}")
            raise SystemExit(f"pc={pc:#x}")
    else:
        raise SystemExit(f"never reached entry; pc={pc:#x}")
    got = bytes(mem[idx(dst) : idx(dst) + length])
    print(
        f"payload {len(payload)} bytes; params magic={magic:#x} src={src:#x} dst={dst:#x} len={length}"
    )
    print("relocated image matches:", got == kernel)
    print(f"entry regs: r0={reg[0]:#x} r1={reg[1]:#x} r2={reg[2]:#x}")
    if got != kernel or (reg[0], reg[1], reg[2]) != (0, 0xFFFFFFFF, DTB):
        raise SystemExit("FAIL")
    print("PASS")


if __name__ == "__main__":
    main()
