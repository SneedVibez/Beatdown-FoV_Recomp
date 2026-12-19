// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target's movie natives on a guest RAM of their own: libpress's driver (runtime/ps1/libpress.cpp) decoding
// macroblocks whose pixels are known (a flat block, a block with one horizontal frequency, 24-bit and 15-bit output),
// and libcd's XA-ADPCM decoding (runtime/ps1/libcd.cpp) of a sector of known samples, as the CD input takes them,
// with CdMix's attenuations and CdInit putting them back.
#include "bozo/ps1/ps1.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

// The runtime's own hooks (runtime/ps1/internal.h)
size_t mdec_pending_words();
size_t libcd_audio(int16_t *out, size_t frames);
void libcd_xa_sector(const uint8_t *raw);
size_t libcd_xa_pending();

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

    Ctx *args(uint32_t a0 = 0, uint32_t a1 = 0)
    {
        std::memset(&g_c, 0, sizeof g_c);
        g_c.r[29] = 0x801FFF00u;
        g_c.budget = 1 << 30;
        g_c.r[4] = a0;
        g_c.r[5] = a1;
        return &g_c;
    }

    const uint32_t kIn = 0x80100000u, kOut = 0x80110000u;

    // a command word, then halfwords (two a word, the first in the low half)
    void put(uint32_t command, const uint16_t *h, size_t n)
    {
        wr32(kIn, command);
        for (size_t i = 0; i < n; i += 2)
            wr32(kIn + 4 + 2 * (uint32_t)i, h[i] | ((i + 1 < n ? h[i + 1] : 0xFE00u) << 16));
    }

    uint8_t outByte(uint32_t i) { return (uint8_t)(rd32(kOut + (i & ~3u)) >> ((i & 3u) * 8)); }
}

int main()
{
    // the quantisation tables: the first entry 2, the rest 16 (the colour table the same)
    wr32(kIn, 0x40000001u);
    for (uint32_t i = 0; i < 128; ++i) wr8(kIn + 4 + i, (i % 64) == 0 ? 2 : 16);
    MdecReset(args(1));
    MdecIn(args(kIn, 32));

    // A colour macroblock: Cr and Cb 0, the four Y blocks with a DC level of 200 (scale 1). DC 200 x 2 = 400; the
    // inverse DCT's DC gain is 1/8: Y = 50 everywhere, so R = G = B = 50 + 128 = 178 (unsigned).
    const uint16_t flat[] = {0x0400, 0xFE00, 0x0400, 0xFE00, 0x04C8, 0xFE00, 0x04C8, 0xFE00, 0x04C8, 0xFE00, 0x04C8, 0xFE00};
    put(0x30000000u | 6u, flat, 12); // decode, 24-bit
    MdecIn(args(kIn, 6));
    check(mdec_pending_words() == 192, "a 24-bit macroblock: 16 x 16 x 3 bytes = 192 words");
    MdecOut(args(kOut, 192));
    bool allFlat = true;
    for (uint32_t i = 0; i < 768; ++i) allFlat = allFlat && outByte(i) == 178;
    check(allFlat, "a flat macroblock: every component 178");
    check(mdec_pending_words() == 0, "all of it out");

    // The same in 15-bit with bit 15 set: 178 >> 3 = 22 in each field
    put(0x3A000000u | 6u, flat, 12);
    MdecIn(args(kIn, 6));
    MdecOut(args(kOut, 128));
    check(rd32(kOut) == 0xDAD6DAD6u && rd32(kOut + 4 * 127) == 0xDAD6DAD6u, "15-bit: 0x5AD6 with bit 15");

    // Y1 with one more coefficient, the first after DC in zigzag order: horizontal frequency 1. Level 64 x 16 x 1,
    // + 4, / 8 = 128. Across Y1's first row the pixels fall from left to right; Y2 (DC only) stays at 178.
    const uint16_t ramp[] = {0x0400, 0xFE00, 0x0400, 0xFE00, 0x04C8, 0x0040, 0xFE00,
                             0x04C8, 0xFE00, 0x04C8, 0xFE00, 0x04C8, 0xFE00};
    put(0x30000000u | 7u, ramp, 13);
    MdecIn(args(kIn, 7));
    MdecOut(args(kOut, 192));
    const int left = outByte(0), right = outByte(7 * 3), next = outByte(8 * 3);
    check(left > 195 && left < 205, "Y1's first pixel: 50 + 22 = 72 (200 unsigned)");
    check(right > 150 && right < 160, "Y1's eighth pixel: 50 - 22 = 28 (156 unsigned)");
    check(next == 178, "Y2's first pixel: the flat 178");
    check(outByte(16 * 3 * 7) == outByte(0) && outByte(16 * 3 * 7 + 7 * 3) == right,
          "the same in Y1's last row (no vertical frequency)");
    check(outByte(16 * 3 * 8) == 178, "Y3 (rows 8 to 15) flat");

    // XA-ADPCM: a stereo 37.8 kHz 4-bit sector whose units all have shift 12 - 0 and filter 0, and every nibble 1: each
    // sample 1 << 12 = 4096; 18 groups x 4 pairs of units x 28 = 2016 stereo pairs a sector
    uint8_t raw[2352] = {};
    raw[16] = 1;
    raw[17] = 1;
    raw[18] = 0x64; // audio, real time, form 2
    raw[19] = 0x01; // stereo, 37.8 kHz, 4-bit
    for (int g = 0; g < 18; ++g)
        for (int i = 16; i < 128; ++i) raw[24 + g * 128 + i] = 0x11;
    libcd_xa_sector(raw);
    check(libcd_xa_pending() == 2016, "a sector: 2016 stereo pairs");
    int16_t out[735 * 2];
    check(libcd_audio(out, 735) == 0, "not started before 3000 pairs are there");
    libcd_xa_sector(raw);
    check(libcd_audio(out, 735) == 735, "then 735 samples a VBlank");
    bool all4096 = true;
    for (int i = 0; i < 735 * 2; ++i) all4096 = all4096 && out[i] == 4096;
    check(all4096, "every sample 4096 on both sides");
    const size_t used = 4032 - libcd_xa_pending();
    check(used >= 629 && used <= 631, "735 samples at 44.1 kHz use 630 at 37.8 kHz");

    // CdMix with every attenuation 0 (a movie player fading out before LoadExec) silences the CD's sound; the next
    // program's CdInit puts it back to as it is
    wr32(kIn, 0);
    CdMix(args(kIn));
    libcd_audio(out, 735);
    check(out[0] == 0 && out[735 * 2 - 1] == 0, "CdMix 0: silent");
    CdInit(args());
    libcd_audio(out, 735);
    check(out[0] == 4096 && out[735 * 2 - 1] == 4096, "CdInit: the attenuations back to as it is");

    if (g_failures)
    {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ps1 movie natives: all passed\n");
    return 0;
}
