// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PNG writer, moved to bozo_render (bozo/render/png_write.h) so headless programs have it too; this name kept for
// the ports that include it.
#pragma once

#include "bozo/render/png_write.h"

namespace bozo::app
{
    using render::writePng;
}
