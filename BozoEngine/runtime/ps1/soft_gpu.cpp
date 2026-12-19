// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target's soft backend for libgpu (docs/ps1-target.md section 1): a 1024x512 16-bit picture memory and a
// software rasteriser fed with the primitives libgpu hands it, the display area, reads back, and PNG output.
// Written from psx-spx "GPU" (render commands, texture pages, CLUTs, semi-transparency, mask bit, texture window,
// drawing area and offset, display control). Simplifications, all deliberate for this first backend:
// no dithering, no texture flips for rectangles, no interlace field selection, no GPU timing, attributes
// interpolated in floating point (exact sub-pixel rules of the hardware are not reproduced).
#include "internal.h"
#include "bozo/state.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace
{
    uint16_t g_vram[512][1024];

    // draw state (GP0 E1-E6)
    uint32_t g_texpage = 0;          // E1 bits 0-11 (x base, y base, semi mode, depth, dither, draw-to-display)
    uint32_t g_twMaskX = 0, g_twMaskY = 0, g_twOffX = 0, g_twOffY = 0; // E2, in 8-pixel steps
    int g_clipX1 = 0, g_clipY1 = 0, g_clipX2 = 1023, g_clipY2 = 511;      // E3/E4, inclusive
    int g_offX = 0, g_offY = 0;                                         // E5
    bool g_setMask = false, g_checkMask = false;                        // E6

    // display (GP1)
    uint32_t g_dispX = 0, g_dispY = 0, g_dispMode = 1; // GP1(05), GP1(08)
    bool g_dispOff = true;
    uint32_t g_info = 0; // GP1(10h)'s answer, read through GPUREAD when no image is being stored

    // transfers
    struct Xfer { int x, y, w, h, i; bool active; } g_load = {}, g_store = {};

    int sext11(uint32_t v) { return (int)((int32_t)(v << 21) >> 21); }

    uint16_t rgb15(uint32_t c) { return (uint16_t)(((c >> 3) & 0x1F) | (((c >> 11) & 0x1F) << 5) | (((c >> 19) & 0x1F) << 10)); }

    // one pixel: semi-transparency (if asked and allowed by the texel), mask check / set
    void plot(int x, int y, uint16_t c, bool semi, uint32_t semiMode)
    {
        if (x < g_clipX1 || x > g_clipX2 || y < g_clipY1 || y > g_clipY2) return;
        uint16_t &d = g_vram[y & 511][x & 1023];
        if (g_checkMask && (d & 0x8000)) return;
        if (semi)
        {
            int br = d & 31, bg = (d >> 5) & 31, bb = (d >> 10) & 31;
            int fr = c & 31, fg = (c >> 5) & 31, fb = (c >> 10) & 31;
            auto mix = [semiMode](int b, int f) {
                int v;
                switch (semiMode)
                {
                case 0: v = (b + f) >> 1; break;
                case 1: v = b + f; break;
                case 2: v = b - f; break;
                default: v = b + (f >> 2); break;
                }
                return std::clamp(v, 0, 31);
            };
            c = (uint16_t)(mix(br, fr) | (mix(bg, fg) << 5) | (mix(bb, fb) << 10) | (c & 0x8000));
        }
        d = (uint16_t)(c | (g_setMask ? 0x8000 : 0));
    }

    // a texel through the texture window and the page's colour depth (0 = transparent)
    uint16_t texel(uint32_t page, uint32_t clut, int u, int v)
    {
        u &= 0xFF;
        v &= 0xFF;
        u = (u & ~(int)(g_twMaskX * 8)) | (int)((g_twOffX & g_twMaskX) * 8);
        v = (v & ~(int)(g_twMaskY * 8)) | (int)((g_twOffY & g_twMaskY) * 8);
        const int bx = (int)(page & 15) * 64, by = (int)((page >> 4) & 1) * 256;
        const uint32_t depth = (page >> 7) & 3;
        const int cx = (int)(clut & 0x3F) * 16, cy = (int)((clut >> 6) & 0x1FF);
        if (depth == 0)
        {
            const uint16_t w = g_vram[(by + v) & 511][(bx + u / 4) & 1023];
            return g_vram[cy & 511][(cx + ((w >> ((u & 3) * 4)) & 15)) & 1023];
        }
        if (depth == 1)
        {
            const uint16_t w = g_vram[(by + v) & 511][(bx + u / 2) & 1023];
            return g_vram[cy & 511][(cx + ((w >> ((u & 1) * 8)) & 0xFF)) & 1023];
        }
        return g_vram[(by + v) & 511][(bx + u) & 1023];
    }

    // texel (5-bit channels) times vertex colour (8-bit, 0x80 = 1.0)
    uint16_t modulate(uint16_t t, int r, int g, int b)
    {
        const int tr = std::min(31, ((t & 31) * r) >> 7), tg = std::min(31, (((t >> 5) & 31) * g) >> 7),
                  tb = std::min(31, (((t >> 10) & 31) * b) >> 7);
        return (uint16_t)(tr | (tg << 5) | (tb << 10) | (t & 0x8000));
    }

    struct Vtx { int x, y; float r, g, b, u, v; };

    // the recorder's view of a primitive (scene.cpp): the drawing state in force
    GpuPrimitive record(GpuPrimitive::Kind kind, uint32_t cmd)
    {
        GpuPrimitive p;
        p.kind = kind;
        p.textured = kind != GpuPrimitive::Line && (cmd & 4);
        p.raw = p.textured && (cmd & 1);
        p.semi = cmd & 2;
        p.gouraud = kind != GpuPrimitive::Rect && (cmd & 0x10);
        p.page = g_texpage & 0x1FF;
        p.window = g_twMaskX | (g_twMaskY << 5) | (g_twOffX << 10) | (g_twOffY << 15);
        p.clip[0] = g_clipX1;
        p.clip[1] = g_clipY1;
        p.clip[2] = g_clipX2;
        p.clip[3] = g_clipY2;
        return p;
    }

    GpuVertex vertexOf(const Vtx &v)
    {
        GpuVertex o;
        o.x = v.x;
        o.y = v.y;
        o.r = (uint8_t)v.r;
        o.g = (uint8_t)v.g;
        o.b = (uint8_t)v.b;
        o.u = (uint8_t)v.u;
        o.v = (uint8_t)v.v;
        return o;
    }

    void triangle(const Vtx &a, const Vtx &b0, const Vtx &c0, bool textured, bool raw, bool semi, bool gouraud,
                  uint32_t page, uint32_t clut)
    {
        // too large on screen: the hardware skips it
        const int minx = std::min({a.x, b0.x, c0.x}), maxx = std::max({a.x, b0.x, c0.x});
        const int miny = std::min({a.y, b0.y, c0.y}), maxy = std::max({a.y, b0.y, c0.y});
        if (maxx - minx >= 1024 || maxy - miny >= 512) return;
        const Vtx *A = &a, *B = &b0, *C = &c0;
        long long area = (long long)(B->x - A->x) * (C->y - A->y) - (long long)(B->y - A->y) * (C->x - A->x);
        if (area == 0) return;
        if (area < 0) { std::swap(B, C); area = -area; }
        const int x0 = std::max(minx, g_clipX1), x1 = std::min(maxx, g_clipX2);
        const int y0 = std::max(miny, g_clipY1), y1 = std::min(maxy, g_clipY2);
        const uint32_t semiMode = (page >> 5) & 3;
        // top-left fill rule: pixels on a right or bottom edge are not drawn
        auto edge = [](const Vtx *p, const Vtx *q, int x, int y) {
            return (long long)(q->x - p->x) * (y - p->y) - (long long)(q->y - p->y) * (x - p->x);
        };
        auto topLeft = [](const Vtx *p, const Vtx *q) { return (p->y == q->y && q->x < p->x) || (q->y > p->y); };
        const bool tlA = topLeft(B, C), tlB = topLeft(C, A), tlC = topLeft(A, B);
        const float inv = 1.0f / (float)area;
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x)
            {
                const long long w0 = edge(B, C, x, y), w1 = edge(C, A, x, y), w2 = edge(A, B, x, y);
                if (w0 < 0 || w1 < 0 || w2 < 0) continue;
                if ((w0 == 0 && !tlA) || (w1 == 0 && !tlB) || (w2 == 0 && !tlC)) continue;
                const float l0 = w0 * inv, l1 = w1 * inv, l2 = w2 * inv;
                int r = (int)A->r, g = (int)A->g, bl = (int)A->b;
                if (gouraud)
                {
                    r = (int)(l0 * A->r + l1 * B->r + l2 * C->r);
                    g = (int)(l0 * A->g + l1 * B->g + l2 * C->g);
                    bl = (int)(l0 * A->b + l1 * B->b + l2 * C->b);
                }
                if (textured)
                {
                    const int u = (int)std::floor(l0 * A->u + l1 * B->u + l2 * C->u);
                    const int v = (int)std::floor(l0 * A->v + l1 * B->v + l2 * C->v);
                    uint16_t t = texel(page, clut, u, v);
                    if (t == 0) continue;
                    if (!raw) t = modulate(t, r, g, bl);
                    plot(x, y, t, semi && (t & 0x8000), semiMode);
                }
                else
                    plot(x, y, rgb15((uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)bl << 16)), semi, semiMode);
            }
    }

    void polygon(const uint32_t *p)
    {
        const uint32_t cmd = p[0] >> 24;
        const bool gouraud = cmd & 0x10, quad = cmd & 8, textured = cmd & 4, semi = cmd & 2, raw = cmd & 1;
        const int n = quad ? 4 : 3;
        Vtx v[4] = {};
        uint32_t clut = 0, page = g_texpage;
        size_t i = 1;
        for (int k = 0; k < n; ++k)
        {
            const uint32_t col = (k > 0 && gouraud) ? p[i++] : p[0];
            const uint32_t xy = p[i++];
            v[k].x = sext11(xy) + g_offX;
            v[k].y = sext11(xy >> 16) + g_offY;
            v[k].r = (float)(col & 0xFF); v[k].g = (float)((col >> 8) & 0xFF); v[k].b = (float)((col >> 16) & 0xFF);
            if (textured)
            {
                const uint32_t uv = p[i++];
                v[k].u = (float)(uv & 0xFF);
                v[k].v = (float)((uv >> 8) & 0xFF);
                if (k == 0) clut = uv >> 16;
                if (k == 1) page = (uv >> 16) & 0x9FF;
            }
        }
        if (textured) g_texpage = (g_texpage & ~0x9FFu) | page; // a textured polygon sets the current page
        else page = g_texpage;
        if (g_sceneOn)
        {
            GpuPrimitive r = record(GpuPrimitive::Polygon, cmd);
            r.page = page & 0x1FF;
            r.clut = clut;
            r.count = n;
            for (int k = 0; k < n; ++k) r.v[k] = vertexOf(v[k]);
            scene_primitive(r);
        }
        triangle(v[0], v[1], v[2], textured, raw, semi, gouraud, page, clut);
        if (quad) triangle(v[1], v[2], v[3], textured, raw, semi, gouraud, page, clut);
    }

    void line(const Vtx &a, const Vtx &b, bool gouraud, bool semi)
    {
        const int dx = b.x - a.x, dy = b.y - a.y;
        if (std::abs(dx) >= 1024 || std::abs(dy) >= 512) return;
        const int steps = std::max(std::abs(dx), std::abs(dy));
        for (int s = 0; s <= steps; ++s)
        {
            const float t = steps ? (float)s / steps : 0.0f;
            const int x = a.x + (int)std::lround(dx * t), y = a.y + (int)std::lround(dy * t);
            const int r = (int)(gouraud ? a.r + (b.r - a.r) * t : a.r), g = (int)(gouraud ? a.g + (b.g - a.g) * t : a.g),
                      bl = (int)(gouraud ? a.b + (b.b - a.b) * t : a.b);
            plot(x, y, rgb15((uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)bl << 16)), semi, (g_texpage >> 5) & 3);
        }
    }

    void lines(const uint32_t *p, size_t n)
    {
        const uint32_t cmd = p[0] >> 24;
        const bool gouraud = cmd & 0x10, semi = cmd & 2;
        std::vector<Vtx> pts;
        uint32_t col = p[0];
        for (size_t i = 1; i < n;)
        {
            if (i > 1 && (p[i] & 0xF000F000u) == 0x50005000u) break; // polyline terminator
            if (gouraud && !pts.empty()) col = p[i++];
            if (i >= n) break;
            const uint32_t xy = p[i++];
            pts.push_back({sext11(xy) + g_offX, sext11(xy >> 16) + g_offY, (float)(col & 0xFF), (float)((col >> 8) & 0xFF),
                           (float)((col >> 16) & 0xFF), 0, 0});
        }
        for (size_t k = 1; k < pts.size(); ++k)
        {
            if (g_sceneOn)
            {
                GpuPrimitive r = record(GpuPrimitive::Line, cmd);
                r.count = 2;
                r.v[0] = vertexOf(pts[k - 1]);
                r.v[1] = vertexOf(pts[k]);
                scene_primitive(r);
            }
            line(pts[k - 1], pts[k], gouraud, semi);
        }
    }

    void rect(const uint32_t *p)
    {
        const uint32_t cmd = p[0] >> 24;
        const bool textured = cmd & 4, semi = cmd & 2, raw = cmd & 1;
        size_t i = 1;
        const uint32_t xy = p[i++];
        uint32_t uv = textured ? p[i++] : 0;
        int w, h;
        switch ((cmd >> 3) & 3)
        {
        case 0: w = (int)(p[i] & 0x3FF); h = (int)((p[i] >> 16) & 0x1FF); break;
        case 1: w = h = 1; break;
        case 2: w = h = 8; break;
        default: w = h = 16; break;
        }
        const int x0 = sext11(xy) + g_offX, y0 = sext11(xy >> 16) + g_offY;
        const int r = (int)(p[0] & 0xFF), g = (int)((p[0] >> 8) & 0xFF), b = (int)((p[0] >> 16) & 0xFF);
        const uint32_t semiMode = (g_texpage >> 5) & 3;
        if (g_sceneOn)
        {
            GpuPrimitive rec = record(GpuPrimitive::Rect, cmd);
            rec.clut = uv >> 16;
            rec.count = 1;
            rec.w = w;
            rec.h = h;
            rec.v[0] = {x0, y0, (uint8_t)r, (uint8_t)g, (uint8_t)b, (uint8_t)(uv & 0xFF), (uint8_t)((uv >> 8) & 0xFF)};
            scene_primitive(rec);
        }
        for (int dy = 0; dy < h; ++dy)
            for (int dx = 0; dx < w; ++dx)
            {
                if (textured)
                {
                    uint16_t t = texel(g_texpage, uv >> 16, (int)(uv & 0xFF) + dx, (int)((uv >> 8) & 0xFF) + dy);
                    if (t == 0) continue;
                    if (!raw) t = modulate(t, r, g, b);
                    plot(x0 + dx, y0 + dy, t, semi && (t & 0x8000), semiMode);
                }
                else
                    plot(x0 + dx, y0 + dy, rgb15(p[0]), semi, semiMode);
            }
    }

    void fill(const uint32_t *p)
    {
        const uint16_t c = rgb15(p[0]);
        const int x = (int)(p[1] & 0x3F0), y = (int)((p[1] >> 16) & 0x1FF);
        const int w = (int)(((p[2] & 0x3FF) + 15) & ~15), h = (int)((p[2] >> 16) & 0x1FF);
        for (int dy = 0; dy < h; ++dy)
            for (int dx = 0; dx < w; ++dx) g_vram[(y + dy) & 511][(x + dx) & 1023] = c; // ignores clip and mask
        if (g_sceneOn) scene_written(x, y, w, h);
    }

    void copy(const uint32_t *p)
    {
        const int sx = (int)(p[1] & 0x3FF), sy = (int)((p[1] >> 16) & 0x1FF), dx = (int)(p[2] & 0x3FF),
                  dy = (int)((p[2] >> 16) & 0x1FF);
        const int w = (int)(((p[3] & 0xFFFF) - 1) & 0x3FF) + 1, h = (int)((((p[3] >> 16) - 1) & 0x1FF)) + 1;
        std::vector<uint16_t> tmp((size_t)w * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) tmp[(size_t)y * w + x] = g_vram[(sy + y) & 511][(sx + x) & 1023];
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                uint16_t &d = g_vram[(dy + y) & 511][(dx + x) & 1023];
                if (g_checkMask && (d & 0x8000)) continue;
                d = (uint16_t)(tmp[(size_t)y * w + x] | (g_setMask ? 0x8000 : 0));
            }
        if (g_sceneOn) scene_copied(sx, sy, dx, dy, w, h);
    }

    Xfer xferRect(const uint32_t *p)
    {
        Xfer t;
        t.x = (int)(p[1] & 0x3FF);
        t.y = (int)((p[1] >> 16) & 0x1FF);
        t.w = (int)(((p[2] & 0xFFFF) - 1) & 0x3FF) + 1;
        t.h = (int)((((p[2] >> 16) - 1) & 0x1FF)) + 1;
        t.i = 0;
        t.active = true;
        return t;
    }

    uint16_t *xferPixel(Xfer &t)
    {
        uint16_t *px = &g_vram[(t.y + t.i / t.w) & 511][(t.x + t.i % t.w) & 1023];
        if (++t.i >= t.w * t.h) t.active = false;
        return px;
    }

    // PNG: 8-bit RGB, zlib "stored" blocks (no compression library needed)
    uint32_t crc32(const uint8_t *d, size_t n, uint32_t c = 0)
    {
        static uint32_t table[256];
        if (!table[1])
            for (uint32_t k = 0; k < 256; ++k)
            {
                uint32_t x = k;
                for (int j = 0; j < 8; ++j) x = (x & 1) ? 0xEDB88320u ^ (x >> 1) : x >> 1;
                table[k] = x;
            }
        c = ~c;
        for (size_t i = 0; i < n; ++i) c = table[(c ^ d[i]) & 0xFF] ^ (c >> 8);
        return ~c;
    }
    void put32(std::vector<uint8_t> &v, uint32_t x) { for (int s = 24; s >= 0; s -= 8) v.push_back((uint8_t)(x >> s)); }
    void chunk(std::vector<uint8_t> &out, const char *type, const std::vector<uint8_t> &data)
    {
        put32(out, (uint32_t)data.size());
        std::vector<uint8_t> td(type, type + 4);
        td.insert(td.end(), data.begin(), data.end());
        out.insert(out.end(), td.begin(), td.end());
        put32(out, crc32(td.data(), td.size()));
    }
    bool writePng(const char *path, int w, int h, const std::vector<uint8_t> &rgb)
    {
        std::vector<uint8_t> raw;
        raw.reserve((size_t)(w * 3 + 1) * h);
        for (int y = 0; y < h; ++y)
        {
            raw.push_back(0);
            raw.insert(raw.end(), rgb.begin() + (size_t)y * w * 3, rgb.begin() + (size_t)(y + 1) * w * 3);
        }
        std::vector<uint8_t> z = {0x78, 0x01};
        uint32_t a = 1, b = 0;
        for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
        for (size_t at = 0; at < raw.size() || at == 0;)
        {
            const size_t n = std::min<size_t>(65535, raw.size() - at);
            const bool last = at + n >= raw.size();
            z.push_back(last ? 1 : 0);
            z.push_back((uint8_t)n); z.push_back((uint8_t)(n >> 8));
            z.push_back((uint8_t)~n); z.push_back((uint8_t)(~n >> 8));
            z.insert(z.end(), raw.begin() + at, raw.begin() + at + n);
            at += n;
            if (last) break;
        }
        put32(z, (b << 16) | a);
        std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A}, ihdr;
        put32(ihdr, (uint32_t)w); put32(ihdr, (uint32_t)h);
        ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
        chunk(out, "IHDR", ihdr);
        chunk(out, "IDAT", z);
        chunk(out, "IEND", {});
        FILE *f = std::fopen(path, "wb");
        if (!f) return false;
        std::fwrite(out.data(), 1, out.size(), f);
        std::fclose(f);
        return true;
    }
}

