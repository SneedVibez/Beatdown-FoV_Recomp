// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target's libgpu driver natives (runtime/ps1/libgpu.cpp) over the soft backend, on a guest RAM of their own:
// each case checks what psx-spx defines (image transfers, GP0(02h) fills, flat polygons and the drawing area, the
// ordering table's linked-list format, GP1(10h)'s answers), reading picture memory back through the natives.
#include "bozo/ps1/ps1.h"

#include <cstdio>
#include <cstring>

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

    using namespace bozo::ps1::native;

    Ctx g_c;

    Ctx *args(uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0, uint32_t a3 = 0)
    {
        std::memset(&g_c, 0, sizeof g_c);
        g_c.r[29] = 0x801FFF00u;
        g_c.budget = 1 << 30;
        g_c.r[4] = a0;
        g_c.r[5] = a1;
        g_c.r[6] = a2;
        g_c.r[7] = a3;
        return &g_c;
    }

    void setRect(uint32_t a, uint16_t x, uint16_t y, uint16_t w, uint16_t h)
    {
        wr16(a, x);
        wr16(a + 2, y);
        wr16(a + 4, w);
        wr16(a + 6, h);
    }

    // one pixel of picture memory, through StoreImage
    uint16_t pixel(uint16_t x, uint16_t y)
    {
        setRect(0x80100000u, x, y, 1, 1);
        wr32(0x80100010u, 0);
        GpuStoreImage(args(0x80100000u, 0x80100010u));
        return (uint16_t)rd32(0x80100010u);
    }

    void packet(const uint32_t *w, uint32_t n)
    {
        for (uint32_t i = 0; i < n; ++i) wr32(0x80110000u + 4 * i, w[i]);
        GpuPacket(args(0x80110000u, n));
    }

    uint32_t info(uint32_t n)
    {
        GpuInfo(args(n));
        return g_c.r[2];
    }

    uint32_t g_queued[2];
    void queuedFunction(Ctx *c)
    {
        g_queued[0] = c->r[4];
        g_queued[1] = c->r[5];
    }
}

int main()
{
    GpuReset(args(0));
    check(g_c.r[2] == 0, "reset(0) answers the original GPU's type, 0");

    // the drawing area all of picture memory, no offset
    const uint32_t env[] = {0xE3000000u, 0xE4000000u | 1023u | (511u << 10), 0xE5000000u};
    packet(env, 3);
    check(info(3) == 0, "GP1(10h) 3: the drawing area's top left");
    check(info(4) == (1023u | (511u << 10)), "GP1(10h) 4: the drawing area's bottom right");
    check(info(7) == 2, "GP1(10h) 7: the GPU's version");

    // LoadImage then StoreImage: the same 4 x 2 pixels back
    setRect(0x80000100u, 100, 50, 4, 2);
    const uint32_t img[4] = {0x00010002u, 0x00030004u, 0x7FFF8000u, 0x12345678u};
    for (int i = 0; i < 4; ++i) wr32(0x80000200u + 4 * i, img[i]);
    GpuLoadImage(args(0x80000100u, 0x80000200u));
    GpuStoreImage(args(0x80000100u, 0x80000300u));
    bool same = true;
    for (int i = 0; i < 4; ++i) same = same && rd32(0x80000300u + 4 * i) == img[i];
    check(same, "LoadImage then StoreImage gives the image back");
    check(pixel(101, 50) == 0x0001 && pixel(100, 51) == 0x8000, "the image's pixels at their places (two a word, low first)");

    // ClearImage, 64-aligned: GP0(02h), rgb 24-bit to 15-bit (red 0xFF -> 0x1F)
    setRect(0x80000400u, 64, 0, 64, 4);
    GpuClear(args(0x80000400u, 0x000000FFu));
    check(pixel(64, 0) == 0x001F && pixel(127, 3) == 0x001F, "aligned clear fills its rectangle");
    check(pixel(128, 0) == 0 && pixel(64, 4) == 0, "aligned clear stops at its edges");

    // ClearImage, unaligned: a flat rectangle at the exact place, the drawing area and offset put back
    const uint32_t area[] = {0xE3000000u | 200u | (100u << 10), 0xE4000000u | 300u | (200u << 10), 0xE5000000u | 3u | ((0x7FFu - 1u) << 11)};
    packet(area, 3);
    setRect(0x80000400u, 10, 10, 5, 3);
    GpuClear(args(0x80000400u, 0x00FF0000u));
    check(pixel(10, 10) == 0x7C00 && pixel(14, 12) == 0x7C00, "unaligned clear fills its rectangle (blue 0xFF -> 0x7C00)");
    check(pixel(9, 10) == 0 && pixel(15, 12) == 0 && pixel(10, 13) == 0, "unaligned clear stops at its exact edges");
    check(info(3) == (200u | (100u << 10)) && info(4) == (300u | (200u << 10)), "unaligned clear puts the drawing area back");
    check(info(5) == (3u | ((0x7FFu - 1u) << 11)), "unaligned clear puts the offset back (3, -2)");
    packet(env, 3);

    // ClearOTagR: entry i links to entry i - 1 (24-bit addresses), entry 0 ends the list
    const uint32_t ot = 0x80001000u;
    GpuClearList(args(ot, 4));
    check(rd32(ot) == 0xFFFFFFu, "cleared table: the first entry ends the list");
    check(rd32(ot + 12) == ((ot + 8) & 0xFFFFFF) && rd32(ot + 4) == (ot & 0xFFFFFF), "cleared table: each entry links to the one below");

    // a flat triangle linked into entry 2, the table drawn from its last entry
    const uint32_t prim = 0x80002000u;
    wr32(prim, (4u << 24) | (rd32(ot + 8) & 0xFFFFFF));
    wr32(prim + 4, 0x2000FF00u); // flat triangle, green
    wr32(prim + 8, (300u << 16) | 300u);
    wr32(prim + 12, (300u << 16) | 316u);
    wr32(prim + 16, (316u << 16) | 300u);
    wr32(ot + 8, prim & 0xFFFFFF);
    GpuDrawList(args(ot + 12));
    check(pixel(302, 302) == 0x03E0, "the triangle covers a point inside it");
    check(pixel(315, 315) == 0, "the triangle leaves a point beyond its long edge");
    check(pixel(316, 300) == 0 && pixel(300, 316) == 0, "the triangle leaves its right and bottom corners (top-left rule)");

    // GP1 read-back, sync, queue
    GpuControl(args(0x08000001u));
    GpuControlRead(args(0x08));
    check(g_c.r[2] == 0x01, "control read-back gives the last GP1(08h)'s low byte");
    GpuSync(args(0));
    check(g_c.r[2] == 0, "sync: nothing queued");
    bozo::ps1::bind(0x80003000u, queuedFunction, "queued");
    Ctx *c = args(0x80003000u, 0x1234u, 8u, 0x5678u);
    c->r[16] = 0xABCDu;
    GpuQueue(c);
    check(g_queued[0] == 0x1234u && g_queued[1] == 0x5678u, "queue runs func(param, arg) at once");
    check(c->r[16] == 0xABCDu && c->r[2] == 0, "queue keeps its caller's registers and answers 0");

    if (g_failures == 0)
        std::printf("ps1 libgpu: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
