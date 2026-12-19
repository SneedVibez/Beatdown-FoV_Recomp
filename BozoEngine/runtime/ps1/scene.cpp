// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target's GL picture (bozo/ps1/scene.h): libgpu's primitives, as the soft backend parses them, recorded as
// the engine renderer's draws for the display buffer they land in.
//
// - Positions are picture memory pixels: the renderer's screen is the displayed area there, drawn at the window's
//   resolution. A pixel's centre (x + 0.5) samples a primitive as the soft backend's integer point x does, so at 1x
//   the two cover the same pixels (but for the hardware's own edge rules on slanted edges).
// - Textures are 256 x 256 RGBA images decoded from picture memory as it is when the primitive is drawn: the page at
//   its colour depth, through its CLUT and the texture window. Colour 0 is transparent (alpha 0); the rest is opaque
//   (alpha 0x80) and drawn with an alpha test. A semi-transparent primitive is drawn twice: its texels without the
//   semi-transparency bit opaque, then those with it blended. A decode is kept until picture memory under its page or
//   CLUT changes.
// - Semi-transparency (psx-spx "GPU Semi-Transparency"): B/2 + F/2, B + F, B - F, B + F/4, as the GS's blend
//   (A - B) * C + D with C fixed.
// - Not reproduced: the mask bit (set and check), dithering, the 24-bit display (shown by the soft picture).
#include "bozo/ps1/scene.h"
#include "internal.h"
#include "bozo/render/renderer.h"
#include "bozo/state.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <unordered_map>

bool g_sceneOn = false;
bool g_ui = false;      // the walk is in the 2D's slots
int g_uiSlots = 0;      // setUiSlots
bool g_wideOn = false;  // setWidescreen
uint64_t g_projSeen = 0;
int g_quiet = 1000;     // VBlanks since the GTE last projected

namespace
{
    using bozo::ps1::SceneDraw;
    using bozo::ps1::SceneFrame;
    using bozo::render::Material;
    using bozo::render::Texture;
    using bozo::render::Vertex;

    // Picture memory in cells of 64 x 16 pixels, each with the stamp of its last write: a decoded page is current while
    // no cell under its page or CLUT has a newer stamp.
    constexpr int kCellW = 64, kCellH = 16, kCellsX = 1024 / kCellW, kCellsY = 512 / kCellH;
    uint64_t g_cells[kCellsY][kCellsX] = {};
    uint64_t g_stamp = 1;
    // Widescreen: the cells whose pixels hold narrowed 3D (drawn while the GTE narrowed X), until a fill or an image
    // covers them; a copy carries them. A backdrop mostly made of them is widened with the 3D.
    bool g_narrowCell[kCellsY][kCellsX] = {};

    template <typename F> void eachCoveredCell(int x, int y, int w, int h, F f) // cells wholly inside the rectangle
    {
        for (int cy = 0; cy < kCellsY; ++cy)
            for (int cx = 0; cx < kCellsX; ++cx)
                if (cx * kCellW >= x && (cx + 1) * kCellW <= x + w && cy * kCellH >= y && (cy + 1) * kCellH <= y + h) f(cx, cy);
    }

    void markCells(int x0, int y0, int x1, int y1) // inclusive, clamped to picture memory
    {
        x0 = std::clamp(x0, 0, 1023);
        x1 = std::clamp(x1, 0, 1023);
        y0 = std::clamp(y0, 0, 511);
        y1 = std::clamp(y1, 0, 511);
        if (x1 < x0 || y1 < y0) return;
        ++g_stamp;
        for (int cy = y0 / kCellH; cy <= y1 / kCellH; ++cy)
            for (int cx = x0 / kCellW; cx <= x1 / kCellW; ++cx) g_cells[cy][cx] = g_stamp;
    }

    uint64_t newest(int x0, int y0, int w, int h) // the newest stamp under a rectangle (wrapping as picture memory)
    {
        uint64_t s = 0;
        for (int cy = y0 / kCellH; cy <= (y0 + h - 1) / kCellH; ++cy)
            for (int cx = x0 / kCellW; cx <= (x0 + w - 1) / kCellW; ++cx)
                s = std::max(s, g_cells[cy % kCellsY][cx % kCellsX]);
        return s;
    }

    uint32_t rgba15(uint16_t c) // 5-bit channels widened to 8, alpha 0x80
    {
        const uint32_t r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
        return ((r << 3) | (r >> 2)) | (((g << 3) | (g >> 2)) << 8) | (((b << 3) | (b >> 2)) << 16) | 0x80000000u;
    }

    uint64_t g_textureVersion = 0;
    bozo::ps1::SceneStats g_stats;

    std::shared_ptr<Texture> newTexture(uint32_t w, uint32_t h)
    {
        auto t = std::make_shared<Texture>();
        t->width = w;
        t->height = h;
        t->rgba.resize(static_cast<size_t>(w) * h);
        t->version = ++g_textureVersion;
        t->key = t->version;
        return t;
    }

