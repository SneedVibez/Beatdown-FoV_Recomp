// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target's libcd (docs/ps1-target.md section 1): the game's CD calls answered from the player's .cue/.bin,
// with no CD controller emulated. The calls' semantics were identified from the first game's own calls; command
// numbers and result layouts are from psx-spx "CDROM Controller Command Summary". Reads complete at once. CD-DA play
// is tracked (which track, where, the reports a playing drive sends) and its samples go to the sound processor's CD
// input. A stream (libcd's streaming library: StSetRing, StSetStream, CdRead2, StGetNext, StFreeRing) is answered at
// those calls over the drive moving 75 or 150 sectors a second: its video sectors (psx-spx "CDROM File Formats", STR)
// are put together into whole frames in the game's ring buffer, and its XA-ADPCM sectors (psx-spx "CDROM XA Audio
// ADPCM Compression") are decoded to the CD input.
#include "bozo/ps1/ps1.h"
#include "disc.h"
#include "internal.h"
#include "bozo/state.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <deque>
#include <string>
#include <vector>

namespace
{
    uint32_t g_pos = 0;        // the head: absolute LBA (MSF - 150)
    uint8_t g_mode = 0;        // Setmode: bit 0 CD-DA, bit 1 AutoPause, bit 2 Report
    bool g_playing = false;
    uint64_t g_playSample = 0; // CD-DA: the next stereo sample played (588 a sector), from Play's position
    uint32_t g_playSub = 0;    // play position fraction: 75 sectors a second, 60 VSyncs a second
    uint64_t g_sectorsRead = 0, g_reads = 0;
    // a drive report waiting for CdReady (psx-spx "CDROM Controller": Play with Report mode sends INT1 every
    // 10 sectors: stat, track, index, mm, ss(+80h for relative), sect, peak lo, peak hi)
    bool g_reportPending = false;
    uint8_t g_report[8] = {};
    bool g_dataEnd = false;    // AutoPause stopped at a track's end (INT4)
    uint32_t g_readyCallback = 0; // CdReadyCallback's function (0: none)
    uint8_t g_filterFile = 0, g_filterChannel = 0; // Setfilter: the XA file and channel played with Setmode bit 3
    uint8_t g_atv[4] = {0x80, 0, 0x80, 0};         // CdMix: left to left, left to right, right to right, right to left

    // The stream (libcd's streaming library), answered here. Its ring buffer (StSetRing) is the game's: `slots`
    // sectors' room, laid out as the library has it: a 32-byte header a slot (the STR header of a frame's first
    // sector, its first halfword the slot's state: 2 ready, 4 taken, 0 free), then the frames' data (2016 bytes a
    // slot, a frame's sectors one after the other).
    struct Held { uint32_t slot, count, frame; bool taken; };
    struct Stream
    {
        bool reading = false;            // CdRead2 started it; Pause or Stop ends it
        uint32_t ring = 0, slots = 0;    // StSetRing
        uint32_t startFrame = 0, endFrame = 0xFFFFFFFFu;
        uint32_t clock = 0;              // 60ths of a sector
        uint32_t frame = 0, count = 0;   // the frame being put together, and its sectors
        uint64_t seen = 0;               // its sectors read
        std::vector<uint8_t> data;
        uint8_t header[32] = {};
        std::deque<Held> held;           // frames in the ring, oldest first
        uint32_t next = 0;               // the next free slot
        uint64_t frames = 0, dropped = 0, audioSectors = 0;
    } g_stream;

    // XA-ADPCM decoded, waiting for the CD input, and the decoder's state (psx-spx: the two previous samples a side)
    struct Xa
    {
        std::deque<int16_t> samples;     // stereo pairs at `rate`
        uint32_t rate = 37800;
        double phase = 0;                // the 44.1 kHz output's position between the first two pairs
        bool primed = false;             // enough decoded to start (and to ride out a sector's late arrival)
        int32_t old[2] = {0, 0}, older[2] = {0, 0};
    } g_xa;

