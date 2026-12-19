#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
"""The PS1 target's lifter for a code module loaded at run time (a level's code, an overlay), linked at 0.

The game relocates such a module wherever it loads it and calls it at offset 0. The relocations come from the port,
which reads its game's own format: {offset: (kind, K)}, kind "word" (a 32-bit pointer), "hi" (a lui), "lo" (the low
half), "j" (a j/jal target field), the relocated value being base + K. The module is lifted at offset 0 and every
relocated constant is emitted as `MB + K`, MB being the base the runtime learns when the game first calls the module
(bozo/ps1/recomp.h, ModuleDesc). Jumps and calls the relocations do not cover are absolute: they go into the
executable, and are written to <name>.calls for its lift (ps1_lift.py --calls). Unrelocated words that point
into RAM go to <name>.pointers (--pointers): the lift keeps those that land on a function start.

`externals` are offsets of the module's own functions that a port answers natively (bozo::ps1::bindModule): calls to
them go through the dispatcher instead of straight to the lifted function, and the module's description lists them.

  from ps1_lift_module import ModuleLifter
  ModuleLifter(name, binary, relocations, externals=()).run(out_dir)

bozo-recomp's R3000A profile lifts a module the same way (`--profile r3000a-module <binary> <out dir> --name NAME
--relocs FILE [--externals FILE]`); write_relocations() writes its relocation file, the externals file is one hex
offset a line.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
from ps1_mips import Image  # noqa: E402
from ps1_lift import Lifter  # noqa: E402


def write_relocations(path, reloc):
    """The relocations as bozo-recomp's R3000A profile reads them: `OFFSET KIND K` (hex), in their order."""
    with open(path, "w") as fh:
        fh.write("".join(f"{off:x} {kind} {K:x}\n" for off, (kind, K) in reloc.items()))


