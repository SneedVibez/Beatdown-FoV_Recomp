// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target's libspu (docs/ps1-target.md section 2): the functions of libspu that reach the sound processor are
// answered here on the engine's native mixer (bozo/audio/mixer.h); everything else in libspu (the allocator, the
// transfer bookkeeping, the event and callback set-up) stays the game's own code. No SPU register is modelled: a call
// that would set a voice's volume, pitch, envelope or addresses sets that voice's playback state in the mixer, an
// upload copies into the mixer's sound memory when it is asked for, and the status calls read the voices as they play.
//
// The mixer plays the PS1's sound processor as one of its groups (group 1, the one its output leaves through): 24
// voices of the same 16-byte ADPCM blocks, ADSR envelopes, volume sweeps and Gaussian interpolation, sound memory
// addressed in bytes (the PS1's 512 KB fit in it). It is clocked by the VBlank: each VBlank mixes 735 samples at 44.1
// kHz (60 VBlanks a second), the processor's own rate, so a pitch of 0x1000 plays a sample per output sample as on the
// PS1. What a call sets takes effect from the next VBlank's samples.
//
// CD-DA (libcd.cpp's drive) is added to each VBlank's samples at the CD volume libcd's initialisation sets.
//
// The processor's registers (0x1F801C00-0x1F801FFF, psx-spx "SPU Control and Status Registers") are answered too, for
// a libspu that writes them itself rather than through a setter a port binds: each write goes where the setter's
// would, a read gives back what was written, or the voice's envelope, the ended voices, the status. The reverb plays
// from its 32 registers and its work area (mBASE to the end of sound memory) on the mixer's reverb. The interrupt:
// the IRQ address reached by a voice reading its block, a transfer writing over it, or the capture buffers' position
// (bytes 0x0000-0x0FFF) while SPUCNT's bit 6 is set, sets SPUSTAT's bit 6 and raises interrupt 9; clearing SPUCNT's
// bit 6 acknowledges it. Not played: pitch modulation, noise, the external input, the CD input's reverb, the mute bit.
//
// Register meanings, encodings and the voice attribute layout: psx-spx "Sound Processing Unit (SPU)"; the libspu
// calls' arguments and effects as read from the game's code (docs/RECOMP_NOTES.md in the port).
#include "bozo/audio/mixer.h"
#include "bozo/audio/port_stream.h"
#include "bozo/ps1/ps1.h"
#include "internal.h"
#include "bozo/state.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace
{
    using bozo::audio::Mixer;
    constexpr int kGroup = 1;                  // the mixer's group that plays the PS1's voices
    constexpr int kVoices = 24;
    constexpr size_t kFramesPerVBlank = 735u;  // 44100 / 60

    struct Spu
    {
        Mixer mixer;
        bozo::audio::PortStream cd;
        bozo::ps1::LibspuData data;
        uint32_t keyedOn = 0;          // the voices keyed on and not off since (libspu's key status)
        uint32_t transferAddress = 0;  // sound memory byte address of the next transfer
        bool transferRead = false;     // the transfer direction: sound memory to RAM
        uint16_t cdVolume[2] = {0, 0}; // the CD input's volume (libcd's CdInit: 0x3FFF)
        bool cdOn = false;             // the CD input enabled (libcd's CdInit; _spu_init turns it off)
        uint32_t reverbBase = 0;       // the reverb work area's start (mBASE, 8-byte units)
        uint16_t regs[0x200] = {};     // the registers as last written (0x1F801C00 on), for their read-back
        uint32_t reverbVoices = 0;     // EON: the voices sent to the reverb
        bool irqFlag = false;          // SPUSTAT's bit 6: the IRQ address reached since SPUCNT's bit 6 was last set
        std::vector<int16_t> frames = std::vector<int16_t>(2u * kFramesPerVBlank);
    };
    Spu *g_spu = nullptr;

    Spu &spu()
    {
        if (!g_spu)
        {
            g_spu = new Spu;
            Mixer::setGaussianInterpolation(true); // the PS1's interpolation
            g_spu->mixer.setPortStream(&g_spu->cd);
            g_spu->mixer.setCaptureAreas(0x000u, 0x800u); // the PS1's capture buffers: bytes 0x0000-0x0FFF
            g_spu->mixer.setIrqCallback([](int) {
                g_spu->irqFlag = true;
                rt_raise_irq(9);
            });
        }
        return *g_spu;
    }

    void unanswered(const char *what, uint32_t value)
    {
        static std::set<std::string> seen;
        if (seen.insert(what).second)
            rt_log("libspu: %s (value %08x) is not played (logged once)", what, value);
    }

    // A value for register index `index` (halfwords from the processor's first register), as libspu's internal
    // setters write it: voices' settings, the main volume, key on and off, the reverb area, the CD volume.
    void setRegister(uint32_t index, uint16_t value)
    {
        Spu &s = spu();
        if (index < 0x200u) s.regs[index] = value;
        if (index >= 0xE0u && index < 0x100u) // the reverb's 32 registers: dAPF1 .. vRIN
        {
            s.mixer.setReverbRegister(kGroup, static_cast<int>(index - 0xE0u), value);
            return;
        }
        if (index < 0xC0u)
        {
            const int voice = static_cast<int>(index >> 3);
            switch (index & 7u)
            {
            case 0: s.mixer.setVolume(kGroup, voice, 0, value); return;
            case 1: s.mixer.setVolume(kGroup, voice, 1, value); return;
            case 2: s.mixer.setPitch(kGroup, voice, value); return;
            case 3: s.mixer.setStart(kGroup, voice, value * 8u); return;
            case 4: s.mixer.setAdsr(kGroup, voice, 0, value); return;
            case 5: s.mixer.setAdsr(kGroup, voice, 1, value); return;
            case 6: return; // the envelope's level: the voice's own
            case 7: s.mixer.setLoop(kGroup, voice, value * 8u); return;
            }
        }
        switch (index)
        {
        case 0xC0: s.mixer.setMasterVolume(kGroup, 0, value); return;
        case 0xC1: s.mixer.setMasterVolume(kGroup, 1, value); return;
        case 0xC4: s.mixer.keyOn(kGroup, value); s.keyedOn |= value; return;
        case 0xC5: s.mixer.keyOn(kGroup, (uint32_t)value << 16); s.keyedOn |= (uint32_t)value << 16; return;
        case 0xC6: s.mixer.keyOff(kGroup, value); s.keyedOn &= ~(uint32_t)value; return;
        case 0xC7: s.mixer.keyOff(kGroup, (uint32_t)value << 16); s.keyedOn &= ~((uint32_t)value << 16); return;
        case 0xC2: s.mixer.setEffectLevel(kGroup, 0, static_cast<int16_t>(value)); return; // vLOUT
        case 0xC3: s.mixer.setEffectLevel(kGroup, 1, static_cast<int16_t>(value)); return; // vROUT
        case 0xCC: case 0xCD: // EON: the voices sent to the reverb
            s.reverbVoices = index == 0xCC ? (s.reverbVoices & 0xFF0000u) | value
                                           : (s.reverbVoices & 0xFFFFu) | ((uint32_t)(value & 0xFFu) << 16);
            s.mixer.setWetMask(kGroup, 0, s.reverbVoices);
            s.mixer.setWetMask(kGroup, 1, s.reverbVoices);
            return;
        case 0xCE: case 0xCF: return; // ENDX: the voices' own
        case 0xD1: // mBASE: the work area to the end of the PS1's 512 KB of sound memory
            s.reverbBase = value;
            s.mixer.setReverbArea(kGroup, value * 8u, 0x80000u);
            return;
        case 0xD2: s.mixer.setIrqAddress(kGroup, value * 8u); return;
        case 0xD3: s.transferAddress = value * 8u; return;
        case 0xD4: // the transfer FIFO: the halfword written at the transfer address at once
        {
            const uint8_t bytes[2] = {static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8)};
            s.mixer.write(s.transferAddress & 0x7FFFFu, bytes, 2);
            s.transferAddress = (s.transferAddress + 2u) & 0x7FFFFu;
            return;
        }
        case 0xD5: // SPUCNT: CD input (bit 0), interrupt enable (6; cleared: acknowledged), reverb (7)
            s.cdOn = (value & 1u) != 0;
            s.mixer.setEffectEnable(kGroup, (value & 0x80u) != 0);
            s.mixer.setIrqEnabled(kGroup, (value & 0x40u) != 0);
            if (!(value & 0x40u)) s.irqFlag = false;
            return;
        case 0xD6: case 0xD7: return; // the transfer control (the transfers are done at once); SPUSTAT (read only)
        case 0xD8: s.cdVolume[0] = value; return;
        case 0xD9: s.cdVolume[1] = value; return;
        case 0xDC: case 0xDD: return; // the main volume now: the mixer's
        default:
        {
            if (!value) return; // off: as played
            char what[48];
            std::snprintf(what, sizeof what, "register %03x", 0x1C00u + index * 2u);
            unanswered(what, value);
        }
        }
    }

    // libspu's key status of one voice: on (1) or off (0) as SpuSetKey last left it, 3 for on with its envelope at
    // zero, 2 for off with its envelope still sounding.
    uint32_t keyStatus(int voice)
    {
        Spu &s = spu();
        const bool on = (s.keyedOn >> voice) & 1u, sounding = s.mixer.envelope(kGroup, voice) != 0;
        return on ? (sounding ? 1u : 3u) : (sounding ? 2u : 0u);
    }

    // An SPU sweep or fixed volume from SpuVoiceAttr's volume and volume mode: mode 0 (or beyond 7) the volume itself,
    // 1-7 the sweeps (linear / exponential, increase / decrease, phase) at the volume as their rate (0-127).
    uint16_t voiceVolume(int16_t volume, int16_t mode)
    {
        if (mode <= 0 || mode >= 8)
            return static_cast<uint16_t>(volume) & 0x7FFFu;
        const int32_t rate = volume >= 128 ? 127 : volume < 0 ? 0 : volume;
        const uint32_t sweep = 0x8000u + (static_cast<uint32_t>(mode) - 1u) * 0x1000u;
        return static_cast<uint16_t>(sweep | static_cast<uint32_t>(rate));
    }
}