    // The drive's interrupt as libcd's handler passes it on: the ready callback with the interrupt's kind (CdlDataReady
    // 1, CdlDataEnd 4). Its result argument is 0 (no result buffer of libcd's is kept here).
    void ready(Ctx *c, uint32_t kind)
    {
        if (!g_readyCallback || !c) return;
        uint32_t regs[32];
        std::memcpy(regs, c->r, sizeof regs);
        const uint32_t hi = c->hi, lo = c->lo;
        c->r[4] = kind;
        c->r[5] = 0;
        rt_call(c, g_readyCallback);
        std::memcpy(c->r, regs, sizeof regs);
        c->hi = hi;
        c->lo = lo;
    }
    int g_logGetloc = 0;

    uint8_t bcd(uint32_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }
    uint32_t unbcd(uint8_t b) { return (b >> 4) * 10 + (b & 15); }
    uint8_t stat() { return 0x02 | (g_playing ? 0x80 : 0); }

    // the track table, read once (disc_track_start opens the track files)
    std::vector<uint32_t> &starts()
    {
        static std::vector<uint32_t> s;
        if (s.empty())
            for (size_t k = 1; k <= disc_track_count() + 1; ++k) s.push_back(disc_track_start(k)); // [k-1]: INDEX 01
        return s;
    }
    uint32_t index1(int t) { return starts()[(size_t)t - 1]; }
    // a track owns its pregap (the 150 sectors before its INDEX 01: index 0)
    int trackOf(uint32_t lba)
    {
        int t = 1;
        for (size_t k = 2; k <= disc_track_count(); ++k)
            if (lba + 150 >= index1((int)k)) t = (int)k;
        return t;
    }
    uint32_t msfParam(uint32_t param)
    {
        return (unbcd((uint8_t)rd8(param)) * 60 + unbcd((uint8_t)rd8(param + 1))) * 75 + unbcd((uint8_t)rd8(param + 2)) - 150;
    }
    // where the head is, as GetlocP and reports give it: track, index, position relative to INDEX 01 (counting
    // down in the pregap), absolute position
    void locate(uint8_t out[8])
    {
        const int t = trackOf(g_pos);
        const bool pregap = t >= 2 && g_pos < index1(t);
        const uint32_t rel = pregap ? index1(t) - g_pos : g_pos - index1(t), abs = g_pos + 150;
        out[0] = bcd((uint32_t)t); out[1] = pregap ? 0 : 1;
        out[2] = bcd(rel / 75 / 60); out[3] = bcd(rel / 75 % 60); out[4] = bcd(rel % 75);
        out[5] = bcd(abs / 75 / 60); out[6] = bcd(abs / 75 % 60); out[7] = bcd(abs % 75);
    }

    // ---- the stream ---------------------------------------------------------------------------------------------
    uint32_t headerAddress(uint32_t slot) { return g_stream.ring + slot * 32u; }
    uint32_t dataAddress(uint32_t slot) { return g_stream.ring + g_stream.slots * 32u + slot * 2016u; }

    // room for `count` slots one after the other from the next free one (or from the ring's start when the end is too
    // near), clear of the frames still held
    bool place(uint32_t count, uint32_t &slot)
    {
        Stream &st = g_stream;
        if (count == 0 || count > st.slots) return false;
        uint32_t at = st.next + count <= st.slots ? st.next : 0;
        for (const Held &h : st.held)
            if (at < h.slot + h.count && h.slot < at + count) return false;
        slot = at;
        return true;
    }

