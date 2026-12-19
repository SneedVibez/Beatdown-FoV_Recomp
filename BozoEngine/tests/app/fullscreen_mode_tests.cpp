// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).

// pickFullscreenMode: exclusive full screen's video mode for a chosen size.
#include "bozo/app/video_settings.h"
#include <cstdio>

int main()
{
    namespace video = bozo::app::video;
    using M = video::DisplayModeChoice;
    // A 3840 x 2160 monitor at 120 Hz that also lists DCI 4K (as SDL lists them: largest first).
    const std::vector<M> modes = {{4096, 2160, 60.0f}, {4096, 2160, 24.0f}, {3840, 2160, 120.0f}, {3840, 2160, 60.0f},
                                  {2560, 1440, 120.0f}, {1920, 1080, 144.0f}, {1920, 1080, 120.0f}, {1280, 720, 60.0f}};
    const M desktop{3840, 2160, 120.0f};
    int failures = 0;
    const auto expect = [&](int width, int height, int wantIndex, const char *what)
    {
        const int got = video::pickFullscreenMode(modes, width, height, desktop);
        if (got != wantIndex)
        {
            std::fprintf(stderr, "%s: %dx%d picked %d, want %d\n", what, width, height, got, wantIndex);
            ++failures;
        }
    };
    expect(3840, 1984, 2, "a resized window's size: the desktop's mode, not 4096 x 2160");
    expect(3840, 2160, 2, "the desktop's size at the desktop's refresh");
    expect(4096, 2160, 0, "a listed mode wider than the desktop, chosen as it is");
    expect(1920, 1080, 6, "a listed size at the desktop's refresh (120), not the highest (144)");
    expect(1600, 900, 6, "between sizes: the smallest holding it (1920 x 1080), at the desktop's refresh");
    expect(5120, 2880, 2, "larger than every mode within the desktop: the largest within it");
    expect(640, 480, 7, "smaller than every mode: the smallest holding it");
    if (video::pickFullscreenMode({}, 1920, 1080, desktop) != -1)
        ++failures;
    // An unknown desktop: every mode allowed.
    if (video::pickFullscreenMode(modes, 3840, 1984, M{}) != 2)
        ++failures, std::fprintf(stderr, "unknown desktop: 3840 x 1984\n");
    return failures;
}