void gpu_packet(const uint32_t *p, size_t n)
{
    const uint32_t cmd = p[0] >> 24;
    if (cmd >= 0x20 && cmd < 0x40) polygon(p);
    else if (cmd >= 0x40 && cmd < 0x60) lines(p, n);
    else if (cmd >= 0x60 && cmd < 0x80) rect(p);
    else if (cmd == 0x02) fill(p);
    else if (cmd >= 0x80 && cmd < 0xA0) copy(p);
    else if (cmd >= 0xA0 && cmd < 0xC0)
    {
        g_load = xferRect(p);
        if (g_sceneOn) scene_written(g_load.x, g_load.y, g_load.w, g_load.h); // its words follow before any primitive
    }
    else if (cmd >= 0xC0 && cmd < 0xE0) g_store = xferRect(p);
    else switch (cmd)
    {
    case 0xE1: g_texpage = p[0] & 0x3FFF; break;
    case 0xE2: g_twMaskX = p[0] & 31; g_twMaskY = (p[0] >> 5) & 31; g_twOffX = (p[0] >> 10) & 31; g_twOffY = (p[0] >> 15) & 31; break;
    case 0xE3: g_clipX1 = (int)(p[0] & 0x3FF); g_clipY1 = (int)((p[0] >> 10) & 0x1FF); break;
    case 0xE4: g_clipX2 = (int)(p[0] & 0x3FF); g_clipY2 = (int)((p[0] >> 10) & 0x1FF); break;
    case 0xE5: g_offX = sext11(p[0]); g_offY = sext11(p[0] >> 11); break;
    case 0xE6: g_setMask = p[0] & 1; g_checkMask = p[0] & 2; break;
    default: break;
    }
}