    // A page's mip levels for texture smoothing (Material::smoothFar), each texel the average of the four under it by
    // their alpha: its alpha their coverage (0x80 all four), its colour that of its shown texels only. Averaged as they
    // are, the transparent texels (0) would darken a cutout's edges as it gets smaller.
    void addLevels(Texture &t)
    {
        const std::vector<uint32_t> *from = &t.rgba;
        for (uint32_t w = t.width / 2, h = t.height / 2, fw = t.width; w >= 1 && h >= 1; fw = w, w /= 2, h /= 2)
        {
            std::vector<uint32_t> level(static_cast<size_t>(w) * h);
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x)
                {
                    uint32_t a = 0, r = 0, g = 0, b = 0;
                    for (uint32_t k = 0; k < 4; ++k)
                    {
                        const uint32_t c = (*from)[static_cast<size_t>(y * 2 + k / 2) * fw + x * 2 + k % 2], ca = c >> 24;
                        a += ca;
                        r += (c & 0xFF) * ca;
                        g += (c >> 8 & 0xFF) * ca;
                        b += (c >> 16 & 0xFF) * ca;
                    }
                    level[static_cast<size_t>(y) * w + x] =
                        a ? (r + a / 2) / a | (g + a / 2) / a << 8 | (b + a / 2) / a << 16 | (a + 2) / 4 << 24 : 0u;
                }
            t.levels.push_back(std::move(level));
            from = &t.levels.back();
            if (w == 1 || h == 1) break;
        }
    }

    // Decoded pages: (page, CLUT, window, variant, levels) -> the decode and the newest stamp it saw.
    // Variant 0: every non-zero texel; 1: those without the semi-transparency bit; 2: those with it. With levels: its
    // mip levels made (addLevels).
    struct Decoded
    {
        std::shared_ptr<const Texture> texture;
        uint64_t stamp = 0;
    };
    std::unordered_map<uint64_t, Decoded> g_decoded;

    std::shared_ptr<const Texture> page(uint32_t page, uint32_t clut, uint32_t window, int variant, bool levels)
    {
        const uint32_t depth = std::min<uint32_t>((page >> 7) & 3, 2);
        const int bx = static_cast<int>(page & 15) * 64, by = static_cast<int>((page >> 4) & 1) * 256;
        const int cx = static_cast<int>(clut & 0x3F) * 16, cy = static_cast<int>((clut >> 6) & 0x1FF);
        const int pageW = depth == 0 ? 64 : depth == 1 ? 128 : 256;
        uint64_t stamp = newest(bx, by, pageW, 256);
        if (depth < 2) stamp = std::max(stamp, newest(cx, cy, depth == 0 ? 16 : 256, 1));
        const uint64_t key = (static_cast<uint64_t>(page & 0x19F)) | (static_cast<uint64_t>(depth < 2 ? clut & 0x7FFF : 0) << 9) |
                             (static_cast<uint64_t>(window & 0xFFFFF) << 24) | (static_cast<uint64_t>(variant) << 44) |
                             (static_cast<uint64_t>(levels) << 46);
        auto found = g_decoded.find(key);
        if (found != g_decoded.end() && found->second.stamp == stamp) return found->second.texture;
        if (g_decoded.size() > 1024) g_decoded.clear();

        const uint16_t *vram = gpu_vram();
        const uint32_t maskX = window & 31, maskY = (window >> 5) & 31, offX = (window >> 10) & 31, offY = (window >> 15) & 31;
        auto t = newTexture(256, 256);
        t->key = key | (1ull << 62); // its GPU copy's slot (Material::tex0): one per page, CLUT, window and variant
        for (int v = 0; v < 256; ++v)
            for (int u = 0; u < 256; ++u)
            {
                const int tu = (u & ~static_cast<int>(maskX * 8)) | static_cast<int>((offX & maskX) * 8);
                const int tv = (v & ~static_cast<int>(maskY * 8)) | static_cast<int>((offY & maskY) * 8);
                const uint16_t *row = vram + static_cast<size_t>((by + tv) & 511) * 1024;
                uint16_t c;
                if (depth == 0)
                    c = vram[static_cast<size_t>(cy & 511) * 1024 + ((cx + ((row[(bx + tu / 4) & 1023] >> ((tu & 3) * 4)) & 15)) & 1023)];
                else if (depth == 1)
                    c = vram[static_cast<size_t>(cy & 511) * 1024 + ((cx + ((row[(bx + tu / 2) & 1023] >> ((tu & 1) * 8)) & 0xFF)) & 1023)];
                else
                    c = row[(bx + tu) & 1023];
                const bool shown = c != 0 && (variant == 0 || (variant == 1) == !(c & 0x8000));
                t->rgba[static_cast<size_t>(v) * 256 + u] = shown ? rgba15(c) : 0u;
            }
        if (levels) addLevels(*t);
        ++g_stats.decodes;
        g_decoded[key] = Decoded{t, stamp};
        return t;
    }

    // A 2D primitive's vertices in a draw, and its pixels (placed in widescreen).
    struct UiPrim
    {
        size_t draw, first, count;
        int x0, y0, x1, y1;
    };

    // A display buffer: an area shown at some time, with what was drawn into it since.
    struct Buffer
    {
        std::vector<UiPrim> ui;
        bool backdropNarrowed = false; // its backdrop mostly narrowed 3D (g_narrowCell)
        bool drew3d = false;      // a 3D primitive among its draws
        // Widescreen: its pixels as they were when the walk reached the 2D after drawing 3D, and the 2D drawn over
        // them then, the backdrop while only 2D is drawn over them since (a paused game redrawing its menu over its
        // last picture: that picture's 2D, drawn 4:3 by the soft backend, would show stretched behind the new; its
        // HUD, no longer drawn, is replayed placed). A copy of a whole buffer onto another carries them.
        std::vector<uint16_t> clean;
        bool cleanValid = false;
        std::vector<SceneDraw> cleanUi;
        std::vector<UiPrim> cleanUiPrims;
        bool snapOpen = false; // the 2D after the snapshot still being drawn: kept when the buffer's draws end
        size_t snapDraw = 0, snapUi = 0;
        // the replayed 2D's textures, copied under keys of their own: the page they came from may be decoded anew
        // (its picture memory reloaded) under the same key, which the renderer keeps one GPU copy of
        std::unordered_map<const Texture *, std::shared_ptr<const Texture>> cleanTextures;
        int x = 0, y = 0, w = 0, h = 0;
        bool active = false;  // a backdrop taken, draws following it
        bool written = false; // a non-primitive write since: fold before going on
        bool drawnShown = false;
        int shownFrames = 0;  // VBlanks in a row it was drawn into while shown
        size_t vertices = 0;
        uint64_t used = 0;
        std::vector<SceneDraw> draws; // draws[0]: the backdrop
    };
    std::vector<Buffer> g_buffers;
    int g_shown = -1;
    uint64_t g_use = 0;
    constexpr size_t kMostVertices = 300000; // a buffer drawn into for long without being shown again: folded

    bool overlaps(const Buffer &b, int x0, int y0, int x1, int y1) // inclusive
    {
        return x0 < b.x + b.w && x1 >= b.x && y0 < b.y + b.h && y1 >= b.y;
    }

    // The 2D drawn since the clean snapshot, kept with it (Buffer::clean), when the buffer's draws end.
    void closeSnap(Buffer &b)
    {
        if (!b.snapOpen) return;
        b.snapOpen = false;
        const size_t from = std::min(b.snapDraw, b.draws.size());
        b.cleanUi.assign(b.draws.begin() + static_cast<std::ptrdiff_t>(from), b.draws.end());
        b.cleanTextures.clear();
        b.cleanUiPrims.clear();
        for (size_t k = std::min(b.snapUi, b.ui.size()); k < b.ui.size(); ++k)
            if (b.ui[k].draw >= from)
            {
                UiPrim u = b.ui[k];
                u.draw -= from;
                b.cleanUiPrims.push_back(u);
            }
    }

    // The buffer's backdrop: its pixels now, drawn first and opaque.
    void begin(Buffer &b)
    {
        closeSnap(b);
        auto t = newTexture(static_cast<uint32_t>(b.w), static_cast<uint32_t>(b.h));
        t->key = (1ull << 63) | static_cast<uint64_t>(&b - g_buffers.data()); // a slot per buffer
        const uint16_t *vram = gpu_vram();
        const bool clean = g_wideOn && b.cleanValid && b.clean.size() == static_cast<size_t>(b.w) * b.h;
        for (int y = 0; y < b.h; ++y)
            for (int x = 0; x < b.w; ++x)
                t->rgba[static_cast<size_t>(y) * b.w + x] =
                    rgba15(clean ? b.clean[static_cast<size_t>(y) * b.w + x]
                                 : vram[static_cast<size_t>((b.y + y) & 511) * 1024 + ((b.x + x) & 1023)]);
        SceneDraw d;
        d.material.textured = true;
        d.material.blend = Material::Blend::Opaque;
        d.material.nearest = true;
        d.material.depthTest = false;
        d.material.depthWrite = false;
        d.material.clampU = d.material.clampV = true;
        d.material.tex0 = t->key;
        d.texture = std::move(t);
        const float x0 = static_cast<float>(b.x), y0 = static_cast<float>(b.y), x1 = x0 + b.w, y1 = y0 + b.h;
        const Vertex corner[4] = {{x0, y0, 0, 0, 0, 0x80808080u}, {x1, y0, 0, 1, 0, 0x80808080u},
                                  {x0, y1, 0, 0, 1, 0x80808080u}, {x1, y1, 0, 1, 1, 0x80808080u}};
        d.vertices = {corner[0], corner[1], corner[2], corner[1], corner[3], corner[2]};
        if (b.active && b.draws.size() > 1) ++g_stats.folds;
        b.draws.clear();
        b.ui.clear();
        {
            int cells = 0, narrow = 0;
            for (int cy = std::max(0, b.y / kCellH); cy <= std::min(kCellsY - 1, (b.y + b.h - 1) / kCellH); ++cy)
                for (int cx = std::max(0, b.x / kCellW); cx <= std::min(kCellsX - 1, (b.x + b.w - 1) / kCellW); ++cx)
                {
                    ++cells;
                    narrow += g_narrowCell[cy][cx] ? 1 : 0;
                }
            b.backdropNarrowed = g_wideOn && cells > 0 && narrow * 2 >= cells;
        }
        b.drew3d = false;
        b.draws.push_back(std::move(d));
        b.vertices = 6;
        if (clean)
            for (size_t k = 0; k < b.cleanUiPrims.size(); ++k)
            {
                if (k == 0 || b.cleanUiPrims[k].draw != b.cleanUiPrims[k - 1].draw)
                    if (b.cleanUiPrims[k].draw < b.cleanUi.size())
                    {
                        b.draws.push_back(b.cleanUi[b.cleanUiPrims[k].draw]);
                        SceneDraw &d = b.draws.back();
                        if (d.texture)
                        {
                            std::shared_ptr<const Texture> &own = b.cleanTextures[d.texture.get()];
                            if (!own)
                            {
                                auto copy = std::make_shared<Texture>(*d.texture);
                                copy->version = ++g_textureVersion;
                                copy->key = (1ull << 61) | copy->version;
                                own = std::move(copy);
                            }
                            d.texture = own;
                            d.material.tex0 = own->key;
                        }
                        b.vertices += d.vertices.size();
                    }
                UiPrim u = b.cleanUiPrims[k];
                u.draw = b.draws.size() - 1;
                b.ui.push_back(u);
            }
        b.active = true;
        b.written = false;
    }

    void reset(Buffer &b)
    {
        closeSnap(b);
        b.active = b.written = b.drawnShown = false;
        b.shownFrames = 0;
        b.draws.clear();
        b.ui.clear();
        b.drew3d = false;
        b.vertices = 0;
    }

    // The shown buffer, found or made for the display area now (at most 8 kept: the least used goes).
    int shownBuffer()
    {
        int x, y, w, h;
        bool rgb24;
        gpu_display_rect(x, y, w, h, rgb24);
        for (size_t i = 0; i < g_buffers.size(); ++i)
            if (g_buffers[i].x == x && g_buffers[i].y == y && g_buffers[i].w == w && g_buffers[i].h == h) return static_cast<int>(i);
        Buffer b;
        b.x = x;
        b.y = y;
        b.w = w;
        b.h = h;
        if (g_buffers.size() < 8)
        {
            g_buffers.push_back(std::move(b));
            return static_cast<int>(g_buffers.size() - 1);
        }
        size_t oldest = g_shown == 0 ? 1 : 0;
        for (size_t i = 0; i < g_buffers.size(); ++i)
            if (static_cast<int>(i) != g_shown && g_buffers[i].used < g_buffers[oldest].used) oldest = i;
        g_buffers[oldest] = std::move(b);
        return static_cast<int>(oldest);
    }

    // The draw's blend from E1's semi-transparency mode (psx-spx): B/2 + F/2, B + F, B - F, B + F/4.
    void semiBlend(Material &m, uint32_t mode)
    {
        m.gsBlend = true;
        switch (mode & 3)
        {
        case 0: m.blendA = 0; m.blendB = 1; m.blendC = 2; m.blendD = 1; m.blendFix = 0x40; break; // (F - B) / 2 + B
        case 1: m.blendA = 0; m.blendB = 2; m.blendC = 2; m.blendD = 1; m.blendFix = 0x80; break; // F + B
        case 2: m.blendA = 1; m.blendB = 0; m.blendC = 2; m.blendD = 2; m.blendFix = 0x80; break; // B - F
        default: m.blendA = 0; m.blendB = 2; m.blendC = 2; m.blendD = 1; m.blendFix = 0x20; break; // F / 4 + B
        }
    }

    bool sameState(const SceneDraw &a, const Material &m, const std::shared_ptr<const Texture> &t, const float clip[4])
    {
        return a.texture == t && std::memcmp(a.clip, clip, sizeof a.clip) == 0 && a.material.textured == m.textured &&
               a.material.lines == m.lines && a.material.blend == m.blend && a.material.gsBlend == m.gsBlend &&
               a.material.blendA == m.blendA && a.material.blendB == m.blendB && a.material.blendC == m.blendC &&
               a.material.blendD == m.blendD && a.material.blendFix == m.blendFix && a.material.alphaTest == m.alphaTest &&
               a.material.directColour == m.directColour && a.material.alphaRef == m.alphaRef && a.material.smoothFar == m.smoothFar &&
               std::memcmp(a.material.uvBounds, m.uvBounds, sizeof m.uvBounds) == 0;
    }

    void add(Buffer &b, const Material &m, const std::shared_ptr<const Texture> &t, const float clip[4], const Vertex *v, size_t n,
             bool ui, const int box[4])
    {
        // A semi-transparent draw is not merged with the one before (each blends over what is drawn before it).
        if (!m.gsBlend && b.draws.size() > 1 && b.draws.back().ui == ui && sameState(b.draws.back(), m, t, clip))
            b.draws.back().vertices.insert(b.draws.back().vertices.end(), v, v + n);
        else
        {
            SceneDraw d;
            d.material = m;
            d.material.tex0 = t ? t->key : 0;
            d.texture = t;
            std::memcpy(d.clip, clip, sizeof d.clip);
            d.vertices.assign(v, v + n);
            d.ui = ui;
            b.draws.push_back(std::move(d));
        }
        if (ui)
            b.ui.push_back({b.draws.size() - 1, b.draws.back().vertices.size() - n, n, box[0], box[1], box[2], box[3]});
        b.vertices += n;
    }

    uint32_t colour(const GpuVertex &v, bool textured, bool raw)
    {
        if (raw) return 0x80808080u;
        (void)textured;
        return static_cast<uint32_t>(v.r) | (static_cast<uint32_t>(v.g) << 8) | (static_cast<uint32_t>(v.b) << 16) | 0x80000000u;
    }
}

