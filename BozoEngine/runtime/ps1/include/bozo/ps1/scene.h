// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target's GL picture (docs/ps1-target.md section 2): what libgpu draws into the displayed area, recorded as
// the engine renderer's draws, so the window draws it at its own resolution instead of showing the soft backend's
// 1x picture. The soft backend stays the picture memory's authority (what the game reads back, textures, the
// records): the recorder only reads it.
//
// Each displayed area (a display buffer) keeps the draws made into it since it was last shown, over what it held
// before the first of them (its backdrop, at 1x). A write that is not a primitive (an image load, a copy, a fill)
// into a buffer with draws folds them into a new backdrop: that frame shows at 1x where it was written.
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "bozo/render/renderer.h"
#include "bozo/render/texture.h"

namespace bozo::ps1
{
    struct SceneDraw
    {
        render::Material material;
        std::shared_ptr<const render::Texture> texture; // null: untextured
        float clip[4] = {0, 0, 0, 0};                   // the drawing area (x0, y0, x1, y1 exclusive); 0s: none
        std::vector<render::Vertex> vertices;           // triangles (pairs with material.lines), picture memory pixels
        bool ui = false;                                // the 2D (setUiSlots), placed on its own in widescreen
    };

    struct SceneFrame
    {
        render::Screen screen;        // the displayed area in picture memory
        std::vector<SceneDraw> draws; // the backdrop first, then the primitives in the order drawn
        bool wide = false;            // widescreen: the screen is 4/3 as wide (16:9 for a 4:3 display), see below
    };

    struct SceneStats
    {
        uint64_t presented = 0;   // VBlanks answered with draws
        uint64_t soft = 0;        // VBlanks left to the soft picture (nothing recorded, display off, 24-bit)
        uint64_t folds = 0;       // draws folded into a backdrop (a non-primitive write, a buffer drawn while shown)
        uint64_t decodes = 0;     // texture pages decoded
        uint64_t primitives = 0;  // primitives recorded
    };

    // Recording on or off (off: no cost, nothing kept). The window turns it on for its GL picture.
    void setSceneRecording(bool on);
    bool sceneRecording();

    // The displayed area as draws, at this VBlank; false: show the soft picture.
    bool takeScene(SceneFrame &out);

    // Widescreen (any thread; applied from the game's next projection). On, the GTE's perspective transforms (RTPS,
    // RTPT) narrow X by 3/4 around the projection centre: a 16:9 view lands inside the game's 4:3 screen, so the
    // game's own screen-space tests (what it skips as off screen) keep working for the wider view. takeScene then
    // widens the frame back: its screen 4/3 as wide, the 3D's X stretched by 4/3. The 2D (the primitives setUiSlots
    // names) keeps its size: its pieces that touch are put together, and each piece is placed at the left, the centre
    // or the right of the wider screen as it is placed on the 4:3 one; a piece nearly as wide as the screen (a fade) is
    // stretched with the 3D. A buffer whose pixels hold narrowed 3D (drawn since its last fill or image) is widened
    // with it, so a paused game's last picture behind its menu stays wide. A frame with no 3D (a movie, a loading
    // picture) stays 4:3. Off, nothing changes.
    void setWidescreen(bool on);
    bool widescreen();
    // The 2D: the primitives an ordering table links from its last `slots` entries (the nearest of a ClearOTagR
    // table; libgpu's DrawOTag walk). 0: none (every primitive is the 3D's). A port sets it for its game.
    void setUiSlots(int slots);

    SceneStats sceneStats();
}
