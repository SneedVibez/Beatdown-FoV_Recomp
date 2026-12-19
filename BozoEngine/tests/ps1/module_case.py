#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
"""A hand-assembled code module for the module lifter's test (tests/ps1/module_tests.cpp), lifted with one external.

  python module_case.py <BozoEngine tools/ps1 dir> <out dir>

It also leaves case.bin, case.relocs and case.ext there, the same module for bozo-recomp's R3000A profile
(tests/ps1/test_r3000a_profile.py).

The module is linked at 0. Its entry (offset 0) calls the function at offset 0x30 through a relocated jal, stores
the result at 0x80001000 and returns; that function returns 5. Offset 0x30 is lifted as an external, so a port can
answer it natively (bozo::ps1::bindModule).
"""
import os
import struct
import sys

sys.path.insert(0, sys.argv[1])
from ps1_lift_module import ModuleLifter, write_relocations  # noqa: E402

FUNC = 0x30
NOP = 0
words = [
    0x27BDFFF8,                   # 00 addiu sp, sp, -8
    0xAFBF0000,                   # 04 sw    ra, 0(sp)
    0x0C000000 | (FUNC >> 2),     # 08 jal   FUNC (relocated)
    NOP,                          # 0c
    0x3C018000,                   # 10 lui   at, 0x8000
    0xAC221000,                   # 14 sw    v0, 0x1000(at)
    0x8FBF0000,                   # 18 lw    ra, 0(sp)
    NOP,                          # 1c (the load delay)
    0x03E00008,                   # 20 jr    ra
    0x27BD0008,                   # 24 addiu sp, sp, 8
    NOP,                          # 28
    NOP,                          # 2c
    0x03E00008,                   # 30 FUNC: jr ra
    0x24020005,                   # 34 addiu v0, zero, 5
]
binary = struct.pack(f"<{len(words)}I", *words)
relocations = {0x08: ("j", FUNC)}
ModuleLifter("case", binary, relocations, externals={FUNC}).run(sys.argv[2])
open(os.path.join(sys.argv[2], "case.bin"), "wb").write(binary)
write_relocations(os.path.join(sys.argv[2], "case.relocs"), relocations)
open(os.path.join(sys.argv[2], "case.ext"), "w").write(f"{FUNC:x}\n")