void scene_primitive(const GpuPrimitive &p)
{
    // its pixels: the bounding box in the drawing area
    int x0 = 1 << 20, y0 = 1 << 20, x1 = -(1 << 20), y1 = -(1 << 20);
    for (int k = 0; k < p.count; ++k)
    {
        x0 = std::min(x0, p.v[k].x);
        y0 = std::min(y0, p.v[k].y);
        x1 = std::max(x1, p.v[k].x + (p.kind == GpuPrimitive::Rect ? p.w - 1 : 0));
        y1 = std::max(y1, p.v[k].y + (p.kind == GpuPrimitive::Rect ? p.h - 1 : 0));
    }
    x0 = std::max(x0, p.clip[0]);
    y0 = std::max(y0, p.clip[1]);
    x1 = std::min(x1, p.clip[2]);
    y1 = std::min(y1, p.clip[3]);
    if (x1 < x0 || y1 < y0) return;
    ++g_stats.primitives;

    // Every buffer it lands in records it, after the backdrop of what was there before it.
    std::vector<Buffer *> into;
    for (Buffer &b : g_buffers)
        if (overlaps(b, x0, y0, x1, y1)) into.push_back(&b);
    markCells(x0, y0, x1, y1);
    if (into.empty()) return;
    for (Buffer *b : into)
        if (!b->active || b->written) begin(*b);

    const float clip[4] = {static_cast<float>(p.clip[0]), static_cast<float>(p.clip[1]), static_cast<float>(p.clip[2] + 1),
                           static_cast<float>(p.clip[3] + 1)};
    Material m;
    m.depthTest = false;
    m.depthWrite = false;
    m.nearest = true;
    m.textured = p.textured;
    m.directColour = !p.textured;
    m.blend = Material::Blend::Opaque;
    m.lines = p.kind == GpuPrimitive::Line;
    // Texture smoothing on: a textured polygon's texture smoothed where it is drawn smaller than its texels (distant 3D),
    // point sampled as before where not (near 3D, a 2D drawn at its size or larger). Its levels averaged by alpha, and
    // the test at half: a cutout's texels drawn where they cover more than half, at any distance. Rectangles (sprites,
    // the HUD) are never drawn smaller.
    const bool smooth = p.textured && p.kind == GpuPrimitive::Polygon && bozo::render::Renderer::instance().textureSmoothing() > 0;
    if (p.textured)
    {
        m.alphaTest = true;
        m.alphaFunc = Material::AlphaFunc::Greater;
        m.alphaRef = smooth ? 0x40 : 0;
        m.smoothFar = smooth;
    }
    if (smooth)
    {
        // Its texels in the page (Material::uvBounds): smoothed, it averages none of its neighbours (a page holds many
        // textures side by side, and is decoded with this primitive's CLUT): from its first texel to past its last,
        // on the block edges a tile in the page sits on (its coordinates 0..31 cover a 32-texel tile).
        int u0 = 255, v0 = 255, u1 = 0, v1 = 0;
        for (int k = 0; k < p.count; ++k)
        {
            u0 = std::min<int>(u0, p.v[k].u);
            v0 = std::min<int>(v0, p.v[k].v);
            u1 = std::max<int>(u1, p.v[k].u);
            v1 = std::max<int>(v1, p.v[k].v);
        }
        m.uvBounds[0] = static_cast<float>(u0) / 256.0f;
        m.uvBounds[1] = static_cast<float>(v0) / 256.0f;
        m.uvBounds[2] = static_cast<float>(u1 + 1) / 256.0f;
        m.uvBounds[3] = static_cast<float>(v1 + 1) / 256.0f;
    }

    Vertex v[6];
    size_t n = 0;
    auto at = [&](const GpuVertex &g, float x, float y, float u, float w, bool flat)
    {
        // The hardware samples each pixel at its integer point and GL at its centre: half a pixel to the right and
        // down puts GL's centres on the hardware's points, so the draws line up with the backdrop and pick the same
        // texels. Drawn larger than 1x, pixel centres also fall right on a primitive's edges, where the texture
        // coordinate is a whole texel: rounding then covers such a centre or not, and samples the texel past the
        // primitive's (a line along a sprite's edge, from its neighbour in the page: the one before at the left or top,
        // the one after at the right or bottom). 1/128 pixel up and left puts the edges between the centres of any
        // usual scale, with every covered centre's coordinate inside the primitive's texels; at 1x the same pixels are
        // covered and each centre sits 1/128 texel past the hardware's point, picking the same texel.
        constexpr float kEdgeNudge = 1.0f / 128.0f;
        Vertex o;
        o.x = x + 0.5f - kEdgeNudge;
        o.y = y + 0.5f - kEdgeNudge;
        o.u = u / 256.0f;
        o.v = w / 256.0f;
        o.rgba = colour(flat ? p.v[0] : g, p.textured, p.raw);
        return o;
    };
    const bool flat = !p.gouraud;
    // The hardware draws no triangle 1024 pixels wide or 512 high or more, nor such a line (psx-spx "GPU Render
    // Polygon Commands"): the soft backend skips them too.
    auto tooLarge = [](const GpuVertex &a, const GpuVertex &b, const GpuVertex &c)
    {
        return std::max({a.x, b.x, c.x}) - std::min({a.x, b.x, c.x}) >= 1024 ||
               std::max({a.y, b.y, c.y}) - std::min({a.y, b.y, c.y}) >= 512;
    };
    if (p.kind == GpuPrimitive::Polygon)
    {
        Vertex q[4];
        for (int k = 0; k < p.count; ++k)
            q[k] = at(p.v[k], static_cast<float>(p.v[k].x), static_cast<float>(p.v[k].y), p.v[k].u, p.v[k].v, flat);
        if (!tooLarge(p.v[0], p.v[1], p.v[2]))
        {
            v[n++] = q[0];
            v[n++] = q[1];
            v[n++] = q[2];
        }
        if (p.count == 4 && !tooLarge(p.v[1], p.v[2], p.v[3]))
        {
            v[n++] = q[1];
            v[n++] = q[2];
            v[n++] = q[3];
        }
        if (n == 0) return;
    }
    else if (p.kind == GpuPrimitive::Line)
    {
        if (tooLarge(p.v[0], p.v[1], p.v[1])) return;
        for (int k = 0; k < 2; ++k)
            v[n++] = at(p.v[k], p.v[k].x + 0.5f, p.v[k].y + 0.5f, 0, 0, flat);
    }
    else
    {
        const GpuVertex &c = p.v[0];
        const float rx0 = static_cast<float>(c.x), ry0 = static_cast<float>(c.y), rx1 = rx0 + p.w, ry1 = ry0 + p.h;
        const float u0 = c.u, v0 = c.v, u1 = u0 + p.w, v1 = v0 + p.h;
        const Vertex q[4] = {at(c, rx0, ry0, u0, v0, true), at(c, rx1, ry0, u1, v0, true), at(c, rx0, ry1, u0, v1, true),
                             at(c, rx1, ry1, u1, v1, true)};
        v[n++] = q[0];
        v[n++] = q[1];
        v[n++] = q[2];
        v[n++] = q[1];
        v[n++] = q[3];
        v[n++] = q[2];
    }

    const uint32_t mode = (p.page >> 5) & 3;
    // In widescreen: the 2D placed on its own; the rest, while the game projects, narrowed 3D in the buffer's pixels
    // (lines are the 3D's wherever they are: a game's rain or sparks in its nearest slots)
    const bool ui = g_wideOn && g_ui && p.kind != GpuPrimitive::Line;
    const bool narrowed = g_wideOn && !ui && g_quiet < 30;
    const int box[4] = {x0, y0, x1, y1};
    if (narrowed)
        for (int cy = std::max(0, y0) / kCellH; cy <= std::min(511, y1) / kCellH; ++cy)
            for (int cx = std::max(0, x0) / kCellW; cx <= std::min(1023, x1) / kCellW; ++cx) g_narrowCell[cy][cx] = true;
    for (Buffer *b : into)
    {
        if (narrowed) b->drew3d = true;
        if (!ui) b->cleanValid = false;
        if (p.textured && p.semi)
        {
            // its plain texels opaque, then its semi-transparent ones blended
            add(*b, m, page(p.page, p.clut, p.window, 1, smooth), clip, v, n, ui, box);
            Material s = m;
            semiBlend(s, mode);
            add(*b, s, page(p.page, p.clut, p.window, 2, smooth), clip, v, n, ui, box);
        }
        else if (p.textured)
            add(*b, m, page(p.page, p.clut, p.window, 0, smooth), clip, v, n, ui, box);
        else if (p.semi)
        {
            Material s = m;
            semiBlend(s, mode);
            add(*b, s, nullptr, clip, v, n, ui, box);
        }
        else
            add(*b, m, nullptr, clip, v, n, ui, box);
        if (g_shown >= 0 && b == &g_buffers[static_cast<size_t>(g_shown)]) b->drawnShown = true;
        if (b->vertices > kMostVertices) b->written = true; // folded at its next use
    }
}