// CPU to VRAM data: two pixels a word
void gpu_image_word(uint32_t w)
{
    for (int k = 0; k < 2 && g_load.active; ++k)
    {
        uint16_t *px = xferPixel(g_load);
        const uint16_t c = (uint16_t)(k ? w >> 16 : w);
        if (!(g_checkMask && (*px & 0x8000))) *px = (uint16_t)(c | (g_setMask ? 0x8000 : 0));
    }
}

// GPUREAD: VRAM to CPU after GP0(C0h)
uint32_t gpu_read()
{
    if (!g_store.active) return g_info;
    uint32_t v = 0;
    for (int k = 0; k < 2 && g_store.active; ++k) v |= (uint32_t)*xferPixel(g_store) << (16 * k);
    return v;
}

void gpu_gp1(uint32_t v)
{
    switch (v >> 24)
    {
    case 0x00: g_dispOff = true; g_texpage = 0; g_load.active = g_store.active = false; break;
    case 0x01: g_load.active = false; break;
    case 0x03: g_dispOff = v & 1; if (g_sceneOn) scene_display(); break;
    case 0x05: g_dispX = v & 0x3FE; g_dispY = (v >> 10) & 0x1FF; if (g_sceneOn) scene_display(); break;
    case 0x08: g_dispMode = v & 0xFF; if (g_sceneOn) scene_display(); break;
    case 0x10: // GPU information (psx-spx "GP1(10h)"): the drawing state as E2-E5 set it, the version
        switch (v & 7)
        {
        case 2: g_info = g_twMaskX | (g_twMaskY << 5) | (g_twOffX << 10) | (g_twOffY << 15); break;
        case 3: g_info = (uint32_t)g_clipX1 | ((uint32_t)g_clipY1 << 10); break;
        case 4: g_info = (uint32_t)g_clipX2 | ((uint32_t)g_clipY2 << 10); break;
        case 5: g_info = ((uint32_t)g_offX & 0x7FF) | (((uint32_t)g_offY & 0x7FF) << 11); break;
        case 7: g_info = 2; break;
        default: break;
        }
        break;
    default: break;
    }
}

