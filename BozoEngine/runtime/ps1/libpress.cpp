// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target's libpress (docs/ps1-target.md section 2): the movie decoder's calls answered at libpress's own
// driver, the few functions through which DecDCTin, DecDCTout, DecDCTReset and DecDCTPutEnv reach the MDEC (its reset,
// a command and its parameters in, the decoded picture out, the waits and the status). The rest of libpress (DecDCTvlc's
// Huffman decoding, the environments, the callbacks) stays the game's code. The decoding follows psx-spx "MDEC
// Decompression": run-length blocks dequantised and placed in zigzag order, an 8 x 8 inverse DCT, the colour
// macroblock's Cr, Cb and four Y blocks converted to RGB. A command's whole output is decoded at once into a queue
// that MDEC_out copies out; each transfer's end interrupt follows it at once.
#include "bozo/ps1/ps1.h"
#include "internal.h"
#include "bozo/state.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>

namespace
{
    struct Mdec
    {
        uint8_t quantY[64] = {}, quantC[64] = {}; // in zigzag order, as the set-quant-table command sends them
        std::deque<uint32_t> out;                 // decoded words waiting for MDEC_out
        uint64_t macroblocks = 0, commands = 0;
    };
    Mdec &mdec()
    {
        static Mdec m;
        return m;
    }

    // psx-spx "MDEC Decompression": the zigzag order (sequence index k -> position in the 8 x 8 block)
    const uint8_t kZagZig[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,
                                 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
                                 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
                                 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

    int32_t signed10(uint16_t n) { return (int32_t)(n & 0x3FFu) - ((n & 0x200u) ? 0x400 : 0); }

    // The halfwords of a decode command's parameters.
    struct Reader
    {
        const std::vector<uint16_t> &h;
        size_t at = 0;
        bool done() const { return at >= h.size(); }
        uint16_t next() { return at < h.size() ? h[at++] : 0xFE00u; }
    };

    // One block: its DC halfword (after any 0xFE00 padding), then (run, level) halfwords to the end code 0xFE00.
    // Dequantised as psx-spx gives it (the DC by the table's first entry, the ACs by the table and the block's scale,
    // rounded, divided by 8; a scale of 0 keeps the levels as they are, doubled, in raster order), limited to 11 bits.
    bool decodeBlock(Reader &r, const uint8_t *qt, double blk[64])
    {
        std::fill(blk, blk + 64, 0.0);
        uint16_t n = r.next();
        while (n == 0xFE00u && !r.done()) n = r.next();
        if (n == 0xFE00u) return false;
        const int32_t scale = (n >> 10) & 0x3F;
        int32_t k = 0;
        int32_t val = signed10(n) * qt[0];
        while (true)
        {
            if (scale == 0) val = signed10(n) * 2;
            val = std::clamp(val, -0x400, 0x3FF);
            blk[scale > 0 ? kZagZig[k] : k] = val;
            n = r.next();
            if (n == 0xFE00u) break;
            k += ((n >> 10) & 0x3F) + 1;
            if (k > 63) break;
            const int32_t v = signed10(n) * qt[k] * scale + 4;
            val = v / 8;
        }
        // the inverse DCT (orthonormal, as the MDEC's cosine table gives it), rows then columns
        static double cosT[8][8];
        static bool init = false;
        if (!init)
        {
            for (int u = 0; u < 8; ++u)
                for (int x = 0; x < 8; ++x)
                    cosT[u][x] = (u == 0 ? std::sqrt(0.125) : 0.5) * std::cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0);
            init = true;
        }
        double tmp[64];
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x)
            {
                double s = 0;
                for (int u = 0; u < 8; ++u) s += cosT[u][x] * blk[y * 8 + u];
                tmp[y * 8 + x] = s;
            }
        for (int x = 0; x < 8; ++x)
            for (int y = 0; y < 8; ++y)
            {
                double s = 0;
                for (int v = 0; v < 8; ++v) s += cosT[v][y] * tmp[v * 8 + x];
                blk[y * 8 + x] = s;
            }
        return true;
    }

    int32_t round8(double v) { return (int32_t)std::lround(v); }

    // A decode command: colour macroblocks (Cr, Cb, Y1..Y4: 16 x 16 pixels, row by row) in 24-bit (3 bytes a pixel) or
    // 15-bit (bit 15 from the command's bit 25), or monochrome blocks (8 x 8) in 8-bit or 4-bit. Unsigned output adds
    // 128 to each component (psx-spx "MDEC YUV to RGB").
    void decode(uint32_t command, const std::vector<uint16_t> &data)
    {
        Mdec &m = mdec();
        const uint32_t depth = (command >> 27) & 3u;
        const bool isSigned = (command >> 26) & 1u, stp = (command >> 25) & 1u;
        Reader r{data};
        std::vector<uint8_t> bytes;
        uint16_t pending = 0; // 15-bit: two pixels a word
        bool half = false;
        auto pushWord = [&](uint32_t w) { m.out.push_back(w); };
        auto pushByte = [&](uint8_t b) {
            bytes.push_back(b);
            if (bytes.size() == 4)
            {
                pushWord(bytes[0] | (bytes[1] << 8) | (bytes[2] << 16) | ((uint32_t)bytes[3] << 24));
                bytes.clear();
            }
        };
        auto component = [&](int32_t v) -> uint8_t {
            v = std::clamp(v, -128, 127);
            return (uint8_t)(isSigned ? v : v + 128);
        };
        while (!r.done())
        {
            if (depth >= 2)
            {
                double cr[64], cb[64], y[4][64];
                if (!decodeBlock(r, m.quantC, cr) || !decodeBlock(r, m.quantC, cb)) break;
                bool ok = true;
                for (int b = 0; b < 4 && ok; ++b) ok = decodeBlock(r, m.quantY, y[b]);
                if (!ok) break;
                ++m.macroblocks;
                for (int py = 0; py < 16; ++py)
                    for (int px = 0; px < 16; ++px)
                    {
                        const int c = (py / 2) * 8 + px / 2;
                        const double vr = cr[c], vb = cb[c];
                        const double lum = y[(py / 8) * 2 + px / 8][(py % 8) * 8 + px % 8];
                        const uint8_t R = component(round8(lum + 1.402 * vr));
                        const uint8_t G = component(round8(lum - 0.3437 * vb - 0.7143 * vr));
                        const uint8_t B = component(round8(lum + 1.772 * vb));
                        if (depth == 2)
                        {
                            pushByte(R);
                            pushByte(G);
                            pushByte(B);
                        }
                        else
                        {
                            const uint16_t p = (uint16_t)((R >> 3) | ((G >> 3) << 5) | ((B >> 3) << 10) | (stp ? 0x8000u : 0u));
                            if (half) pushWord(pending | ((uint32_t)p << 16));
                            else pending = p;
                            half = !half;
                        }
                    }
            }
            else
            {
                double yb[64];
                if (!decodeBlock(r, m.quantY, yb)) break;
                ++m.macroblocks;
                for (int i = 0; i < 64; ++i)
                {
                    const uint8_t v = component(round8(yb[i]));
                    if (depth == 1) pushByte(v);
                    else // 4-bit: two pixels a byte, the first in the low nibble
                    {
                        if (half) pushByte((uint8_t)(pending | (v & 0xF0u)));
                        else pending = v >> 4;
                        half = !half;
                    }
                }
            }
        }
        if (!bytes.empty())
        {
            while (bytes.size() < 4) bytes.push_back(0);
            pushWord(bytes[0] | (bytes[1] << 8) | (bytes[2] << 16) | ((uint32_t)bytes[3] << 24));
        }
    }

    // A command and its parameter words (psx-spx "MDEC I/O Ports"): 1 decode, 2 the quantisation tables (luminance,
    // then with bit 0 the colour one), 3 the cosine table (the MDEC's own IDCT here uses the exact cosines).
    void command(uint32_t address, uint32_t words)
    {
        Mdec &m = mdec();
        const uint32_t cmd = rd32(address);
        ++m.commands;
        switch (cmd >> 29)
        {
        case 1:
        {
            const uint32_t n = std::min<uint32_t>(cmd & 0xFFFFu, words);
            std::vector<uint16_t> data(n * 2u);
            for (uint32_t i = 0; i < n; ++i)
            {
                const uint32_t w = rd32(address + 4 + 4 * i);
                data[2 * i] = (uint16_t)w;
                data[2 * i + 1] = (uint16_t)(w >> 16);
            }
            decode(cmd, data);
            break;
        }
        case 2:
            for (int i = 0; i < 64; ++i) m.quantY[i] = rd8(address + 4 + i);
            if (cmd & 1u)
                for (int i = 0; i < 64; ++i) m.quantC[i] = rd8(address + 68 + i);
            break;
        case 3: break;
        default: rt_log("libpress: MDEC command %08x not answered", cmd);
        }
    }
}

