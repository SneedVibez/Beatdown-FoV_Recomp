// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The GTE (COP2): the PS1's fixed-point geometry coprocessor, in software.
//
// Written from the register and command descriptions in the public psx-spx notes ("Geometry Transformation Engine"):
// register layout, read/write quirks, the flag register, the 44-bit MAC / 16-bit IR saturation rules and the
// Newton-Raphson division with its 257-entry reciprocal table (generated here from its formula). Not from any
// emulator's source. Overflow flags of intermediate MVMVA sums are checked on each partial sum.
#include "internal.h"
#include "bozo/state.h"
#include <algorithm>
#include <cstring>

namespace
{
    struct Gte
    {
        // data registers as the hardware stores them
        int16_t v[3][3];      // VX, VY, VZ of V0..V2
        uint8_t rgbc[4];
        uint16_t otz;
        int16_t ir[4];        // IR0..IR3
        int16_t sxy[3][2];    // SXY0..SXY2 (x, y)
        uint16_t sz[4];       // SZ0..SZ3
        uint32_t rgb[3];      // RGB0..RGB2 (colour FIFO)
        uint32_t res1;
        int32_t mac[4];       // MAC0..MAC3
        uint32_t lzcs, lzcr;
        // control registers
        int16_t rt[3][3], lm[3][3], lc[3][3];
        int32_t tr[3], bk[3], fc[3];
        int32_t ofx, ofy;
        uint16_t h;
        int16_t dqa;
        int32_t dqb;
        int16_t zsf3, zsf4;
        uint32_t flag;
    } g;

    uint8_t unr[257];
    bool g_wide = false;
    uint64_t g_projections = 0;
    struct InitUnr
    {
        InitUnr()
        {
            for (int i = 0; i < 257; ++i)
                unr[i] = (uint8_t)std::max(0, (0x40000 / (i + 0x100) + 1) / 2 - 0x101);
        }
    } initUnr;

    int sfShift, lmClamp;

    void setFlag(int bit) { g.flag |= 1u << bit; }

    // MAC1..3: the 44-bit check, then the shift
    int64_t checkMac(int n, int64_t v)
    {
        if (v > 0x7FFFFFFFFFFll) setFlag(31 - n);       // 30, 29, 28 positive
        else if (v < -0x80000000000ll) setFlag(28 - n); // 27, 26, 25 negative
        return v;
    }
    // a sum of 44-bit terms, checking each partial sum and keeping it wrapped to 44 bits as the hardware does
    int64_t ext44(int64_t v) { return (v << 20) >> 20; }
    int64_t acc(int n, int64_t a, int64_t b) { return ext44(checkMac(n, a + b)); }

