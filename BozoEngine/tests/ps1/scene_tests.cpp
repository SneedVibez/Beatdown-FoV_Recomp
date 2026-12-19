// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target's GL picture recorder (runtime/ps1/scene.cpp) over the soft backend, without a window: display
// buffers and flips, a buffer's backdrop, primitives as draws (positions, colours, texture coordinates, the decoded
// page through its CLUT, the semi-transparency modes as blends, a triangle too large for the hardware left out), and a
// write that is not a primitive folding a buffer; with texture smoothing on, a polygon smoothed where minified.
#include "bozo/ps1/scene.h"
#include "bozo/render/renderer.h"

#include <cstdio>
#include <cstdlib>

// The soft backend (runtime/ps1/internal.h)
void gpu_packet(const uint32_t *p, size_t n);
void gpu_image_word(uint32_t w);
void gpu_gp1(uint32_t v);

namespace
{
    int g_failures = 0;

    void check(bool ok, const char *what)
    {
        if (!ok)
        {
            std::fprintf(stderr, "FAIL: %s\n", what);
            ++g_failures;
        }
    }

    void packet(std::initializer_list<uint32_t> words)
    {
        const std::vector<uint32_t> p(words);
        gpu_packet(p.data(), p.size());
    }

    using bozo::ps1::SceneFrame;
    using bozo::render::Material;

    bool near(float a, float b) { return a > b - 1e-4f && a < b + 1e-4f; }
    constexpr float kNudge = 1.0f / 128.0f; // scene.cpp: the draws 1/128 pixel up and left, off the centres of a larger picture
}

