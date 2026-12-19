// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The settings window (F2) drawn without a game: a hidden window, the panel over a picture (or a dark backdrop), the
// result written as a PNG. For looking at the panel's design (no test: nothing is compared).
//
//   bozo-panel-preview <out.png> [backdrop.png] [width height]
//
// PS2X_SETTINGS_OPEN picks the section ("Video", "Controls/Controller", "Controls/Keyboard", "Example"); PS2X_USER_DIR
// a user folder (input.ini, video.ini) other than the current one. An "Example" tab drawn with bozo/app/settings_tabs.h's
// rows stands for a port's own.
#include "bozo/app/app.h"
#include "bozo/app/panel.h"
#include "bozo/app/settings_tabs.h"
#include "bozo/app/video_settings.h"
#include "bozo/render/gl.h"

#include "imgui.h"

#include <SDL3/SDL.h>

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace
{
    void *procAddress(const char *name) { return reinterpret_cast<void *>(SDL_GL_GetProcAddress(name)); }

    void exampleTab()
    {
        using namespace bozo::app;
        static bool health = false, weapons = true, levels = false;
        static int speed = 1, lives = 3;
        static const char *kSpeeds[] = {"Slow", "Normal", "Fast"};
        ui::heading("Player");
        static bool p1 = true, p2 = false;
        ui::beginRow("Infinite health", "Per player.");
        ui::checkbox("P1", &p1);
        ImGui::SameLine(0.0f, 16.0f * ImGui::GetStyle().FontScaleDpi);
        ui::checkbox("P2", &p2);
        ui::endRow();
        (void)health;
        ui::toggleRow("Infinite weapons", "Pickups never run out.", &weapons);
        ui::sliderRow("Lives", "At the start of a level.", &lives, 1, 9, "%d");
        ui::heading("Game");
        ui::choiceRow("Game speed", nullptr, &speed, kSpeeds, 3);
        ui::toggleRow("Unlock every level", "Applies to the current save.", &levels);
    }
}

int main(int argc, char **argv)
{
    using namespace bozo;
    if (argc < 2)
    {
        std::fprintf(stderr, "usage: bozo-panel-preview <out.png> [backdrop.png] [width height]\n");
        return 2;
    }
    const char *out = argv[1];
    const char *backdrop = argc > 2 ? argv[2] : nullptr;
    const int width = argc > 4 ? std::atoi(argv[3]) : 1600;
    const int height = argc > 4 ? std::atoi(argv[4]) : 900;

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD))
    {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_Window *window = SDL_CreateWindow("bozo-panel-preview", width, height, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    SDL_GLContext context = window ? SDL_GL_CreateContext(window) : nullptr;
    if (!context || !SDL_GL_MakeCurrent(window, context) || !render::gl::load(&procAddress))
    {
        std::fprintf(stderr, "no OpenGL 3.3 window: %s\n", SDL_GetError());
        return 1;
    }
    const render::gl::Api &g = render::gl::api();

    app::video::offerWidescreen(true);
    app::video::loadAtStartup(width, height);
    app::ui::registerTab("Example", exampleTab);
    app::Panel panel;
    if (!panel.init(window, context))
        return 1;
    if (!panel.settingsOpen())
        panel.toggleSettings();

    // The backdrop: the picture, stretched to the window, through a framebuffer blit.
    render::gl::GLuint picture = 0, readFramebuffer = 0;
    int pictureW = 0, pictureH = 0;
    if (backdrop)
    {
        SDL_Surface *file = SDL_LoadPNG(backdrop);
        SDL_Surface *rgba = file ? SDL_ConvertSurface(file, SDL_PIXELFORMAT_RGBA32) : nullptr;
        if (!rgba)
        {
            std::fprintf(stderr, "could not read %s: %s\n", backdrop, SDL_GetError());
            return 1;
        }
        pictureW = rgba->w;
        pictureH = rgba->h;
        g.GenTextures(1, &picture);
        g.BindTexture(render::gl::kTexture2D, picture);
        g.TexImage2D(render::gl::kTexture2D, 0, static_cast<render::gl::GLint>(render::gl::kRgba8), pictureW, pictureH, 0,
                     render::gl::kRgba, render::gl::kUnsignedByte, rgba->pixels);
        g.GenFramebuffers(1, &readFramebuffer);
        g.BindFramebuffer(render::gl::kReadFramebuffer, readFramebuffer);
        g.FramebufferTexture2D(render::gl::kReadFramebuffer, render::gl::kColorAttachment0, render::gl::kTexture2D, picture, 0);
        SDL_DestroySurface(rgba);
        SDL_DestroySurface(file);
    }

    std::vector<unsigned char> pixels(static_cast<size_t>(width) * height * 4);
    // A few frames: ImGui lays a window out over two, the fonts load on the first.
    for (int frame = 0; frame < 6; ++frame)
    {
        SDL_Event event;
        while (SDL_PollEvent(&event))
            panel.handleEvent(event);
        g.BindFramebuffer(render::gl::kFramebuffer, 0);
        g.Viewport(0, 0, width, height);
        g.ClearColor(0.10f, 0.12f, 0.16f, 1.0f);
        g.Clear(render::gl::kColorBufferBit);
        if (picture)
        {
            // Flipped: the PNG's first row is its top, GL's its bottom.
            g.BindFramebuffer(render::gl::kReadFramebuffer, readFramebuffer);
            g.BlitFramebuffer(0, 0, pictureW, pictureH, 0, height, width, 0, render::gl::kColorBufferBit, render::gl::kLinear);
            g.BindFramebuffer(render::gl::kFramebuffer, 0);
        }
        panel.draw();
    }
    g.ReadPixels(0, 0, width, height, render::gl::kRgba, render::gl::kUnsignedByte, pixels.data());
    SDL_Surface *shot = SDL_CreateSurface(width, height, SDL_PIXELFORMAT_RGBA32);
    for (int y = 0; y < height; ++y)
        SDL_memcpy(static_cast<unsigned char *>(shot->pixels) + static_cast<size_t>(y) * shot->pitch,
                   pixels.data() + static_cast<size_t>(height - 1 - y) * width * 4, static_cast<size_t>(width) * 4);
    const bool saved = SDL_SavePNG(shot, out);
    SDL_DestroySurface(shot);
    if (!saved)
        std::fprintf(stderr, "could not write %s: %s\n", out, SDL_GetError());
    panel.shutdown();
    SDL_GL_DestroyContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return saved ? 0 : 1;
}
