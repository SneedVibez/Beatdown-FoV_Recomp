// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// PS1 root counter interrupts (runtime.cpp, psx-spx "Timers" and "BIOS Events") on a lifted test program
// (tests/ps1/rcnt_case.py) from a one-file disc: counter 1 on the horizontal blank, target 131, its interrupt (5) to a
// handler in the kernel's chain that counts and acknowledges it; counter 2 on the system clock / 8, target 17640, its
// interrupt (6) to the kernel's own timer event (class F2000002h), whose function counts. A frame is 263 lines and
// 70560 cycles of the system clock / 8: two interrupts of counter 1 and four of counter 2 a frame.
#include "bozo/ps1/ps1.h"
#include "bozo/ps1/recomp.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "r_funcs.h"

extern const FuncEntry r_table[];
extern const unsigned r_table_size;
extern const uint32_t r_routed[];
extern const unsigned r_routed_size;

namespace
{
    void bindCase() { bozo::ps1::bind(0x800100c8u, bozo::ps1::native::VSync, "VSync"); }

    int failures = 0;
    void check(bool ok, const char *what)
    {
        if (!ok)
        {
            std::fprintf(stderr, "FAIL: %s\n", what);
            ++failures;
        }
    }
}

int main(int argc, char **argv)
{
    if (argc != 2)
    {
        std::fprintf(stderr, "usage: bozo-ps1-rcnt-tests DIR\n");
        return 2;
    }
    const std::string dir = argv[1];
    bozo::ps1::Program program;
    program.table = r_table;
    program.count = r_table_size;
    program.routed = r_routed;
    program.routedCount = r_routed_size;
    program.exe = "CASE.EXE";
    program.bind = bindCase;
    bozo::ps1::Options options;
    options.cue = dir + "/case.cue";
    options.outDir = dir;
    options.frameLimit = 70;

    struct Counts { uint32_t hblank, clock; };
    std::vector<Counts> seen; // by VBlank, from 1
    options.onVBlank = [&](uint64_t, const bozo::ps1::Picture &) { seen.push_back({rd32(0x80001000u), rd32(0x80001004u)}); };

    const int code = bozo::ps1::run(program, options);
    check(code == 0, "the run stops as asked");
    check(seen.size() == 70, "70 VBlanks");
    if (seen.size() == 70)
    {
        // over 60 frames from the 10th: 263 * 60 / 132 lines, 70560 * 60 / 17641 cycles
        const uint32_t hblank = seen[69].hblank - seen[9].hblank, clock = seen[69].clock - seen[9].clock;
        std::printf("over 60 frames: counter 1 %u interrupts, counter 2 %u\n", hblank, clock);
        check(hblank >= 118 && hblank <= 121, "counter 1 (lines, target 131): about two interrupts a frame");
        check(clock >= 238 && clock <= 241, "counter 2 (system clock / 8, target 17640): about four a frame");
        bool steady = true;
        for (size_t k = 10; k < 70; ++k)
        {
            const uint32_t h = seen[k].hblank - seen[k - 1].hblank, c = seen[k].clock - seen[k - 1].clock;
            steady = steady && h >= 1 && h <= 3 && c >= 3 && c <= 5;
        }
        check(steady, "each frame: one to three of counter 1, three to five of counter 2");
    }
    if (failures == 0) std::printf("ps1 root counters: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
