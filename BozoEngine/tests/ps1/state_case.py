#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
"""A hand-assembled PS-X EXE on a one-file disc for the save state test (tests/ps1/state_tests.cpp).

  python state_case.py <out dir>     writes case.exe, case.bin / case.cue (the disc), externals.txt

The entry loops for ever: s0 counts the turns and is stored at 0x80001008, the word at 0x80001000 too, then it calls
A. A calls B and adds what B returns to the word at 0x80001004. B leaves for C by a tail jump. C waits for the next
VBlank (VSync(0), the external at VSYNC, bound to the runtime's native) and returns the turn count plus 3. A state
saved in that VSync is four calls deep (the entry, A, B, C) with B's tail jump, s0 live in a register. The entry calls
C once first, so that C is a function of its own.
"""
import os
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
    def sw(self, t, off, s): self.w(i_(0x2B, s, t, off))
    def lw(self, t, off, s): self.w(i_(0x23, s, t, off))
    def jr(self, s): self.w((R[s] << 21) | 0x08)
    def nop(self): self.w(0)

    def jump(self, op, name):
        self.fix.append((len(self.words), op, name))
        self.w(0)

    def j(self, name): self.jump(2, name)
    def jal(self, name): self.jump(3, name)

    def link(self):
        for at, op, name in self.fix:
            self.words[at] = (op << 26) | ((self.labels[name] >> 2) & 0x3FFFFFF)
        return struct.pack(f"<{len(self.words)}I", *self.words)


a = Asm()
a.label("entry")
a.addiu("s0", "zero", 0)
a.jal("C")  # once: C is a function of its own, so B's jump to it is a tail call
a.nop()
a.label("loop")
a.addiu("s0", "s0", 1)
a.lui("at", 0x8000)
a.sw("s0", 0x1008, "at")
a.sw("s0", 0x1000, "at")
a.jal("A")
a.nop()
a.j("loop")
a.nop()

a.label("A")
a.addiu("sp", "sp", -8)
a.sw("ra", 0, "sp")
a.jal("B")
a.nop()
a.lui("at", 0x8000)
a.lw("v1", 0x1004, "at")
a.nop()
a.addu("v1", "v1", "v0")
a.sw("v1", 0x1004, "at")
a.lw("ra", 0, "sp")
a.nop()
a.jr("ra")
a.addiu("sp", "sp", 8)

a.label("B")
a.j("C")
a.nop()

a.label("C")
a.addiu("sp", "sp", -8)
a.sw("ra", 0, "sp")
a.jal("VSYNC")
a.addiu("a0", "zero", 0)
a.lui("at", 0x8000)
a.lw("t1", 0x1000, "at")
a.nop()
a.addiu("v0", "t1", 3)
a.lw("ra", 0, "sp")
a.nop()
a.jr("ra")
a.addiu("sp", "sp", 8)

a.label("VSYNC")  # answered by the runtime's VSync
a.jr("ra")
a.nop()

text = a.link()
text += bytes(-len(text) % 2048)
header = bytearray(2048)
header[0:8] = b"PS-X EXE"
struct.pack_into("<IIII", header, 0x10, a.labels["entry"], 0, BASE, len(text))
exe = bytes(header) + text

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
open(os.path.join(out, "case.exe"), "wb").write(exe)
open(os.path.join(out, "externals.txt"), "w").write(f"{a.labels['VSYNC']:08x} VSync\n")


# the disc: mode 2 form 1 sectors (user data at 24), an ISO 9660 primary descriptor at 16, the root directory at 18
# with CASE.EXE;1, the file from 20
def record(lba, size, name):
    n = name.encode()
    r = bytearray(33 + len(n) + (1 - len(n) % 2))
    r[0] = len(r)
    struct.pack_into("<I", r, 2, lba)
    struct.pack_into("<I", r, 10, size)
    r[25] = 2 if name in ("\0", "\1") else 0
    r[32] = len(n)
    r[33:33 + len(n)] = n
    return bytes(r)


EXE_LBA = 20
sectors = {}
pvd = bytearray(2048)
pvd[0] = 1
pvd[1:6] = b"CD001"
pvd[156:156 + 34] = record(18, 2048, "\0")
sectors[16] = bytes(pvd)
root = record(18, 2048, "\0") + record(18, 2048, "\1") + record(EXE_LBA, len(exe), "CASE.EXE;1")
sectors[18] = root + bytes(2048 - len(root))
for k in range(len(exe) // 2048):
    sectors[EXE_LBA + k] = exe[k * 2048:(k + 1) * 2048]
count = EXE_LBA + len(exe) // 2048
with open(os.path.join(out, "case.bin"), "wb") as fh:
    for lba in range(count):
        raw = bytearray(2352)
        raw[24:24 + 2048] = sectors.get(lba, bytes(2048))
        fh.write(raw)
open(os.path.join(out, "case.cue"), "w").write('FILE "case.bin" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n')
