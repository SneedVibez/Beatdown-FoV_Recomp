// The game's memory and where RenderWare keeps things in it (docs/CROSSOVER_NOTES.txt). Shared by the bd_rw files.
#pragma once
#include "bd_port.h"
#include "bozo/render/renderer.h"
#include <memory>
#include <vector>

namespace bd::rw
{
    using bozo::render::Material;
    using bozo::render::Renderer;
    using bozo::render::Screen;
    using bozo::render::Texture;
    using bozo::render::Vertex;

    extern uint8_t *g_ram;
    constexpr uint32_t kMask = 0x1FFFFFFu;
    inline uint8_t u8(uint32_t a) { return g_ram[a & kMask]; }
    inline uint16_t u16(uint32_t a) { uint16_t v; std::memcpy(&v, g_ram + (a & kMask), 2); return v; }
    inline uint32_t u32(uint32_t a) { uint32_t v; std::memcpy(&v, g_ram + (a & kMask), 4); return v; }
    inline uint64_t u64(uint32_t a) { uint64_t v; std::memcpy(&v, g_ram + (a & kMask), 8); return v; }
    inline float f32(uint32_t a) { float v; std::memcpy(&v, g_ram + (a & kMask), 4); return v; }
    inline void w32(uint32_t a, uint32_t v) { std::memcpy(g_ram + (a & kMask), &v, 4); }
    inline void w64(uint32_t a, uint64_t v) { std::memcpy(g_ram + (a & kMask), &v, 8); }

    constexpr uint32_t kEngine = 0x69e328u, kCurCamera = kEngine, kCurWorld = kEngine + 4u;
    constexpr uint32_t kIm3d = kGp - 0x5568u;      // the offset of Im3D's block in the engine
    constexpr uint32_t kRasterExt = kGp - 0x55c8u; // the offset of the driver's part of a raster
    constexpr uint32_t kSkinGlobals = 0x4eb5d0u;
    // The driver's render state, as its setters (0x278388, 0x279230) leave it.
    constexpr uint32_t kTexRaster = kGp - 0x55c0u, kTexAlpha = kGp - 0x55bcu, kVertexAlpha = kGp - 0x55b8u;
    constexpr uint32_t kPrim = kGp - 0x7220u, kTest = kGp - 0x7258u, kClamp = kGp - 0x7240u, kFilter = kGp - 0x7238u,
                       kBlend = kGp - 0x7230u, kFogColour = kGp - 0x7248u, kDepthMask = kGp - 0x7268u, 
                       kCull = kGp - 0x71d0u, kShown = kGp - 0x720cu;

    struct Stats
    {
        uint64_t frames = 0, im2d = 0, im3d = 0, sectors = 0, atomics = 0, skinned = 0, triangles = 0, decodes = 0, ptank = 0;
    };
    extern Stats g_stats;

    // A raster's texels as RGBA, decoded again when the game changes them.
    struct Cached
    {
        uint64_t hash = 0, checked = ~0ull;
        std::shared_ptr<const Texture> texture;
        bool translucent = false;
    };
    const Cached *textureOf(uint32_t raster);
    void forgetTexture(uint32_t raster);
    void forgetTextures();
}
