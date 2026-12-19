// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target's libgpu (docs/ps1-target.md section 2): libgpu's public functions (ResetGraph, LoadImage,
// PutDrawEnv, DrawOTag...) stay the game's own code, with their bookkeeping (the DRAWENV / DISPENV records, the
// primitives they build). Everything they ask of the hardware goes through one layer inside the library, a table of
// driver functions (the command queue, GP1 writes, the ordering-table and image transfers, reset, sync). That layer is
// answered here: primitives go to the backend (soft_gpu.cpp) as they are asked for, images are copied at once, nothing
// is queued, and no GPU or DMA register is touched. A port binds each driver function's address (bozo/ps1/ps1.h).
//
// Primitive and command formats: psx-spx "GPU Render Polygon/Line/Rectangle Commands", "GPU Memory Transfer
// Commands", "GPU Display Control Commands (GP1)", "DMA Channels" (the linked-list format of an ordering table).
#include "bozo/ps1/ps1.h"
#include "internal.h"
#include "bozo/state.h"

#include <algorithm>
#include <cstring>

namespace
{
    uint8_t g_control[256]; // the last GP1 command of each number's low byte (the driver's read-back)

    // a rectangle argument (RECT: x, y, w, h as 16-bit values)
    void rect(uint32_t a, uint32_t &x, uint32_t &y, uint32_t &w, uint32_t &h)
    {
        x = rd16(a) & 0xFFFF;
        y = rd16(a + 2) & 0xFFFF;
        w = rd16(a + 4) & 0xFFFF;
        h = rd16(a + 6) & 0xFFFF;
    }
}

namespace bozo::ps1::native
{
    // clear(rect, rgb): ClearImage's worker. The rectangle, its size clamped to picture memory (a negative size is 0),
    // filled with rgb (bit 31: dithered). A rectangle whose x and width are multiples of 64 is filled as GP0(02) does;
    // another is drawn as a flat rectangle with the drawing area opened to all of picture memory, the offset 0 and the
    // mask bits off, then the drawing area and offset put back (as the library's worker does).
    void GpuClear(Ctx *c)
    {
        uint32_t x, y, w, h;
        rect(c->r[4], x, y, w, h);
        const uint32_t rgb = c->r[5];
        const int32_t sw = (int16_t)w, sh = (int16_t)h;
        w = sw < 0 ? 0u : (uint32_t)std::min<int32_t>(sw, 1023);
        h = sh < 0 ? 0u : (uint32_t)std::min<int32_t>(sh, 511);
        const uint32_t texpage = 0xE1000000u | (gpu_texpage() & 0x7FF) | ((rgb >> 31) << 10);
        if ((x & 0x3F) == 0 && (w & 0x3F) == 0)
        {
            for (uint32_t word : {0xE6000000u, texpage, 0x02000000u | (rgb & 0xFFFFFF), (y << 16) | x, (h << 16) | w})
                gp0_write(word);
        }
        else
        {
            gpu_gp1(0x10000003u);
            const uint32_t areaTL = gpu_read() & 0xFFFFF;
            gpu_gp1(0x10000004u);
            const uint32_t areaBR = gpu_read() & 0xFFFFF;
            gpu_gp1(0x10000005u);
            const uint32_t offset = gpu_read() & 0x3FFFFF;
            for (uint32_t word : {0xE3000000u, 0xE4FFFFFFu, 0xE5000000u, 0xE6000000u, texpage,
                                  0x60000000u | (rgb & 0xFFFFFF), (y << 16) | x, (h << 16) | w,
                                  0xE3000000u | areaTL, 0xE4000000u | areaBR, 0xE5000000u | offset})
                gp0_write(word);
        }
        c->r[2] = 0;
    }

    // queue(func, param, size, arg): runs func(param, arg) now (nothing waits: every transfer completes at once).
    void GpuQueue(Ctx *c)
    {
        const uint32_t func = c->r[4], param = c->r[5], arg = c->r[7];
        uint32_t regs[32];
        std::memcpy(regs, c->r, sizeof regs);
        const uint32_t hi = c->hi, lo = c->lo;
        c->r[4] = param;
        c->r[5] = arg;
        rt_call(c, func);
        std::memcpy(c->r, regs, sizeof regs); // the queue keeps its caller's registers
        c->hi = hi;
        c->lo = lo;
        c->r[2] = 0;
    }

    // control(word): a display control command (GP1)
    void GpuControl(Ctx *c)
    {
        const uint32_t w = c->r[4];
        g_control[w >> 24] = (uint8_t)w;
        gpu_gp1(w);
    }

    // controlRead(n): the low byte of the last GP1 command n
    void GpuControlRead(Ctx *c) { c->r[2] = g_control[c->r[4] & 0xFF]; }

    // packet(words, n): n words of primitives (DrawPrim)
    void GpuPacket(Ctx *c)
    {
        const uint32_t a = c->r[4], n = c->r[5];
        for (uint32_t i = 0; i < n; ++i) gp0_write(rd32(a + 4 * i));
        c->r[2] = 0;
    }

