// RenderWare's PS2 driver answered natively: no packets, no registers.
#pragma once
#include "bd_port.h"
namespace bd::rw
{
    void install(bozo::port::Registry &r);
    void frameEnd();
    void reset(); // before a run: nothing kept from the run before (its rasters were addresses in its memory)
    void report();
    uint64_t draws3d(); // 3D draws so far: immediate, level sectors, objects, particle tanks
}
