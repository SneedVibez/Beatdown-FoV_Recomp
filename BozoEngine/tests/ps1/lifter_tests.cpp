// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 lifter (tools/ps1/ps1_lift.py) on a hand-assembled program (tests/ps1/lifter_case.py): its lifted C++ run
// directly, each case's result checked (delay slots, a return through a copy of ra, the ra-skip idiom, lwl / lwr).
#include "t_funcs.h"

#include <cstdio>
#include <cstring>

int main()
{
    int failures = 0;
    auto check = [&](bool ok, const char *what)
    {
        if (!ok)
        {
            std::fprintf(stderr, "FAIL: %s\n", what);
            ++failures;
        }
    };
    const uint8_t bytes[4] = {0x11, 0x22, 0x33, 0x44};
    for (int i = 0; i < 4; ++i) wr8(0x80002001u + i, bytes[i]);
    static Ctx c;
    c.r[29] = 0x801FFFF0u;
    c.r[31] = 0x80000000u; // where the entry returns to (nothing there: it must return, not jump)
    c.budget = 1 << 30;
    f_80010000(&c);
    check(c.ret == 0x80000000u, "the entry returns to its caller");
    check(rd32(0x80001000u) == 15, "sum(5) = 15");
    check(rd32(0x80001004u) == 5, "a branch's delay slot runs on every pass (5 times)");
    check(rd32(0x80001008u) == 115, "the jal's delay slot changes the argument before the call: sum(5) + 100");
    check(rd32(0x8000100Cu) == 7, "a return through a copy of ra");
    check(rd32(0x80001010u) == 8, "the ra-skip idiom: the call returns past two instructions");
    check(rd32(0x80001014u) == 0x44332211u, "an unaligned word through lwr / lwl");
    if (failures == 0)
        std::printf("ps1 lifter: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