    void setMac(int n, int64_t v, int shift)
    {
        checkMac(n, v);
        g.mac[n] = (int32_t)(v >> shift);
    }
    int16_t limIr(int n, int32_t v, bool lm)
    {
        const int32_t lo = lm ? 0 : -0x8000;
        if (v < lo) { setFlag(25 - n); return (int16_t)lo; }   // 24, 23, 22
        if (v > 0x7FFF) { setFlag(25 - n); return 0x7FFF; }
        return (int16_t)v;
    }
    void macToIr(bool lm)
    {
        for (int n = 1; n <= 3; ++n)
            g.ir[n] = limIr(n, g.mac[n], lm);
    }
    uint8_t limColour(int n, int32_t v)
    {
        if (v < 0) { setFlag(22 - n); return 0; } // 21, 20, 19
        if (v > 0xFF) { setFlag(22 - n); return 0xFF; }
        return (uint8_t)v;
    }
    void pushColour()
    {
        g.rgb[0] = g.rgb[1];
        g.rgb[1] = g.rgb[2];
        g.rgb[2] = limColour(1, g.mac[1] >> 4) | (limColour(2, g.mac[2] >> 4) << 8) |
                   (limColour(3, g.mac[3] >> 4) << 16) | ((uint32_t)g.rgbc[3] << 24);
    }
    void setMac0(int64_t v)
    {
        if (v > 0x7FFFFFFFll) setFlag(16);
        else if (v < -0x80000000ll) setFlag(15);
        g.mac[0] = (int32_t)v;
    }
    void pushSz(int64_t v)
    {
        g.sz[0] = g.sz[1]; g.sz[1] = g.sz[2]; g.sz[2] = g.sz[3];
        if (v < 0) { setFlag(18); v = 0; }
        if (v > 0xFFFF) { setFlag(18); v = 0xFFFF; }
        g.sz[3] = (uint16_t)v;
    }
    void pushSxy(int32_t x, int32_t y)
    {
        std::memmove(g.sxy[0], g.sxy[1], sizeof(g.sxy[0]) * 2);
        if (x < -0x400) { setFlag(14); x = -0x400; }
        if (x > 0x3FF) { setFlag(14); x = 0x3FF; }
        if (y < -0x400) { setFlag(13); y = -0x400; }
        if (y > 0x3FF) { setFlag(13); y = 0x3FF; }
        g.sxy[2][0] = (int16_t)x;
        g.sxy[2][1] = (int16_t)y;
    }
    uint32_t divide(uint32_t h, uint32_t sz3)
    {
        if (h >= sz3 * 2u)
        {
            setFlag(17);
            return 0x1FFFF;
        }
        int z = 0;
        while (z < 16 && !((sz3 << z) & 0x8000)) ++z;
        uint64_t n = (uint64_t)h << z;
        uint32_t d = sz3 << z;
        uint32_t u = unr[(d - 0x7FC0) >> 7] + 0x101;
        d = (0x2000080 - d * u) >> 8;
        d = (0x0000080 + d * u) >> 8;
        return (uint32_t)std::min<uint64_t>(0x1FFFF, (n * d + 0x8000) >> 16);
    }

    // RTPS on vector i; `last` does the depth cueing part
    void rtp(int i, bool last)
    {
        int64_t m[3];
        for (int r = 0; r < 3; ++r)
        {
            int64_t s = (int64_t)g.tr[r] << 12;
            for (int c = 0; c < 3; ++c)
                s = acc(r + 1, s, (int64_t)g.rt[r][c] * g.v[i][c]);
            m[r] = s;
            setMac(r + 1, s, sfShift);
        }
        g.ir[1] = limIr(1, g.mac[1], lmClamp);
        g.ir[2] = limIr(2, g.mac[2], lmClamp);
        // IR3: saturated from MAC3, but its flag is decided on MAC3 >> 12 whatever sf is (hardware quirk)
        {
            const int32_t v = g.mac[3];
            const int32_t lo = lmClamp ? 0 : -0x8000;
            const int32_t f = (int32_t)(m[2] >> 12);
            if (f < -0x8000 || f > 0x7FFF) setFlag(22);
            g.ir[3] = (int16_t)std::clamp(v, lo, 0x7FFF);
        }
        pushSz(m[2] >> 12);
        const uint32_t n = divide(g.h, g.sz[3]);
        // Widescreen: X narrowed by 3/4 around the centre (OFX), so a 16:9 view fits the game's 4:3 screen; the
        // recorder widens the picture back by 4/3
        int64_t px = (int64_t)n * g.ir[1];
        if (g_wide) px = px * 3 / 4;
        ++g_projections;
        int64_t x = px + g.ofx;
        int64_t y = (int64_t)n * g.ir[2] + g.ofy;
        setMac0(x);
        setMac0(y);
        pushSxy((int32_t)(x >> 16), (int32_t)(y >> 16));
        if (last)
        {
            int64_t d = (int64_t)n * g.dqa + g.dqb;
            setMac0(d);
            int64_t ir0 = d >> 12;
            if (ir0 < 0) { setFlag(12); ir0 = 0; }
            if (ir0 > 0x1000) { setFlag(12); ir0 = 0x1000; }
            g.ir[0] = (int16_t)ir0;
        }
    }

