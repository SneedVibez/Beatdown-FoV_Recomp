// SPDX-License-Identifier: MIT
// Renderer::setGsAlphaArithmetic: an alpha blend (Material::Blend::Alpha, the GS's ALPHA 0x44) ends each layer as
// floor((Cs - Cd) x As / 128) + Cd, as the GS does. Eight faint layers (Cs 253, As 2) over a grey: on the GS each adds
// its whole levels only (64 to 80); blended exactly, each rounds to nearest and gains most of a level (64 to 88).
// Also a GS blend of that form (gsBlend, A Cs, B Cd, C As, D Cd). Hidden video-only window.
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
    auto *window = SDL_CreateWindow("Bozo alpha arithmetic tests", 64, 48, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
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
    Material alpha = plain;
    alpha.blend = Material::Blend::Alpha;
    Material gsAlpha = plain;
    gsAlpha.gsBlend = true;
    gsAlpha.blendA = 0, gsAlpha.blendB = 1, gsAlpha.blendC = 0, gsAlpha.blendD = 1;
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
    // The grey (0x20: byte 64), then the layers (colour 0x7f: Cs byte 253; alpha 2), each a Material of its own form.
    const auto picture = [&](const Material *layer, int layers, uint32_t base) {
        r.beginFrame(screen);
        quad(plain, base);
        for (int i = 0; i < layers; ++i)
            quad(*layer, 0x027f7f7fu);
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
    picture(&alpha, 0, 0x80202020u); // the first read waits for a present that shows a frame: one before it
    const int grey = picture(&alpha, 0, 0x80202020u), cs = picture(&alpha, 0, 0x807f7f7fu);
    int gs = grey;
    for (int i = 0; i < 8; ++i)
        gs += (cs - gs) * 2 / 128; // the GS: floor((Cs - Cd) x As / 128) + Cd (Cs > Cd: the division truncates)
    r.setGsAlphaArithmetic(false);
    const int exact = picture(&alpha, 8, 0x80202020u);
    r.setGsAlphaArithmetic(true);
    const int truncated = picture(&alpha, 8, 0x80202020u), truncatedGs = picture(&gsAlpha, 8, 0x80202020u);
    r.setGsAlphaArithmetic(false);
    if (grey < 0 || cs < 0 || exact < 0 || truncated < 0 || truncatedGs < 0)
    {
        std::printf("FAIL no picture read back (%d, %d, %d, %d, %d)\n", grey, cs, exact, truncated, truncatedGs);
        ++failures;
    }
    else
    {
        if (truncated != gs || truncatedGs != gs)
        {
            std::printf("FAIL truncated: %d (Blend::Alpha), %d (GS blend 0x44), the GS's %d\n", truncated, truncatedGs, gs);
            ++failures;
        }
        if (exact < gs + 4)
        {
            std::printf("FAIL exact: %d, the GS's %d (eight layers rounded to nearest expected higher)\n", exact, gs);
            ++failures;
        }
    }
    SDL_GL_DestroyContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    if (failures)
        std::printf("%u failures\n", failures);
    else
        std::printf("alpha arithmetic: ok (grey %d, Cs %d, exact %d, truncated %d, GS %d)\n", grey, cs, exact, truncated, gs);
    return failures ? 1 : 0;
}