    // A whole frame: into the ring if there is room (otherwise dropped, as the library drops what it cannot hold)
    void frameDone()
    {
        Stream &st = g_stream;
        uint32_t slot = 0;
        if (st.frame < st.startFrame || st.frame > st.endFrame) return;
        if (!place(st.count, slot))
        {
            ++st.dropped;
            return;
        }
        for (uint32_t i = 0; i < st.count * 2016u; i += 4)
            wr32(dataAddress(slot) + i, st.data[i] | (st.data[i + 1] << 8) | (st.data[i + 2] << 16) | ((uint32_t)st.data[i + 3] << 24));
        for (uint32_t i = 0; i < 32; i += 4)
            wr32(headerAddress(slot) + i, st.header[i] | (st.header[i + 1] << 8) | (st.header[i + 2] << 16) | ((uint32_t)st.header[i + 3] << 24));
        wr16(headerAddress(slot), 2);
        st.held.push_back({slot, st.count, st.frame, false});
        st.next = slot + st.count;
        if (st.next >= st.slots) st.next = 0;
        if (st.frames++ < 3)
            rt_log("stream: frame %u (%u sectors, %ux%u) in the ring at slot %u", st.frame, st.count,
                   st.header[16] | (st.header[17] << 8), st.header[18] | (st.header[19] << 8), slot);
    }

    // The end of a stream (Pause, Stop, the ring given back, another read): what it delivered, in the log
    void streamEnd()
    {
        Stream &st = g_stream;
        if (st.reading)
            rt_log("stream: ended, %llu frames into the ring, %llu dropped (the ring full), %llu audio sectors",
                   (unsigned long long)st.frames, (unsigned long long)st.dropped, (unsigned long long)st.audioSectors);
        st.reading = false;
        st.frames = st.dropped = st.audioSectors = 0;
    }

    // A video sector (psx-spx "CDROM File Formats": the STR header, 0x0160 0x8001, then 2016 bytes of the frame)
    void videoSector(const uint8_t *user)
    {
        Stream &st = g_stream;
        const uint32_t index = user[4] | (user[5] << 8), count = user[6] | (user[7] << 8);
        const uint32_t frame = user[8] | (user[9] << 8) | (user[10] << 16) | ((uint32_t)user[11] << 24);
        if (count == 0 || index >= count || count > 64) return;
        if (frame != st.frame || count != st.count)
        {
            st.frame = frame;
            st.count = count;
            st.seen = 0;
            st.data.assign(count * 2016u, 0);
        }
        if (index == 0) std::memcpy(st.header, user, 32);
        std::memcpy(&st.data[index * 2016u], user + 32, 2016);
        st.seen |= 1ull << index;
        if (st.seen == (count == 64 ? ~0ull : (1ull << count) - 1))
        {
            frameDone();
            st.seen = 0;
            st.count = 0;
        }
    }

    // An XA-ADPCM sector's 18 sound groups (psx-spx "CDROM XA Audio ADPCM Compression"): 4-bit, 8 units of 28 samples a
    // group (8-bit: 4 units), each unit's shift and filter in the group's header; stereo units alternate left, right.
    void audioSector(const uint8_t *raw)
    {
        static const int32_t kPos[4] = {0, 60, 115, 98}, kNeg[4] = {0, 0, -52, -55};
        const uint8_t coding = raw[19];
        const bool stereo = (coding & 3) == 1, eight = ((coding >> 4) & 3) == 1;
        g_xa.rate = ((coding >> 2) & 3) == 1 ? 18900u : 37800u;
        const uint8_t *data = raw + 24;
        std::vector<int16_t> side[2];
        const int units = eight ? 4 : 8;
        for (int g = 0; g < 18; ++g)
        {
            const uint8_t *grp = data + g * 128;
            for (int u = 0; u < units; ++u)
            {
                const uint8_t param = grp[4 + u];
                const int shift = (eight ? 8 : 12) - (param & 0x0F), filter = (param >> 4) & 3;
                const int ch = stereo ? (u & 1) : 0;
                for (int j = 0; j < 28; ++j)
                {
                    int32_t t;
                    if (eight) t = (int8_t)grp[16 + u + j * 4];
                    else t = (int32_t)((uint32_t)((grp[16 + u / 2 + j * 4] >> ((u & 1) * 4)) & 0x0Fu) << 28) >> 28;
                    int32_t v = (shift >= 0 ? t << shift : t >> -shift) +
                                ((g_xa.old[ch] * kPos[filter] + g_xa.older[ch] * kNeg[filter] + 32) >> 6);
                    v = std::clamp(v, -0x8000, 0x7FFF);
                    g_xa.older[ch] = g_xa.old[ch];
                    g_xa.old[ch] = v;
                    side[ch].push_back((int16_t)v);
                }
            }
        }
        const size_t n = stereo ? std::min(side[0].size(), side[1].size()) : side[0].size();
        for (size_t i = 0; i < n; ++i)
        {
            g_xa.samples.push_back(side[0][i]);
            g_xa.samples.push_back(stereo ? side[1][i] : side[0][i]);
        }
        ++g_stream.audioSectors;
    }