    // MAC = (T << 12 + M * V) >> sf, IR from MAC
    void mulMatVec(const int16_t (*mat)[3], const int16_t *vec, const int32_t *t, bool lm)
    {
        for (int r = 0; r < 3; ++r)
        {
            int64_t s = t ? (int64_t)t[r] << 12 : 0;
            for (int c = 0; c < 3; ++c)
                s = acc(r + 1, s, (int64_t)mat[r][c] * vec[c]);
            setMac(r + 1, s, sfShift);
        }
        macToIr(lm);
    }
    // MAC = MAC + (FC - MAC) * IR0 (the depth cue / interpolation step), from mac[] values already << 12 scale
    void interpolate(int64_t m1, int64_t m2, int64_t m3)
    {
        int64_t in[3] = {m1, m2, m3};
        for (int n = 1; n <= 3; ++n)
        {
            int64_t d = checkMac(n, ((int64_t)g.fc[n - 1] << 12) - in[n - 1]) >> sfShift;
            g.ir[n] = limIr(n, (int32_t)d, false);
        }
        for (int n = 1; n <= 3; ++n)
            setMac(n, (int64_t)g.ir[n] * g.ir[0] + in[n - 1], sfShift);
        macToIr(lmClamp);
    }
    void lightAndColour(int i)
    {
        mulMatVec(g.lm, g.v[i], nullptr, lmClamp);
        int16_t irv[3] = {g.ir[1], g.ir[2], g.ir[3]};
        mulMatVec(g.lc, irv, g.bk, lmClamp);
    }
    void colourMul(bool shiftFirst) // MAC = RGB * IR << 4
    {
        for (int n = 1; n <= 3; ++n)
        {
            int64_t v = ((int64_t)g.rgbc[n - 1] * g.ir[n]) << 4;
            if (shiftFirst) setMac(n, v, sfShift);
            else g.mac[n] = (int32_t)v;
        }
    }
    void ncd(int i)
    {
        lightAndColour(i);
        int64_t m[3];
        for (int n = 1; n <= 3; ++n) m[n - 1] = ((int64_t)g.rgbc[n - 1] * g.ir[n]) << 4;
        interpolate(m[0], m[1], m[2]);
        pushColour();
    }
    void ncc(int i)
    {
        lightAndColour(i);
        colourMul(true);
        macToIr(lmClamp);
        pushColour();
    }
    void nc(int i)
    {
        lightAndColour(i);
        pushColour();
    }
    int32_t leadingCount(uint32_t v)
    {
        if (v & 0x80000000u) v = ~v;
        int n = 0;
        while (n < 32 && !(v & 0x80000000u)) { v <<= 1; ++n; }
        return n;
    }
    uint32_t pack16(int16_t lo, int16_t hi) { return (uint16_t)lo | ((uint32_t)(uint16_t)hi << 16); }
    int16_t clampIrgb(int16_t v) { return (int16_t)std::clamp(v >> 7, 0, 0x1F); }
} // namespace

uint32_t gte_read_data(Ctx *, uint32_t r)
{
    switch (r)
    {
    case 0: return pack16(g.v[0][0], g.v[0][1]);
    case 1: return (uint32_t)(int32_t)g.v[0][2];
    case 2: return pack16(g.v[1][0], g.v[1][1]);
    case 3: return (uint32_t)(int32_t)g.v[1][2];
    case 4: return pack16(g.v[2][0], g.v[2][1]);
    case 5: return (uint32_t)(int32_t)g.v[2][2];
    case 6: { uint32_t v; std::memcpy(&v, g.rgbc, 4); return v; }
    case 7: return g.otz;
    case 8: case 9: case 10: case 11: return (uint32_t)(int32_t)g.ir[r - 8];
    case 12: case 13: case 14: return pack16(g.sxy[r - 12][0], g.sxy[r - 12][1]);
    case 15: return pack16(g.sxy[2][0], g.sxy[2][1]);
    case 16: case 17: case 18: case 19: return g.sz[r - 16];
    case 20: case 21: case 22: return g.rgb[r - 20];
    case 23: return g.res1;
    case 24: case 25: case 26: case 27: return (uint32_t)g.mac[r - 24];
    case 28: case 29:
        return clampIrgb(g.ir[1]) | (clampIrgb(g.ir[2]) << 5) | (clampIrgb(g.ir[3]) << 10);
    case 30: return g.lzcs;
    case 31: return g.lzcr;
    }
    return 0;
}

