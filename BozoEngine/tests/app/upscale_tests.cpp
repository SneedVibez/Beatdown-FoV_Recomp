// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).

#include "bozo/app/video_settings.h"
#include "bozo/app/settings_tabs.h"
#include "bozo/render/renderer.h"

int main()
{
    namespace ui = bozo::app::ui;
    namespace video = bozo::app::video;
    auto &renderer = bozo::render::Renderer::instance();
    auto &settings = video::edited();
    settings.texturePack = "test-pack";
    settings.textureUpscale.factor = 4;
    ui::setUpscaleOffWithTexturePack(true);
    video::applyAtStartup(nullptr);
    if (renderer.textureUpscale().on())
        return 1;

    // Late registration must leave unrelated pending edits alone.
    settings.renderScale = 2.0f;
    ui::setUpscaleOffWithTexturePack(false);
    video::frameUpdate();
    if (renderer.textureUpscale().factor != 4 || video::current().renderScale == 2.0f)
        return 2;
    ui::setUpscaleOffWithTexturePack(true);
    video::frameUpdate();
    if (renderer.textureUpscale().on() || settings.renderScale != 2.0f)
        return 3;

    settings.texturePack = "off";
    video::requestApply();
    video::frameUpdate();
    return renderer.textureUpscale().factor == 4 && video::current().renderScale == 2.0f ? 0 : 4;
}