    // One sector under the head while streaming: its subheader says what it is (psx-spx "CDROM XA Subheader")
    void streamSector()
    {
        uint8_t raw[2352];
        if (!disc_read_raw(g_pos, raw))
        {
            rt_log("stream: LBA %u out of the disc, stopped", g_pos);
            streamEnd();
            return;
        }
        ++g_pos;
        const uint8_t file = raw[16], channel = raw[17], submode = raw[18];
        if (submode & 0x04)
        {
            const bool filtered = (g_mode & 0x08) && (file != g_filterFile || channel != g_filterChannel);
            if ((g_mode & 0x40) && !filtered) audioSector(raw);
            return;
        }
        const uint8_t *user = raw + 24;
        if (user[0] == 0x60 && user[1] == 0x01 && user[2] == 0x01 && user[3] == 0x80) videoSector(user);
    }

    void command(Ctx *c, uint32_t com, uint32_t param, uint32_t result)
    {
        auto res = [&](int i, uint8_t v) { if (result) wr8(result + i, v); };
        switch (com)
        {
        case 0x01: break; // Getstat
        case 0x02:        // Setloc
            if (param) g_pos = msfParam(param);
            break;
        case 0x03: // Play (libcd sends Setloc first when given a position)
            if (param) g_pos = msfParam(param);
            g_playing = true;
            g_playSub = 0;
            g_playSample = (uint64_t)g_pos * 588u;
            g_dataEnd = false;
            rt_log("CD-DA: Play at LBA %u = track %d (mode %02x)", g_pos, trackOf(g_pos), g_mode);
            break;
        case 0x09: case 0x08: g_playing = false; streamEnd(); break; // Pause, Stop
        case 0x0E: if (param) g_mode = (uint8_t)rd8(param); break; // Setmode
        case 0x13: res(1, 1); res(2, bcd((uint32_t)disc_track_count())); break; // GetTN
        case 0x14: { // GetTD: track start (INDEX 01) as minutes, seconds; 0 = the disc's end
            const uint32_t t = param ? unbcd((uint8_t)rd8(param)) : 0;
            const uint32_t msf = (t == 0 ? index1((int)disc_track_count() + 1) : index1((int)t)) + 150;
            res(1, bcd(msf / 75 / 60)); res(2, bcd(msf / 75 % 60));
            break;
        }
        case 0x11: { // GetlocP: track, index, relative MSF, absolute MSF
            uint8_t l[8];
            locate(l);
            for (int i = 0; i < 8; ++i) res(i, l[i]);
            if (g_logGetloc++ < 12)
                rt_log("CD-DA: GetlocP at LBA %u: track %02x index %02x rel %02x:%02x:%02x (fn %08x)", g_pos, l[0], l[1],
                       l[2], l[3], l[4], c->fn);
            return; // no status byte first
        }
        case 0x15: case 0x16: // SeekL, SeekP: the head moves there and stops
            if (param) g_pos = msfParam(param);
            g_playing = false;
            break;
        case 0x0A: case 0x0B: case 0x0C: break; // Init, Mute, Demute
        case 0x0D: // Setfilter: file, channel
            if (param) { g_filterFile = (uint8_t)rd8(param); g_filterChannel = (uint8_t)rd8(param + 1); }
            break;
        case 0x06: case 0x1B: // ReadN/ReadS: CdRead does the transfer
            if (param) g_pos = msfParam(param);
            break;
        default:
            rt_log("CdControl: command %02x not answered (param %08x) from fn %08x", com, param, c->fn);
        }
        res(0, stat());
    }

}

