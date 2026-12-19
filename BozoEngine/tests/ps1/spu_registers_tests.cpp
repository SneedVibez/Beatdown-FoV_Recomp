// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 SPU's registers (runtime/ps1/libspu.cpp, psx-spx "SPU Control and Status Registers"), as a libspu with no
// native bound reaches them: only register reads and writes, on a guest RAM of their own. The checks:
//   - a sample written through the transfer FIFO, read back through DMA channel 4, and a DMA write read back;
//   - a voice set up and keyed on by its registers: its envelope, the ended voices, the samples;
//   - the reverb from its 32 registers, its work area (mBASE), EON, vLOUT / vROUT and SPUCNT's bit 7: the same samples
//     as the mixer's own Room mode (the PS2's libsd preset, which psx-spx lists for the PS1 too), and a tail after the
//     voice's release that the dry output does not have;
//   - the interrupt: the IRQ address reached by a voice, by a transfer and by the capture buffers' position, SPUSTAT's
//     bit 6 and I_STAT's bit 9, the acknowledgement by SPUCNT's bit 6;
//   - SPUSTAT's mode bits.
#include "bozo/audio/mixer.h"
#include "bozo/ps1/ps1.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

// The runtime's own hooks (runtime/ps1/internal.h)
void spu_start(const bozo::ps1::LibspuData &data);
void spu_vblank();
const int16_t *spu_last_frames(size_t &count);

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

    constexpr uint32_t kSpu = 0x1F801C00u;
    void reg(uint32_t offset, uint32_t value) { wr16(kSpu + offset, value); }
    uint32_t reg(uint32_t offset) { return rd16(kSpu + offset) & 0xFFFFu; }
    uint32_t istat() { return rd32(0x1F801070u); }

    // libsd's Room preset (bozo/audio/mixer.cpp's table; psx-spx "SPU Reverb Examples"): dAPF1 .. vRIN, and its work
    // area's size in 8-byte units
    constexpr uint16_t kRoom[32] = {0x007D, 0x005B, 0x6D80, 0x54B8, 0xBED0, 0x0000, 0x0000, 0xBA80, 0x5800, 0x5300, 0x04D6,
                                    0x0333, 0x03F0, 0x0227, 0x0374, 0x01EF, 0x0336, 0x01B7, 0x0335, 0x01B6, 0x0334, 0x01B5,
                                    0x0334, 0x01B5, 0x0334, 0x01B5, 0x01B4, 0x0136, 0x00B8, 0x005C, 0x8000, 0x8000};
    constexpr uint32_t kRoomArea = 0x4D8;

    // A 2-block sample: every nibble 7 at shift 0, filter 0 (each sample 0x7000), looping (start, then end + repeat).
    std::vector<uint8_t> sample()
    {
        std::vector<uint8_t> s(32, 0x77);
        s[0] = 0x00;
        s[1] = 0x04;
        s[16] = 0x00;
        s[17] = 0x03;
        return s;
    }

    // Voice v at the sample (sound memory `at`), full volume, pitch 0x1000, the fastest attack, sustain at the top,
    // the fastest release; by registers
    void voice(int v, uint32_t at)
    {
        const uint32_t base = 0x10u * (uint32_t)v;
        reg(base + 0x0, 0x3FFF);
        reg(base + 0x2, 0x3FFF);
        reg(base + 0x4, 0x1000);
        reg(base + 0x6, at / 8u);
        reg(base + 0x8, 0x000F);
        reg(base + 0xA, 0x0000);
    }

    size_t g_count = 0;
    const int16_t *vblank()
    {
        spu_vblank();
        return spu_last_frames(g_count);
    }
}