// libspu's equal-temperament conversion (a note and its 1/128 fine part against the sample's centre note and fine):
// the semitone difference's octaves as powers of two of 0x1000, its quarter semitones as steps of 4155/4096, the
// rest interpolated in 32 parts, the result at most 0x3FFF. The same integer arithmetic as the library's.
uint16_t spu_note_pitch(uint32_t centerNote, uint32_t centerFine, uint32_t note, uint32_t fine)
{
    const int32_t from = static_cast<int32_t>(((centerNote & 0xFFFFu) << 7) + (centerFine & 0xFFFFu));
    const int32_t delta = static_cast<int32_t>(((note & 0xFFFFu) << 7) + (fine & 0xFFFFu)) - from;
    const int32_t size = delta < 0 ? -delta : delta;
    int32_t octaves = size / 1536;
    int32_t rest = size - octaves * 1536;
    uint32_t base;
    if (delta >= 0)
        base = 4096u << (octaves & 31);
    else
    {
        if (rest != 0)
        {
            ++octaves;
            rest = 1536 - rest;
        }
        base = static_cast<uint32_t>(4096 >> (octaves & 31));
    }
    base &= 0xFFFFu;
    uint32_t step = 4155u, low = base << 12, high = base * 4155u;
    for (int32_t k = 0; k < (rest >> 5); ++k)
    {
        low = base * step;
        step = (step * 4155u) >> 12;
        high = base * step;
    }
    const uint32_t pitch = (low + ((high - low) >> 5) * static_cast<uint32_t>(rest & 31)) >> 12;
    return static_cast<uint16_t>(pitch >= 0x4000u ? 0x3FFFu : pitch);
}