namespace bozo::ps1::native
{
    // CdReadyCallback(func): the function the drive's interrupts are passed to; answers the previous one.
    void CdReadyCallback(Ctx *c)
    {
        const uint32_t previous = g_readyCallback;
        g_readyCallback = c->r[4];
        c->r[2] = previous;
    }

    // CdInit(): the drive is ready at once; libcd's reset also sets up the CD's sound input in the sound processor
    // (libspu.cpp) and puts the CD's attenuations back to as it is (a program before LoadExec may leave them at 0)
    void CdInit(Ctx *c)
    {
        spu_cd_reset();
        g_atv[0] = g_atv[2] = 0x80;
        g_atv[1] = g_atv[3] = 0;
        c->r[2] = 1;
    }
    void CdControl(Ctx *c) { command(c, c->r[4] & 0xFF, c->r[5], c->r[6]); c->r[2] = 1; }
    void CdControlF(Ctx *c) { command(c, c->r[4] & 0xFF, c->r[5], 0); c->r[2] = 1; }
    void CdSync(Ctx *c) { if (c->r[5]) wr8(c->r[5], stat()); c->r[2] = 2; }  // CdlComplete
    // CdReady(mode, result): CdlDataReady (1) with the pending report, CdlDataEnd (4) after AutoPause, else
    // CdlNoIntr (0). Mode 0 would block until one comes; while playing with reports one comes within 10 sectors,
    // so it is answered at once (the runtime's clock does not run inside a native call).
    void CdReady(Ctx *c)
    {
        const uint32_t result = c->r[5];
        if (g_reportPending)
        {
            g_reportPending = false;
            if (result)
                for (int i = 0; i < 8; ++i) wr8(result + i, g_report[i]);
            c->r[2] = 1;
            return;
        }
        if (result) wr8(result, stat());
        if (g_dataEnd) { g_dataEnd = false; c->r[2] = 4; return; }
        c->r[2] = 0;
    }
    // CdRead(sectors, buf, mode): 2048 bytes a sector (mode bit 0x20 would ask for 2340: not used by this game)
    void CdRead(Ctx *c)
    {
        const uint32_t n = c->r[4], buf = c->r[5], mode = c->r[6];
        if (mode & 0x20)
            rt_log("CdRead: 2340-byte sectors asked (mode %02x): not answered", mode);
        uint8_t sec[2048];
        for (uint32_t i = 0; i < n; ++i)
        {
            if (!disc_read_user(g_pos + i, sec))
            {
                rt_log("CdRead: LBA %u out of the disc", g_pos + i);
                break;
            }
            for (uint32_t k = 0; k < 2048; k += 4)
                wr32(buf + i * 2048 + k, sec[k] | (sec[k + 1] << 8) | (sec[k + 2] << 16) | ((uint32_t)sec[k + 3] << 24));
        }
        ++g_reads;
        g_sectorsRead += n;
        if (g_reads <= 64)
            rt_log("CdRead: %u sectors at LBA %u to %08x", n, g_pos, buf);
        g_pos += n;
        g_playing = false;
        c->r[2] = 1;
    }
    void CdReadSync(Ctx *c) { if (c->r[5]) wr8(c->r[5], stat()); c->r[2] = 0; } // nothing left to read

    // CdControlB(com, param, result): CdControl, waiting for the command to complete (here: at once)
    void CdControlB(Ctx *c) { command(c, c->r[4] & 0xFF, c->r[5], c->r[6]); c->r[2] = 1; }

