// RenderWare's PS2 driver (the "sky" device) answered natively. The game's own objects (cameras, rasters, meshes, lights) are
// read where RenderWare keeps them in its memory and drawn with the PC's GPU (bozo::render). No packet is built or read, no
// VU1 program, no GS memory.
#include "bd_rw.h"
#include "bd_rw_mem.h"
#include "bd_functions.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>

namespace bd::rw
{
    namespace
    {
        std::map<uint32_t, uint64_t> g_unhandled; // functions reached that have no native answer yet
        bool g_begun = false;

        // ---- The picture being drawn: the frame, or a camera texture ----
        struct Target
        {
            uint8_t image = 0;
            float width = 640, height = 224, x = 0, y = 0;
        } g_target;
        std::map<uint32_t, uint8_t> g_images;        // camera texture -> auxiliary image
        std::vector<uint8_t> g_freeImages{15, 14, 13, 12, 11, 10, 9, 7, 6, 5, 4, 3, 2, 1};
        constexpr float kWidth = 640, kHeight = 224; // the game's picture: one field's lines, shown at 4:3
        uint32_t top(uint32_t raster)
        {
            while (u32(raster) && u32(raster) != raster)
                raster = u32(raster);
            return raster;
        }
        bool isCameraTexture(uint32_t whole) { return (u8(whole + 0x20) & 7u) == 5 && !(u8(whole + 0x21) & 0x80u); }
        uint8_t imageOf(uint32_t raster)
        {
            auto it = g_images.find(raster);
            if (it != g_images.end())
                return it->second;
            if (g_freeImages.empty())
            {
                ++g_unhandled[raster]; // more camera textures alive than the renderer has images
                return 15;
            }
            const uint8_t n = g_freeImages.back();
            g_freeImages.pop_back();
            const uint32_t w = u32(raster + 0xc), h = u32(raster + 0x10);
            if (w < 512)
                Renderer::instance().setTargetSize(n, uint16_t(w), uint16_t(h));
            return g_images[raster] = n;
        }
        void begin()
        {
            if (g_begun)
                return;
            g_begun = true;
            Screen s;
            s.originX = 0;
            s.originY = 0;
            s.width = kWidth;
            s.height = kHeight;
            s.depthMax = 65535.0f;
            Renderer::instance().beginFrame(s);
        }

        // The display buffer being drawn this frame (its address in the texture registers' units): the two alternate with the
        // driver's count of pictures shown, which chooses one of the two frame registers it prepared.
        uint32_t drawnBuffer() { return uint32_t(u64(u32(kShown) & 1u ? 0x6a2c80u : 0x6a2df0u) & 0x1FFu) * 32u; }