// Each VBlank (runtime.cpp): the CD's samples for the VBlank in, 735 samples mixed, handed to the port.
void spu_vblank()
{
    Spu &s = spu();
    int16_t cd[2 * kFramesPerVBlank];
    const size_t got = libcd_audio(cd, kFramesPerVBlank);
    if (got && s.cdOn)
    {
        for (size_t i = 0; i < got * 2u; ++i)
        {
            const int32_t volume = static_cast<int16_t>(s.cdVolume[i & 1u]);
            cd[i] = static_cast<int16_t>((static_cast<int32_t>(cd[i]) * volume) >> 15);
        }
        s.cd.push(cd, got);
    }
    s.mixer.render(s.frames.data(), kFramesPerVBlank);
    if (const auto *o = rt_options(); o && o->onAudio)
        o->onAudio(s.frames.data(), kFramesPerVBlank);
}

const int16_t *spu_last_frames(size_t &count)
{
    count = kFramesPerVBlank;
    return spu().frames.data();
}

uint64_t spu_audio_hash()
{
    uint64_t hash = 0;
    uint32_t count = 0;
    spu().mixer.takeMixed(hash, count);
    return hash;
}

// libcd's initialisation of the CD's sound input (native CdInit, libcd.cpp): the main volume to 0x3FFF if it is 0, the
// CD input's volume to 0x3FFF on both sides, the input on.
void spu_cd_reset()
{
    Spu &s = spu();
    if (s.mixer.masterVolume(kGroup, 0) == 0 && s.mixer.masterVolume(kGroup, 1) == 0)
    {
        s.mixer.setMasterVolume(kGroup, 0, 0x3FFF);
        s.mixer.setMasterVolume(kGroup, 1, 0x3FFF);
    }
    s.cdVolume[0] = s.cdVolume[1] = 0x3FFF;
    s.cdOn = true;
    rt_log("libcd: the CD's sound input on (volume 3fff)");
}

