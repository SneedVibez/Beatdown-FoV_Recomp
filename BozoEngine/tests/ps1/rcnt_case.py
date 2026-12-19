#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
"""A hand-assembled PS-X EXE on a one-file disc for the root counter test (tests/ps1/rcnt_tests.cpp).

  python rcnt_case.py <out dir>     writes case.exe, case.bin / case.cue (the disc), externals.txt

The entry puts an interrupt handler in the kernel's chain (SysEnqIntRP, C0:02): it counts counter 1's interrupts (I_STAT
bit 5) at 0x80001000 and acknowledges them. It opens the kernel's event for counter 2 (OpenEvent B0:08, class
F2000002h, spec 2 (EvSpINT), mode 1000h (a function)) and enables it (B0:0C): the function counts at 0x80001004. Then
I_MASK 0x60, counter 1 at target 131 on the horizontal blank (mode 158h: reset at target, interrupt at target,
repeated), counter 2 at target 17640 on the system clock / 8 (mode 258h), interrupts on (SR 401h), and the loop: some
busy work, VSync(0) (the external at VSYNC, bound to the runtime's native), again. A frame holds 263 lines and 70560
system clock / 8 cycles (psx-spx "Timers"): two interrupts of counter 1 (each 132 lines) and four of counter 2 (each
17641 cycles) a frame.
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
        self.words, self.labels, self.fix, self.branches, self.halves = [], {}, [], [], []

    def here(self):
        return BASE + 4 * len(self.words)

    def label(self, name):
        self.labels[name] = self.here()

    def w(self, word):
        self.words.append(word & 0xFFFFFFFF)

    def addu(self, d, s, t): self.w((R[s] << 21) | (R[t] << 16) | (R[d] << 11) | 0x21)
    def addiu(self, t, s, imm): self.w(i_(0x09, s, t, imm))
    def andi(self, t, s, imm): self.w(i_(0x0C, s, t, imm))
    def ori(self, t, s, imm): self.w(i_(0x0D, s, t, imm))
    def lui(self, t, imm): self.w(i_(0x0F, "zero", t, imm))
    def sw(self, t, off, s): self.w(i_(0x2B, s, t, off))
    def lw(self, t, off, s): self.w(i_(0x23, s, t, off))
    def jr(self, s): self.w((R[s] << 21) | 0x08)
    def mtc0(self, t, rd): self.w(0x40800000 | (R[t] << 16) | (rd << 11))
    def nop(self): self.w(0)

    def la(self, t, name):  # lui / ori of a label's address
        self.halves.append((len(self.words), name))
        self.lui(t, 0)
        self.ori(t, t, 0)

    def branch(self, op, s, t, name):
        self.branches.append((len(self.words), name))
        self.w(i_(op, s, t, 0))

    def beq(self, s, t, name): self.branch(0x04, s, t, name)
    def bne(self, s, t, name): self.branch(0x05, s, t, name)

    def jump(self, op, name):
        self.fix.append((len(self.words), op, name))
        self.w(0)

    def j(self, name): self.jump(2, name)
    def jal(self, name): self.jump(3, name)

    def link(self):
        for at, op, name in self.fix:
            self.words[at] = (op << 26) | ((self.labels[name] >> 2) & 0x3FFFFFF)
        for at, name in self.branches:
            self.words[at] |= ((self.labels[name] - (BASE + 4 * at + 4)) >> 2) & 0xFFFF
        for at, name in self.halves:
            self.words[at] |= self.labels[name] >> 16
            self.words[at + 1] |= self.labels[name] & 0xFFFF
        return struct.pack(f"<{len(self.words)}I", *self.words)


a = Asm()
a.label("entry")
# the chain entry at 0x80002000: next 0, second function 0, first function `handler`
a.lui("s1", 0x8000)
a.la("t0", "handler")
a.sw("t0", 0x2008, "s1")
a.sw("zero", 0x2004, "s1")
a.sw("zero", 0x2000, "s1")
a.addiu("a0", "zero", 2)
a.lui("a1", 0x8000)
a.jal("SysEnqIntRP")
a.ori("a1", "a1", 0x2000)
# counter 2's event, its function `tick`
a.lui("a0", 0xF200)
a.ori("a0", "a0", 2)
a.addiu("a1", "zero", 2)
a.addiu("a2", "zero", 0x1000)
a.la("a3", "tick")
a.jal("OpenEvent")
a.nop()
a.jal("EnableEvent")
a.addu("a0", "v0", "zero")
# I_MASK, the counters, SR
a.lui("s2", 0x1F80)
a.addiu("t0", "zero", 0x60)
a.sw("t0", 0x1074, "s2")
a.addiu("t0", "zero", 131)
a.sw("t0", 0x1118, "s2")
a.addiu("t0", "zero", 0x158)
a.sw("t0", 0x1114, "s2")
a.addiu("t0", "zero", 17640)
a.sw("t0", 0x1128, "s2")
a.addiu("t0", "zero", 0x258)
a.sw("t0", 0x1124, "s2")
a.addiu("t0", "zero", 0x401)
a.mtc0("t0", 12)
a.label("loop")
a.addiu("t3", "zero", 2000)
a.label("busy")
a.addiu("t3", "t3", -1)
a.bne("t3", "zero", "busy")
a.nop()
a.jal("VSYNC")
a.addiu("a0", "zero", 0)
a.j("loop")
a.nop()

# the BIOS's call stubs
a.label("SysEnqIntRP")
a.addiu("t2", "zero", 0xC0)
a.jr("t2")
a.addiu("t1", "zero", 0x02)
a.label("OpenEvent")
a.addiu("t2", "zero", 0xB0)
a.jr("t2")
a.addiu("t1", "zero", 0x08)
a.label("EnableEvent")
a.addiu("t2", "zero", 0xB0)
a.jr("t2")
a.addiu("t1", "zero", 0x0C)

a.label("VSYNC")  # answered by the runtime's VSync
a.jr("ra")
a.nop()

# reached through pointers only: each opens a stack frame after the previous function's `jr ra; nop`
a.label("handler")  # counter 1's interrupts (I_STAT bit 5), counted and acknowledged; 0: no second function
a.addiu("sp", "sp", -8)
a.lui("t4", 0x1F80)
a.lw("t0", 0x1070, "t4")
a.nop()
a.andi("t0", "t0", 0x20)
a.beq("t0", "zero", "handled")
a.nop()
a.addiu("t1", "zero", -0x21)
a.sw("t1", 0x1070, "t4")
a.lui("t4", 0x8000)
a.lw("t2", 0x1000, "t4")
a.nop()
a.addiu("t2", "t2", 1)
a.sw("t2", 0x1000, "t4")
a.label("handled")
a.addiu("v0", "zero", 0)
a.jr("ra")
a.addiu("sp", "sp", 8)

a.label("tick")  # counter 2's event function
a.addiu("sp", "sp", -8)
a.lui("t4", 0x8000)
a.lw("t2", 0x1004, "t4")
a.nop()
a.addiu("t2", "t2", 1)
a.sw("t2", 0x1004, "t4")
a.jr("ra")
a.addiu("sp", "sp", 8)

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
open(os.path.join(out, "vsync.txt"), "w").write(f"{a.labels['VSYNC']:08x}\n")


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