        // ---- A draw's material, from the driver's render state ----
        struct Draw
        {
            Material m;
            std::shared_ptr<const Texture> texture;
            float uScale = 1, vScale = 1;
            bool failing = false; // texels failing the alpha test still drawn, without depth (TEST's AFAIL 1)
            bool second = false;  // the picture itself has alphas that may fail
        };
        void setTest(Draw &d, uint64_t test) // a TEST register: the alpha and the depth test
        {
            Material &m = d.m;
            m.alphaFunc = static_cast<Material::AlphaFunc>(test >> 1 & 7u);
            m.alphaRef = uint8_t(test >> 4);
            m.alphaTest = (test & 1u) && m.alphaFunc != Material::AlphaFunc::Always;
            d.failing = m.alphaTest && (test >> 12 & 3u) == 1u;
            m.depthTest = (test >> 17 & 3u) >= 2u;
            m.depthGreater = (test >> 17 & 3u) == 3u;
        }
        Draw materialNow()
        {
            Draw d;
            Material &m = d.m;
            const uint64_t prim = u64(kPrim), test = u64(kTest), clamp = u64(kClamp), blend = u64(kBlend);
            m.target = g_target.image;
            m.frameAlpha = g_target.image != 0;
            m.textured = false;
            if (const uint32_t raster = prim & 0x10u ? u32(kTexRaster) : 0)
            {
                const uint32_t whole = top(raster), type = u8(whole + 0x20) & 7u;
                if (type == 5 || type == 2)
                {
                    m.textured = true;
                    m.fromFrame = 1;
                    d.second = true;
                    m.frameWidth = uint16_t(kWidth);
                    m.frameHeight = uint16_t(kHeight);
                    if (isCameraTexture(whole))
                        m.source = imageOf(whole);
                    else
                    {
                        // A texture laid over a display buffer: the one being drawn, or the one shown last.
                        const uint32_t base = u32(whole + u32(kRasterExt) + 8) & 0x3FFFu, drawn = drawnBuffer();
                        m.source = type != 2 && base == drawn ? uint8_t(0) : Material::kPreviousFrame; // a camera raster: always the other one
                        m.frameAverage = true;
                        d.uScale = float(std::bit_ceil(u32(whole + 0xc))) / kWidth; // a texture's sizes are powers of two
                        d.vScale = float(std::bit_ceil(u32(whole + 0x10))) / kHeight;
                    }
                }
                else if (const Cached *c = textureOf(raster))
                {
                    m.textured = true;
                    d.texture = c->texture;
                    m.tex0 = c->texture->key;
                    d.second = c->translucent;
                }
            }
            m.directColour = !m.textured;
            m.clampU = clamp & 1u;
            m.clampV = clamp >> 2 & 1u;
            m.nearest = (u64(kFilter) & 0x20u) == 0;
            if (prim & 0x40u)
            {
                m.gsBlend = true;
                m.blendA = blend & 3u;
                m.blendB = blend >> 2 & 3u;
                m.blendC = blend >> 4 & 3u;
                m.blendD = blend >> 6 & 3u;
                m.blendFix = uint8_t(blend >> 32);
            }
            else
            {
                m.blend = Material::Blend::Opaque;
                m.alphaBlend = false;
            }
            setTest(d, test);
            m.depthWrite = !(u64(kDepthMask) >> 32 & 1u);
            m.fog = prim & 0x20u;
            m.fogColour = uint32_t(u64(kFogColour)) & 0xFFFFFFu;
            return d;
        }
        uint32_t g_object = 0, g_mesh = 0; // what is being drawn, for the probe
        // BD_PROBE=frame,x,y: every triangle of that frame over that point of the 640 x 224 picture, in drawing order.
        void probe(const Draw &d, const float m[16], const std::vector<Vertex> &v)
        {
            static long long at = -1;
            static float px = 0, py = 0;
            static const bool on = [] { const char *e = std::getenv("BD_PROBE"); return e && std::sscanf(e, "%lld,%f,%f", &at, &px, &py) == 3; }();
            if (!on || static_cast<long long>(g_stats.frames) != at || d.m.lines)
                return;
            for (size_t i = 0; i + 2 < v.size(); i += 3)
            {
                float q[3][4];
                for (int k = 0; k < 3; ++k)
                    for (int r = 0; r < 4; ++r)
                        q[k][r] = m[r] * v[i + k].x + m[4 + r] * v[i + k].y + m[8 + r] * v[i + k].z + m[12 + r];
                // Homogeneous edge functions: right for triangles partly behind the camera as well.
                float e[3];
                for (int k = 0; k < 3; ++k)
                {
                    const float *a = q[(k + 1) % 3], *b = q[(k + 2) % 3];
                    e[k] = px * (a[1] * b[3] - b[1] * a[3]) - py * (a[0] * b[3] - b[0] * a[3]) + (a[0] * b[1] - b[0] * a[1]);
                }
                const bool in = (e[0] > 0 && e[1] > 0 && e[2] > 0) || (e[0] < 0 && e[1] < 0 && e[2] < 0);
                if (!in)
                    continue;
                const float sum = e[0] + e[1] + e[2];
                float z = 0, w = 0, c[4] = {}, uv[2] = {};
                for (int k = 0; k < 3; ++k)
                {
                    z += e[k] / sum * q[k][2];
                    w += e[k] / sum * q[k][3];
                    uv[0] += e[k] / sum * v[i + k].u;
                    uv[1] += e[k] / sum * v[i + k].v;
                    for (int j = 0; j < 4; ++j)
                        c[j] += e[k] / sum * float(v[i + k].rgba >> (8 * j) & 255u);
                }
                if (w <= 0)
                    continue;
                std::printf("probe: target %u object %x mesh %x raster %x z %.1f w %.3f colour %.0f %.0f %.0f %.0f textured %d blend %d %u%u%u%u fix %x atest %d/%d/%x second %d depth %d%d cull %02x/%u fog %d w's %.2f %.2f %.2f uv %.4f %.4f (%.3f %.3f, %.3f %.3f, %.3f %.3f) clamp %d%d nearest %d\n",
                            d.m.target, g_object, g_mesh, u32(kTexRaster), z / w, w, c[0], c[1], c[2], c[3], d.m.textured, d.m.gsBlend, d.m.blendA, d.m.blendB, d.m.blendC, d.m.blendD, d.m.blendFix,
                            d.m.alphaTest, int(d.m.alphaFunc), d.m.alphaRef, d.failing, d.m.depthTest, d.m.depthWrite, u8(kCull), u32(kGp - 0x55b4u), d.m.fog, q[0][3], q[1][3], q[2][3], uv[0], uv[1],
                            v[i].u, v[i].v, v[i + 1].u, v[i + 1].v, v[i + 2].u, v[i + 2].v, d.m.clampU, d.m.clampV, d.m.nearest);
            }
        }
        void submit(Draw &d, const float matrix[16], std::vector<Vertex> &v)
        {
            probe(d, matrix, v);
            static const char *const hide = std::getenv("BD_HIDE"); // objects, meshes or rasters (hexadecimal) left out
            if (hide)
                for (uint32_t x : {g_object, g_mesh, u32(kTexRaster)})
                {
                    char name[12];
                    std::snprintf(name, sizeof name, "%x", x);
                    if (x && std::strstr(hide, name))
                        return;
                }
            if (v.empty())
                return;
            begin();
            if (d.uScale != 1 || d.vScale != 1)
                for (Vertex &p : v)
                {
                    p.u *= d.uScale;
                    p.v *= d.vScale;
                }
            // The motion blur lays the last picture over this one, line on line: its coordinates end half a pixel past the
            // edge, which the console rounds away. At the PC's resolution that half would move the picture a little every
            // frame, and as each blur holds the one before, smear even what stands still (the subtitles).
            if (d.m.fromFrame && d.m.source == Material::kPreviousFrame && !d.m.target)
            {
                const bool copy = std::all_of(v.begin(), v.end(), [](const Vertex &p) {
                    return std::fabs(p.u * kWidth - p.x) < 1 && std::fabs(p.v * kHeight - p.y) < 1;
                });
                if (copy)
                    for (Vertex &p : v)
                    {
                        p.u = p.x / kWidth;
                        p.v = p.y / kHeight;
                    }
            }
            static const long long logAt = [] { const char *e = std::getenv("BD_LOG_FRAME"); return e ? std::atoll(e) : -1ll; }();
            if (static_cast<long long>(g_stats.frames) == logAt && (d.m.fromFrame || d.m.target))
            {
                const uint32_t w = d.m.fromFrame ? top(u32(kTexRaster)) : 0;
                std::printf("draw: target %u (%gx%g) source %u frame %u raster %x %ux%u type %02x flags %02x tbp %x drawn %x, blend %d%d%d%d fix %x, %zu vertices, alpha test %d func %d ref %x, depth %d%d, blends %d, fog %d %x\n", d.m.target, g_target.width,
                            g_target.height, d.m.source, d.m.fromFrame, w, u32(w + 0xc), u32(w + 0x10), u8(w + 0x20), u8(w + 0x21), u32(w + u32(kRasterExt) + 8) & 0x3FFFu,
                            drawnBuffer(), d.m.blendA, d.m.blendB, d.m.blendC, d.m.blendD, d.m.blendFix, v.size(), d.m.alphaTest, int(d.m.alphaFunc), d.m.alphaRef, d.m.depthTest, d.m.depthWrite, d.m.gsBlend, d.m.fog, d.m.fogColour);
                for (size_t i = 0; i < v.size() && i < 24; ++i)
                    std::printf("   %g %g %g  uv %g %g  %08x\n", v[i].x, v[i].y, v[i].z, v[i].u, v[i].v, v[i].rgba);
            }
            Renderer &r = Renderer::instance();
            g_stats.triangles += v.size() / 3;
            r.draw(d.m, matrix, v.data(), uint32_t(v.size()), d.texture);
            // What is tested is the texel's alpha times the vertex's: a solid texture fails as well where the vertices fade
            // (the prologue's towers towards the street), along a line across each triangle.
            const bool faded = std::any_of(v.begin(), v.end(), [](const Vertex &p) { return (p.rgba >> 24) < 128u; });
            if (d.failing && (d.second || faded))
            {
                static constexpr uint8_t inverse[8] = {1, 0, 5, 6, 7, 2, 3, 4};
                Material m = d.m;
                m.alphaFunc = static_cast<Material::AlphaFunc>(inverse[uint32_t(m.alphaFunc)]);
                m.depthWrite = false;
                r.draw(m, matrix, v.data(), uint32_t(v.size()), d.texture);
            }
        }
        uint32_t pack(float r, float g, float b, float a, bool textured)
        {
            const float k = textured ? 128.0f / 255.0f : 1.0f;
            auto c = [](float v) { return uint32_t(std::clamp(v, 0.0f, 255.0f) + 0.5f); };
            return c(r * k) | c(g * k) << 8 | c(b * k) << 16 | c(a * 128.0f / 255.0f) << 24;
        }
        uint32_t pack(uint32_t c, bool textured)
        {
            return pack(float(c & 255u), float(c >> 8 & 255u), float(c >> 16 & 255u), float(c >> 24), textured);
        }

