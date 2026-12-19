// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target in BozoEngine's window (docs/ps1-target.md section 4): the game runs on the window's game thread; each
// VBlank its displayed picture is published, as the draws that made it at the window's resolution (bozo/ps1/scene.h)
// or as the soft backend's 1x picture (Renderer::setBackdrop, held), the frame held to 60 a second
// (app::FramePacer), and port 1's pad read from the PC's devices (app::DevicePad, player 1).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "bozo/ps1/ps1.h"

namespace bozo::ps1
{
    struct WindowRun
    {
        std::string title = "BozoEngine PS1";
        bool hidden = false;          // a test run: the window never shown (bozo::app::WindowOptions::hidden)
        uint64_t quitAfterFrames = 0; // close once the game ran this many VBlanks (0: never)
        bool paced = true;            // held to 60 VBlanks a second (off: as fast as the PC goes)
        bool sound = true;            // the game's sound on the default playback device (off: mixed, not heard)
        bool glPicture = true;        // drawn by the renderer at its resolution (off: the soft picture at 1x, scaled)
        // The player's video settings (bozo/app/video_settings.h: video.ini, the F2 Video tab, a port's own menu through
        // video::post): the window's size and mode, render scale, anti-aliasing, texture smoothing, fast forward, the
        // pause in the background. The port calls video::loadAtStartup first. Off: the defaults (a test run).
        bool videoSettings = false;
        // Widescreen at the start (bozo/ps1/scene.h; the port sets setUiSlots for its game). With videoSettings and
        // video::offerWidescreen, the player's setting then follows the Video tab and video::post.
        bool widescreen = false;
        // Test captures (bozo::app::WindowOptions): the picture presented after each of these VBlanks, as PNG in
        // captureDir (a scratch folder), the renderer's own picture with nothing drawn over it.
        std::string captureDir;
        std::vector<uint64_t> captureFrames;
    };

    // Runs `program` as run() does (options.onVBlank, pad and stop are the window's), in the window until it closes or
    // the game stops. A port's own options.onVBlank still runs first at each VBlank (the game thread), and its
    // options.stop, once set, ends the run as closing the window does. Returns the game's exit code (3: no window).
    int runWindowed(const Program &program, Options options, const WindowRun &window);
    // The same for a disc's programs (run(programs, ...): the first, then each LoadExec starts).
    int runWindowed(const std::vector<Program> &programs, Options options, const WindowRun &window);
}