void spu_start(const bozo::ps1::LibspuData &data)
{
    Spu &s = spu();
    s.data = data;
    s.mixer.reset();
    s.cd.clear();
    s.keyedOn = 0;
    s.transferAddress = 0;
    s.transferRead = false;
    s.cdVolume[0] = s.cdVolume[1] = 0;
    s.cdOn = false;
    std::fill(std::begin(s.regs), std::end(s.regs), uint16_t{0});
    for (int side = 0; side < 2; ++side) s.mixer.setDryMask(kGroup, side, 0xFFFFFFu); // every PS1 voice reaches the output
    s.reverbVoices = 0;
    s.reverbBase = 0;
    s.irqFlag = false;
}

namespace bozo::ps1::native
{
    // _spu_init(flag): the processor to its start state. Main volume 0, every voice silent, the CD input off; unless
    // flag, the CD volume 0, every voice pointed at libspu's silent looping block (sound memory 0x1000) at pitch 0x3FFF
    // and keyed on, then off, and the transfer address left there (0x1000). The transfer address variable is
    // libspu's (data.transferAddress).
    void SpuInitHardware(Ctx *c)
    {
        Spu &s = spu();
        const bool keep = c->r[4] != 0;
        s.mixer.reset();
        s.keyedOn = 0;
        s.transferRead = false;
        s.reverbVoices = 0;
        s.irqFlag = false;
        s.cdOn = false; // the control word libspu leaves: the CD input off
        for (int side = 0; side < 2; ++side)
        {
            s.mixer.setMasterVolume(kGroup, side, 0);
            s.mixer.setDryMask(kGroup, side, 0xFFFFFFu); // every PS1 voice reaches the output
        }
        if (s.data.transferAddress) wr16(s.data.transferAddress, 0);
        if (!keep)
        {
            static const uint8_t silent[16] = {0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07,
                                               0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07};
            s.mixer.write(0x1000u, silent, sizeof silent);
            for (int v = 0; v < kVoices; ++v)
            {
                s.mixer.setVolume(kGroup, v, 0, 0);
                s.mixer.setVolume(kGroup, v, 1, 0);
                s.mixer.setPitch(kGroup, v, 0x3FFF);
                s.mixer.setStart(kGroup, v, 0x1000u);
                s.mixer.setAdsr(kGroup, v, 0, 0);
                s.mixer.setAdsr(kGroup, v, 1, 0);
            }
            s.mixer.keyOn(kGroup, 0xFFFFFFu);
            s.mixer.keyOff(kGroup, 0xFFFFFFu);
            s.cdVolume[0] = s.cdVolume[1] = 0;
            s.transferAddress = 0x1000u;
            s.regs[0xD3] = 0x1000u / 8u;
            if (s.data.transferAddress) wr16(s.data.transferAddress, 0x200);
        }
        rt_log("libspu: _spu_init(%u)", c->r[4]);
        c->r[2] = 0;
    }

