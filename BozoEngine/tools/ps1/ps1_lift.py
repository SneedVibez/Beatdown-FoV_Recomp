#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
"""The PS1 target's lifter: an R3000A (MIPS I + GTE) PS-X EXE to C++, one C++ function per guest function.

  python ps1_lift.py <exe> <out dir> [--files N]

The output is generated from the player's executable: it goes to a build folder, never into the repository.

Rules (docs/ps1-target.md section 3):
- Functions: the entry, every `jal` target, and code pointers found in the image that sit at a plausible function
  start. A function's body is what is reachable from its start before the next function's start.
- Delay slots: a branch's condition is computed first, then the delay slot runs, then the branch is taken.
- Load delay: loads are emitted in order (the loaded value is visible at once). An instruction in a load's delay slot
  that reads the loaded register would behave differently on the R3000A: the lifter reports every such case
  (`load_delay_hazards` in the summary); none may remain for the output to be trusted.
- `jr ra` returns; `jal` is a C++ call; `jalr`, jumps and branches leaving the function, and `jr` through another
  register go through the runtime's dispatcher (rt_call / rt_jump), which also answers the BIOS vectors A0/B0/C0.
- A checkpoint (rt_tick) on every backward branch and every call: where the runtime delivers VSync and interrupts.
"""
import argparse
import bisect
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
from ps1_mips import Image, REG, LOADS, BRANCHES  # noqa: E402

COND = {"beq": "{s} == {t}", "bne": "{s} != {t}", "blez": "(int32_t){s} <= 0", "bgtz": "(int32_t){s} > 0",
        "bltz": "(int32_t){s} < 0", "bgez": "(int32_t){s} >= 0", "bltzal": "(int32_t){s} < 0",
        "bgezal": "(int32_t){s} >= 0"}
ENDS = {"j", "jr"}


def R(n):
    return "0u" if n == 0 else f"c->r[{n}]"


def reads(i):
    o = i.op
    if o in ("nop", "j", "jal", "lui", "mfhi", "mflo", "?", "rfe", "syscall", "break") or o.startswith("gte."):
        return set()
    if o in ("sll", "srl", "sra"):
        return {i.rt}
    if o in ("jr", "jalr", "mthi", "mtlo", "bltz", "bgez", "blez", "bgtz", "bltzal", "bgezal"):
        return {i.rs}
    if o in ("addiu", "addi", "andi", "ori", "xori", "slti", "sltiu", "lwc2", "swc2"):
        return {i.rs}
    if o in LOADS:
        return {i.rs} | ({i.rt} if o in ("lwl", "lwr") else set())
    if o in ("mtc2", "ctc2", "mtc0"):
        return {i.rt}
    if o in ("mfc2", "cfc2", "mfc0"):
        return set()
    return {i.rs, i.rt}