int main()
{
    using namespace bozo::ps1;
    gpu_gp1(0x08000001u); // 320 x 240, 15-bit
    gpu_gp1(0x03000000u); // display on
    gpu_gp1(0x05000000u); // shown: (0, 0)
    setSceneRecording(true);
    SceneFrame frame;
    check(!takeScene(frame), "a buffer nothing was drawn into: the soft picture");

    // Flip to (0, 240): the game draws into (0, 0) next.
    gpu_gp1(0x05000000u | (240u << 10));
    for (uint32_t w : {0xE3000000u, 0xE4000000u | 319u | (239u << 10), 0xE5000000u, 0xE6000000u, 0xE1000000u}) packet({w});
    packet({0x02102030u, 0x00000000u, (240u << 16) | 320u}); // clear (0, 0) to rgb 30 20 10: before any draw, not a fold

    // A 4-bit CLUT at (512, 480): entry 1 = pure red (0x001F), entry 2 = blue with the semi-transparency bit (0xFC00).
    packet({0xA0000000u, (480u << 16) | 512u, (1u << 16) | 16u});
    for (uint32_t w : {0x001F0000u, 0x0000FC00u, 0u, 0u, 0u, 0u, 0u, 0u}) gpu_image_word(w);
    // Texture page 8 (x 512, y 0), 4-bit: row 0's first texels 1, 2, 0, 1 (one word: nibbles 1 2 0 1).
    packet({0xA0000000u, (0u << 16) | 512u, (1u << 16) | 1u});
    gpu_image_word(0x1021u);

    // A flat untextured triangle, opaque.
    packet({0x20405060u, (10u << 16) | 10u, (10u << 16) | 50u, (40u << 16) | 10u});
    // A textured rectangle 16 x 1, semi-transparent (mode 1, B + F), modulated by 0x80 0x80 0x80, page 8, CLUT (512, 480).
    packet({0xE1000000u | 8u | (1u << 5)});
    const uint32_t clut = (480u << 6) | (512u / 16u);
    packet({0x66808080u, (100u << 16) | 100u, (clut << 16) | 0u, (1u << 16) | 16u});
    // An untextured Gouraud quad, semi-transparent mode 2 (B - F), through E1.
    packet({0xE1000000u | (2u << 5)});
    packet({0x3A0000FFu, (200u << 16) | 200u, 0x0000FF00u, (200u << 16) | 220u, 0x00FF0000u, (220u << 16) | 200u, 0x00FFFFFFu,
            (220u << 16) | 220u});
    // A triangle 512 pixels high: the hardware draws none (nor does the soft backend), so it is not kept.
    packet({0x20FFFFFFu, (0u << 16) | 0u, (0u << 16) | 10u, (512u << 16) | 5u});
    // Off the shown buffers: (640, 0) is no display buffer.
    for (uint32_t w : {0xE3000000u | 640u, 0xE4000000u | 959u | (239u << 10)}) packet({w});
    packet({0x20FFFFFFu, (5u << 16) | 645u, (5u << 16) | 700u, (60u << 16) | 645u});

    gpu_gp1(0x05000000u); // flip back: (0, 0) shown, with its draws
    check(takeScene(frame), "the drawn buffer, shown: its draws");
    check(near(frame.screen.originX, 0) && near(frame.screen.originY, 0) && near(frame.screen.width, 320) &&
              near(frame.screen.height, 240), "the screen is the displayed area in picture memory");
    // backdrop, triangle, rect (plain texels), rect (semi texels), quad
    check(frame.draws.size() == 5, "a backdrop, then the triangle, the rectangle twice, the quad (the oversized and off-buffer ones not)");
    if (frame.draws.size() == 5)
    {
        const auto &bd = frame.draws[0];
        check(bd.texture && bd.texture->width == 320 && bd.texture->height == 240, "the backdrop is the buffer's 320 x 240");
        check(bd.texture && (bd.texture->rgba[0] & 0xFFFFFFu) == ((0x30u >> 3 << 3 | 0x30u >> 5) | ((0x20u >> 3 << 3 | 0x20u >> 5) << 8) |
                                                                     ((0x10u >> 3 << 3 | 0x10u >> 5) << 16)),
              "the backdrop holds the clear made before the first draw");
        check(bd.material.blend == Material::Blend::Opaque, "the backdrop is opaque");

        const auto &tri = frame.draws[1];
        check(!tri.texture && tri.material.directColour && tri.material.blend == Material::Blend::Opaque && !tri.material.gsBlend,
              "a flat triangle: untextured, its colour as it is, opaque");
        check(tri.vertices.size() == 3 && near(tri.vertices[1].x, 50.5f - kNudge) && near(tri.vertices[1].y, 10.5f - kNudge) &&
                  (tri.vertices[2].rgba & 0xFFFFFFu) == 0x405060u, "its vertices on the pixel centres it was drawn at (1/128 up and left), its colour on each");
        check(near(tri.clip[0], 0) && near(tri.clip[2], 320) && near(tri.clip[3], 240), "clipped to the drawing area (exclusive)");

        const auto &plain = frame.draws[2], &semi = frame.draws[3];
        check(plain.texture && semi.texture && plain.texture != semi.texture, "a semi-transparent texture: two variants");
        if (plain.texture && semi.texture)
        {
            check(plain.texture->rgba[0] == 0x800000FFu, "texel 0: CLUT entry 1, red, opaque");
            check(plain.texture->rgba[1] == 0u && semi.texture->rgba[1] == 0x80FF0000u,
                  "texel 1: entry 2 has the semi-transparency bit: only in the blended variant");
            check(plain.texture->rgba[2] == 0u && semi.texture->rgba[2] == 0u, "texel 2: colour 0, transparent in both");
            check(semi.texture->rgba[0] == 0u, "a plain texel is not blended");
        }
        check(!plain.material.gsBlend && plain.material.alphaTest, "the plain texels opaque, alpha tested");
        check(semi.material.gsBlend && semi.material.blendA == 0 && semi.material.blendB == 2 && semi.material.blendC == 2 &&
                  semi.material.blendD == 1 && semi.material.blendFix == 0x80, "mode 1, B + F: (Cs - 0) * 1 + Cd");
        check(plain.vertices.size() == 6 && near(plain.vertices[3].x, 116.5f - kNudge) && near(plain.vertices[4].y, 101.5f - kNudge) &&
                  near(plain.vertices[4].u, 16.0f / 256.0f), "the rectangle's corners, its texture across 16 texels");
        check((plain.vertices[0].rgba & 0xFFFFFFu) == 0x808080u, "modulated by 0x80: neutral");

        const auto &quad = frame.draws[4];
        check(quad.vertices.size() == 6 && quad.material.gsBlend && quad.material.blendA == 1 && quad.material.blendB == 0 &&
                  quad.material.blendD == 2, "mode 2, B - F: (Cd - Cs) * 1 + 0, two triangles");
        check((quad.vertices[1].rgba & 0xFFFFFFu) == 0x00FF00u && (quad.vertices[5].rgba & 0xFFFFFFu) == 0xFFFFFFu,
              "Gouraud: each vertex its own colour");
    }
    check(takeScene(frame) && frame.draws.size() == 5, "shown again at the next VBlank: the same draws");

    // A write that is not a primitive into the buffer with draws: folded into its backdrop, at 1x.
    gpu_gp1(0x05000000u | (240u << 10)); // flip away
    for (uint32_t w : {0xE3000000u, 0xE4000000u | 319u | (239u << 10), 0xE5000000u}) packet({w});
    packet({0x20000000u, (0u << 16) | 0u, (0u << 16) | 30u, (30u << 16) | 0u});
    packet({0xA0000000u, (5u << 16) | 5u, (1u << 16) | 2u});
    gpu_image_word(0x7FFF7FFFu); // two white pixels at (5, 5)
    gpu_gp1(0x05000000u);
    check(takeScene(frame) && frame.draws.size() == 1, "an image loaded over the draws: the backdrop alone");
    if (!frame.draws.empty() && frame.draws[0].texture)
    {
        check((frame.draws[0].texture->rgba[5 * 320 + 5] & 0xFFFFFFu) == 0xFFFFFFu, "the backdrop has the loaded image");
        check((frame.draws[0].texture->rgba[2 * 320 + 2] & 0xFFFFFFu) == 0u, "and the triangle drawn before it (black)");
    }

    gpu_gp1(0x03000001u); // display off
    check(!takeScene(frame), "display off: the soft picture");
    const SceneStats stats = sceneStats();
    check(stats.primitives == 6 && stats.folds == 1 && stats.decodes == 2, "the counts: 6 primitives seen, 1 fold, 2 decodes");

    // Texture smoothing on: a textured polygon's texture gets levels averaged by alpha and is smoothed where minified
    // (alpha test at half); a rectangle stays as it was.
    bozo::render::Renderer::instance().setTextureSmoothing(16);
    gpu_gp1(0x03000000u);
    gpu_gp1(0x05000000u | (240u << 10));
    for (uint32_t w : {0xE3000000u, 0xE4000000u | 319u | (239u << 10), 0xE5000000u}) packet({w});
    packet({0x24808080u, (10u << 16) | 10u, (clut << 16) | 0u, (10u << 16) | 40u, (8u << 16) | 4u, (40u << 16) | 10u,
            (4u << 8) | 0u}); // a flat textured triangle, page 8, opaque
    packet({0x24808080u, (10u << 16) | 50u, (clut << 16) | 16u, (10u << 16) | 80u, (8u << 16) | 20u, (40u << 16) | 50u,
            (20u << 8) | 16u}); // the same, from other texels of the page
    packet({0xE1000000u | 8u});
    packet({0x64808080u, (100u << 16) | 100u, (clut << 16) | 0u, (1u << 16) | 16u}); // a textured rectangle, opaque
    gpu_gp1(0x05000000u);
    check(takeScene(frame) && frame.draws.size() == 4, "smoothing on: a backdrop, the two triangles apart, the rectangle");
    if (frame.draws.size() == 4)
    {
        const auto &tri = frame.draws[1], &other = frame.draws[2], &rect = frame.draws[3];
        check(tri.material.uvBounds[0] == 0.0f && tri.material.uvBounds[1] == 0.0f && tri.material.uvBounds[2] == 5.0f / 256.0f &&
                  tri.material.uvBounds[3] == 5.0f / 256.0f,
              "the polygon's texels in the page: u 0..4, v 0..4 (to past the last)");
        check(other.material.uvBounds[0] == 16.0f / 256.0f && other.material.uvBounds[3] == 21.0f / 256.0f && other.texture == tri.texture,
              "the second polygon: the same texture, its own texels (u 16, v up to 20), a draw of its own");
        check(tri.material.smoothFar && tri.material.nearest && tri.material.alphaRef == 0x40,
              "the polygon: point sampled up close, smoothed where minified, its alpha tested at half");
        check(tri.texture && tri.texture->levels.size() == 8 && tri.texture->levels[0].size() == 128u * 128u &&
                  tri.texture->levels[7].size() == 1u,
              "its texture with levels 128 x 128 down to 1 x 1");
        // texels (0, 0) red and (1, 0) blue, both opaque, (0, 1) and (1, 1) transparent: half covered, their colours
        // averaged without the transparent ones'
        check(tri.texture && !tri.texture->levels.empty() && tri.texture->levels[0][0] == 0x40800080u,
              "level 1's first texel: coverage half (0x40), red and blue averaged (0x80 each), no darkening");
        check(!rect.material.smoothFar && rect.material.alphaRef == 0 && rect.texture && rect.texture->levels.empty() &&
                  rect.material.uvBounds[2] == 0.0f,
              "the rectangle: as before, no levels, no bounds");
    }
    bozo::render::Renderer::instance().setTextureSmoothing(0);
    setSceneRecording(false);

    if (g_failures) std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