void scene_written(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    markCells(x, y, x + w - 1, y + h - 1);
    for (Buffer &b : g_buffers)
        if (overlaps(b, x, y, x + w - 1, y + h - 1))
        {
            if (b.active) b.written = true;
            b.cleanValid = false;
        }
    eachCoveredCell(x, y, w, h, [](int cx, int cy) { g_narrowCell[cy][cx] = false; });
}

void scene_copied(int sx, int sy, int dx, int dy, int w, int h)
{
    scene_written(dx, dy, w, h);
    eachCoveredCell(dx, dy, w, h, [&](int cx, int cy)
    {
        const int x = (cx * kCellW + kCellW / 2 - dx + sx) & 1023, y = (cy * kCellH + kCellH / 2 - dy + sy) & 511;
        g_narrowCell[cy][cx] = g_narrowCell[y / kCellH][x / kCellW];
    });
    // a whole buffer copied from another's area: its clean pixels and 2D go with it
    for (Buffer &to : g_buffers)
    {
        if (to.x < dx || to.y < dy || to.x + to.w > dx + w || to.y + to.h > dy + h) continue;
        for (Buffer &from : g_buffers)
            if (&from != &to && from.x == to.x - dx + sx && from.y == to.y - dy + sy && from.w == to.w && from.h == to.h &&
                from.cleanValid)
            {
                closeSnap(from);
                to.clean = from.clean;
                to.cleanUi = from.cleanUi;
                to.cleanUiPrims = from.cleanUiPrims;
                to.cleanTextures = from.cleanTextures;
                // moved to the copy's place
                const float mx = static_cast<float>(to.x - from.x), my = static_cast<float>(to.y - from.y);
                for (SceneDraw &d : to.cleanUi)
                {
                    for (Vertex &v : d.vertices)
                    {
                        v.x += mx;
                        v.y += my;
                    }
                    if (d.clip[2] > d.clip[0])
                    {
                        d.clip[0] += mx;
                        d.clip[2] += mx;
                        d.clip[1] += my;
                        d.clip[3] += my;
                    }
                }
                for (UiPrim &u : to.cleanUiPrims)
                {
                    u.x0 += to.x - from.x;
                    u.x1 += to.x - from.x;
                    u.y0 += to.y - from.y;
                    u.y1 += to.y - from.y;
                }
                to.cleanValid = true;
                to.snapOpen = false;
                break;
            }
    }
}