void gte_write_data(Ctx *, uint32_t r, uint32_t v)
{
    const int16_t lo = (int16_t)v, hi = (int16_t)(v >> 16);
    switch (r)
    {
    case 0: g.v[0][0] = lo; g.v[0][1] = hi; break;
    case 1: g.v[0][2] = lo; break;
    case 2: g.v[1][0] = lo; g.v[1][1] = hi; break;
    case 3: g.v[1][2] = lo; break;
    case 4: g.v[2][0] = lo; g.v[2][1] = hi; break;
    case 5: g.v[2][2] = lo; break;
    case 6: std::memcpy(g.rgbc, &v, 4); break;
    case 7: g.otz = (uint16_t)v; break;
    case 8: case 9: case 10: case 11: g.ir[r - 8] = lo; break;
    case 12: case 13: case 14: g.sxy[r - 12][0] = lo; g.sxy[r - 12][1] = hi; break;
    case 15: std::memmove(g.sxy[0], g.sxy[1], sizeof(g.sxy[0]) * 2); g.sxy[2][0] = lo; g.sxy[2][1] = hi; break;
    case 16: case 17: case 18: case 19: g.sz[r - 16] = (uint16_t)v; break;
    case 20: case 21: case 22: g.rgb[r - 20] = v; break;
    case 23: g.res1 = v; break;
    case 24: case 25: case 26: case 27: g.mac[r - 24] = (int32_t)v; break;
    case 28:
        g.ir[1] = (int16_t)((v & 0x1F) << 7);
        g.ir[2] = (int16_t)(((v >> 5) & 0x1F) << 7);
        g.ir[3] = (int16_t)(((v >> 10) & 0x1F) << 7);
        break;
    case 29: break; // ORGB is read-only
    case 30: g.lzcs = v; g.lzcr = (uint32_t)leadingCount(v); break;
    case 31: break; // LZCR is read-only
    }
}

uint32_t gte_read_ctrl(Ctx *, uint32_t r)
{
    auto mat = [](int16_t (*m)[3], uint32_t k) -> uint32_t {
        const int16_t *e = &m[0][0];
        if (k == 4) return (uint32_t)(int32_t)e[8];
        return pack16(e[k * 2], e[k * 2 + 1]);
    };
    switch (r)
    {
    case 0: case 1: case 2: case 3: case 4: return mat(g.rt, r);
    case 5: case 6: case 7: return (uint32_t)g.tr[r - 5];
    case 8: case 9: case 10: case 11: case 12: return mat(g.lm, r - 8);
    case 13: case 14: case 15: return (uint32_t)g.bk[r - 13];
    case 16: case 17: case 18: case 19: case 20: return mat(g.lc, r - 16);
    case 21: case 22: case 23: return (uint32_t)g.fc[r - 21];
    case 24: return (uint32_t)g.ofx;
    case 25: return (uint32_t)g.ofy;
    case 26: return (uint32_t)(int32_t)(int16_t)g.h; // H reads back sign-extended
    case 27: return (uint32_t)(int32_t)g.dqa;
    case 28: return (uint32_t)g.dqb;
    case 29: return (uint32_t)(int32_t)g.zsf3;
    case 30: return (uint32_t)(int32_t)g.zsf4;
    case 31: return g.flag;
    }
    return 0;
}

void gte_write_ctrl(Ctx *, uint32_t r, uint32_t v)
{
    auto mat = [](int16_t (*m)[3], uint32_t k, uint32_t v) {
        int16_t *e = &m[0][0];
        if (k == 4) { e[8] = (int16_t)v; return; }
        e[k * 2] = (int16_t)v;
        e[k * 2 + 1] = (int16_t)(v >> 16);
    };
    switch (r)
    {
    case 0: case 1: case 2: case 3: case 4: mat(g.rt, r, v); break;
    case 5: case 6: case 7: g.tr[r - 5] = (int32_t)v; break;
    case 8: case 9: case 10: case 11: case 12: mat(g.lm, r - 8, v); break;
    case 13: case 14: case 15: g.bk[r - 13] = (int32_t)v; break;
    case 16: case 17: case 18: case 19: case 20: mat(g.lc, r - 16, v); break;
    case 21: case 22: case 23: g.fc[r - 21] = (int32_t)v; break;
    case 24: g.ofx = (int32_t)v; break;
    case 25: g.ofy = (int32_t)v; break;
    case 26: g.h = (uint16_t)v; break;
    case 27: g.dqa = (int16_t)v; break;
    case 28: g.dqb = (int32_t)v; break;
    case 29: g.zsf3 = (int16_t)v; break;
    case 30: g.zsf4 = (int16_t)v; break;
    case 31:
        g.flag = v & 0x7FFFF000u;
        break;
    }
}