    // _spu_writeByIO(ram, bytes): bytes from RAM to sound memory at libspu's transfer address.
    void SpuWriteByIo(Ctx *c)
    {
        Spu &s = spu();
        const uint32_t from = c->r[4], bytes = c->r[5];
        const uint32_t to = s.data.transferAddress ? (rd16(s.data.transferAddress) & 0xFFFFu) * 8u : s.transferAddress;
        std::vector<uint8_t> data(bytes);
        for (uint32_t i = 0; i < bytes; ++i) data[i] = rd8(from + i);
        s.mixer.write(to, data.data(), bytes);
    }

    // _spu_t(command, ...): libspu's transfers. 2 (address): the transfer address (bytes, kept in 8-byte units in
    // libspu's variable); 1: the next transfer writes sound memory; 0: it reads it; 3 (ram, bytes): the transfer, in
    // blocks of 64 bytes, done at once, then the DMA channel's end interrupt as the transfer would raise it.
    void SpuTransfer(Ctx *c)
    {
        Spu &s = spu();
        switch (c->r[4])
        {
        case 2:
        {
            const uint32_t units = (c->r[5] >> 3) & 0xFFFFu;
            if (s.data.transferAddress) wr16(s.data.transferAddress, units);
            s.transferAddress = units * 8u;
            s.regs[0xD3] = static_cast<uint16_t>(units);
            break;
        }
        case 1: s.transferRead = false; break;
        case 0: s.transferRead = true; break;
        case 3:
        {
            const uint32_t ram = c->r[5], bytes = (c->r[6] + 63u) & ~63u;
            std::vector<uint8_t> data(bytes);
            if (s.transferRead)
            {
                s.mixer.read(s.transferAddress, data.data(), bytes);
                for (uint32_t i = 0; i < bytes; ++i) wr8(ram + i, data[i]);
            }
            else
            {
                for (uint32_t i = 0; i < bytes; ++i) data[i] = rd8(ram + i);
                s.mixer.write(s.transferAddress, data.data(), bytes);
            }
            dma_complete(4);
            break;
        }
        default: break;
        }
        c->r[2] = 0;
    }

    // The transfer's end (libspu's DMA channel callback): libspu's transfer callback if one is set, otherwise its
    // transfer event (class 0xF0000009, the SPU's, spec 0x20).
    void SpuTransferEnd(Ctx *c)
    {
        Spu &s = spu();
        const uint32_t callback = s.data.transferCallback ? rd32(s.data.transferCallback) : 0;
        if (callback)
        {
            uint32_t regs[32];
            std::memcpy(regs, c->r, sizeof regs);
            rt_call(c, callback);
            std::memcpy(c->r, regs, sizeof regs);
        }
        else
            rt_deliver_event(c, 0xF0000009u, 0x20u);
    }