void scene_set_ui(bool on)
{
    // reaching the 2D after 3D: the buffers drawn into keep their pixels as they are (Buffer::clean)
    if (on && !g_ui && g_wideOn)
    {
        const uint16_t *vram = gpu_vram();
        for (Buffer &b : g_buffers)
            if (b.drew3d && !b.cleanValid)
            {
                b.clean.resize(static_cast<size_t>(b.w) * b.h);
                for (int y = 0; y < b.h; ++y)
                    for (int x = 0; x < b.w; ++x)
                        b.clean[static_cast<size_t>(y) * b.w + x] = vram[static_cast<size_t>((b.y + y) & 511) * 1024 + ((b.x + x) & 1023)];
                b.cleanValid = true;
                b.snapOpen = true;
                b.snapDraw = b.draws.size();
                b.snapUi = b.ui.size();
                b.cleanUi.clear();
                b.cleanUiPrims.clear();
            }
    }
    g_ui = on;
}
int scene_ui_slots() { return g_wideOn ? g_uiSlots : 0; }

namespace
{
    // Widescreen: the frame's screen 4/3 as wide; the 3D (and the narrowed backdrop) stretched by 4/3 from the
    // buffer's left edge, the 2D's pieces placed (bozo/ps1/scene.h).
    void widen(const Buffer &b, SceneFrame &out)
    {
        constexpr float kWide = 4.0f / 3.0f;
        const float ox = static_cast<float>(b.x), w = static_cast<float>(b.w), extra = w * (kWide - 1.0f);
        auto stretch = [&](float x) { return ox + (x - ox) * kWide; };
        for (size_t i = 0; i < out.draws.size(); ++i)
        {
            SceneDraw &d = out.draws[i];
            if (d.ui || (i == 0 && !b.backdropNarrowed)) continue;
            for (Vertex &v : d.vertices) v.x = stretch(v.x);
            if (d.clip[2] > d.clip[0])
            {
                d.clip[0] = stretch(d.clip[0]);
                d.clip[2] = stretch(d.clip[2]);
            }
        }
        // A backdrop that is not narrowed (a picture drawn 4:3) stays 4:3, in the middle
        if (!b.backdropNarrowed && !out.draws.empty())
            for (Vertex &v : out.draws[0].vertices) v.x += extra / 2.0f;
        // The 2D: pieces of primitives that touch (within a few pixels, in any order), each placed as a whole
        const size_t n = b.ui.size();
        std::vector<size_t> root(n);
        for (size_t i = 0; i < n; ++i) root[i] = i;
        auto find = [&](size_t i)
        {
            while (root[i] != i) i = root[i] = root[root[i]];
            return i;
        };
        constexpr int kTouch = 8;
        for (size_t i = 0; i < n; ++i)
            for (size_t j = i + 1; j < n; ++j)
                if (b.ui[j].x0 <= b.ui[i].x1 + kTouch && b.ui[j].x1 >= b.ui[i].x0 - kTouch && b.ui[j].y0 <= b.ui[i].y1 + kTouch &&
                    b.ui[j].y1 >= b.ui[i].y0 - kTouch)
                    root[find(j)] = find(i);
        std::vector<int> box(n * 4);
        for (size_t i = 0; i < n; ++i)
        {
            box[i * 4] = box[i * 4 + 1] = 1 << 20;
            box[i * 4 + 2] = box[i * 4 + 3] = -(1 << 20);
        }
        for (size_t i = 0; i < n; ++i)
        {
            int *g = &box[find(i) * 4];
            g[0] = std::min(g[0], b.ui[i].x0);
            g[1] = std::min(g[1], b.ui[i].y0);
            g[2] = std::max(g[2], b.ui[i].x1);
            g[3] = std::max(g[3], b.ui[i].y1);
        }
        for (size_t i = 0; i < n; ++i)
        {
            const int *g = &box[find(i) * 4];
            const float left = static_cast<float>(g[0]) - ox, right = static_cast<float>(g[2] + 1) - ox;
            // a piece over (nearly) the whole screen, a fade: stretched; any other, however large (a menu's whole
            // layout), keeps its shape
            const bool full = right - left >= w * 0.98f && static_cast<float>(g[3] - g[1] + 1) >= static_cast<float>(b.h) * 0.9f;
            const float centre = (left + right) / 2.0f;
            const float shift = centre < w / 3.0f ? 0.0f : centre > w * 2.0f / 3.0f ? extra : extra / 2.0f;
            SceneDraw &d = out.draws[b.ui[i].draw];
            for (size_t q = b.ui[i].first; q < b.ui[i].first + b.ui[i].count && q < d.vertices.size(); ++q)
                d.vertices[q].x = full ? stretch(d.vertices[q].x) : d.vertices[q].x + shift;
        }
        for (SceneDraw &d : out.draws)
            if (d.ui && d.clip[2] > d.clip[0])
            {
                d.clip[0] = ox;
                d.clip[2] = ox + w * kWide;
            }
        out.screen.width = w * kWide;
        out.wide = true;
    }
}

