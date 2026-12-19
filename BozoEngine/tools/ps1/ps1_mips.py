#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
"""R3000A (MIPS I) decoder and disassembler, plus PS-X EXE loading (BozoEngine's PS1 target).

Written from the MIPS I instruction set (R3000 architecture manuals) and the GTE command list in the public psx-spx
hardware notes. Covers every MIPS I opcode, COP0 (mfc0/mtc0/rfe) and COP2 (GTE: mfc2/mtc2/cfc2/ctc2/lwc2/swc2 and
the commands). Unknown words decode as op "?".

  python ps1_mips.py <exe> [start] [count]     disassemble (addresses in guest space)
"""
import struct
import sys

REG = ["zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
       "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"]

GTE_CMDS = {0x01: "rtps", 0x06: "nclip", 0x0C: "op", 0x10: "dpcs", 0x11: "intpl", 0x12: "mvmva", 0x13: "ncds",
            0x14: "cdp", 0x16: "ncdt", 0x1B: "nccs", 0x1C: "cc", 0x1E: "ncs", 0x20: "nct", 0x28: "sqr",
            0x29: "dcpl", 0x2A: "dpct", 0x2D: "avsz3", 0x2E: "avsz4", 0x30: "rtpt", 0x3D: "gpf", 0x3E: "gpl",
            0x3F: "ncct"}

SPECIAL = {0x00: "sll", 0x02: "srl", 0x03: "sra", 0x04: "sllv", 0x06: "srlv", 0x07: "srav", 0x08: "jr",
           0x09: "jalr", 0x0C: "syscall", 0x0D: "break", 0x10: "mfhi", 0x11: "mthi", 0x12: "mflo", 0x13: "mtlo",
           0x18: "mult", 0x19: "multu", 0x1A: "div", 0x1B: "divu", 0x20: "add", 0x21: "addu", 0x22: "sub",
           0x23: "subu", 0x24: "and", 0x25: "or", 0x26: "xor", 0x27: "nor", 0x2A: "slt", 0x2B: "sltu"}

PRIMARY = {0x02: "j", 0x03: "jal", 0x04: "beq", 0x05: "bne", 0x06: "blez", 0x07: "bgtz", 0x08: "addi",
           0x09: "addiu", 0x0A: "slti", 0x0B: "sltiu", 0x0C: "andi", 0x0D: "ori", 0x0E: "xori", 0x0F: "lui",
           0x20: "lb", 0x21: "lh", 0x22: "lwl", 0x23: "lw", 0x24: "lbu", 0x25: "lhu", 0x26: "lwr", 0x28: "sb",
           0x29: "sh", 0x2A: "swl", 0x2B: "sw", 0x2E: "swr", 0x32: "lwc2", 0x3A: "swc2"}

LOADS = {"lb", "lh", "lwl", "lw", "lbu", "lhu", "lwr"}
STORES = {"sb", "sh", "swl", "sw", "swr"}
BRANCHES = {"beq", "bne", "blez", "bgtz", "bltz", "bgez", "bltzal", "bgezal"}


