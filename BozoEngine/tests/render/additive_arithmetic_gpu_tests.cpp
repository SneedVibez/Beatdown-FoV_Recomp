// SPDX-License-Identifier: MIT
// Renderer::setGsAdditiveArithmetic: an additive draw (Material::Blend::Additive, the GS's ALPHA 0x48) adds
// floor(Cs x As / 128) a layer, as the GS does. Eight faint layers (Cs 2, As 0x26: 2 x 38 / 128 truncates to 0) over a
// grey: the GS leaves the grey as it is; blended exactly, each layer rounds up a level. Hidden video-only window.
#include "bozo/render/gl.h"
#include "bozo/render/renderer.h"
#include <SDL3/SDL.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
using namespace bozo::render;
int main()
{
    if (!SDL_Init(SDL_INIT_VIDEO))
        return 1;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    auto *window = SDL_CreateWindow("Bozo additive arithmetic tests", 64, 48, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!window)
        return 1;
    const auto context = SDL_GL_CreateContext(window);
    if (!context || !gl::load([](const char *s) { return reinterpret_cast<void *>(SDL_GL_GetProcAddress(s)); }))
        return 1;
    auto &r = Renderer::instance();
    r.setEnabled(true);
    r.setPresentsAlone(true);
    r.setClearColour(0);
    const Screen screen{0, 0, 64, 48};
    const float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    Material plain;
    plain.textured = false;
    plain.depthTest = false;
    plain.depthWrite = false;
    plain.blend = Material::Blend::Opaque;
    Material add = plain;
    add.blend = Material::Blend::Additive;
    const auto quad = [&](const Material &m, uint32_t colour) {
        const float xy[6][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 0}, {1, 1}, {0, 1}};
        Vertex v[6];
        for (unsigned i = 0; i < 6; ++i)
        {
            v[i].x = xy[i][0] * 64;
            v[i].y = xy[i][1] * 48;
            v[i].z = 0;
            v[i].u = xy[i][0];
            v[i].v = xy[i][1];
            v[i].rgba = colour;
        }
        r.draw(m, id, v, 6);
    };
    // The grey (0x20, a quarter: byte 64), then the layers (colour 1: Cs byte 2; alpha 0x26).
    const auto picture = [&](int layers) {
        r.beginFrame(screen);
        quad(plain, 0x80202020u);
        for (int i = 0; i < layers; ++i)
            quad(add, 0x26010101u);
        r.endFrame();
        std::vector<uint32_t> rgba;
        std::atomic<bool> done{false}, read{false};
        std::thread reader([&] {
            read = r.readPicture(0, 0, 64, 48, 4, 2, rgba, 2000);
            done = true;
        });
        for (int presents = 0; !done && presents < 400; ++presents)
        {
            gl::api().Viewport(0, 0, 64, 48);
            r.present(0, 0, 64, 48);
            SDL_GL_SwapWindow(window);
            SDL_Delay(5);
        }
        reader.join();
        return read && !rgba.empty() ? static_cast<int>(rgba[0] & 0xffu) : -1;
    };
    unsigned failures = 0;
    picture(0); // the first read waits for a present that shows a frame: one before it
    const int grey = picture(0);
    r.setGsAdditiveArithmetic(false);
    const int exact = picture(8);
    r.setGsAdditiveArithmetic(true);
    const int truncated = picture(8);
    r.setGsAdditiveArithmetic(false);
    if (grey < 0 || exact < 0 || truncated < 0)
    {
        std::printf("FAIL no picture read back (%d, %d, %d)\n", grey, exact, truncated);
        ++failures;
    }
    else
    {
        if (truncated != grey)
        {
            std::printf("FAIL truncated: %d, the grey alone %d\n", truncated, grey);
            ++failures;
        }
        if (exact < grey + 8)
        {
            std::printf("FAIL exact: %d, the grey alone %d (eight layers rounded up expected)\n", exact, grey);
            ++failures;
        }
    }
    SDL_GL_DestroyContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    if (failures)
        std::printf("%u failures\n", failures);
    else
        std::printf("additive arithmetic: ok (grey %d, exact %d, truncated %d)\n", grey, exact, truncated);
    return failures ? 1 : 0;
}