void scene_display()
{
    const int shown = shownBuffer();
    if (shown != g_shown)
    {
        // The buffer no longer shown is drawn anew: its draws start over from its next backdrop.
        if (g_shown >= 0 && static_cast<size_t>(g_shown) < g_buffers.size()) reset(g_buffers[static_cast<size_t>(g_shown)]);
        g_shown = shown;
        g_buffers[static_cast<size_t>(shown)].shownFrames = 0;
        g_buffers[static_cast<size_t>(shown)].drawnShown = false;
    }
}

// PS1_SCENEDUMP (runtime.cpp): the shown buffer's draws as text and their textures as raw RGBA, into a scratch folder,
// for checking what the renderer is given against the soft picture.
void scene_dump(const char *dir)
{
    if (g_shown < 0) return;
    const Buffer &b = g_buffers[static_cast<size_t>(g_shown)];
    FILE *f = std::fopen((std::string(dir) + "/scene_draws.txt").c_str(), "w");
    if (!f) return;
    std::fprintf(f, "buffer %d %d %d %d active %d written %d draws %zu\n", b.x, b.y, b.w, b.h, b.active ? 1 : 0, b.written ? 1 : 0,
                 b.draws.size());
    std::set<const Texture *> saved;
    for (const SceneDraw &d : b.draws)
    {
        const Material &m = d.material;
        std::fprintf(f, "draw tex %llx textured %d direct %d lines %d blend %d gs %d %u%u%u%u fix %u atest %d clip %g %g %g %g n %zu\n",
                     d.texture ? (unsigned long long)d.texture->key : 0ull, m.textured ? 1 : 0, m.directColour ? 1 : 0, m.lines ? 1 : 0,
                     static_cast<int>(m.blend), m.gsBlend ? 1 : 0, m.blendA, m.blendB, m.blendC, m.blendD, m.blendFix,
                     m.alphaTest ? 1 : 0, d.clip[0], d.clip[1], d.clip[2], d.clip[3], d.vertices.size());
        for (const Vertex &v : d.vertices) std::fprintf(f, "  %g %g %g %g %08x\n", v.x, v.y, v.u, v.v, v.rgba);
        if (d.texture && saved.insert(d.texture.get()).second)
        {
            char name[64];
            std::snprintf(name, sizeof name, "/tex_%llx.rgba", (unsigned long long)d.texture->key);
            if (FILE *t = std::fopen((std::string(dir) + name).c_str(), "wb"))
            {
                const uint32_t wh[2] = {d.texture->width, d.texture->height};
                std::fwrite(wh, sizeof wh, 1, t);
                std::fwrite(d.texture->rgba.data(), 4, d.texture->rgba.size(), t);
                std::fclose(t);
            }
        }
    }
    std::fclose(f);
}