class Lifter:
    def __init__(self, img, externals=(), calls=(), pointers=()):
        self.img = img
        self.externals = set(externals)
        self.warn = []
        self.hazards = []
        starts = {img.entry}
        for i in img.range():
            if i.op == "jal" and img.contains(i.target):
                starts.add(i.target)
        # setjmp return points (BIOS A0:13 through its stub): entered again by longjmp / the interrupt hook
        setjmp_stubs = set()
        for i in img.range():
            if i.op == "addiu" and i.rs == 0 and i.rt == 10 and i.imm == 0xA0:
                n1, n2 = img.ins(i.addr + 4), img.ins(i.addr + 8)
                if n1.op == "jr" and n1.rs == 10 and n2.op == "addiu" and n2.rt == 9 and n2.imm == 0x13:
                    setjmp_stubs.add(i.addr)
        self.setjmp_points = {i.addr + 8 for i in img.range() if i.op == "jal" and i.target in setjmp_stubs}
        # functions nothing names (reached through pointers built at run time): after the previous function's
        # `jr ra; delay`, an instruction opening a stack frame (`addiu sp, sp, -N`)
        for i in img.range():
            if i.op == "addiu" and i.rs == 29 and i.rt == 29 and i.simm < 0 and i.addr not in starts and self.plausible(i.addr):
                starts.add(i.addr)
        # code pointers held in the level modules' data (callbacks into the executable): a function start where one
        # fits (after the previous function's `jr ra; delay`), otherwise ignored (data that only looks like a pointer)
        for t in pointers:
            if img.contains(t) and t % 4 == 0 and t not in starts and self.plausible(t):
                starts.add(t)
        # targets the level modules call or jump to: a function start if one fits there, else an extra entry
        for t in calls:
            if img.contains(t) and t not in starts:
                if self.plausible(t):
                    starts.add(t)
                else:
                    self.setjmp_points.add(t)
        # jump tables: `lw rX, lo(rY)` with rY built by `lui` (+ addu of the index) shortly before `jr rX`
        self.tables = {}   # jr address -> targets
        table_words = set()
        for i in img.range():
            if i.op != "jr" or i.rs == 31:
                continue
            base, lo, lwreg = None, None, None
            for k in range(1, 12):
                p = img.ins(i.addr - 4 * k)
                if lo is None and p.op == "lw" and p.rt == i.rs:
                    lo, lwreg = p.simm, p.rs
                elif lo is not None and p.op == "lui" and p.rt == lwreg:
                    base = (p.imm << 16) + lo
                    break
                elif lo is not None and p.op == "addiu" and p.rt == lwreg and p.rs == lwreg:
                    lo += p.simm
            if base is None or not img.contains(base):
                continue
            targets = []
            a = base
            while img.contains(a) and len(targets) < 512:
                t = img.word(a)
                if not (img.contains(t) and t % 4 == 0 and abs(t - i.addr) < 0x4000):
                    break
                targets.append(t)
                table_words.add(a)
                a += 4
            if targets:
                self.tables[i.addr] = targets
        # code pointers stored in the image (callbacks, tables of functions): a pointer that is not a jump-table entry
        # and follows `jr ra; delay` (the end of the function before it) starts a function
        for o in range(0, len(img.data) - 3, 4):
            w = struct.unpack_from("<I", img.data, o)[0]
            if img.base + o in table_words:
                continue
            if img.contains(w) and w % 4 == 0 and w not in starts and self.plausible(w):
                starts.add(w)
        # code addresses built in code (lui + addiu/ori), passed as callbacks
        hi = {}
        for i in img.range():
            if i.op == "lui":
                hi[i.rt] = (i.imm << 16, i.addr)
            elif i.op in ("addiu", "ori") and i.rs in hi and i.addr - hi[i.rs][1] <= 40:
                w = (hi[i.rs][0] + i.simm) & 0xFFFFFFFF if i.op == "addiu" else hi[i.rs][0] | i.imm
                if img.contains(w) and w % 4 == 0 and w not in starts and self.plausible(w):
                    starts.add(w)
        self.starts = sorted(starts)
        self.code_ptrs = set()
        for o in range(0, len(img.data) - 3, 4):
            w = struct.unpack_from("<I", img.data, o)[0]
            if img.contains(w) and w % 4 == 0:
                self.code_ptrs.add(w)
        self.funcs = {}

    # ---- hooks: the executable's defaults; ModuleLifter (relocatable level code) overrides them ----
    reloc = {}
    pfx = ""

    def fname(self, a):
        return f"{self.pfx}f_{a:08x}"

    def ename(self, a):
        return f"{self.pfx}e_{a:08x}"

    def bname(self, a):
        return f"{self.pfx}b_{a:08x}"

    def aexpr(self, a):
        """C++ for a guest address of this image."""
        return f"0x{a:08x}u"

    def jtarget(self, i):
        """(target, internal) of a j/jal: internal = an address of this image."""
        return i.target, self.img.contains(i.target)

    def plausible(self, a):
        """A code pointer that follows `jr ra; delay` (the end of the function before it) and decodes."""
        img = self.img
        if a - 8 < img.base:
            return False
        p = img.ins(a - 8)
        return p.op == "jr" and p.rs == 31 and img.ins(a).op not in ("?",)

    def next_start(self, a):
        k = bisect.bisect_right(self.starts, a)
        return self.starts[k] if k < len(self.starts) else self.img.end

    def owner(self, a):
        k = bisect.bisect_right(self.starts, a) - 1
        return self.starts[k] if k >= 0 else None

    def analyse(self, start, entries=()):
        img, end = self.img, self.next_start(start)
        visited, delay = set(), set()   # reached as ordinary flow / as a delay slot only
        labels, work = {start, *entries}, [start, *sorted(entries)]
        exits = set()
        bad = False
        while work:
            a = work.pop()
            while start <= a < end and a not in visited:
                i = img.ins(a)
                if i.op in ("?", "cop?0", "cop?2", "cop0?") or i.op.startswith("gte.?"):
                    self.warn.append(f"{start:08x}: undecodable word {i.word:08x} at {a:08x} reached")
                    bad = True
                    break
                visited.add(a)
                if i.op in BRANCHES or i.op in ("j", "jal", "jr", "jalr"):
                    delay.add(a + 4)
                    ds = img.ins(a + 4)
                    if ds.op in BRANCHES or ds.op in ("j", "jal", "jr", "jalr"):
                        self.warn.append(f"branch in delay slot at {a + 4:08x}")
                    if i.op in BRANCHES or i.op == "j":
                        tgt, internal = self.jtarget(i) if i.op == "j" else (i.target, True)
                        if internal and start <= tgt < end:
                            labels.add(tgt)
                            work.append(tgt)
                        elif internal and not i.op.endswith("al"):
                            exits.add(tgt)
                    elif i.op == "jr" and i.rs != 31:
                        for p in self.tables.get(a, ()):
                            if start <= p < end:
                                labels.add(p)
                                work.append(p)
                        if a not in self.tables:
                            self.warn.append(f"{start:08x}: jr {REG[i.rs]} at {a:08x} with no table found")
                    if i.op in ENDS:
                        break
                    if i.op in BRANCHES and i.rs == 0 and i.rt == 0 and i.op in ("beq", "bgez"):
                        break  # unconditional branch
                    labels.add(a + 8)
                    a += 8
                    continue
                a += 4
        seen = visited | delay
        if seen and max(seen) + 4 >= end:
            exits.add(end)
        return dict(start=start, end=end, seen=seen, labels=labels, bad=bad, exits=exits, entries=set(entries))

    # ---- emission --------------------------------------------------------------------------------------------------
    def body(self, i):
        """C++ for a non-control-flow instruction."""
        o, s, t, d = i.op, R(i.rs), R(i.rt), i.rd
        def wd(expr):
            return "" if d == 0 else f"c->r[{d}] = {expr};"
        def wt(expr):
            return "" if i.rt == 0 else f"c->r[{i.rt}] = {expr};"
        rel = self.reloc.get(i.addr)
        SIMM, IMM = f"(uint32_t){i.simm}", f"0x{i.imm:x}u"
        if rel and rel[0] == "lo":   # the low half of base + K
            SIMM = f"(uint32_t)(int32_t)(int16_t)((MB + 0x{rel[1]:x}u) & 0xFFFFu)"
            IMM = f"((MB + 0x{rel[1]:x}u) & 0xFFFFu)"
        ea = f"{s} + {SIMM}" if rel else (f"{s} + {i.simm}u" if i.simm >= 0 else f"{s} - {-i.simm}u")
        if o == "nop":
            return ""
        if o in ("addiu", "addi"): return wt(f"{s} + {SIMM}")
        if o == "slti": return wt(f"(int32_t){s} < (int32_t){SIMM} ? 1u : 0u")
        if o == "sltiu": return wt(f"{s} < {SIMM} ? 1u : 0u")
        if o == "andi": return wt(f"{s} & {IMM}")
        if o == "ori": return wt(f"{s} | {IMM}")
        if o == "xori": return wt(f"{s} ^ {IMM}")
        if o == "lui":
            if rel and rel[0] == "hi":  # the high half of base + K, rounded for the signed low half
                return wt(f"(MB + 0x{rel[1]:x}u + 0x8000u) & 0xFFFF0000u")
            return wt(f"0x{i.imm << 16:x}u")
        if o == "sll": return wd(f"{t} << {i.sa}")
        if o == "srl": return wd(f"{t} >> {i.sa}")
        if o == "sra": return wd(f"(uint32_t)((int32_t){t} >> {i.sa})")
        if o == "sllv": return wd(f"{t} << ({s} & 31)")
        if o == "srlv": return wd(f"{t} >> ({s} & 31)")
        if o == "srav": return wd(f"(uint32_t)((int32_t){t} >> ({s} & 31))")
        if o in ("add", "addu"): return wd(f"{s} + {t}")
        if o in ("sub", "subu"): return wd(f"{s} - {t}")
        if o == "and": return wd(f"{s} & {t}")
        if o == "or": return wd(f"{s} | {t}")
        if o == "xor": return wd(f"{s} ^ {t}")
        if o == "nor": return wd(f"~({s} | {t})")
        if o == "slt": return wd(f"(int32_t){s} < (int32_t){t} ? 1u : 0u")
        if o == "sltu": return wd(f"{s} < {t} ? 1u : 0u")
        if o == "mfhi": return wd("c->hi")
        if o == "mflo": return wd("c->lo")
        if o == "mthi": return f"c->hi = {s};"
        if o == "mtlo": return f"c->lo = {s};"
        if o == "mult": return f"{{ int64_t m = (int64_t)(int32_t){s} * (int32_t){t}; c->lo = (uint32_t)m; c->hi = (uint32_t)(m >> 32); }}"
        if o == "multu": return f"{{ uint64_t m = (uint64_t){s} * {t}; c->lo = (uint32_t)m; c->hi = (uint32_t)(m >> 32); }}"
        if o == "div": return f"rt_div(c, {s}, {t});"
        if o == "divu": return f"rt_divu(c, {s}, {t});"
        if o == "lb": return wt(f"(uint32_t)(int8_t)rd8({ea})")
        if o == "lbu": return wt(f"rd8({ea})")
        if o == "lh": return wt(f"(uint32_t)(int16_t)rd16({ea})")
        if o == "lhu": return wt(f"rd16({ea})")
        if o == "lw": return wt(f"rd32({ea})")
        if o == "lwl": return wt(f"rt_lwl({ea}, {t})")
        if o == "lwr": return wt(f"rt_lwr({ea}, {t})")
        if o == "sb": return f"wr8({ea}, (uint8_t){t});"
        if o == "sh": return f"wr16({ea}, (uint16_t){t});"
        if o == "sw": return f"wr32({ea}, {t});"
        if o == "swl": return f"rt_swl({ea}, {t});"
        if o == "swr": return f"rt_swr({ea}, {t});"
        if o == "mfc0": return wt(f"rt_mfc0(c, {i.rd})")
        if o == "mtc0": return f"rt_mtc0(c, {i.rd}, {t});"
        if o == "rfe": return "rt_rfe(c);"
        if o == "mfc2": return wt(f"gte_read_data(c, {i.rd})")
        if o == "cfc2": return wt(f"gte_read_ctrl(c, {i.rd})")
        if o == "mtc2": return f"gte_write_data(c, {i.rd}, {t});"
        if o == "ctc2": return f"gte_write_ctrl(c, {i.rd}, {t});"
        if o == "lwc2": return f"gte_write_data(c, {i.rt}, rd32({ea}));"
        if o == "swc2": return f"wr32({ea}, gte_read_data(c, {i.rt}));"
        if o.startswith("gte."): return f"gte_command(c, 0x{i.word & 0x1FFFFFF:07x}u);"
        if o == "syscall": return f"c->pc = 0x{i.addr:08x}u; rt_syscall(c);"
        if o == "break": return f"c->pc = 0x{i.addr:08x}u; rt_break(c, 0x{(i.word >> 6) & 0xFFFFF:x}u);"
        raise ValueError(f"no translation for {i}")

    def check_load_delay(self, i, nxt):
        if (i.op in LOADS or i.op in ("mfc2", "cfc2", "mfc0")) and i.rt != 0:
            if i.rt in reads(nxt) and not (i.op in ("lwl", "lwr") and nxt.op in ("lwl", "lwr")):
                self.hazards.append((i.addr, str(i), str(nxt)))

    def emit(self, f):
        img = self.img
        start, end, seen, labels = f["start"], f["end"], f["seen"], f["labels"]
        ents = sorted(f["entries"])
        if ents:
            out = [f"static void {self.bname(start)}(Ctx *c, uint32_t entry_)", "{", f"    FnScope scope_(c, {self.aexpr(start)});",
                   "    switch (entry_) { " + " ".join(f"case 0x{e:08x}u: goto L_{e:08x};" for e in ents) + " default: break; }"]
        else:
            out = [f"void {self.fname(start)}(Ctx *c)", "{", f"    FnScope scope_(c, {self.aexpr(start)});"]
        addrs = sorted(seen)
        # `jr rX` (rX != ra, not a table) may return through a copy of ra (`addu t8, ra, zero` helpers):
        # the ra this function was entered with is kept and such a jump to it returns
        # Every return stores its guest target in c->ret. After a call, a target other than the call's return point
        # is a non-local return (a callee jumping into a caller's epilogue): return further, or go there.
        out.insert(3, "    const uint32_t ra0_ = c->r[31];")  # before the entry switch
        # `jal f` with `addiu ra, ra, K` in its delay slot: f returns K bytes further on (skipping code)
        ra_skip = {}
        for x in addrs:
            if img.ins(x).op == "jal":
                d = img.ins(x + 4)
                if d.op == "addiu" and d.rt == 31 and d.rs == 31:
                    ra_skip[x] = x + 8 + d.simm
                    labels.add(x + 8 + d.simm)
        # Save states (docs/ps1-target.md "Save states"): a call site is a place to resume at, keyed by the ra its callee
        # is entered with. Resuming re-enters each frame of the saved calls from the outermost: entered while
        # g_rtResume is set, a function goes straight to the call it was in and calls the next frame again
        # (rt_resume_call; the innermost frame's call returns the saved state), then goes on as after that call. A frame
        # whose callee was entered with the frame's own ra left by a tail jump: it calls the next frame and returns.
        jumps = ("j", "jal", "jr", "jalr")
        resume = {}  # key -> (where execution goes on, whether the call checks where it returned)
        for x in addrs:
            if x - 4 in seen and (img.ins(x - 4).op in BRANCHES or img.ins(x - 4).op in jumps):
                continue  # in a delay slot
            i, d = img.ins(x), img.ins(x + 4)
            if d.op in BRANCHES or d.op in jumps:
                continue
            if i.op == "jal":
                key = ra_skip.get(x, x + 8)
                resume.setdefault(key, (key, True))
            elif i.op == "jalr" and i.rd == 31:
                resume.setdefault(x + 8, (x + 8, True))
            elif i.op in ("bltzal", "bgezal"):
                resume.setdefault(x + 8, (x + 8, False))
        for expect, _ in resume.values():
            labels.add(expect)
        f["resume"] = sorted(resume)
        conds = " ".join(f"if (k_ == {self.aexpr(k)}) goto RS_{k:08x};" for k in sorted(resume))
        out.insert(4, f"    if (g_rtResume) {{ const uint32_t k_ = rt_resume_key(); if (k_ == ra0_) {{ rt_resume_call(c); return; }} "
                      f"{conds}{' ' if conds else ''}rt_resume_fail(c); return; }}")
        skip = set()
        def check(expect):  # after a call: did it return where this call expects?
            return f"if (c->ret != {self.aexpr(expect)}) {{ if (c->ret == ra0_ || rt_ret_outer(c)) return; rt_jump(c, c->ret); return; }}"
        def tail(target):  # leave the function towards `target`
            return f"{{ rt_jump(c, {self.aexpr(target)}); return; }}"
        def goto(target):
            if start <= target < end and target in labels:
                back = "rt_tick(c); " if target <= cur else ""
                return f"{{ {back}goto L_{target:08x}; }}"
            return tail(target)
        for a in addrs:
            if a in skip:
                continue
            cur = a
            i = img.ins(a)
            if a in labels:
                out.append(f"L_{a:08x}:")
            if a + 4 in seen:
                self.check_load_delay(i, img.ins(a + 4))
            com = f"  // {str(i)[10:]}"
            if i.op in BRANCHES or i.op in ("j", "jal", "jr", "jalr"):
                ds = img.ins(a + 4)
                delay = self.body(ds) if not (ds.op in BRANCHES or ds.op in ("j", "jal", "jr", "jalr")) else "/*branch in delay slot*/"
                if a + 4 not in labels:
                    skip.add(a + 4)
                after = ""
                if a + 4 in labels:  # the delay slot is reached on its own too: emitted again after
                    after = f" goto L_{a + 8:08x};"
                    labels.add(a + 8)
                o = i.op
                if o in BRANCHES:
                    cond = COND[o].format(s=R(i.rs), t=R(i.rt))
                    link = f"c->r[31] = {self.aexpr(a + 8)}; " if o.endswith("al") else ""
                    if o.endswith("al"):
                        act = f"rt_call(c, {self.aexpr(i.target)});"
                        out.append(f"    {{ const bool b = {cond}; {link}{delay} if (b) {{ {act} }} }}{after}{com}")
                    else:
                        out.append(f"    {{ const bool b = {cond}; {delay} if (b) {goto(i.target)} }}{after}{com}")
                elif o == "j":
                    tgt, internal = self.jtarget(i)
                    go = goto(tgt) if internal else f"{{ rt_jump(c, 0x{tgt:08x}u); return; }}"
                    out.append(f"    {delay} {go}{com}")
                elif o == "jal":
                    tgt, internal = self.jtarget(i)
                    if internal and tgt in self.funcs and tgt not in self.externals:
                        call = f"{self.fname(tgt)}(c);"
                    else:
                        call = f"rt_call(c, {self.aexpr(tgt) if internal else f'0x{tgt:08x}u'});"
                    expect = a + 8
                    if a in ra_skip:  # resumes where the adjusted ra points
                        after = f" goto L_{ra_skip[a]:08x};"
                        expect = ra_skip[a]
                    out.append(f"    c->r[31] = {self.aexpr(a + 8)}; {delay} rt_tick(c); {call} {check(expect)}{after}{com}")
                elif o == "jalr":
                    link = f"c->r[{i.rd}] = {self.aexpr(a + 8)}; " if i.rd else ""
                    chk = check(a + 8) if i.rd == 31 else ""
                    out.append(f"    {{ const uint32_t t = {R(i.rs)}; {link}{delay} rt_tick(c); rt_call(c, t); {chk}}}{after}{com}")
                elif o == "jr" and i.rs == 31:
                    out.append(f"    {{ const uint32_t t = c->r[31]; {delay} c->ret = t; return; }}{com}")
                else:  # jr through another register: a jump table inside the function, or a jump elsewhere
                    cases = " ".join(f"if (t == {self.aexpr(l)}) goto L_{l:08x};" for l in sorted(set(self.tables.get(a, ()))) if start <= l < end)
                    ret = "" if a in self.tables else "if (t == ra0_) { c->ret = t; return; } "
                    out.append(f"    {{ const uint32_t t = {R(i.rs)}; {delay} {cases} {ret}rt_jump(c, t); return; }}{com}")
                continue
            out.append(f"    {self.body(i)}{com}")
        # falls off the end: into the next function
        last = addrs[-1] if addrs else start
        li = img.ins(last - 4) if last - 4 >= start else None
        out.append(f"    rt_jump(c, {self.aexpr(end)}); return;")
        for k in sorted(resume):  # resuming a saved state: the call again, then on as after it
            expect, checked = resume[k]
            out.append(f"RS_{k:08x}: rt_resume_call(c); {check(expect) + ' ' if checked else ''}goto L_{expect:08x};")
        out.append("}")
        # labels referenced but never emitted (delay-slot re-entry past the end): define them
        text = "\n".join(out)
        missing = [l for l in sorted(labels) if f"goto L_{l:08x}" in text and f"L_{l:08x}:" not in text]
        if missing:
            text = text[:-2] + "\n" + "\n".join(f"L_{l:08x}: rt_jump(c, {self.aexpr(l)}); return;" for l in missing) + "\n}"
        if ents:
            text += f"\nvoid {self.fname(start)}(Ctx *c) {{ {self.bname(start)}(c, 0); }}"
            for e in ents:
                text += f"\nvoid {self.ename(e)}(Ctx *c) {{ {self.bname(start)}(c, 0x{e:08x}u); }}"
        return text

    def run(self, outdir, prefix, nfiles, namespace=None):
        entries = {st: set() for st in self.starts}
        for p in self.setjmp_points:
            o = self.owner(p)
            if o is not None and p != o:
                entries[o].add(p)
        todo = set(self.starts)
        while todo:
            for st in sorted(todo):  # in order: the warnings come out the same each time
                self.funcs[st] = self.analyse(st, entries[st])
            todo = set()
            for f in list(self.funcs.values()):
                for t in f["exits"]:
                    o = self.owner(t)
                    if o is not None and t != o and t not in entries[o] and self.img.contains(t):
                        entries[o].add(t)
                        todo.add(o)
        analysed = [self.funcs[st] for st in self.starts]
        bodies = [self.emit(f) for f in analysed]
        os.makedirs(outdir, exist_ok=True)
        hdr = [f"// generated by ps1_lift.py from {os.path.basename(self.img.name)}: do not commit", "#pragma once",
               '#include "bozo/ps1/recomp.h"']
        # with a namespace, a second program at the same addresses links beside the first (their names would clash)
        opening, closing = ([f"namespace {namespace}", "{"], ["}"]) if namespace else ([], [])
        hdr += opening
        hdr += [f"void f_{s:08x}(Ctx *c);" for s in self.starts]
        hdr += [f"void e_{e:08x}(Ctx *c);" for f in analysed for e in sorted(f["entries"])]
        hdr += closing
        open(os.path.join(outdir, f"{prefix}_funcs.h"), "w").write("\n".join(hdr) + "\n")
        per = (len(bodies) + nfiles - 1) // nfiles
        for k in range(nfiles):
            chunk = bodies[k * per:(k + 1) * per]
            src = f'#include "{prefix}_funcs.h"\n#pragma GCC diagnostic ignored "-Wunused-label"\n\n'
            src += (f"namespace {namespace}\n{{\n" if namespace else "") + "\n\n".join(chunk) + "\n" + ("}\n" if namespace else "")
            path = os.path.join(outdir, f"{prefix}_{k:02d}.cpp")
            if not os.path.exists(path) or open(path).read() != src:
                open(path, "w").write(src)
        tab = [f'#include "{prefix}_funcs.h"', f"extern const FuncEntry {prefix}_table[];",
               f"extern const unsigned {prefix}_table_size;", f"const FuncEntry {prefix}_table[] = {{"]
        q = f"{namespace}::" if namespace else ""
        rows = [(st, f"{q}f_{st:08x}") for st in self.starts] + [(e, f"{q}e_{e:08x}") for f in analysed for e in f["entries"]]
        # each function's resume keys (save states): a count, then the keys
        rk = {st: self.funcs[st]["resume"] for st in self.starts if self.funcs[st]["resume"]}
        tab[3:3] = [f"static const uint32_t rk_{st:08x}[] = {{{len(k)}u, " + ", ".join(f"0x{x:08x}u" for x in k) + "};"
                    for st, k in sorted(rk.items())]
        tab += [f"    {{0x{a:08x}u, {n}, {f'rk_{a:08x}' if a in rk else 'nullptr'}}}," for a, n in sorted(rows)]
        tab += ["};", f"const unsigned {prefix}_table_size = {len(rows)};"]
        # the addresses every call reaches through the dispatcher (--externals): the natives a port may bind
        routed = sorted(self.externals)
        tab += [f"extern const uint32_t {prefix}_routed[];", f"extern const unsigned {prefix}_routed_size;",
                f"const uint32_t {prefix}_routed[] = {{" + ", ".join(f"0x{a:08x}u" for a in routed) + ("" if routed else "0") + "};",
                f"const unsigned {prefix}_routed_size = {len(routed)};"]
        open(os.path.join(outdir, f"{prefix}_table.cpp"), "w").write("\n".join(tab) + "\n")
        ins = sum(len(f["seen"]) for f in analysed)
        print(f"functions {len(self.starts)}, extra entries {sum(len(f['entries']) for f in analysed)}, instructions {ins}, files {nfiles}")
        print(f"load_delay_hazards {len(self.hazards)}")
        for h in self.hazards[:20]:
            print("  hazard", h[1], "|", h[2])
        print(f"warnings {len(self.warn)}")
        for w in self.warn[:30]:
            print("  ", w)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exe")
    ap.add_argument("out")
    ap.add_argument("--prefix", default="game")
    ap.add_argument("--files", type=int, default=8)
    ap.add_argument("--namespace", help="a C++ namespace for the lifted functions (a disc's second program)")
    ap.add_argument("--externals", help="file of 'ADDR name' lines answered by the runtime")
    ap.add_argument("--calls", nargs="*", default=[], help="files of hex addresses the level modules call (ps1_lift_module.py)")
    ap.add_argument("--pointers", nargs="*", default=[],
                    help="files of hex words in the level modules' data that may point at executable code (ps1_lift_module.py)")
    a = ap.parse_args()
    ext = []
    if a.externals:
        for line in open(a.externals):
            line = line.split("#")[0].split()
            if line:
                ext.append(int(line[0], 16))
    calls, pointers = set(), set()
    for fn in a.calls:
        calls |= {int(w, 16) for w in open(fn).read().split()}
    for fn in a.pointers:
        pointers |= {int(w, 16) for w in open(fn).read().split()}
    Lifter(Image.from_exe(a.exe), ext, sorted(calls), sorted(pointers)).run(a.out, a.prefix, a.files, a.namespace)


if __name__ == "__main__":
    main()