    // CdMix(atv): the CD's sound to the sound processor's input, by the four attenuations (0x80 = as it is): left to
    // left, left to right, right to right, right to left
    void CdMix(Ctx *c)
    {
        for (int i = 0; i < 4; ++i) g_atv[i] = (uint8_t)rd8(c->r[4] + i);
        c->r[2] = 1;
    }

    // CdSearchFile(file, name): the file's position (CdlLOC: minute, second, sector in BCD, then 0), size and name
    // (CdlFILE: 4 + 4 + 16 bytes) from the disc's directories; answers file, or 0 when it is not there
    void CdSearchFile(Ctx *c)
    {
        const uint32_t file = c->r[4];
        std::string name;
        for (uint32_t a = c->r[5]; name.size() < 128; ++a)
        {
            const char ch = (char)rd8(a);
            if (!ch) break;
            name += ch;
        }
        uint32_t lba = 0, size = 0;
        if (!disc_find(name, lba, size))
        {
            rt_log("CdSearchFile: %s not found", name.c_str());
            c->r[2] = 0;
            return;
        }
        const uint32_t msf = lba + 150;
        wr8(file + 0, bcd(msf / 75 / 60));
        wr8(file + 1, bcd(msf / 75 % 60));
        wr8(file + 2, bcd(msf % 75));
        wr8(file + 3, 0);
        wr32(file + 4, size);
        std::string base = name.substr(name.find_last_of("\\/") == std::string::npos ? 0 : name.find_last_of("\\/") + 1);
        for (uint32_t i = 0; i < 16; ++i) wr8(file + 8 + i, i < base.size() && i < 15 ? (uint8_t)base[i] : 0);
        rt_log("CdSearchFile: %s at LBA %u, %u bytes", name.c_str(), lba, size);
        c->r[2] = file;
    }

    // ---- libcd's streaming library ----------------------------------------------------------------------------
    // StSetRing(ring, sectors): the ring buffer, emptied
    void StSetRing(Ctx *c)
    {
        g_stream.ring = c->r[4];
        g_stream.slots = c->r[5];
        g_stream.held.clear();
        g_stream.next = 0;
        g_stream.count = 0;
        c->r[2] = 0;
    }
    // StClearRing(): every frame out of the ring
    void StClearRing(Ctx *c)
    {
        g_stream.held.clear();
        g_stream.next = 0;
        g_stream.count = 0;
        c->r[2] = 0;
    }
    // StUnSetRing(): the stream ends (the ring is the game's again)
    void StUnSetRing(Ctx *c)
    {
        streamEnd();
        g_stream.held.clear();
        c->r[2] = 0;
    }
    // StSetStream(mode, start frame, end frame, func1, func2): frames before the start and after the end are skipped
    // (the callbacks are not called: the first game passes none)
    void StSetStream(Ctx *c)
    {
        g_stream.startFrame = c->r[5];
        g_stream.endFrame = c->r[6];
        g_stream.count = 0;
        if (c->r[7] || rd32(c->r[29] + 16))
            rt_log("StSetStream: callbacks %08x %08x not called", c->r[7], rd32(c->r[29] + 16));
        c->r[2] = 0;
    }
    // CdRead2(mode): Setmode (the low byte: bit 7 double speed, bit 6 XA-ADPCM played, bit 3 the XA filter), then
    // ReadS from the position Setloc gave; with the stream bit (0x100) the video sectors go to the ring
    void CdRead2(Ctx *c)
    {
        const uint32_t mode = c->r[4];
        g_mode = (uint8_t)mode;
        g_playing = false;
        streamEnd();
        g_stream.reading = (mode & 0x100u) != 0;
        g_stream.clock = 0;
        g_stream.count = 0;
        g_xa.samples.clear();
        g_xa.primed = false;
        g_xa.phase = 0;
        g_xa.old[0] = g_xa.old[1] = g_xa.older[0] = g_xa.older[1] = 0;
        rt_log("CdRead2(%03x): stream from LBA %u", mode, g_pos);
        c->r[2] = 1;
    }
    // StGetNext(&data, &header): the oldest whole frame not yet taken; 0, or 1 when none is there
    void StGetNext(Ctx *c)
    {
        for (Held &h : g_stream.held)
            if (!h.taken)
            {
                h.taken = true;
                wr16(headerAddress(h.slot), 4);
                wr32(c->r[4], dataAddress(h.slot));
                wr32(c->r[5], headerAddress(h.slot));
                c->r[2] = 0;
                return;
            }
        c->r[2] = 1;
    }
    // StFreeRing(data): that frame's room back; 0, or 1 when no frame starts there
    void StFreeRing(Ctx *c)
    {
        auto &held = g_stream.held;
        for (auto it = held.begin(); it != held.end(); ++it)
            if (dataAddress(it->slot) == c->r[4])
            {
                wr16(headerAddress(it->slot), 0);
                held.erase(it);
                c->r[2] = 0;
                return;
            }
        c->r[2] = 1;
    }
    // StCdInterrupt(): the library's sector handler. The stream is filled at the VBlank here: nothing to do.
    void StCdInterrupt(Ctx *c) { c->r[2] = 0; }
}