    // _spu_FsetRXX(index, value, address): register index set to value (address: a byte address, in 8-byte units).
    void SpuSetRegister(Ctx *c)
    {
        const uint32_t value = c->r[6] ? c->r[5] >> 3 : c->r[5];
        setRegister(c->r[4], static_cast<uint16_t>(value));
    }

    // _spu_FsetRXXa(index, address): a byte address rounded up to 8 bytes; index -2 returns it, -1 returns it in 8-byte
    // units, otherwise sets register index to it (in units) and returns it.
    void SpuSetRegisterAddress(Ctx *c)
    {
        const int32_t index = static_cast<int32_t>(c->r[4]);
        uint32_t address = c->r[5];
        if (address % 8u) address = (address + 8u) & ~7u;
        const uint32_t units = address >> 3;
        if (index == -1)
            c->r[2] = units & 0xFFFFu;
        else
        {
            if (index != -2) setRegister(static_cast<uint32_t>(index), static_cast<uint16_t>(units));
            c->r[2] = address;
        }
    }

    // _SpuSetVoiceAttr(attr, first, last, noWait): an SpuVoiceAttr applied to the voices first..last (those of its
    // voice bits, unless first == last). Its mask chooses the fields (0: all): volumes with their modes, pitch, note
    // (from the voice's sample note), sample note, start and loop addresses, the ADSR words or their parts. 0, or -3
    // for a voice range outside 0-23.
    void SpuSetVoiceAttrRange(Ctx *c)
    {
        Spu &s = spu();
        const uint32_t a = c->r[4];
        int32_t first = static_cast<int32_t>(c->r[5]), last = static_cast<int32_t>(c->r[6]);
        const bool single = first == last;
        if (first < 0) first = 0;
        if (first >= kVoices || last < 0) { c->r[2] = static_cast<uint32_t>(-3); return; }
        if (last >= kVoices) last = kVoices - 1;
        if (last < first) { c->r[2] = static_cast<uint32_t>(-3); return; }
        const uint32_t voices = rd32(a), mask = rd32(a + 4);
        const bool all = mask == 0;
        auto has = [&](uint32_t bit) { return all || (mask & bit) != 0; };
        for (int v = first; v <= last; ++v)
        {
            if (!single && !((voices >> v) & 1u)) continue;
            if (has(0x10)) s.mixer.setPitch(kGroup, v, static_cast<uint16_t>(rd16(a + 20)));
            const uint32_t notes = s.data.sampleNotes ? s.data.sampleNotes + 2u * static_cast<uint32_t>(v) : 0;
            if (has(0x40) && notes) wr16(notes, rd16(a + 24));
            if (has(0x20))
            {
                const uint32_t center = notes ? rd16(notes) & 0xFFFFu : 0xC000u, note = rd16(a + 22) & 0xFFFFu;
                s.mixer.setPitch(kGroup, v, spu_note_pitch(center >> 8, center & 0xFF, note >> 8, note & 0xFF));
            }
            if (has(0x20000)) s.mixer.setAdsr(kGroup, v, 0, static_cast<uint16_t>(rd16(a + 58)));
            if (has(0x40000)) s.mixer.setAdsr(kGroup, v, 1, static_cast<uint16_t>(rd16(a + 60)));
            for (int side = 0; side < 2; ++side)
                if (has(1u << side))
                {
                    const int16_t volume = static_cast<int16_t>(rd16(a + 8 + 2 * side));
                    const int16_t mode = has(4u << side) ? static_cast<int16_t>(rd16(a + 12 + 2 * side)) : 0;
                    s.mixer.setVolume(kGroup, v, side, voiceVolume(volume, mode));
                }
            auto rounded = [](uint32_t address) { return address % 8u ? (address + 8u) & ~7u : address; };
            if (has(0x10000)) s.mixer.setLoop(kGroup, v, rounded(rd32(a + 32)));
            if (has(0x80)) s.mixer.setStart(kGroup, v, rounded(rd32(a + 28)));
            uint16_t adsr1 = s.mixer.adsr(kGroup, v, 0), adsr2 = s.mixer.adsr(kGroup, v, 1);
            if (has(0x800)) // attack rate, exponential when its mode is 5
            {
                const uint32_t exp = has(0x100) && rd32(a + 36) == 5 ? 0x80u : 0u;
                const uint32_t rate = std::min<uint32_t>(rd16(a + 48) & 0xFFFFu, 127u);
                adsr1 = static_cast<uint16_t>((adsr1 & 0xFFu) | ((rate | exp) << 8));
            }
            auto field = [&](uint32_t offset, uint32_t most) // an attribute's halfword, at most `most`
            { return std::min<uint32_t>(rd16(a + offset) & 0xFFFFu, most); };
            if (has(0x1000)) adsr1 = static_cast<uint16_t>((adsr1 & 0xFF0Fu) | (field(50, 15) << 4)); // decay rate
            if (has(0x8000)) adsr1 = static_cast<uint16_t>((adsr1 & 0xFFF0u) | field(56, 15));        // sustain level
            if (has(0x2000)) // sustain rate and direction: modes 1 linear up, 3 linear down, 5 exponential up, 7 down
            {
                uint32_t bits = 0;
                if (has(0x200))
                    switch (rd32(a + 40))
                    {
                    case 1: bits = 0; break;
                    case 5: bits = 0x200; break;
                    case 7: bits = 0x300; break;
                    default: bits = 0x100; break;
                    }
                const uint32_t rate = std::min<uint32_t>(rd16(a + 52) & 0xFFFFu, 127u);
                adsr2 = static_cast<uint16_t>((adsr2 & 0x3Fu) | ((rate | bits) << 6));
            }
            if (has(0x4000)) // release rate, exponential when its mode is 7
            {
                const uint32_t exp = has(0x400) && rd32(a + 44) == 7 ? 0x20u : 0u;
                adsr2 = static_cast<uint16_t>((adsr2 & 0xFFC0u) | field(54, 31) | exp);
            }
            if (has(0x800) || has(0x1000) || has(0x8000)) s.mixer.setAdsr(kGroup, v, 0, adsr1);
            if (has(0x2000) || has(0x4000)) s.mixer.setAdsr(kGroup, v, 1, adsr2);
        }
        c->r[2] = 0;
    }