void gte_command(Ctx *c, uint32_t cmd)
{
    sfShift = (cmd & (1u << 19)) ? 12 : 0;
    lmClamp = (cmd >> 10) & 1;
    g.flag = 0;
    const uint32_t op = cmd & 0x3F;
    switch (op)
    {
    case 0x01: rtp(0, true); break;                                    // RTPS
    case 0x30: rtp(0, false); rtp(1, false); rtp(2, true); break;      // RTPT
    case 0x06: {                                                       // NCLIP
        const int64_t x0 = g.sxy[0][0], y0 = g.sxy[0][1], x1 = g.sxy[1][0], y1 = g.sxy[1][1];
        const int64_t x2 = g.sxy[2][0], y2 = g.sxy[2][1];
        setMac0(x0 * y1 + x1 * y2 + x2 * y0 - x0 * y2 - x1 * y0 - x2 * y1);
        break;
    }
    case 0x0C: {                                                       // OP
        const int64_t d1 = g.rt[0][0], d2 = g.rt[1][1], d3 = g.rt[2][2];
        setMac(1, g.ir[3] * d2 - g.ir[2] * d3, sfShift);
        setMac(2, g.ir[1] * d3 - g.ir[3] * d1, sfShift);
        setMac(3, g.ir[2] * d1 - g.ir[1] * d2, sfShift);
        macToIr(lmClamp);
        break;
    }
    case 0x28:                                                         // SQR
        for (int n = 1; n <= 3; ++n) setMac(n, (int64_t)g.ir[n] * g.ir[n], sfShift);
        macToIr(lmClamp);
        break;
    case 0x2D: case 0x2E: {                                            // AVSZ3 / AVSZ4
        const int64_t s = op == 0x2D ? (int64_t)g.zsf3 * (g.sz[1] + g.sz[2] + g.sz[3])
                                     : (int64_t)g.zsf4 * (g.sz[0] + g.sz[1] + g.sz[2] + g.sz[3]);
        setMac0(s);
        int64_t o = s >> 12;
        if (o < 0) { setFlag(18); o = 0; }
        if (o > 0xFFFF) { setFlag(18); o = 0xFFFF; }
        g.otz = (uint16_t)o;
        break;
    }
    case 0x12: {                                                       // MVMVA
        const uint32_t mx = (cmd >> 17) & 3, vx = (cmd >> 15) & 3, cv = (cmd >> 13) & 3;
        int16_t vec[3];
        if (vx == 3) { vec[0] = g.ir[1]; vec[1] = g.ir[2]; vec[2] = g.ir[3]; }
        else std::memcpy(vec, g.v[vx], sizeof(vec));
        int16_t garbage[3][3] = {{(int16_t)-(g.rgbc[0] << 4), (int16_t)(g.rgbc[0] << 4), g.ir[0]},
                                 {g.rt[0][2], g.rt[0][2], g.rt[0][2]}, {g.rt[1][1], g.rt[1][1], g.rt[1][1]}};
        const int16_t (*m)[3] = mx == 0 ? g.rt : mx == 1 ? g.lm : mx == 2 ? g.lc : garbage;
        const int32_t *t = cv == 0 ? g.tr : cv == 1 ? g.bk : cv == 2 ? g.fc : nullptr;
        if (cv == 2)
        {
            // FC as translation is broken on hardware: only the last two columns reach the result; the first
            // column's product only sets flags. Modelled as described in psx-spx.
            for (int r = 0; r < 3; ++r)
            {
                checkMac(r + 1, ((int64_t)g.fc[r] << 12) + (int64_t)m[r][0] * vec[0]);
                int64_t s = acc(r + 1, (int64_t)m[r][1] * vec[1], (int64_t)m[r][2] * vec[2]);
                setMac(r + 1, s, sfShift);
            }
            macToIr(lmClamp);
        }
        else
            mulMatVec(m, vec, t, lmClamp);
        break;
    }
    case 0x13: ncd(0); break;                                          // NCDS
    case 0x16: ncd(0); ncd(1); ncd(2); break;                          // NCDT
    case 0x1B: ncc(0); break;                                          // NCCS
    case 0x3F: ncc(0); ncc(1); ncc(2); break;                          // NCCT
    case 0x1E: nc(0); break;                                           // NCS
    case 0x20: nc(0); nc(1); nc(2); break;                             // NCT
    case 0x1C: {                                                       // CC
        int16_t irv[3] = {g.ir[1], g.ir[2], g.ir[3]};
        mulMatVec(g.lc, irv, g.bk, lmClamp);
        colourMul(true);
        macToIr(lmClamp);
        pushColour();
        break;
    }
    case 0x14: {                                                       // CDP
        int16_t irv[3] = {g.ir[1], g.ir[2], g.ir[3]};
        mulMatVec(g.lc, irv, g.bk, lmClamp);
        int64_t m[3];
        for (int n = 1; n <= 3; ++n) m[n - 1] = ((int64_t)g.rgbc[n - 1] * g.ir[n]) << 4;
        interpolate(m[0], m[1], m[2]);
        pushColour();
        break;
    }
    case 0x10:                                                         // DPCS
        interpolate((int64_t)g.rgbc[0] << 16, (int64_t)g.rgbc[1] << 16, (int64_t)g.rgbc[2] << 16);
        pushColour();
        break;
    case 0x2A:                                                         // DPCT
        for (int k = 0; k < 3; ++k)
        {
            const uint32_t c0 = g.rgb[0];
            interpolate((int64_t)(c0 & 0xFF) << 16, (int64_t)((c0 >> 8) & 0xFF) << 16, (int64_t)((c0 >> 16) & 0xFF) << 16);
            pushColour();
        }
        break;
    case 0x11:                                                         // INTPL
        interpolate((int64_t)g.ir[1] << 12, (int64_t)g.ir[2] << 12, (int64_t)g.ir[3] << 12);
        pushColour();
        break;
    case 0x29: {                                                       // DCPL
        int64_t m[3];
        for (int n = 1; n <= 3; ++n) m[n - 1] = ((int64_t)g.rgbc[n - 1] * g.ir[n]) << 4;
        interpolate(m[0], m[1], m[2]);
        pushColour();
        break;
    }
    case 0x3D:                                                         // GPF
        for (int n = 1; n <= 3; ++n) setMac(n, (int64_t)g.ir[0] * g.ir[n], sfShift);
        macToIr(lmClamp);
        pushColour();
        break;
    case 0x3E:                                                         // GPL
        for (int n = 1; n <= 3; ++n)
            setMac(n, ((int64_t)g.mac[n] << sfShift) + (int64_t)g.ir[0] * g.ir[n], sfShift);
        macToIr(lmClamp);
        pushColour();
        break;
    default:
        rt_log("GTE: unknown command %07x at pc %08x", cmd, c->pc);
        break;
    }
    if (g.flag & 0x7F87E000u)
        g.flag |= 0x80000000u;
    ++c->gte_ops;
}

void gte_reset() { std::memset(&g, 0, sizeof(g)); }
uint32_t gte_state_hash()
{
    const uint8_t *p = reinterpret_cast<const uint8_t *>(&g);
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < sizeof(g); ++i) h = (h ^ p[i]) * 16777619u;
    return h;
}

void gte_set_widescreen(bool on) { g_wide = on; }
uint64_t gte_projections() { return g_projections; }

// Save states: the registers and the projections counted (the widescreen setting is the player's, not the game's)
void gte_serialize(bozo::state::Archive &a)
{
    a.begin("gte");
    bozo::state::pod(a, g);
    bozo::state::fields(a, g_projections);
    a.end();
}