namespace bozo::ps1
{
    void setSceneRecording(bool on)
    {
        g_sceneOn = on;
        g_buffers.clear();
        g_decoded.clear();
        g_shown = -1;
        if (on) scene_display();
    }

    bool sceneRecording() { return g_sceneOn; }

    bool takeScene(SceneFrame &out)
    {
        out.draws.clear();
        out.wide = false;
        if (gte_projections() != g_projSeen)
        {
            g_projSeen = gte_projections();
            g_quiet = 0;
        }
        else if (g_quiet < 1000)
            ++g_quiet;
        int x, y, w, h;
        bool rgb24;
        const bool on = gpu_display_rect(x, y, w, h, rgb24);
        if (!g_sceneOn || !on || rgb24 || g_shown < 0)
        {
            ++g_stats.soft;
            return false;
        }
        Buffer &b = g_buffers[static_cast<size_t>(g_shown)];
        b.used = ++g_use;
        if (!b.active)
        {
            ++g_stats.soft;
            return false;
        }
        if (b.written) begin(b); // a write since its last draw: what it shows now, at 1x
        out.screen.originX = static_cast<float>(b.x);
        out.screen.originY = static_cast<float>(b.y);
        out.screen.width = static_cast<float>(b.w);
        out.screen.height = static_cast<float>(b.h);
        out.draws = b.draws;
        out.wide = false;
        if (g_wideOn && (b.drew3d || b.backdropNarrowed)) widen(b, out);
        ++g_stats.presented;
        // A buffer drawn into while it is shown (one buffer, no flip): from the second VBlank in a row, its draws
        // so far are folded into its backdrop so they do not pile up.
        if (b.drawnShown)
        {
            b.drawnShown = false;
            if (++b.shownFrames >= 2)
            {
                begin(b);
                b.shownFrames = 0;
            }
        }
        else
            b.shownFrames = 0;
        return true;
    }

    SceneStats sceneStats() { return g_stats; }

    void setWidescreen(bool on)
    {
        g_wideOn = on;
        gte_set_widescreen(on);
    }
    bool widescreen() { return g_wideOn; }
    void setUiSlots(int slots) { g_uiSlots = slots; }
}

// Save states: the 2D walk and the GTE's quiet count; after a load the buffers, decoded pages and the cells' marks
// belong to the old picture memory and start again
void scene_serialize(bozo::state::Archive &a)
{
    a.begin("scene");
    bozo::state::fields(a, g_ui, g_projSeen, g_quiet);
    a.end();
    if (!a.loading()) return;
    g_buffers.clear();
    g_decoded.clear();
    g_shown = -1;
    ++g_stamp;
    for (auto &row : g_cells) for (uint64_t &cell : row) cell = g_stamp;
    std::memset(g_narrowCell, 0, sizeof g_narrowCell);
    if (g_sceneOn) scene_display();
}