    // SpuSetKey(on, voices): key the voices on (1) or off (0).
    void SpuSetKey(Ctx *c)
    {
        Spu &s = spu();
        const uint32_t voices = c->r[5] & 0xFFFFFFu;
        if (c->r[4] == 1)
        {
            s.mixer.keyOn(kGroup, voices);
            s.keyedOn |= voices;
        }
        else if (c->r[4] == 0)
        {
            s.mixer.keyOff(kGroup, voices);
            s.keyedOn &= ~voices;
        }
    }

    // SpuGetKeyStatus(voice bit): the lowest voice of the bits' status (keyStatus), -1 for none.
    void SpuGetKeyStatus(Ctx *c)
    {
        for (int v = 0; v < kVoices; ++v)
            if ((c->r[4] >> v) & 1u)
            {
                c->r[2] = keyStatus(v);
                return;
            }
        c->r[2] = static_cast<uint32_t>(-1);
    }

    // SpuGetAllKeysStatus(status): the 24 voices' status bytes.
    void SpuGetAllKeysStatus(Ctx *c)
    {
        for (int v = 0; v < kVoices; ++v) wr8(c->r[4] + static_cast<uint32_t>(v), static_cast<uint8_t>(keyStatus(v)));
    }

    // (voice, left, right): a voice's fixed volumes.
    void SpuSetVoiceVolume(Ctx *c)
    {
        Spu &s = spu();
        const int v = static_cast<int>(c->r[4] & 31u);
        if (v >= kVoices) return;
        s.mixer.setVolume(kGroup, v, 0, static_cast<uint16_t>(c->r[5] & 0x7FFFu));
        s.mixer.setVolume(kGroup, v, 1, static_cast<uint16_t>(c->r[6] & 0x7FFFu));
    }