    // drawList(list): an ordering table or packet list: each node a header (word count << 24 | next) and its words,
    // until the end marker (bit 23 of next set). With the 2D's slots set (scene_ui_slots, widescreen), an ordering
    // table (64 empty entries or more) is walked twice: first to count its entries, then marking the primitives
    // linked from its last `slots` entries (the nearest, ClearOTagR's order) as the 2D.
    void GpuDrawList(Ctx *c)
    {
        gpu_note_draw_list();
        const uint32_t head = c->r[4] & 0x1FFFFC;
        uint32_t uiFrom = 0; // the 1-based empty entry after which the 2D starts (0: none)
        if (const int slots = scene_ui_slots(); slots > 0)
        {
            uint32_t empties = 0, a = head;
            for (uint32_t guard = 0; guard < 1000000; ++guard)
            {
                const uint32_t h = rd32(a);
                if ((h >> 24) == 0) ++empties;
                if (h & 0x800000) break;
                a = h & 0x1FFFFC;
            }
            if (empties >= 64) uiFrom = empties - static_cast<uint32_t>(slots) + 1;
        }
        uint32_t a = head, seen = 0;
        for (uint32_t guard = 0; guard < 1000000; ++guard)
        {
            const uint32_t h = rd32(a);
            const uint32_t n = h >> 24;
            if (n == 0 && uiFrom && ++seen == uiFrom) scene_set_ui(true);
            for (uint32_t i = 0; i < n; ++i) gp0_write(rd32(a + 4 + 4 * i));
            if (h & 0x800000) break;
            a = h & 0x1FFFFC;
        }
        scene_set_ui(false);
        c->r[2] = 0;
    }

    // loadImage(rect, p): RAM to picture memory
    void GpuLoadImage(Ctx *c)
    {
        uint32_t x, y, w, h;
        rect(c->r[4], x, y, w, h);
        gp0_write(0xA0000000u);
        gp0_write((y << 16) | x);
        gp0_write((h << 16) | w);
        const uint32_t w2 = (w - 1) % 1024 + 1, h2 = (h - 1) % 512 + 1;
        const uint32_t words = (w2 * h2 + 1) / 2;
        for (uint32_t i = 0; i < words; ++i) gp0_write(rd32(c->r[5] + 4 * i)); // the image's words follow its packet
        c->r[2] = 0;
    }

    // storeImage(rect, p): picture memory to RAM
    void GpuStoreImage(Ctx *c)
    {
        uint32_t x, y, w, h;
        rect(c->r[4], x, y, w, h);
        gp0_write(0xC0000000u);
        gp0_write((y << 16) | x);
        gp0_write((h << 16) | w);
        const uint32_t w2 = (w - 1) % 1024 + 1, h2 = (h - 1) % 512 + 1;
        const uint32_t words = (w2 * h2 + 1) / 2;
        for (uint32_t i = 0; i < words; ++i) wr32(c->r[5] + 4 * i, gpu_read());
        c->r[2] = 0;
    }

    // clearList(ot, n): an empty ordering table, each entry linking to the one below, the first the end marker
    void GpuClearList(Ctx *c)
    {
        const uint32_t ot = c->r[4] & 0x1FFFFC, n = c->r[5];
        for (uint32_t i = 0; i < n; ++i)
            wr32(ot + 4 * i, i ? ((ot + 4 * (i - 1)) & 0xFFFFFF) : 0xFFFFFFu);
        c->r[2] = 0;
    }

    // info(n): GP1(10h) n's answer (drawing area, offset, texture window, version)
    void GpuInfo(Ctx *c)
    {
        gpu_gp1(0x10000000u | (c->r[4] & 0xFFFFFF));
        c->r[2] = gpu_read() & 0xFFFFFF;
    }

    // reset(mode): mode & 7 = 0 or 5 resets the GPU (and the control read-back), 1 or 3 only its command buffer;
    // mode & 7 = 0 answers the GPU's type: 0 (the original GPU, as the proof of concept's model answered)
    void GpuReset(Ctx *c)
    {
        const uint32_t m = c->r[4] & 7;
        if (m == 0 || m == 5)
        {
            for (uint8_t &b : g_control) b = 0;
            gpu_gp1(0x00000000u);
        }
        else if (m == 1 || m == 3)
            gpu_gp1(0x01000000u);
        c->r[2] = 0;
    }

    // sync(mode): mode 0 waits for the queue (always empty), else counts what is queued (none)
    void GpuSync(Ctx *c) { c->r[2] = 0; }

    // runQueue(): starts the next queued command (there is none)
    void GpuRunQueue(Ctx *c) { c->r[2] = 0; }

    // status(): the GPU's status word: ready for commands, transfers and reads
    void GpuStatus(Ctx *c) { c->r[2] = 0x1C802000u; }
}

// Save states: the GP1 read-back
void libgpu_serialize(bozo::state::Archive &a)
{
    a.begin("libgpu");
    bozo::state::fields(a, g_control);
    a.end();
}
