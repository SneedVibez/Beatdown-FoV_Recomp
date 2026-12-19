// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target's libspu natives (runtime/ps1/libspu.cpp) on the native mixer, on a guest RAM of their own: transfers
// into sound memory and back, a voice set up by an SpuVoiceAttr and keyed on and off as libspu's key status reports
// it, what the VBlank's samples hold, and libspu's note-to-pitch conversion.
#include "bozo/ps1/ps1.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

// The runtime's own hooks (runtime/ps1/internal.h)
void spu_start(const bozo::ps1::LibspuData &data);
void spu_vblank();
const int16_t *spu_last_frames(size_t &count);
uint16_t spu_note_pitch(uint32_t centerNote, uint32_t centerFine, uint32_t note, uint32_t fine);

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

    uint32_t keyStatus(int voice)
    {
        SpuGetKeyStatus(args(1u << voice));
        return g_c.r[2];
    }

    // the last VBlank's last sample on a side
    int lastSample(int side)
    {
        size_t count = 0;
        const int16_t *frames = spu_last_frames(count);
        return frames[(count - 1) * 2 + side];
    }

    constexpr uint32_t kRam = 0x80100000u, kBack = 0x80110000u, kAttr = 0x80120000u, kStatus = 0x80130000u;
    constexpr uint32_t kNotes = 0x80140000u; // libspu's sample notes (the game's 0x80069B74)
}

int main()
{
    bozo::ps1::LibspuData data;
    data.sampleNotes = kNotes;
    spu_start(data);
    SpuInitHardware(args(0));
    check(g_c.r[2] == 0, "_spu_init answers 0");

    // A 2-block sample: every nibble 7 at shift 0, filter 0 (each sample 0x7000), looping (start, then end + repeat).
    for (uint32_t i = 0; i < 32; ++i) wr8(kRam + i, 0x77);
    wr8(kRam + 0, 0x00);
    wr8(kRam + 1, 0x04);
    wr8(kRam + 16, 0x00);
    wr8(kRam + 17, 0x03);
    SpuTransfer(args(2, 0x2000));
    SpuTransfer(args(1));
    SpuTransfer(args(3, kRam, 32));
    check(g_c.r[2] == 0, "the transfer answers 0");
    for (uint32_t i = 0; i < 64; ++i) wr8(kBack + i, 0xEE);
    SpuTransfer(args(2, 0x2000));
    SpuTransfer(args(0));
    SpuTransfer(args(3, kBack, 32));
    bool same = true;
    for (uint32_t i = 0; i < 32; ++i) same = same && rd8(kBack + i) == rd8(kRam + i);
    check(same, "a transfer written to sound memory reads back");
    check(rd8(kBack + 40) == 0, "a transfer moves whole 64-byte blocks (sound memory past the sample is zero)");
    SpuTransferEnd(args());

    SpuSetRegisterAddress(args(static_cast<uint32_t>(-1), 0x1001));
    check(g_c.r[2] == 0x201, "_spu_FsetRXXa(-1): an address rounded up to 8 bytes, in 8-byte units");
    SpuSetRegisterAddress(args(static_cast<uint32_t>(-2), 0x1008));
    check(g_c.r[2] == 0x1008, "_spu_FsetRXXa(-2): an aligned address as it is");

    // Voice 5 from an SpuVoiceAttr with every field (mask 0): volumes 0x3FFF fixed, the note at the sample's note
    // (pitch 0x1000), the sample at 0x2000, the fastest attack, sustain at the top, the fastest release.
    for (uint32_t i = 0; i < 64; ++i) wr8(kAttr + i, 0);
    wr32(kAttr + 0, 1u << 5);
    wr16(kAttr + 8, 0x3FFF);
    wr16(kAttr + 10, 0x3FFF);
    wr16(kAttr + 20, 0x1000);
    wr16(kAttr + 22, 0x3C00);
    wr16(kAttr + 24, 0x3C00);
    wr32(kAttr + 28, 0x2000);
    wr32(kAttr + 32, 0x2000);
    wr32(kAttr + 36, 1);
    wr32(kAttr + 40, 1);
    wr32(kAttr + 44, 3);
    wr16(kAttr + 56, 15);
    SpuSetVoiceAttrRange(args(kAttr, 0, 23, 0));
    check(g_c.r[2] == 0, "_SpuSetVoiceAttr answers 0");
    SpuSetVoiceAttrRange(args(kAttr, 24, 30, 0));
    check(g_c.r[2] == static_cast<uint32_t>(-3), "_SpuSetVoiceAttr refuses voices past 23");
    SpuSetMasterVolume(args(0x3FFF, 0x3FFF));

    check(keyStatus(5) == 0, "a voice never keyed on is off");
    SpuSetKey(args(1, 1u << 5));
    check(keyStatus(5) == 3, "keyed on, before any sample: on, its envelope still at zero");
    spu_vblank();
    check(keyStatus(5) == 1, "keyed on and played: on and sounding");
    check(lastSample(0) > 20000 && lastSample(1) > 20000, "the looping sample plays at full volume on both sides");
    SpuSetVoiceVolume(args(5, 0, 0x3FFF));
    spu_vblank();
    check(lastSample(0) == 0 && lastSample(1) > 20000, "a voice's volume set to 0 on the left silences that side only");
    SpuSetKey(args(0, 1u << 5));
    check(keyStatus(5) == 2, "keyed off: off, its envelope still sounding");
    spu_vblank();
    check(keyStatus(5) == 0, "after its release: off and silent");
    check(lastSample(1) == 0, "the released voice is silent");
    SpuGetAllKeysStatus(args(kStatus));
    check(rd8(kStatus + 5) == 0 && rd8(kStatus + 23) == 0, "the status of every voice, one byte each");

    // libspu's equal temperament: octaves are powers of two of 0x1000, a semitone four steps of 4155/4096.
    check(spu_note_pitch(60, 0, 60, 0) == 0x1000, "the sample's own note plays at 0x1000");
    check(spu_note_pitch(60, 0, 72, 0) == 0x2000, "an octave up doubles the pitch");
    check(spu_note_pitch(60, 0, 48, 0) == 0x0800, "an octave down halves it");
    check(spu_note_pitch(60, 0, 61, 0) == 4335, "a semitone up: four quarter-semitone steps of 4155/4096");
    check(spu_note_pitch(60, 0, 96, 0) == 0x3FFF, "the pitch stops at 0x3FFF");

    if (g_failures)
    {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("libspu natives: all checks passed\n");
    return 0;
}