    // (voice, pitch)
    void SpuSetVoicePitch(Ctx *c)
    {
        const int v = static_cast<int>(c->r[4] & 31u);
        if (v < kVoices) spu().mixer.setPitch(kGroup, v, static_cast<uint16_t>(c->r[5]));
    }

    // (left, right): the main volume, fixed.
    void SpuSetMasterVolume(Ctx *c)
    {
        Spu &s = spu();
        s.mixer.setMasterVolume(kGroup, 0, static_cast<uint16_t>(c->r[4] & 0x7FFFu));
        s.mixer.setMasterVolume(kGroup, 1, static_cast<uint16_t>(c->r[5] & 0x7FFFu));
    }
}

// Save states: the mixer (voices, sound memory, its clock) and libspu's own settings; the CD input's queued samples
// belong to the old state
void spu_serialize(bozo::state::Archive &a)
{
    Spu &s = spu();
    a.begin("libspu");
    s.mixer.serialize(a, nullptr, 0);
    bozo::state::fields(a, s.keyedOn, s.transferAddress, s.transferRead, s.cdVolume, s.cdOn, s.reverbBase, s.regs,
                        s.reverbVoices, s.irqFlag);
    a.end();
    if (a.loading()) s.cd.clear();
}

// A register read (index: halfwords from 0x1F801C00): what was last written (the transfer address too: the one written,
// not the one transfers have moved on to), or the processor's own state (a voice's envelope and current volumes, the
// ended voices, SPUSTAT).
uint16_t spu_register_read(uint32_t index)
{
    Spu &s = spu();
    index &= 0x1FFu;
    if (index < 0xC0u && (index & 7u) == 6u) return s.mixer.envelope(kGroup, static_cast<int>(index >> 3));
    if (index >= 0x100u && index < 0x130u) // the voices' current volumes, left and right
        return s.mixer.currentVolume(kGroup, static_cast<int>((index - 0x100u) >> 1), static_cast<int>(index & 1u));
    switch (index)
    {
    case 0xC4: case 0xC5: case 0xC6: case 0xC7: return s.regs[index]; // key on / off: as written
    case 0xCE: return static_cast<uint16_t>(s.mixer.ended(kGroup) & 0xFFFFu);
    case 0xCF: return static_cast<uint16_t>(s.mixer.ended(kGroup) >> 16);
    case 0xD7: // SPUSTAT: SPUCNT's mode bits, the interrupt flag, the transfer request (SPUCNT's bit 5); never busy
    {
        const uint16_t control = s.regs[0xD5];
        return static_cast<uint16_t>((control & 0x3Fu) | (s.irqFlag ? 0x40u : 0u) | ((control & 0x20u) << 2));
    }
    case 0xDC: return s.mixer.masterVolume(kGroup, 0);
    case 0xDD: return s.mixer.masterVolume(kGroup, 1);
    default: return s.regs[index];
    }
}

void spu_register_write(uint32_t index, uint16_t value) { setRegister(index & 0x1FFu, value); }

// The SPU's DMA channel (4): `words` words between RAM at madr and sound memory at the transfer address, at once.
void spu_dma(uint32_t madr, uint32_t words, bool toSpu)
{
    Spu &s = spu();
    const uint32_t bytes = words * 4u;
    std::vector<uint8_t> data(bytes);
    if (toSpu)
    {
        for (uint32_t i = 0; i < bytes; ++i) data[i] = static_cast<uint8_t>(rd8(madr + i));
        s.mixer.write(s.transferAddress & 0x7FFFFu, data.data(), bytes);
    }
    else
    {
        s.mixer.read(s.transferAddress & 0x7FFFFu, data.data(), bytes);
        for (uint32_t i = 0; i < bytes; ++i) wr8(madr + i, data[i]);
    }
    s.transferAddress = (s.transferAddress + bytes) & 0x7FFFFu;
}