uint32_t gpu_vram_hash()
{
    uint32_t h = 2166136261u;
    const uint8_t *b = reinterpret_cast<const uint8_t *>(g_vram);
    for (size_t i = 0; i < sizeof g_vram; ++i) h = (h ^ b[i]) * 16777619u;
    return h;
}

namespace
{
    // the display area's size and corner (GP1(05), GP1(08)), or all of picture memory
    void displayArea(bool wholeVram, int &x0, int &y0, int &w, int &h, bool &rgb24)
    {
        static const int widths[4] = {256, 320, 512, 640};
        w = (g_dispMode & 0x40) ? 368 : widths[g_dispMode & 3];
        h = ((g_dispMode & 4) && (g_dispMode & 0x20)) ? 480 : 240;
        x0 = (int)g_dispX;
        y0 = (int)g_dispY;
        rgb24 = (g_dispMode & 0x10) && !wholeVram;
        if (wholeVram) { w = 1024; h = 512; x0 = y0 = 0; rgb24 = false; }
    }
    // one pixel of the area: 8-bit R, G, B
    inline void displayPixel(int x0, int y0, int x, int y, bool rgb24, uint8_t o[3])
    {
        if (rgb24)
        {
            const uint8_t *row = reinterpret_cast<const uint8_t *>(g_vram[(y0 + y) & 511]);
            for (int c = 0; c < 3; ++c) o[c] = row[((size_t)x0 * 2 + (size_t)x * 3 + c) % 2048];
        }
        else
        {
            const uint16_t c = g_vram[(y0 + y) & 511][(x0 + x) & 1023];
            const int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
            o[0] = (uint8_t)((r << 3) | (r >> 2));
            o[1] = (uint8_t)((g << 3) | (g >> 2));
            o[2] = (uint8_t)((b << 3) | (b >> 2));
        }
    }
}

