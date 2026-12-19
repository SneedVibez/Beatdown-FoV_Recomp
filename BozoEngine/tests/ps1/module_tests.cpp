// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 module lifter (tools/ps1/ps1_lift_module.py) on a hand-assembled module (tests/ps1/module_case.py) with
// one external: the module recognised where it is called, its external reached through the dispatcher, then answered
// by a native bound with bozo::ps1::bindModule, the module's base known to it.
#include "bozo/ps1/ps1.h"
#include "bozo/ps1/recomp.h"

#include <cstdint>
#include <cstdio>

namespace
{
    constexpr uint32_t kBase = 0x80100000u; // where "the game" loaded the module
    constexpr uint32_t kWords[] = {0x27BDFFF8u, 0xAFBF0000u, 0x0C00000Cu, 0u, 0x3C018000u, 0xAC221000u, 0x8FBF0000u,
                                   0u,          0x03E00008u, 0x27BD0008u, 0u, 0u, 0x03E00008u, 0x24020005u};
    uint32_t g_seenBase = 0;

    void answer(Ctx *c)
    {
        g_seenBase = bozo::ps1::moduleBase("case");
        c->r[2] = 42;
    }

    uint32_t runEntry()
    {
        static Ctx c;
        c.r[29] = 0x801FFFF0u;
        c.r[31] = 0x80000000u;
        c.budget = 1 << 30;
        wr32(0x80001000u, 0);
        rt_call(&c, kBase);
        return rd32(0x80001000u);
    }
}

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
    // the module as the game's relocator leaves it at kBase: the jal's target field moved by the base
    for (unsigned k = 0; k < sizeof kWords / sizeof kWords[0]; ++k)
        wr32(kBase + 4u * k, k == 2 ? kWords[k] + ((kBase & 0x0FFFFFFFu) >> 2) : kWords[k]);

    check(bozo::ps1::moduleBase("case") == 0, "no base before the module is called");
    check(runEntry() == 5, "the lifted module runs where it is called, its external through the dispatcher");
    check(bozo::ps1::moduleBase("case") == kBase, "the module's base, once it is called");
    check(bozo::ps1::moduleBase("other") == 0, "no base for a module not loaded");

    bozo::ps1::bindModule("case", 0x30, answer, "Answer");
    check(runEntry() == 42, "a native bound to the module's external answers it");
    check(g_seenBase == kBase, "the native knows the module's base");
    if (failures == 0)
        std::printf("ps1 module lifter: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
