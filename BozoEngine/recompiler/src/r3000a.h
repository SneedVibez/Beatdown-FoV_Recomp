// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// bozo-recomp's R3000A profile (the PS1 target, docs/ps1-target.md): a PS-X EXE, or a code module linked at 0 with its
// relocations, to C++ for the PS1 runtime (runtime/ps1/include/bozo/ps1/recomp.h). Its output is the same as the
// Python lifter's (tools/ps1/ps1_lift.py, ps1_lift_module.py), line for line but the first comment: the PS1 target's
// tests check the two against each other.
#pragma once

namespace bozo::r3000a
{
    // bozo-recomp --profile r3000a ... / --profile r3000a-module ...: argv from the profile's name on. Returns the
    // exit code.
    int runExecutable(int argc, char **argv);
    int runModule(int argc, char **argv);
}