// CD-DA for this VBlank: the playing track's samples from the play position (the .bin's raw sectors: 588 stereo 16-bit
// samples each, little-endian, left first), as many as the VBlank plays (735 at 75 sectors a second). The sample
// position follows Play's; libcd_vblank moves the drive's own position at the same rate.
namespace
{
    // XA-ADPCM at its rate to 44.1 kHz (linear between the decoded pairs). It starts once 3000 pairs are decoded, so a
    // sector arriving a VBlank late finds samples left; when the decoded ones run out, silence until it is primed again.
    size_t xaAudio(int16_t *out, size_t frames)
    {
        Xa &x = g_xa;
        if (!x.primed)
        {
            if (x.samples.size() < 2 * 3000) return 0;
            x.primed = true;
        }
        const double step = x.rate / 44100.0;
        for (size_t i = 0; i < frames; ++i)
        {
            if (x.samples.size() < 4)
            {
                x.primed = false;
                out[2 * i] = out[2 * i + 1] = 0;
                continue;
            }
            for (int k = 0; k < 2; ++k)
                out[2 * i + k] = (int16_t)std::lround(x.samples[k] + (x.samples[2 + k] - x.samples[k]) * x.phase);
            x.phase += step;
            while (x.phase >= 1.0 && x.samples.size() >= 4)
            {
                x.phase -= 1.0;
                x.samples.pop_front();
                x.samples.pop_front();
            }
        }
        return frames;
    }

    // CdMix's attenuations (0x80 = 1)
    void mix(int16_t *out, size_t frames)
    {
        if (g_atv[0] == 0x80 && g_atv[1] == 0 && g_atv[2] == 0x80 && g_atv[3] == 0) return;
        for (size_t i = 0; i < frames; ++i)
        {
            const int32_t l = out[2 * i], r = out[2 * i + 1];
            out[2 * i] = (int16_t)std::clamp((l * g_atv[0] + r * g_atv[3]) >> 7, -0x8000, 0x7FFF);
            out[2 * i + 1] = (int16_t)std::clamp((r * g_atv[2] + l * g_atv[1]) >> 7, -0x8000, 0x7FFF);
        }
    }
}

