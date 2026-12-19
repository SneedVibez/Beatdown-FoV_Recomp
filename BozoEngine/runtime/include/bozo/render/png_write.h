// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// A PNG writer with no dependency (window captures, the texture dump): 8-bit RGB or RGBA, rows top-down, the image data
// in stored (uncompressed) deflate blocks, so no zlib is needed. In bozo_render, so headless programs have it too
// (bozo/app/png.h names the same function).
#pragma once

#include <cstdint>
#include <string>

namespace bozo::render
{
    // `path`: a narrow string, as the engine's other paths (UTF-8 in a port whose manifest makes UTF-8 its code page).
    // `pixels`: width x height pixels of 4 bytes (R, G, B, A), rows top-down. alpha false: written as RGB.
    bool writePng(const std::string &path, const uint8_t *pixels, uint32_t width, uint32_t height, bool alpha = false);
}
