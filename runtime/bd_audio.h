// The game's sound and streaming modules (gen/iop, translated by BozoEngine's native_irx tools) and their loader.
#pragma once
#include "bozo/libs/libraries.h"
#include "bozo/native/compiled_libraries.h"
#include <vector>
namespace bd::audio
{
    std::vector<bozo::native::irx::Image> images();
    void attach(bozo::libs::Libraries &libraries);
    void detach(); // before the libraries it was attached to end
}
