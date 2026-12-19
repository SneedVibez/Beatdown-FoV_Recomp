#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
"""A hand-assembled PS-X EXE for the PS1 lifter's test (tests/ps1/lifter_tests.cpp).

  python lifter_case.py <out .exe>

The entry function calls each case and stores its result at 0x80001000 + 4k:
  0  sum(5): a loop whose branch's delay slot counts (v0 = 15)       4  iterations counted in the delay slot (5)
  8  call with the argument changed in the jal's delay slot (115)    12 a return through a copy of ra (7)
  16 the ra-skip idiom: jal with `addiu ra, ra, 8` in its delay slot (8)
  20 an unaligned word through lwr / lwl (0x44332211)
"""
import struct
import sys

R = {n: i for i, n in enumerate(["zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5",
                                  "t6", "t7", "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1",
                                  "gp", "sp", "fp", "ra"])}
BASE = 0x80010000


def i_(op, rs, rt, imm):
    return (op << 26) | (R[rs] << 21) | (R[rt] << 16) | (imm & 0xFFFF)


class Asm:
    def __init__(self):
        self.words, self.labels, self.fix = [], {}, []

    def here(self):
        return BASE + 4 * len(self.words)

    def label(self, name):
        self.labels[name] = self.here()

    def w(self, word):
        self.words.append(word & 0xFFFFFFFF)

    def addu(self, d, s, t): self.w((R[s] << 21) | (R[t] << 16) | (R[d] << 11) | 0x21)
    def addiu(self, t, s, imm): self.w(i_(0x09, s, t, imm))
    def lui(self, t, imm): self.w(i_(0x0F, "zero", t, imm))
    def ori(self, t, s, imm): self.w(i_(0x0D, s, t, imm))
    def sw(self, t, off, s): self.w(i_(0x2B, s, t, off))
    def lw(self, t, off, s): self.w(i_(0x23, s, t, off))
    def lwl(self, t, off, s): self.w(i_(0x22, s, t, off))
    def lwr(self, t, off, s): self.w(i_(0x26, s, t, off))
    def jr(self, s): self.w((R[s] << 21) | 0x08)
    def nop(self): self.w(0)

    def bne(self, s, t, label):
        self.fix.append((len(self.words), "b", label))
        self.w(i_(0x05, s, t, 0))

    def jal(self, label):
        self.fix.append((len(self.words), "j", label))
        self.w(0x03 << 26)

    def done(self):
        for at, kind, label in self.fix:
            target = self.labels[label]
            if kind == "b":
                self.words[at] |= ((target - (BASE + 4 * at + 4)) >> 2) & 0xFFFF
            else:
                self.words[at] |= (target >> 2) & 0x3FFFFFF
        return struct.pack(f"<{len(self.words)}I", *self.words)


def program():
    a = Asm()
    # entry: each case's result to 0x80001000 + 4k (s0 the base), then return
    a.label("main")
    a.addiu("sp", "sp", -16)
    a.sw("ra", 0, "sp")
    a.sw("s0", 4, "sp")
    a.lui("s0", 0x8000)
    a.ori("s0", "s0", 0x1000)
    a.addiu("a0", "zero", 5)
    a.jal("sum")
    a.addu("v1", "zero", "zero")       # delay slot: the counter starts at 0
    a.sw("v0", 0, "s0")
    a.sw("v1", 4, "s0")
    a.jal("caller")
    a.addiu("a0", "zero", 4)
    a.sw("v0", 8, "s0")
    a.jal("racopy")
    a.nop()
    a.sw("v0", 12, "s0")
    a.jal("skip")
    a.nop()
    a.sw("v0", 16, "s0")
    a.lui("a0", 0x8000)
    a.ori("a0", "a0", 0x2001)          # an unaligned address
    a.jal("unaligned")
    a.nop()
    a.sw("v0", 20, "s0")
    a.lw("ra", 0, "sp")
    a.lw("s0", 4, "sp")
    a.jr("ra")
    a.addiu("sp", "sp", 16)
    # sum(a0): v0 = a0 + ... + 1; v1 counts the delay slot's runs
    a.label("sum")
    a.addu("v0", "zero", "zero")
    a.label("loop")
    a.addu("v0", "v0", "a0")
    a.addiu("a0", "a0", -1)
    a.bne("a0", "zero", "loop")
    a.addiu("v1", "v1", 1)             # delay slot: runs on every pass, taken or not
    a.jr("ra")
    a.nop()
    # caller(a0): sum(a0 + 1) + 100, the argument changed in the jal's delay slot
    a.label("caller")
    a.addiu("sp", "sp", -8)
    a.sw("ra", 0, "sp")
    a.jal("sum")
    a.addiu("a0", "a0", 1)
    a.addiu("v0", "v0", 100)
    a.lw("ra", 0, "sp")
    a.nop()                            # the load delay: jr would see the old ra
    a.jr("ra")
    a.addiu("sp", "sp", 8)
    # racopy(): returns 7 through a copy of ra
    a.label("racopy")
    a.addu("t8", "ra", "zero")
    a.addiu("v0", "zero", 7)
    a.jr("t8")
    a.nop()
    # skip(): racopy() returns past two instructions (ra + 8, set in the jal's delay slot), then + 1
    a.label("skip")
    a.addiu("sp", "sp", -8)
    a.sw("ra", 0, "sp")
    a.jal("racopy")
    a.addiu("ra", "ra", 8)
    a.addiu("v0", "v0", 1000)          # skipped
    a.addiu("v0", "v0", 1000)          # skipped
    a.addiu("v0", "v0", 1)
    a.lw("ra", 0, "sp")
    a.nop()                            # the load delay: jr would see the old ra
    a.jr("ra")
    a.addiu("sp", "sp", 8)
    # unaligned(a0): the word at a0 (little-endian: lwr the low bytes, lwl the high ones)
    a.label("unaligned")
    a.lwr("v0", 0, "a0")
    a.lwl("v0", 3, "a0")
    a.jr("ra")
    a.nop()
    return a.done()


def main():
    text = program()
    text += bytes(-len(text) % 0x800)
    hdr = bytearray(0x800)
    hdr[0:8] = b"PS-X EXE"
    struct.pack_into("<I", hdr, 0x10, BASE)           # pc
    struct.pack_into("<I", hdr, 0x18, BASE)           # text address
    struct.pack_into("<I", hdr, 0x1C, len(text))      # text size
    struct.pack_into("<I", hdr, 0x30, 0x801FFFF0)     # stack
    with open(sys.argv[1], "wb") as f:
        f.write(bytes(hdr) + text)


if __name__ == "__main__":
    main()