class Ins:
    __slots__ = ("addr", "word", "op", "rs", "rt", "rd", "sa", "imm", "simm", "target", "funct", "cop")

    def __init__(self, addr, w):
        self.addr, self.word = addr, w
        o = w >> 26
        self.rs, self.rt, self.rd = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
        self.sa, self.funct = (w >> 6) & 31, w & 63
        self.imm = w & 0xFFFF
        self.simm = self.imm - 0x10000 if self.imm & 0x8000 else self.imm
        self.target = None
        self.cop = None
        if o == 0:
            self.op = SPECIAL.get(self.funct, "?")
            if w == 0:
                self.op = "nop"
        elif o == 1:
            self.op = {0x00: "bltz", 0x01: "bgez", 0x10: "bltzal", 0x11: "bgezal"}.get(self.rt, "?")
        elif o in (2, 3):
            self.op = PRIMARY[o]
            self.target = ((addr + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2)
        elif o in (0x10, 0x12):  # COP0 / COP2
            self.cop = o - 0x10
            if w & (1 << 25):
                if o == 0x10:
                    self.op = "rfe" if self.funct == 0x10 else "cop0?"
                else:
                    self.op = "gte." + GTE_CMDS.get(self.funct, f"?{self.funct:02x}")
            else:
                self.op = {0: "mfc", 2: "cfc", 4: "mtc", 6: "ctc"}.get(self.rs, "cop?") + str(self.cop)
        else:
            self.op = PRIMARY.get(o, "?")
        if self.op in BRANCHES:
            self.target = (addr + 4 + (self.simm << 2)) & 0xFFFFFFFF

    def __str__(self):
        op, r = self.op, REG
        if op == "nop":
            a = ""
        elif op in ("j", "jal"):
            a = f"{self.target:08x}"
        elif op in ("beq", "bne"):
            a = f"{r[self.rs]}, {r[self.rt]}, {self.target:08x}"
        elif op in BRANCHES:
            a = f"{r[self.rs]}, {self.target:08x}"
        elif op in LOADS or op in STORES:
            a = f"{r[self.rt]}, {self.simm}({r[self.rs]})"
        elif op in ("lwc2", "swc2"):
            a = f"gte{self.rt}, {self.simm}({r[self.rs]})"
        elif op == "lui":
            a = f"{r[self.rt]}, 0x{self.imm:04x}"
        elif op in ("andi", "ori", "xori"):
            a = f"{r[self.rt]}, {r[self.rs]}, 0x{self.imm:04x}"
        elif op in ("addi", "addiu", "slti", "sltiu"):
            a = f"{r[self.rt]}, {r[self.rs]}, {self.simm}"
        elif op in ("sll", "srl", "sra"):
            a = f"{r[self.rd]}, {r[self.rt]}, {self.sa}"
        elif op in ("jr",):
            a = r[self.rs]
        elif op == "jalr":
            a = f"{r[self.rd]}, {r[self.rs]}"
        elif op in ("mfhi", "mflo"):
            a = r[self.rd]
        elif op in ("mthi", "mtlo"):
            a = r[self.rs]
        elif op in ("mult", "multu", "div", "divu"):
            a = f"{r[self.rs]}, {r[self.rt]}"
        elif op in ("syscall", "break"):
            a = f"0x{(self.word >> 6) & 0xFFFFF:x}"
        elif op[:3] in ("mfc", "mtc", "cfc", "ctc"):
            a = f"{r[self.rt]}, ${self.rd}"
        elif op.startswith("gte."):
            a = f"0x{self.word & 0x1FFFFFF:07x}"
        elif op in SPECIAL.values():
            a = f"{r[self.rd]}, {r[self.rs]}, {r[self.rt]}"
        else:
            a = f"{self.word:08x}"
        return f"{self.addr:08x}: {self.word:08x}  {op:8s}{a}"

    @property
    def is_load(self):
        return self.op in LOADS or self.op in ("mfc0", "mfc2", "cfc2")  # coprocessor moves also have a delay


class Image:
    """A PS-X EXE (or a raw code block) mapped at its load address."""

    def __init__(self, data, base, entry=None, name=""):
        self.data, self.base, self.entry, self.name = data, base, entry, name
        self.end = base + len(data)

    @classmethod
    def from_exe(cls, path):
        d = open(path, "rb").read()
        assert d[:8] == b"PS-X EXE", path
        pc, text, size = struct.unpack_from("<I", d, 0x10)[0], *struct.unpack_from("<II", d, 0x18)
        return cls(d[0x800:0x800 + size], text, pc, path)

    def contains(self, a):
        return self.base <= a < self.end

    def word(self, a):
        return struct.unpack_from("<I", self.data, a - self.base)[0]

    def ins(self, a):
        return Ins(a, self.word(a))

    def range(self, start=None, end=None):
        a = self.base if start is None else start
        e = self.end if end is None else end
        while a < e:
            yield self.ins(a)
            a += 4

    def cstr(self, a, maxlen=200):
        if not self.contains(a):
            return None
        o = a - self.base
        s = self.data[o:o + maxlen].split(b"\0")[0]
        return s.decode("latin-1") if s and all(32 <= c < 127 or c in (9, 10, 13) for c in s) else None


if __name__ == "__main__":
    img = Image.from_exe(sys.argv[1])
    start = int(sys.argv[2], 16) if len(sys.argv) > 2 else img.entry
    n = int(sys.argv[3]) if len(sys.argv) > 3 else 40
    for i in img.range(start, start + 4 * n):
        print(i)
