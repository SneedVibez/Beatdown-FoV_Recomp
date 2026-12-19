// RenderWare rasters as RGBA textures, read from where the game keeps their texels. The order of a "swizzled" raster's
// texels is the one librw documents (src/ps2/ps2raster.cpp, MIT, Copyright (c) 2014 aap).
#include "bd_rw_mem.h"
#include <algorithm>
#include <unordered_map>

namespace bd::rw
{
    uint8_t *g_ram = nullptr;
    Stats g_stats;
    namespace
    {
        std::unordered_map<uint32_t, Cached> g_textures;
        uint64_t hashBytes(uint32_t a, uint32_t n, uint64_t h)
        {
            const uint8_t *p = g_ram + (a & kMask);
            for (; n >= 8; n -= 8, p += 8)
            {
                uint64_t v;
                std::memcpy(&v, p, 8);
                h = (h ^ v) * 0x9E3779B97F4A7C15ull;
                h ^= h >> 29;
            }
            return h;
        }
        uint32_t swizzled(uint32_t x, uint32_t y, uint32_t logw)
        {
            const uint32_t y1 = y >> 1 & 1u, y2 = y >> 2 & 1u, base = (y & ~3u) << logw;
            x ^= (y1 ^ y2) << 2;
            const uint32_t nx = (x & 7u) | ((x >> 1) & ~7u), ny = (y & 1u) | ((y >> 1) & ~1u), n = y1 | (x >> 3 & 1u) << 1;
            return base + ((n | nx << 2 | ny << (logw + 1u)) & ((1u << (logw + 2u)) - 1u));
        }
    }

    void forgetTexture(uint32_t raster) { g_textures.erase(raster); }
    void forgetTextures() { g_textures.clear(); }
    const Cached *textureOf(uint32_t raster)
    {
        Cached &c = g_textures[raster];
        if (c.checked == g_stats.frames)
            return c.texture ? &c : nullptr;
        c.checked = g_stats.frames;
        const uint32_t pixels = u32(raster + 4), palette = u32(raster + 8), w = u32(raster + 0xc), h = u32(raster + 0x10), depth = u32(raster + 0x14);
        const uint32_t format = u8(raster + 0x23), flags = u8(raster + u32(kRasterExt) + 0x36);
        if (!pixels || !w || !h || w > 1024 || h > 1024 || (depth <= 8 && !palette))
        {
            c.texture = nullptr;
            return nullptr;
        }
        // A swizzled raster is kept at least as wide as the piece the console's memory is written in: narrower ones have
        // their rows padded on the right.
        const bool swz = depth <= 8 && (flags & (depth == 8 ? 2u : 4u));
        const uint32_t stored = swz ? std::max(w, depth == 8 ? 16u : 32u) : w;
        uint64_t hash = hashBytes(pixels, stored * h * depth / 8, (uint64_t(w) << 40 | uint64_t(h) << 20 | depth << 8 | format) * 0x9E3779B97F4A7C15ull + flags);
        if (depth <= 8)
            hash = hashBytes(palette, 4u << depth, hash);
        if (c.texture && c.hash == hash)
            return &c;
        c.hash = hash;
        auto t = std::make_shared<Texture>();
        t->width = w;
        t->height = h;
        t->rgba.resize(size_t(w) * h);
        t->key = raster;
        t->version = ++g_stats.decodes;
        t->asset = true;
        uint32_t logw = 0;
        while ((1u << logw) < stored)
            ++logw;
        const uint8_t *p = g_ram + (pixels & kMask);
        c.translucent = false;
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x)
            {
                uint32_t v = 0;
                if (depth <= 8)
                {
                    const uint32_t s = swz ? swizzled(x, y, logw) : y * w + x;
                    uint32_t i = depth == 8 ? p[s] : (s & 1u ? p[s >> 1] >> 4 : p[s >> 1] & 15u);
                    if (depth == 8)
                        i = (i & 0xE7u) | (i & 8u) << 1 | (i & 16u) >> 1; // the palette's own order
                    v = u32(palette + i * 4);
                }
                else if (depth == 32)
                    std::memcpy(&v, p + (y * w + x) * 4, 4);
                else if (depth == 16)
                {
                    uint16_t s;
                    std::memcpy(&s, p + (y * w + x) * 2, 2);
                    v = (s & 31u) << 3 | (s >> 5 & 31u) << 11 | (s >> 10 & 31u) << 19 | (s & 0x8000u ? 0x80000000u : 0u);
                }
                if ((v >> 24) < 0x80u)
                    c.translucent = true;
                t->rgba[size_t(y) * w + x] = v;
            }
        c.texture = std::move(t);
        return &c;
    }
}