// the display area as an image (or the whole VRAM)
bool gpu_write_png(const char *path, bool wholeVram)
{
    int x0, y0, w, h;
    bool rgb24;
    displayArea(wholeVram, x0, y0, w, h, rgb24);
    std::vector<uint8_t> rgb((size_t)w * h * 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            displayPixel(x0, y0, x, y, rgb24, &rgb[((size_t)y * w + x) * 3]);
    return writePng(path, w, h, rgb);
}

bool gpu_display_rgba(uint32_t *out, uint32_t &width, uint32_t &height)
{
    int x0, y0, w, h;
    bool rgb24;
    displayArea(false, x0, y0, w, h, rgb24);
    width = (uint32_t)w;
    height = (uint32_t)h;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
        {
            uint8_t o[3];
            displayPixel(x0, y0, x, y, rgb24, o);
            out[(size_t)y * w + x] = (uint32_t)o[0] | ((uint32_t)o[1] << 8) | ((uint32_t)o[2] << 16) | 0x80000000u;
        }
    return !g_dispOff;
}

uint32_t gpu_texpage() { return g_texpage & 0x7FF; }

const uint16_t *gpu_vram() { return &g_vram[0][0]; }

bool gpu_display_rect(int &x, int &y, int &w, int &h, bool &rgb24)
{
    displayArea(false, x, y, w, h, rgb24);
    return !g_dispOff;
}

// Save states: picture memory, the drawing and display settings, the transfers under way
void gpu_serialize(bozo::state::Archive &a)
{
    using bozo::state::fields;
    a.begin("gpu");
    a.raw(g_vram, sizeof g_vram);
    fields(a, g_texpage, g_twMaskX, g_twMaskY, g_twOffX, g_twOffY, g_clipX1, g_clipY1, g_clipX2, g_clipY2, g_offX, g_offY,
           g_setMask, g_checkMask, g_dispX, g_dispY, g_dispMode, g_dispOff, g_info);
    bozo::state::pod(a, g_load);
    bozo::state::pod(a, g_store);
    a.end();
}