int main()
{
    spu_start(bozo::ps1::LibspuData{});
    reg(0x1AA, 0xC000); // SPUCNT: on, unmuted
    reg(0x180, 0x3FFF); // the main volume
    reg(0x182, 0x3FFF);

    // ---- transfers ----
    const std::vector<uint8_t> s = sample();
    reg(0x1A6, 0x2000 / 8); // the transfer address
    for (size_t i = 0; i < s.size(); i += 2) reg(0x1A8, s[i] | (s[i + 1] << 8));
    check(reg(0x1A6) == 0x2000 / 8, "the transfer address register reads back as written");
    // DMA 4 from the SPU: 8 words from 0x2000 into RAM
    reg(0x1A6, 0x2000 / 8);
    wr32(0x1F8010C0u, 0x80010000u);
    wr32(0x1F8010C4u, 0x00010008u);
    wr32(0x1F8010C8u, 0x01000200u);
    bool same = true;
    for (size_t i = 0; i < s.size(); ++i) same = same && rd8(0x80010000u + (uint32_t)i) == s[i];
    check(same, "the FIFO's sample read back through DMA 4");
    check(!(rd32(0x1F8010C8u) & 0x01000000u), "DMA 4 done at once");
    // DMA 4 to the SPU, at 0x3000, then back
    for (size_t i = 0; i < s.size(); ++i) wr8(0x80011000u + (uint32_t)i, s[i] ^ 0x11u);
    reg(0x1A6, 0x3000 / 8);
    wr32(0x1F8010C0u, 0x80011000u);
    wr32(0x1F8010C4u, 0x00020004u); // two blocks of 4 words
    wr32(0x1F8010C8u, 0x01000201u);
    reg(0x1A6, 0x3000 / 8);
    wr32(0x1F8010C0u, 0x80012000u);
    wr32(0x1F8010C4u, 0x00010008u);
    wr32(0x1F8010C8u, 0x01000200u);
    same = true;
    for (size_t i = 0; i < s.size(); ++i) same = same && rd8(0x80012000u + (uint32_t)i) == (s[i] ^ 0x11u);
    check(same, "a DMA 4 write read back");

    // ---- a voice ----
    voice(0, 0x2000);
    reg(0x188, 0x0001); // key on voice 0
    const int16_t *f = vblank();
    check(reg(0x00C) > 0x7000, "the voice's envelope (ENVX) after its attack");
    check((reg(0x19C) & 1u) == 1u, "ENDX: the voice passed its end block (it loops)");
    check(f[(g_count - 1) * 2] > 20000 && f[(g_count - 1) * 2 + 1] > 20000, "the voice plays at full volume");
    reg(0x18C, 0x0001); // key off
    vblank();
    vblank();
    check(reg(0x00C) == 0, "released: its envelope back to 0");

    // ---- the reverb against the mixer's Room mode ----
    spu_start(bozo::ps1::LibspuData{});
    reg(0x1AA, 0xC080); // reverb on
    reg(0x180, 0x3FFF);
    reg(0x182, 0x3FFF);
    reg(0x184, 0x4000); // vLOUT / vROUT
    reg(0x186, 0x4000);
    reg(0x1A6, 0x2000 / 8);
    for (size_t i = 0; i < s.size(); i += 2) reg(0x1A8, s[i] | (s[i + 1] << 8));
    for (int i = 0; i < 32; ++i) reg(0x1C0 + 2u * (uint32_t)i, kRoom[i]);
    reg(0x1A2, (0x80000u - kRoomArea * 8u) / 8u); // mBASE: the area up to the end of sound memory
    reg(0x198, 0x0001);                           // EON: voice 0
    voice(0, 0x2000);

    bozo::audio::Mixer room;
    room.setCaptureAreas(0x000u, 0x800u);
    room.setEffect(1, 1, 0, 0, 0x7FFFF);
    room.write(0x2000, s.data(), (uint32_t)s.size());
    for (int side = 0; side < 2; ++side)
    {
        room.setMasterVolume(1, side, 0x3FFF);
        room.setDryMask(1, side, 0xFFFFFFu);
        room.setWetMask(1, side, 1u);
        room.setEffectLevel(1, side, 0x4000);
        room.setVolume(1, 0, side, 0x3FFF);
    }
    room.setPitch(1, 0, 0x1000);
    room.setStart(1, 0, 0x2000);
    room.setAdsr(1, 0, 0, 0x000F);
    room.setAdsr(1, 0, 1, 0x0000);
    room.setEffectEnable(1, true);

    reg(0x188, 0x0001);
    room.keyOn(1, 1u);
    std::vector<int16_t> expect(2 * 735);
    bool equal = true;
    long tail = 0;
    for (int n = 0; n < 20; ++n)
    {
        if (n == 5)
        {
            reg(0x18C, 0x0001);
            room.keyOff(1, 1u);
        }
        f = vblank();
        room.render(expect.data(), 735);
        equal = equal && std::memcmp(f, expect.data(), expect.size() * sizeof(int16_t)) == 0;
        if (n >= 8)
            for (size_t i = 0; i < g_count * 2; ++i) tail += std::labs(f[i]);
    }
    check(equal, "the reverb by its registers gives the Room mode's samples, VBlank after VBlank");
    check(tail > 0, "after the voice's release, the reverb's tail is heard");
    reg(0x1AA, 0xC000); // reverb off: the tail stops at once
    f = vblank();
    long dry = 0;
    for (size_t i = 0; i < g_count * 2; ++i) dry += std::labs(f[i]);
    check(dry == 0, "with SPUCNT's bit 7 clear, no reverb is heard");

    // ---- the interrupt ----
    spu_start(bozo::ps1::LibspuData{});
    reg(0x1AA, 0xC000);
    reg(0x1A6, 0x2000 / 8);
    for (size_t i = 0; i < s.size(); i += 2) reg(0x1A8, s[i] | (s[i + 1] << 8));
    voice(0, 0x2000);
    wr32(0x1F801070u, 0); // I_STAT acknowledged
    reg(0x1A4, (0x2000 + 16) / 8); // the IRQ address: the sample's second block
    reg(0x188, 0x0001);
    vblank();
    check(!(reg(0x1AE) & 0x40u) && !(istat() & 0x200u), "with SPUCNT's bit 6 clear, no interrupt");
    reg(0x1AA, 0xC040); // interrupts on
    vblank();
    check((reg(0x1AE) & 0x40u) != 0, "a voice reading the IRQ address's block: SPUSTAT's bit 6");
    check((istat() & 0x200u) != 0, "... and interrupt 9 (I_STAT's bit 9)");
    reg(0x1AA, 0xC000); // acknowledged
    wr32(0x1F801070u, ~0x200u);
    check(!(reg(0x1AE) & 0x40u) && !(istat() & 0x200u), "acknowledged by SPUCNT's bit 6 and I_STAT");
    reg(0x18C, 0x0001);
    vblank();
    vblank();
    // a transfer writing over the IRQ address
    reg(0x1A4, 0x4000 / 8);
    reg(0x1AA, 0xC040);
    reg(0x1A6, 0x4000 / 8);
    check(!(reg(0x1AE) & 0x40u), "the IRQ address not yet written");
    reg(0x1A8, 0x1234);
    check((reg(0x1AE) & 0x40u) != 0 && (istat() & 0x200u), "a transfer writing over the IRQ address raises it at once");
    reg(0x1AA, 0xC000);
    wr32(0x1F801070u, ~0x200u);
    // the capture buffers: voice 1's at bytes 0x800-0xBFF, reached as the output position comes round (512 samples)
    reg(0x1A4, 0x0900 / 8);
    reg(0x1AA, 0xC040);
    vblank();
    check((reg(0x1AE) & 0x40u) != 0 && (istat() & 0x200u), "the capture buffers' position reaching the IRQ address");

    // ---- SPUSTAT ----
    reg(0x1AA, 0xC015);
    check((reg(0x1AE) & 0x3Fu) == 0x15u, "SPUSTAT's bits 0-5 are SPUCNT's");
    check((reg(0x1AE) & 0x400u) == 0, "never busy");

    if (g_failures == 0) std::printf("ps1 SPU registers: all checks passed\n");
    return g_failures == 0 ? 0 : 1;
}