class ModuleLifter(Lifter):
    def __init__(self, name, binary, reloc, externals=()):
        self.size = len(binary)
        binary = binary + bytes(-len(binary) % 4)  # the module's tail is data; pad to whole words
        self.img = img = Image(binary, 0, 0, name)
        self.externals = set(externals)
        self.warn, self.hazards = [], []
        self.reloc = dict(reloc)
        self.name = name
        self.pfx = f"m_{name}_"
        starts = {0}
        for off, (kind, K) in self.reloc.items():
            if kind == "j" and img.ins(off).op == "jal":
                starts.add(K)
        for off, (kind, K) in self.reloc.items():
            if kind in ("word", "lo") and K % 4 == 0 and img.contains(K) and self.plausible(K):
                starts.add(K)
        self.setjmp_points = set()
        # jump tables: `lw rX, lo` whose low half is relocated (the table's address), then relocated words
        self.tables = {}
        for i in img.range():
            if i.op != "jr" or i.rs == 31:
                continue
            for back in range(1, 12):
                p = img.ins(i.addr - 4 * back)
                r = self.reloc.get(p.addr)
                if p.op == "lw" and p.rt == i.rs and r and r[0] == "lo":
                    targets, a = [], r[1]
                    while img.contains(a) and self.reloc.get(a, ("",))[0] == "word" and len(targets) < 512:
                        t = self.reloc[a][1]
                        if abs(t - i.addr) >= 0x4000:
                            break
                        targets.append(t)
                        a += 4
                    if targets:
                        self.tables[i.addr] = targets
                    break
        self.starts = sorted(s for s in starts if img.contains(s))
        self.funcs = {}

    def jtarget(self, i):
        r = self.reloc.get(i.addr)
        if r and r[0] == "j":
            return r[1], True
        return 0x80000000 | ((i.word & 0x3FFFFFF) << 2), False

    def aexpr(self, a):
        return f"(MB + 0x{a:x}u)"

    def run(self, outdir):
        entries = {st: set() for st in self.starts}
        todo = set(self.starts)
        while todo:
            for st in sorted(todo):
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
        # absolute calls and jumps into the executable, for its lift (--calls)
        out_calls = set()
        for f in analysed:
            for a in f["seen"]:
                i = self.img.ins(a)
                if i.op in ("j", "jal"):
                    t, internal = self.jtarget(i)
                    if not internal:
                        out_calls.add(t)
        with open(os.path.join(outdir, self.name + ".calls"), "w") as fh:
            fh.write("".join(f"{t:08x}\n" for t in sorted(out_calls)))
        # unrelocated words in the module that point into RAM: maybe code pointers into the executable (callbacks
        # the module's data hands it), for its lift (--pointers), which keeps only those at a function start
        out_ptrs = set()
        for o in range(0, len(self.img.data) - 3, 4):
            if o in self.reloc:
                continue
            w = struct.unpack_from("<I", self.img.data, o)[0]
            if 0x80010000 <= w < 0x80200000:
                out_ptrs.add(w)
        with open(os.path.join(outdir, self.name + ".pointers"), "w") as fh:
            fh.write("".join(f"{t:08x}\n" for t in sorted(out_ptrs)))
        rows = [(st, self.fname(st)) for st in self.starts] + [(e, self.ename(e)) for f in analysed for e in sorted(f["entries"])]
        relocated = set()
        for off, (kind, _) in self.reloc.items():
            relocated.add(off)
        ident = [(o, struct.unpack_from("<I", self.img.data, o)[0]) for o in range(0, min(len(self.img.data), 0x2000), 4)
                 if o not in relocated][:48]
        p = self.pfx
        src = [f"// generated by ps1_lift_module.py from {self.name}: do not commit", '#include "bozo/ps1/recomp.h"',
               '#pragma GCC diagnostic ignored "-Wunused-label"', f"uint32_t g_modbase_{p};", f"#define MB g_modbase_{p}"]
        src += [f"void {n}(Ctx *c);" for _, n in rows]
        src += bodies
        rk = {st: self.funcs[st]["resume"] for st in self.starts if self.funcs[st]["resume"]}  # save states' resume keys
        src += [f"static const uint32_t {p}rk_{st:x}[] = {{{len(k)}u, " + ", ".join(f"0x{x:x}u" for x in k) + "};"
                for st, k in sorted(rk.items())]
        src.append(f"static const FuncEntry {p}table[] = {{")
        src += [f"    {{0x{a:x}u, {n}, {f'{p}rk_{a:x}' if a in rk else 'nullptr'}}}," for a, n in sorted(rows)]
        src.append("};")
        src.append(f"static const uint32_t {p}ident[][2] = {{" + ", ".join(f"{{0x{o:x}u, 0x{w:08x}u}}" for o, w in ident) + "};")
        routed = ""
        if self.externals:
            src.append(f"static const uint32_t {p}routed[] = {{" + ", ".join(f"0x{o:x}u" for o in sorted(self.externals)) + "};")
            routed = f", {p}routed, {len(self.externals)}u"
        src.append(f'static const ModuleDesc {p}desc = {{"{self.name}", {len(self.img.data)}u, {p}table, {len(rows)}u, '
                   f"{p}ident, {len(ident)}u, &g_modbase_{p}{routed}}};")
        src.append(f"static const bool {p}registered = (rt_register_module(&{p}desc), true);")
        os.makedirs(outdir, exist_ok=True)
        path = os.path.join(outdir, f"mod_{self.name}.cpp")
        text = "\n".join(src) + "\n"
        if not os.path.exists(path) or open(path).read() != text:
            open(path, "w").write(text)
        kinds = {}
        for kind, _ in self.reloc.values():
            kinds[kind] = kinds.get(kind, 0) + 1
        ins = sum(len(f["seen"]) for f in analysed)
        print(f"{self.name}: {len(self.img.data)} bytes, relocations {kinds}, functions {len(self.starts)}, "
              f"entries {len(rows) - len(self.starts)}, instructions {ins}, jump tables {len(self.tables)}, "
              f"load_delay_hazards {len(self.hazards)}, warnings {len(self.warn)}")
        for w in self.warn[:5]:
            print("   ", w)