namespace bozo::ps1::native
{
    // MDEC_reset(option): 0 the decoder to its start state and libpress's default tables sent (its own two commands,
    // whose addresses the port gives in LibpressData); 1 the decoder only. Pending output is dropped.
    void MdecReset(Ctx *c)
    {
        Mdec &m = mdec();
        m.out.clear();
        if (c->r[4] == 0)
        {
            const LibpressData data = rt_libpress();
            if (data.quantCommand) command(data.quantCommand, 32);
            if (data.scaleCommand) command(data.scaleCommand, 32);
        }
        c->r[2] = 0;
    }

    // MDEC_in(address, words): the command word at address and its parameters after it, decoded at once; then DMA0's
    // end interrupt.
    void MdecIn(Ctx *c)
    {
        command(c->r[4], c->r[5]);
        dma_complete(0);
        rt_deliver_irq(c);
        c->r[2] = 0;
    }

    // MDEC_out(address, words): the next words of decoded output (in blocks of 32, as the transfer moves them; zero when
    // there is less), then DMA1's end interrupt, delivered before the call returns when interrupts are on.
    void MdecOut(Ctx *c)
    {
        Mdec &m = mdec();
        const uint32_t address = c->r[4], words = c->r[5] & ~31u;
        for (uint32_t i = 0; i < words; ++i)
        {
            uint32_t w = 0;
            if (!m.out.empty())
            {
                w = m.out.front();
                m.out.pop_front();
            }
            wr32(address + 4 * i, w);
        }
        dma_complete(1);
        rt_deliver_irq(c);
        c->r[2] = 0;
    }

    // MDEC_in_sync / MDEC_out_sync: nothing is ever left to transfer
    void MdecSync(Ctx *c) { c->r[2] = 0; }

    // The MDEC's status (psx-spx "MDEC Status Register"): the output FIFO empty, nothing busy, no request
    void MdecStatus(Ctx *c) { c->r[2] = 0x80000000u; }
}

// tests: the decoder's output queue, and its counters
size_t mdec_pending_words() { return mdec().out.size(); }

// Save states: the MDEC's tables and the decoded words not yet taken
void mdec_serialize(bozo::state::Archive &a)
{
    Mdec &m = mdec();
    a.begin("mdec");
    bozo::state::fields(a, m.quantY, m.quantC, m.out, m.macroblocks, m.commands);
    a.end();
}