size_t libcd_audio(int16_t *out, size_t frames)
{
    if (!g_playing)
    {
        const size_t got = xaAudio(out, frames);
        if (got) mix(out, got);
        return got;
    }
    static uint32_t cachedLba = 0xFFFFFFFFu;
    static uint8_t sector[2352];
    for (size_t i = 0; i < frames; ++i, ++g_playSample)
    {
        const uint32_t lba = (uint32_t)(g_playSample / 588u), at = (uint32_t)(g_playSample % 588u) * 4u;
        if (lba != cachedLba)
        {
            if (!disc_read_raw(lba, sector)) std::memset(sector, 0, sizeof sector);
            cachedLba = lba;
        }
        out[2 * i] = (int16_t)(sector[at] | (sector[at + 1] << 8));
        out[2 * i + 1] = (int16_t)(sector[at + 2] | (sector[at + 3] << 8));
    }
    mix(out, frames);
    return frames;
}

// tests: an XA-ADPCM sector (raw, 2352 bytes) decoded as a stream plays it (XA on, no filter), and the pairs waiting
void libcd_xa_sector(const uint8_t *raw)
{
    g_mode |= 0x40;
    audioSector(raw);
}
size_t libcd_xa_pending() { return g_xa.samples.size() / 2; }

void libcd_stop()
{
    g_playing = false;
    streamEnd();
    g_stream.held.clear();
    g_xa.samples.clear();
    g_xa.primed = false;
    g_readyCallback = 0;
}

// Each VSync: a playing drive moves 75 sectors a second (NTSC: 1.25 a VSync), reports every 10 sectors in Report
// mode, and with AutoPause stops where the next track starts (CdlDataEnd). Reports and the end go to the ready
// callback.
void libcd_vblank(Ctx *c)
{
    if (g_stream.reading)
    {
        g_stream.clock += (g_mode & 0x80) ? 150 : 75; // double speed: 150 sectors a second
        while (g_stream.clock >= 60 && g_stream.reading)
        {
            g_stream.clock -= 60;
            streamSector();
        }
    }
    if (!g_playing) return;
    g_playSub += 75;
    while (g_playSub >= 60)
    {
        g_playSub -= 60;
        const int before = trackOf(g_pos);
        ++g_pos;
        if (g_pos >= index1((int)disc_track_count() + 1))
        {
            g_playing = false;
            g_dataEnd = true;
            ready(c, 4);
            return;
        }
        if ((g_mode & 2) && trackOf(g_pos) != before)
        {
            g_playing = false;
            g_dataEnd = true;
            ready(c, 4);
            return;
        }
        if ((g_mode & 4) && g_pos % 10 == 0)
        {
            uint8_t l[8];
            locate(l);
            const bool relative = (g_pos / 10) % 2 == 1; // reports alternate absolute and relative positions
            g_report[0] = stat();
            g_report[1] = l[0];
            g_report[2] = l[1];
            g_report[3] = relative ? l[2] : l[5];
            g_report[4] = relative ? (uint8_t)(l[3] | 0x80) : l[6];
            g_report[5] = relative ? l[4] : l[7];
            g_report[6] = g_report[7] = 0; // peak level: no audio yet
            g_reportPending = true;
            ready(c, 1);
        }
    }
}

// Save states: the drive, the stream and the XA decoder
void libcd_serialize(bozo::state::Archive &a)
{
    using bozo::state::fields;
    a.begin("libcd");
    fields(a, g_pos, g_mode, g_playing, g_playSample, g_playSub, g_sectorsRead, g_reads, g_reportPending, g_report, g_dataEnd,
           g_readyCallback, g_filterFile, g_filterChannel, g_atv);
    Stream &s = g_stream;
    fields(a, s.reading, s.ring, s.slots, s.startFrame, s.endFrame, s.clock, s.frame, s.count, s.seen, s.data, s.header);
    uint64_t n = bozo::state::count(a, s.held.size());
    if (a.loading()) s.held.resize(n);
    for (Held &h : s.held) fields(a, h.slot, h.count, h.frame, h.taken);
    fields(a, s.next, s.frames, s.dropped, s.audioSectors);
    fields(a, g_xa.samples, g_xa.rate, g_xa.phase, g_xa.primed, g_xa.old, g_xa.older);
    a.end();
}