        // ---- Cameras ----
        struct Mat
        {
            float m[16]; // columns: where x, y, z and the origin go
        };
        Mat readMatrix(uint32_t a)
        {
            Mat r;
            for (int c = 0; c < 4; ++c)
            {
                for (int k = 0; k < 3; ++k)
                    r.m[c * 4 + k] = f32(a + c * 16 + k * 4);
                r.m[c * 4 + 3] = c == 3 ? 1.0f : 0.0f;
            }
            return r;
        }
        Mat operator*(const Mat &a, const Mat &b)
        {
            Mat r;
            for (int c = 0; c < 4; ++c)
                for (int k = 0; k < 4; ++k)
                {
                    float s = 0;
                    for (int i = 0; i < 4; ++i)
                        s += a.m[i * 4 + k] * b.m[c * 4 + i];
                    r.m[c * 4 + k] = s;
                }
            return r;
        }
        struct Camera
        {
            Mat screen{};
            float fogStart = 0, near = 0, far = 1;
            bool perspective = false;
        } g_camera;
        Mat toPicture() // the camera raster's pixels to the picture's
        {
            const float sx = kWidth / g_target.width, sy = kHeight / g_target.height;
            return {{sx, 0, 0, 0, 0, sy, 0, 0, 0, 0, 1, 0, g_target.x * sx, g_target.y * sy, 0, 1}};
        }
        void cameraBegin(uint8_t *ram, R5900Context *ctx, Runtime *) // (result, camera)
        {
            g_ram = ram;
            const uint32_t camera = getRegU32(ctx, 5), raster = u32(camera + 0x60), whole = top(raster);
            begin();
            w32(kCurCamera, camera);
            g_target = {};
            if (isCameraTexture(whole))
                g_target.image = imageOf(whole);
            g_target.width = float(u32(whole + 0xc));
            g_target.height = float(u32(whole + 0x10));
            Renderer &r = Renderer::instance();
            r.clearClip();
            const float w = float(u32(raster + 0xc)), h = float(u32(raster + 0x10)), zScale = f32(camera + 0x8c), zShift = f32(camera + 0x90);
            if (raster != whole)
            {
                g_target.x = float(u16(raster + 0x1c));
                g_target.y = float(u16(raster + 0x1e));
                const float sx = kWidth / g_target.width, sy = kHeight / g_target.height;
                r.setClip(g_target.x * sx, g_target.y * sy, (g_target.x + w) * sx, (g_target.y + h) * sy);
            }
            g_camera.near = f32(camera + 0x80);
            g_camera.far = f32(camera + 0x84);
            g_camera.perspective = u32(camera + 0x14) != 2;
            g_camera.fogStart = f32(camera + 0x88);
            // The view matrix gives (x, y, z) with x / z and y / z across the picture from 0 to 1, z the distance.
            const Mat p = u32(camera + 0x14) == 2 ? Mat{{w, 0, 0, 0, 0, h, 0, 0, 0, 0, zScale, 0, 0, 0, zShift, 1}}
                                                  : Mat{{w, 0, 0, 0, 0, h, 0, 0, 0, 0, zShift, 1, 0, 0, zScale, 0}};
            g_camera.screen = toPicture() * p * readMatrix(camera + 0x20);
            static const bool track = std::getenv("BD_TRACK") != nullptr;
            if (track && !g_target.image && u32(camera + 0x14) != 2)
            {
                const uint32_t f = u32(camera + 4);
                std::printf("track: %llu camera %.3f %.3f %.3f  facing %.3f %.3f %.3f near %.2f far %.2f fog from %.2f\n", static_cast<unsigned long long>(g_stats.frames), f32(f + 0x40), f32(f + 0x44), f32(f + 0x48), f32(f + 0x30), f32(f + 0x34), f32(f + 0x38), f32(camera + 0x80), f32(camera + 0x84), f32(camera + 0x88));
            }
            leave(ctx, 1);
        }
        void cameraEnd(uint8_t *, R5900Context *ctx, Runtime *)
        {
            Renderer::instance().clearClip();
            g_target = {};
            leave(ctx, 1);
        }
        constexpr float kOne[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        void fill(uint32_t rgba, bool colour, bool depth)
        {
            Material m;
            m.target = g_target.image;
            m.frameAlpha = true;
            m.textured = false;
            m.directColour = true;
            m.blend = Material::Blend::Opaque;
            m.alphaBlend = false;
            m.depthTest = false;
            m.depthWrite = depth;
            m.colourMask = colour ? 0xF : 0;
            rgba = (rgba & 0xFFFFFFu) | ((rgba >> 24) * 128u / 255u) << 24;
            Vertex v[6];
            static constexpr float xs[6] = {0, 1, 0, 1, 1, 0}, ys[6] = {0, 0, 1, 0, 1, 1};
            for (int i = 0; i < 6; ++i)
            {
                v[i].x = xs[i] * kWidth;
                v[i].y = ys[i] * kHeight;
                v[i].rgba = rgba;
            }
            begin();
            Renderer::instance().draw(m, kOne, v, 6);
        }
        void cameraClear(uint8_t *ram, R5900Context *ctx, Runtime *) // (camera, colour, what): 1 colour, 2 depth
        {
            g_ram = ram;
            const uint32_t what = getRegU32(ctx, 6), whole = top(u32(getRegU32(ctx, 4) + 0x60));
            const Target kept = g_target;
            g_target = {};
            if (isCameraTexture(whole))
                g_target.image = imageOf(whole);
            if (std::getenv("BD_LOG_FRAME") && std::atoll(std::getenv("BD_LOG_FRAME")) == (long long)g_stats.frames)
                std::printf("clear: image %u colour %08x what %u\n", g_target.image, u32(getRegU32(ctx, 5)), what);
            fill(u32(getRegU32(ctx, 5)), what & 1u, what & 2u);
            g_target = kept;
            leave(ctx, 1);
        }

        // ---- Primitives (1 lines, 2 polyline, 3 triangles, 4 strip, 5 fan) as triangles; at(i) gives vertex i ----
        template <typename F>
        void assemble(uint32_t primitive, uint32_t n, std::vector<Vertex> &out, F &&at)
        {
            auto tri = [&](uint32_t a, uint32_t b, uint32_t c) {
                out.push_back(at(a));
                out.push_back(at(b));
                out.push_back(at(c));
            };
            if (primitive == 3)
                for (uint32_t i = 0; i + 2 < n; i += 3)
                    tri(i, i + 1, i + 2);
            else if (primitive == 4)
                for (uint32_t i = 0; i + 2 < n; ++i)
                    tri(i & 1u ? i + 1 : i, i & 1u ? i : i + 1, i + 2);
            else if (primitive == 5)
                for (uint32_t i = 1; i + 1 < n; ++i)
                    tri(0, i, i + 1);
            else
                for (uint32_t i = 0; i + 1 < n; i += primitive == 1 ? 2 : 1)
                {
                    out.push_back(at(i));
                    out.push_back(at(i + 1));
                }
        }

        // ---- 2D ----
        template <typename F>
        void im2d(uint32_t primitive, uint32_t n, F &&address)
        {
            ++g_stats.im2d;
            Draw d = materialNow();
            d.m.lines = primitive == 1 || primitive == 2;
            d.m.fog = false;
            std::vector<Vertex> v;
            assemble(primitive, n, v, [&](uint32_t i) {
                const uint32_t a = address(i);
                Vertex p;
                p.x = f32(a);
                p.y = f32(a + 4);
                p.z = f32(a + 8);
                p.u = f32(a + 0x10);
                p.v = f32(a + 0x14);
                p.rgba = pack(f32(a + 0x20), f32(a + 0x24), f32(a + 0x28), f32(a + 0x2c), d.m.textured);
                return p;
            });
            submit(d, toPicture().m, v);
        }
        void im2dPrimitive(uint8_t *ram, R5900Context *ctx, Runtime *) // (primitive, vertices, count)
        {
            g_ram = ram;
            const uint32_t v = getRegU32(ctx, 5);
            im2d(getRegU32(ctx, 4), getRegU32(ctx, 6), [=](uint32_t i) { return v + i * 0x40u; });
            leave(ctx, 1);
        }
        void im2dIndexed(uint8_t *ram, R5900Context *ctx, Runtime *) // (primitive, vertices, count, indices, index count)
        {
            g_ram = ram;
            const uint32_t v = getRegU32(ctx, 5), x = getRegU32(ctx, 7);
            im2d(getRegU32(ctx, 4), getRegU32(ctx, 8), [=](uint32_t i) { return v + u16(x + i * 2) * 0x40u; });
            leave(ctx, 1);
        }
        void im2dSome(uint8_t *ram, R5900Context *ctx, uint32_t primitive, uint32_t n) // (vertices, count, i, j[, k])
        {
            g_ram = ram;
            const uint32_t v = getRegU32(ctx, 4), which[3] = {getRegU32(ctx, 6), getRegU32(ctx, 7), getRegU32(ctx, 8)};
            im2d(primitive, n, [&](uint32_t i) { return v + which[i] * 0x40u; });
            leave(ctx, 1);
        }
        void im2dLine(uint8_t *ram, R5900Context *ctx, Runtime *) { im2dSome(ram, ctx, 1, 2); }
        void im2dTriangle(uint8_t *ram, R5900Context *ctx, Runtime *) { im2dSome(ram, ctx, 3, 3); }

        // ---- 3D ----
        float fogAt(float z)
        {
            const float range = g_camera.far - g_camera.fogStart;
            return range > 0 ? std::clamp((g_camera.far - z) / range, 0.0f, 1.0f) : 1.0f;
        }
        // Whether a triangle faces away: the sign of its area on the screen (right also behind the camera).
        bool facesAway(const Mat &m, const Vertex *v)
        {
            float p[3][3];
            for (int i = 0; i < 3; ++i)
                for (int k = 0; k < 3; ++k)
                {
                    const int row = k == 2 ? 3 : k;
                    p[i][k] = m.m[row] * v[i].x + m.m[4 + row] * v[i].y + m.m[8 + row] * v[i].z + m.m[12 + row];
                }
            const float det = p[0][0] * (p[1][1] * p[2][2] - p[1][2] * p[2][1]) - p[0][1] * (p[1][0] * p[2][2] - p[1][2] * p[2][0]) +
                              p[0][2] * (p[1][0] * p[2][1] - p[1][1] * p[2][0]);
            return det > 0;
        }
        // What lies between the camera's near and far limits, as RenderWare cuts it: scenery past the far limit is never
        // seen (it would be a silhouette in the fog's colour, its depth past the end of the scale), nor is what touches
        // the lens. The third row of the matrix's w gives the distance.
        void cutToView(const Mat &screen, std::vector<Vertex> &v, size_t corners)
        {
            auto distance = [&](const Vertex &p) { return screen.m[3] * p.x + screen.m[7] * p.y + screen.m[11] * p.z + screen.m[15]; };
            bool all = true;
            for (const Vertex &p : v)
            {
                const float w = distance(p);
                all = all && w >= g_camera.near && w <= g_camera.far;
            }
            if (all)
                return;
            auto between = [](const Vertex &a, const Vertex &b, float t) {
                Vertex r = a;
                auto mix = [t](float p, float q) { return p + (q - p) * t; };
                r.x = mix(a.x, b.x);
                r.y = mix(a.y, b.y);
                r.z = mix(a.z, b.z);
                r.u = mix(a.u, b.u);
                r.v = mix(a.v, b.v);
                r.rgba = 0;
                for (int k = 0; k < 32; k += 8)
                    r.rgba |= uint32_t(mix(float(a.rgba >> k & 255u), float(b.rgba >> k & 255u)) + 0.5f) << k;
                return r;
            };
            std::vector<Vertex> out;
            out.reserve(v.size());
            for (size_t i = 0; i + corners <= v.size(); i += corners)
            {
                Vertex shape[8], next[8];
                size_t n = corners;
                std::copy_n(&v[i], corners, shape);
                for (int side = 0; side < 2 && n; ++side)
                {
                    auto inside = [&](const Vertex &p) { return side ? g_camera.far - distance(p) : distance(p) - g_camera.near; };
                    size_t m = 0;
                    const size_t edges = corners == 2 ? 1 : n; // a line has one edge, its second end not followed by the first
                    for (size_t k = 0; k < edges; ++k)
                    {
                        const Vertex &a = shape[k], &b = shape[(k + 1) % n];
                        const float da = inside(a), db = inside(b);
                        if (da >= 0)
                            next[m++] = a;
                        if ((da >= 0) != (db >= 0))
                            next[m++] = between(a, b, da / (da - db));
                        if (corners == 2 && db >= 0)
                            next[m++] = b;
                    }
                    n = m;
                    std::copy_n(next, n, shape);
                }
                if (corners == 2)
                {
                    if (n == 2)
                        out.insert(out.end(), shape, shape + 2);
                }
                else
                    for (size_t k = 1; k + 1 < n; ++k)
                        for (size_t c : {size_t(0), k, k + 1})
                            out.push_back(shape[c]);
            }
            v = std::move(out);
        }
        void submit3d(Draw &d, const Mat &screen, std::vector<Vertex> &v)
        {
            static const bool uncut = std::getenv("BD_NOCUT") != nullptr; // to see what the cut removes
            if (g_camera.perspective && !uncut)
                cutToView(screen, v, d.m.lines ? 2 : 3);
            if ((u8(kCull) & 0x20u) && !d.m.lines)
            {
                size_t n = 0;
                for (size_t i = 0; i + 2 < v.size(); i += 3)
                    if (!facesAway(screen, &v[i]))
                    {
                        if (n != i)
                            std::copy_n(&v[i], 3, &v[n]);
                        n += 3;
                    }
                v.resize(n);
            }
            if (d.m.fog)
                for (Vertex &p : v)
                    p.fog = fogAt(screen.m[3] * p.x + screen.m[7] * p.y + screen.m[11] * p.z + screen.m[15]);
            submit(d, screen.m, v);
        }

        // One of the game's own functions, run to its end from here: the scheduler may otherwise make it leave halfway (an
        // event due), which only generated code can go on from. The time it takes still counts; the event comes after.
        uint32_t call(uint8_t *ram, R5900Context *ctx, Runtime *rt, void (*f)(uint8_t *, R5900Context *, Runtime *), uint32_t a0, uint32_t a1 = 0)
        {
            const auto limit = ctx->cycleLimit;
            const Gpr128 ra = ctx->r[31];
            ctx->cycleLimit = std::numeric_limits<std::remove_cv_t<decltype(limit)>>::max();
            setRegU32(ctx, 4, a0);
            setRegU32(ctx, 5, a1);
            f(ram, ctx, rt);
            ctx->r[31] = ra;
            ctx->cycleLimit = limit;
            return getRegU32(ctx, 2);
        }
        uint32_t frameMatrix(uint8_t *ram, R5900Context *ctx, Runtime *rt, uint32_t frame) // the game's RwFrameGetLTM
        {
            return call(ram, ctx, rt, &func_0x268020, frame);
        }
        struct Light
        {
            int type; // 1 directional, 2 ambient, 0x80 and up at a point
            float r, g, b, dir[3], pos[3], radius;
        };
        std::vector<Light> gatherLights(uint8_t *ram, R5900Context *ctx, Runtime *rt)
        {
            std::vector<Light> out;
            const uint32_t world = u32(kCurWorld);
            if (!world)
                return out;
            for (uint32_t head : {world + 0x3cu, world + 0x34u})
            {
                int guard = 0;
                for (uint32_t link = u32(head); link && link != head && guard < 64; link = u32(link), ++guard)
                {
                    const uint32_t l = link - 0x34u;
                    if (!(u8(l + 2) & 1u)) // lights objects
                        continue;
                    Light x{};
                    x.type = u8(l + 1);
                    x.radius = f32(l + 0x14);
                    x.r = f32(l + 0x18);
                    x.g = f32(l + 0x1c);
                    x.b = f32(l + 0x20);
                    if (x.type != 2 && u32(l + 4))
                    {
                        const uint32_t m = frameMatrix(ram, ctx, rt, u32(l + 4));
                        for (int k = 0; k < 3; ++k)
                        {
                            x.dir[k] = f32(m + 0x20 + k * 4);
                            x.pos[k] = f32(m + 0x30 + k * 4);
                        }
                    }
                    out.push_back(x);
                }
            }
            return out;
        }

        // An object's vertices, shared by its meshes: where the game keeps them, or computed (blended shapes, skin, light).
        struct Source
        {
            uint32_t flags = 0, positions = 0, normals = 0, prelit = 0, uv = 0;
            std::vector<float> xyz, normal, light; // light: ambient and direct, six a vertex
            float position(uint32_t i, int k) const { return xyz.empty() ? f32(positions + i * 12 + k * 4) : xyz[i * 3 + k]; }
            float normalAt(uint32_t i, int k) const { return normal.empty() ? f32(normals + i * 12 + k * 4) : normal[i * 3 + k]; }
        };
        void drawMeshes(uint32_t header, const Source &s, const Mat &screen)
        {
            const uint32_t count = u16(header + 4), strip = u32(header) & 1u;
            uint32_t mesh = header + 0x10 + u32(header + 0xc);
            for (uint32_t k = 0; k < count; ++k, mesh += 0xc)
            {
                g_mesh = mesh;
                const uint32_t indices = u32(mesh), n = u32(mesh + 4), material = u32(mesh + 8);
                if (n < 3 || n > 100000 || !material)
                    continue;
                const uint32_t texture = u32(material), raster = texture ? u32(texture) : 0;
                const uint32_t colour = s.flags & 0x40u ? u32(material + 4) : 0xFFFFFFFFu;
                // The render state as the driver's own material step (0x24b650) leaves it.
                uint64_t prim = u64(kPrim) & ~0x50ull, test = u64(kTest) & ~1ull;
                const uint32_t format = raster ? u8(raster + 0x23) & 15u : 0, alpha = format == 5 || format == 1, vertexAlpha = (colour >> 24) != 255;
                if (raster)
                {
                    static constexpr uint16_t filters[8] = {0, 0, 0x60, 0x80, 0x120, 0xc0, 0x160, 0};
                    const uint32_t address = u32(texture + 0x50);
                    prim |= 0x10u;
                    w64(kFilter, (u64(kFilter) & ~0x1E0ull) | filters[address & 7u]);
                    w64(kClamp, ((address >> 8 & 15u) == 3 ? 1u : 0u) | ((address >> 12 & 15u) == 3 ? 4u : 0u));
                }
                if (alpha)
                    test |= 1u;
                if (alpha || vertexAlpha)
                    prim |= 0x40u;
                w32(kTexRaster, raster);
                w32(kTexAlpha, alpha);
                w32(kVertexAlpha, vertexAlpha);
                w64(kPrim, prim);
                w64(kTest, test);
                Draw d = materialNow();
                const float mr = float(colour & 255u) / 255.0f, mg = float(colour >> 8 & 255u) / 255.0f, mb = float(colour >> 16 & 255u) / 255.0f,
                            ma = float(colour >> 24) / 255.0f, ambient = f32(material + 0xc), diffuse = f32(material + 0x14);
                std::vector<Vertex> v;
                v.reserve(strip ? size_t(n) * 3 : n);
                assemble(strip ? 4 : 3, n, v, [&](uint32_t i) {
                    const uint32_t x = u16(indices + i * 2);
                    Vertex p;
                    p.x = s.position(x, 0);
                    p.y = s.position(x, 1);
                    p.z = s.position(x, 2);
                    if (s.uv)
                    {
                        p.u = f32(s.uv + x * 8);
                        p.v = f32(s.uv + x * 8 + 4);
                    }
                    float c[4] = {0, 0, 0, 255}; // black without baked colours, lit or not (0x24cc98): the window panes' painted rims
                    if (s.prelit)
                        for (int j = 0; j < 4; ++j)
                            c[j] = float(u8(s.prelit + x * 4 + j));
                    if (!s.light.empty())
                        for (int j = 0; j < 3; ++j)
                            c[j] += 255 * (s.light[x * 6 + j] * ambient + s.light[x * 6 + 3 + j] * diffuse);
                    p.rgba = pack(std::min(c[0], 255.0f) * mr, std::min(c[1], 255.0f) * mg, std::min(c[2], 255.0f) * mb, c[3] * ma, d.m.textured);
                    return p;
                });
                submit3d(d, screen, v);
            }
        }

        void sector(uint32_t o)
        {
            ++g_stats.sectors;
            const uint32_t world = u32(kCurWorld);
            Source s;
            s.flags = (world ? u32(world + 8) : 0x4Eu) & ~0x20u; // the level keeps its baked light: the game sets no light to light it
            s.positions = u32(o + 8);
            s.uv = u32(o + 0x10);
            s.prelit = u32(o + 0x30);
            drawMeshes(u32(o + 0x78), s, g_camera.screen);
        }

        void atomic(uint8_t *ram, R5900Context *ctx, Runtime *rt, uint32_t o, bool skinned)
        {
            ++g_stats.atomics;
            const uint32_t geometry = u32(o + 0x18), header = u32(geometry + 0x54), n = u32(geometry + 0x14), shapes = u32(geometry + 0x5c);
            if (!header || !u16(header + 4))
                return;
            const Mat place = readMatrix(frameMatrix(ram, ctx, rt, u32(o + 4)));
            static const bool track = std::getenv("BD_TRACK") != nullptr; // where every moving figure stands, each frame
            if (track && skinned && !g_target.image)
                std::printf("track: %llu %x %.3f %.3f %.3f\n", static_cast<unsigned long long>(g_stats.frames), o, place.m[12], place.m[13], place.m[14]);
            Source s;
            s.flags = u32(geometry + 8);
            s.prelit = u32(geometry + 0x30);
            s.uv = u32(geometry + 0x34);
            s.positions = u32(shapes + 0x14);
            s.normals = u32(shapes + 0x18);
            const bool lit = (s.flags & 0x20u) && s.normals;
            if (u32(geometry + 0x18) > 1) // between two shapes
            {
                const uint32_t from = shapes + 0x1cu * u16(o + 0x50), to = shapes + 0x1cu * u16(o + 0x52);
                const float t = f32(o + 0x58) * f32(o + 0x5c);
                const uint32_t a = u32(from + 0x14), b = u32(to + 0x14), na = u32(from + 0x18), nb = u32(to + 0x18);
                s.xyz.resize(size_t(n) * 3);
                for (uint32_t i = 0; i < n * 3; ++i)
                    s.xyz[i] = f32(a + i * 4) + (f32(b + i * 4) - f32(a + i * 4)) * t;
                if (lit)
                {
                    s.normal.resize(size_t(n) * 3);
                    for (uint32_t i = 0; i < n * 3; ++i)
                        s.normal[i] = f32(na + i * 4) + (f32(nb + i * 4) - f32(na + i * 4)) * t;
                }
            }
            if (const uint32_t skin = skinned ? u32(geometry + u32(kSkinGlobals + 8)) : 0)
            {
                ++g_stats.skinned;
                const uint32_t pose = call(ram, ctx, rt, &func_0x1f24b8, o, skin); // each bone's matrix
                const uint32_t bones = u32(skin), which = u32(skin + 0x14), weights = u32(skin + 0x18);
                std::vector<Mat> M(bones);
                for (uint32_t b = 0; b < bones; ++b)
                    M[b] = readMatrix(pose + b * 0x40);
                std::vector<float> xyz(size_t(n) * 3), normal(lit ? size_t(n) * 3 : 0);
                for (uint32_t i = 0; i < n; ++i)
                {
                    const float p[3] = {s.position(i, 0), s.position(i, 1), s.position(i, 2)};
                    float q[3] = {};
                    if (lit)
                        for (int k = 0; k < 3; ++k)
                            q[k] = s.normalAt(i, k);
                    for (int j = 0; j < 4; ++j)
                    {
                        const float w = f32(weights + i * 16 + j * 4);
                        const uint32_t b = u8(which + i * 4 + j);
                        if (w <= 0.0001f || b >= bones)
                            continue;
                        const float *m = M[b].m;
                        for (int k = 0; k < 3; ++k)
                        {
                            xyz[i * 3 + k] += w * (m[k] * p[0] + m[4 + k] * p[1] + m[8 + k] * p[2] + m[12 + k]);
                            if (lit)
                                normal[i * 3 + k] += w * (m[k] * q[0] + m[4 + k] * q[1] + m[8 + k] * q[2]);
                        }
                    }
                }
                s.xyz = std::move(xyz);
                s.normal = std::move(normal);
            }
            if (lit)
            {
                const std::vector<Light> lights = gatherLights(ram, ctx, rt);
                s.light.assign(size_t(n) * 6, 0.0f);
                for (uint32_t i = 0; i < n; ++i)
                {
                    float w[3], at[3], len = 0;
                    for (int k = 0; k < 3; ++k)
                    {
                        w[k] = place.m[k] * s.normalAt(i, 0) + place.m[4 + k] * s.normalAt(i, 1) + place.m[8 + k] * s.normalAt(i, 2);
                        at[k] = place.m[k] * s.position(i, 0) + place.m[4 + k] * s.position(i, 1) + place.m[8 + k] * s.position(i, 2) + place.m[12 + k];
                        len += w[k] * w[k];
                    }
                    len = len > 0 ? 1.0f / std::sqrt(len) : 0;
                    float *l = &s.light[size_t(i) * 6];
                    for (const Light &x : lights)
                    {
                        float d = 0;
                        if (x.type == 2)
                        {
                            l[0] += x.r;
                            l[1] += x.g;
                            l[2] += x.b;
                            continue;
                        }
                        if (x.type == 1)
                            d = -(w[0] * x.dir[0] + w[1] * x.dir[1] + w[2] * x.dir[2]) * len;
                        else
                        {
                            const float to[3] = {x.pos[0] - at[0], x.pos[1] - at[1], x.pos[2] - at[2]};
                            const float dist = std::sqrt(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
                            if (dist > 0 && dist < x.radius)
                                d = (w[0] * to[0] + w[1] * to[1] + w[2] * to[2]) * len / dist * (1 - dist / x.radius);
                        }
                        if (d > 0)
                        {
                            l[3] += x.r * d;
                            l[4] += x.g * d;
                            l[5] += x.b * d;
                        }
                    }
                }
            }
            drawMeshes(header, s, g_camera.screen * place);
        }

        // Every model and level sector goes through this one step of RenderWare's pipeline: (node, parameters -> the object).
        void object(uint8_t *ram, R5900Context *ctx, Runtime *rt)
        {
            g_ram = ram;
            const uint32_t o = u32(getRegU32(ctx, 5));
            g_object = o;
            if (o && u32(kCurCamera))
            {
                if (u32(o) == 0xFFFFFFFFu)
                    sector(o);
                else
                    atomic(ram, ctx, rt, o, u32(u32(getRegU32(ctx, 4) + 0x14) + 0x10) == 0x1f6378u); // the pipeline's set-up for skinned objects
            }
            leave(ctx, 1);
        }

        // ---- Immediate 3D: (vertices, count, matrix or none, flags), then primitives of it ----
        struct
        {
            uint32_t vertices = 0, count = 0;
            Mat screen{};
        } g_im3d;
        void im3dTransform(uint8_t *ram, R5900Context *ctx, Runtime *)
        {
            g_ram = ram;
            const uint32_t matrix = getRegU32(ctx, 6);
            g_im3d.vertices = getRegU32(ctx, 4);
            g_im3d.count = getRegU32(ctx, 5);
            g_im3d.screen = matrix ? g_camera.screen * readMatrix(matrix) : g_camera.screen;
            w32(kEngine + u32(kIm3d) + 0x44u, g_im3d.vertices);
            leave(ctx, int32_t(g_im3d.vertices));
        }
        void im3d(uint32_t primitive, uint32_t indices, uint32_t n)
        {
            ++g_stats.im3d;
            Draw d = materialNow();
            d.m.lines = primitive == 1 || primitive == 2;
            std::vector<Vertex> v;
            assemble(primitive, n, v, [&](uint32_t i) {
                const uint32_t a = g_im3d.vertices + 0x24u * (indices ? u16(indices + i * 2) : i);
                Vertex p;
                p.x = f32(a);
                p.y = f32(a + 4);
                p.z = f32(a + 8);
                p.u = f32(a + 0x1c);
                p.v = f32(a + 0x20);
                p.rgba = pack(u32(a + 0xc), d.m.textured);
                return p;
            });
            submit3d(d, g_im3d.screen, v);
        }
        void im3dPrimitive(uint8_t *ram, R5900Context *ctx, Runtime *)
        {
            g_ram = ram;
            im3d(getRegU32(ctx, 4), 0, g_im3d.count);
            leave(ctx, 1);
        }
        void im3dIndexed(uint8_t *ram, R5900Context *ctx, Runtime *)
        {
            g_ram = ram;
            im3d(getRegU32(ctx, 4), getRegU32(ctx, 5), getRegU32(ctx, 6));
            leave(ctx, 1);
        }
        void im3dEnd(uint8_t *ram, R5900Context *ctx, Runtime *)
        {
            g_ram = ram;
            w32(kEngine + u32(kIm3d) + 0x44u, 0);
            leave(ctx, 1);
        }
        // A particle tank (RpPTank): squares facing the camera, each with a place, colour, size and angle. The tank keeps
        // an array of each, twice over (one is filled while the other is drawn); its instance says which is drawn now.
        void particles(uint8_t *ram, R5900Context *ctx, Runtime *) // (node, parameters -> the object)
        {
            g_ram = ram;
            ++g_stats.ptank;
            const uint32_t o = u32(getRegU32(ctx, 5)), tank = u32(o + u32(kGp - 0x7588u)), instance = u32(tank + 0x9c);
            const uint32_t n = u32(tank + 4), flags = u32(tank + 0xa8), camera = u32(kCurCamera);
            const uint32_t material = u32(u32(u32(o + 0x18) + 0x20)), texture = u32(material), raster = texture ? u32(texture) : 0;
            leave(ctx, 1);
            if (!n || n > 100000 || !camera)
                return;
            const uint32_t first = u32(instance + 0x18), size = u32(instance + 0x38) - first, drawn = u32(instance + u32(instance + 0xe4) * 0x20 + 0x18);
            struct Array
            {
                uint32_t at = 0, stride = 0;
                uint32_t operator()(uint32_t i) const { return at + i * stride; }
            };
            auto array = [&](uint32_t field, bool used) {
                Array x;
                if (!used || !u32(tank + field))
                    return x;
                uint32_t offset = u32(tank + field) - first;
                if (offset >= size)
                    offset -= size;
                x.at = drawn + offset;
                x.stride = u32(tank + field + 4);
                return x;
            };
            const Array place = array(0x54, flags & 1u), colour = array(0x74, flags & 2u), extent = array(0x6c, flags & 4u), angle = array(0x84, flags & 0x20u);
            if (!place.at || (flags & 0x7ffd8u)) // per-vertex colours, matrices...: not used by any tank seen so far
            {
                ++g_unhandled[flags];
                return;
            }
            w32(kTexRaster, raster);
            w64(kPrim, (u64(kPrim) & ~0x10ull) | (raster ? 0x10u : 0u) | 0x40u);
            Draw d = materialNow();
            const uint64_t blend = u64(instance + 0xb8);
            // The tank keeps only its alpha test. The driver (0x20bd20) adds the render state's depth test each time it draws,
            // and tests alpha unless the texture has none (format 6): without it fire and dust show through walls.
            uint64_t test = u64(instance + 0xc8) | (u64(kTest) & 0x70000u);
            test = raster && (u8(raster + 0x23) & 15u) != 6 ? test | 1u : test & ~1ull;
            w64(instance + 0xc8, test);
            d.m.gsBlend = true;
            d.m.blendA = blend & 3u;
            d.m.blendB = blend >> 2 & 3u;
            d.m.blendC = blend >> 4 & 3u;
            d.m.blendD = blend >> 6 & 3u;
            d.m.blendFix = uint8_t(blend >> 32);
            setTest(d, test);
            const Mat view = readMatrix(camera + 0x20);
            const float w = float(u32(u32(camera + 0x60) + 0xc)), h = float(u32(u32(camera + 0x60) + 0x10)), zScale = f32(camera + 0x8c), zShift = f32(camera + 0x90);
            const Mat screen = toPicture() * Mat{{w, 0, 0, 0, 0, h, 0, 0, 0, 0, zShift, 1, 0, 0, zScale, 0}};
            const float halfX = 0.25f * f32(camera + 0x70), halfY = 0.25f * f32(camera + 0x74);
            const uint32_t tint = material ? u32(material + 4) : 0xFFFFFFFFu, corners = tank + 0xe0;
            std::vector<Vertex> v;
            v.reserve(size_t(n) * 6);
            for (uint32_t i = 0; i < n; ++i)
            {
                const float x = f32(place(i)), y = f32(place(i) + 4), z = f32(place(i) + 8);
                float c[3];
                for (int k = 0; k < 3; ++k)
                    c[k] = view.m[k] * x + view.m[4 + k] * y + view.m[8 + k] * z + view.m[12 + k];
                const uint32_t e = extent.at ? extent(i) : tank + 0xc0, rgba = u32(colour.at ? colour(i) : tank + 0xcc);
                const float ex = f32(e), ey = f32(e + 4), t = angle.at ? f32(angle(i)) : f32(tank + 0xc8), co = std::cos(t), si = std::sin(t);
                Vertex q[4];
                for (int k = 0; k < 4; ++k)
                {
                    const float px = (k & 1 ? 1.0f : -1.0f) * ex, py = (k & 2 ? 1.0f : -1.0f) * ey;
                    q[k].x = c[0] + (px * co - py * si) * halfX;
                    q[k].y = c[1] + (px * si + py * co) * halfY;
                    q[k].z = c[2];
                    q[k].u = f32(corners + (k & 1 ? 8 : 0));
                    q[k].v = f32(corners + (k & 2 ? 12 : 4));
                    float rgb[4];
                    for (int j = 0; j < 4; ++j)
                        rgb[j] = float(rgba >> (8 * j) & 255u) * float(tint >> (8 * j) & 255u) / 255.0f;
                    q[k].rgba = pack(rgb[0], rgb[1], rgb[2], rgb[3], d.m.textured);
                }
                if (c[2] < f32(camera + 0x80) || c[2] > f32(camera + 0x84))
                    continue; // outside the camera's near and far limits
                for (int k : {0, 1, 2, 2, 1, 3})
                    v.push_back(q[k]);
            }
            if (d.m.fog)
                for (Vertex &p : v)
                    p.fog = fogAt(p.z);
            submit(d, screen.m, v);
        }

        // ---- The retired packet layer ----
        void nothing(uint8_t *, R5900Context *ctx, Runtime *) { leave(ctx, 1); } // nothing to send, upload, flush or wait for
        // Opening a packet: a render state setter still writes one after keeping its state. It goes to the driver's own buffer,
        // from its start every time, and nobody reads it.
        void openPacket(uint8_t *ram, R5900Context *ctx, Runtime *)
        {
            g_ram = ram;
            w32(kGp - 0x5660u, u32(kGp - 0x5628u));
            leave(ctx, 1);
        }
        // Freeing a raster waits until the hardware is done with it: nothing native ever holds one.
        void rasterDestroy(uint8_t *ram, R5900Context *ctx, Runtime *rt) // (result, raster)
        {
            g_ram = ram;
            const uint32_t raster = getRegU32(ctx, 5);
            w32(raster + u32(kRasterExt), 0);
            forgetTexture(raster);
            if (auto it = g_images.find(raster); it != g_images.end())
            {
                g_freeImages.push_back(it->second);
                g_images.erase(it);
            }
            func_0x27de88(ram, ctx, rt); // the game's own: frees its memory
        }
        template <uint32_t Address>
        void unhandled(uint8_t *, R5900Context *ctx, Runtime *)
        {
            ++g_unhandled[Address];
            leave(ctx, 1);
        }
    }

    void frameEnd()
    {
        if (g_begun)
            Renderer::instance().endFrame();
        g_begun = false;
        if (g_ram)
            w32(kShown, u32(kShown) + 1);
        ++g_stats.frames;
    }
    void reset()
    {
        g_unhandled.clear();
        g_begun = false; // a picture left half built is dropped by the next beginFrame
        g_target = {};
        g_images.clear();
        g_freeImages = {15, 14, 13, 12, 11, 10, 9, 7, 6, 5, 4, 3, 2, 1};
        g_object = g_mesh = 0;
        g_camera = {};
        g_im3d = {};
        g_ram = nullptr;
        g_stats = {};
        forgetTextures();
        Renderer::instance().clearClip();
    }
    void install(bozo::port::Registry &r)
    {
        // The packet layer, texture uploads (0x291000 select, 0x290c50 palette, 0x291c68 counts the uses in flight) and the hardware's set-up.
        for (uint32_t a : {0x2762a0u, 0x2764b8u, 0x276630u, 0x277718u, 0x277a40u, 0x278118u, 0x278038u, 0x2918e8u, 0x275e28u, 0x278320u, 0x277910u, 0x276800u, 0x291000u, 0x290c50u, 0x291c68u, 0x20bec8u, 0x248c68u})
            r.registerFunction(a, &nothing);
        for (uint32_t a : {0x276998u, 0x276e98u, 0x277350u, 0x2774b0u})
            r.registerFunction(a, &openPacket);
        r.registerFunction(0x27de88u, &rasterDestroy);
        r.registerFunction(0x279428u, &cameraBegin);
        r.registerFunction(0x283808u, &cameraEnd);
        r.registerFunction(0x279e28u, &cameraClear);
        r.registerFunction(0x28f058u, &im2dLine);
        r.registerFunction(0x28f0b0u, &im2dTriangle);
        r.registerFunction(0x28f110u, &im2dPrimitive);
        r.registerFunction(0x28f180u, &im2dIndexed);
        r.registerFunction(0x24a108u, &object);
        r.registerFunction(0x20f0b0u, &particles);
        r.registerFunction(0x292a00u, &im3dTransform);
        r.registerFunction(0x2924a8u, &im3dPrimitive);
        r.registerFunction(0x292318u, &im3dIndexed);
        r.registerFunction(0x292aa8u, &im3dEnd);
        r.registerFunction(0x284380u, &unhandled<0x284380u>); // clear a rectangle of a raster
        r.registerFunction(0x289bf0u, &unhandled<0x289bf0u>); // clear a raster
        r.registerFunction(0x284f10u, &unhandled<0x284f10u>); // draw a raster onto another: as it is, scaled, fast
        r.registerFunction(0x286ac8u, &unhandled<0x286ac8u>);
        r.registerFunction(0x288128u, &unhandled<0x288128u>);
        r.registerFunction(0x2b2ff0u, &unhandled<0x2b2ff0u>); // the crossfade's copy of the screen
        Renderer::instance().setEnabled(true);
        Renderer::instance().setGsArithmetic(true); // colours truncated to bytes as the console does
        Renderer::instance().setPresentsAlone(true);
    }
    uint64_t draws3d() { return g_stats.im3d + g_stats.sectors + g_stats.atomics + g_stats.ptank; }
    void report()
    {
        const Stats &s = g_stats;
        auto n = [](uint64_t v) { return static_cast<unsigned long long>(v); };
        std::printf("native: %llu frames, %llu 2D, %llu immediate 3D, %llu level sectors, %llu objects (%llu skinned), %llu triangles, %llu textures decoded, %llu particle draws\n",
                    n(s.frames), n(s.im2d), n(s.im3d), n(s.sectors), n(s.atomics), n(s.skinned), n(s.triangles), n(s.decodes), n(s.ptank));
        for (auto [a, k] : g_unhandled)
            std::printf("  no native answer yet: 0x%x, %llu calls\n", a, n(k));
    }
}
