// SPDX-License-Identifier: MIT
// libmpeg's PCM tracks: a movie may hold several (stream 0xBD, sub-header ff a0 00 channel, their packets alternating).
// sceMpegAddStrCallback's channel picks one: only its packets reach the game's callback and the movie's sound.
#include "bozo/libs/libraries.h"
#include "bozo/libs/mpeg.h"
#include "bozo/ee/dispatcher.h"
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>
using namespace bozo;
namespace
{
    void check(bool v, const char *what)
    {
        if (!v)
            throw std::runtime_error(std::string("mpeg pcm tracks: ") + what);
    }
    struct TestHost : ee::Host
    {
        libs::Libraries l;
        void libraryCall(ee::Dispatcher &, R5900Context *, uint32_t) override { throw std::runtime_error("library"); }
        void vu0Microprogram(ee::Dispatcher &, R5900Context *, uint32_t) override { throw std::runtime_error("VU"); }
        void ioRead(ee::Dispatcher &, R5900Context *, uint32_t, uint32_t, uint64_t[2]) override { throw std::runtime_error("IO"); }
        void ioWrite(ee::Dispatcher &, R5900Context *, uint32_t, uint32_t, const uint64_t[2]) override { throw std::runtime_error("IO"); }
        void fault(ee::Dispatcher &, R5900Context *, const std::string &s) override { throw std::runtime_error(s); }
    };
    struct Sink : libs::MovieSoundSink
    {
        int formats = 0;
        std::vector<int16_t> frames;
        void format(const libs::MovieSoundFormat &) override { ++formats; }
        void samples(const int16_t *f, size_t count, int64_t) override { frames.insert(frames.end(), f, f + count * 2); }
    };

    void put32(std::vector<uint8_t> &v, uint32_t x)
    {
        for (int i = 0; i < 4; ++i)
            v.push_back(static_cast<uint8_t>(x >> (8 * i)));
    }

    // A PCM packet of `channel`: its SShd (2 channels, interleave 4 bytes) and SSbd, then one block of `sample`.
    std::vector<uint8_t> pcmPacket(uint8_t channel, uint16_t sample)
    {
        std::vector<uint8_t> body = {0xFF, 0xA0, 0x00, channel};
        body.insert(body.end(), {'S', 'S', 'h', 'd'});
        put32(body, 0x18);
        put32(body, 1);
        put32(body, 48000);
        put32(body, 2);
        put32(body, 4);
        put32(body, 0xFFFFFFFF);
        put32(body, 0xFFFFFFFF);
        body.insert(body.end(), {'S', 'S', 'b', 'd'});
        put32(body, 8);
        for (int i = 0; i < 4; ++i)
        {
            body.push_back(static_cast<uint8_t>(sample));
            body.push_back(static_cast<uint8_t>(sample >> 8));
        }
        const size_t length = 3 + body.size();
        std::vector<uint8_t> packet = {0x00, 0x00, 0x01, 0xBD, static_cast<uint8_t>(length >> 8),
                                       static_cast<uint8_t>(length), 0x81, 0x00, 0x00};
        packet.insert(packet.end(), body.begin(), body.end());
        return packet;
    }
} // namespace

int main()
{
    try
    {
        if (!libs::haveVideoDecoder())
        {
            std::puts("mpeg pcm tracks: no video decoder in this build, skipped");
            return 0;
        }
        TestHost host;
        ee::Dispatcher d(host);
        host.l.attach(d);
        host.l.mpegOptions = {.referenceLayout = false, .paced = false, .sdkNodata = true, .picturesAhead = 32,
                              .sdkDemux = true, .callbacksOnCaller = true};
        Sink sink;
        host.l.movieSound = &sink;
        d.boot(0x100000, 0x1fff000);
        ee::Kernel &k = d.kernel();
        k.setRunning(1);
        uint8_t *ram = d.runtime().memory.ram();
        R5900Context c;
        c.r[28].uw[0] = 0x123456;
        auto call = [&](const char *name, std::initializer_list<uint32_t> args) {
            unsigned i = 4;
            for (uint32_t a : args)
                c.r[i++].uw[0] = a;
            libs::Guest g(d.runtime(), &c);
            const libs::Function *f = host.l.find(name);
            check(f != nullptr, name);
            f->handler(host.l, g);
            return c.r[2].sw[0];
        };
        auto endHandler = [&](int32_t result) {
            check(k.handlerQueuedFor(1), "the callback is the caller's");
            ee::Frame &f = k.stackHandler(*k.thread(1));
            f.ctx.r[2].sd[0] = result;
            auto run = host.l.takeHandlerEnd(f.sequence);
            check(static_cast<bool>(run), "the callback has its end");
            libs::Guest g(d.runtime(), &f.ctx);
            run(host.l, g);
            k.endHandler(*k.thread(1));
        };

        const uint32_t mp = 0x100000, work = 0x110000, data = 0x200000;
        call("sceMpegInit", {});
        call("sceMpegCreate", {mp, work, 0x10000});
        call("sceMpegAddStrCallback", {mp, 2, 1, 0x300200, 0x300300}); // PCM, track 1

        // One sector: track 0's packet, track 1's, then padding.
        std::vector<uint8_t> sector;
        const std::vector<uint8_t> track0 = pcmPacket(0, 0x1111), track1 = pcmPacket(1, 0x2222);
        sector.insert(sector.end(), track0.begin(), track0.end());
        sector.insert(sector.end(), track1.begin(), track1.end());
        const size_t padLength = 0x800 - sector.size() - 6;
        sector.insert(sector.end(), {0x00, 0x00, 0x01, 0xBE, static_cast<uint8_t>(padLength >> 8), static_cast<uint8_t>(padLength)});
        sector.resize(0x800, 0);
        std::memcpy(ram + data, sector.data(), sector.size());

        call("sceMpegDemuxPssRing", {mp, data, 0x800, 0, 0});
        check(host.l.takeRestartCall(), "track 1's packet stops the demux for its callback");
        check(host.l.mpeg.heldAt == track0.size(), "the callback's packet is track 1's, not track 0's");
        check(sink.frames.empty(), "track 0's packet does not reach the sound");
        endHandler(1);
        check(call("sceMpegDemuxPssRing", {mp, data, 0x800, 0, 0}) == 0x800, "the call ends with the whole sector");
        check(!host.l.takeRestartCall(), "no callback for track 0");
        check(sink.formats == 1, "one header, track 1's");
        check(sink.frames.size() == 4, "track 1's block, 2 frames of 2 channels");
        for (int16_t s : sink.frames)
            check(s == 0x2222, "only track 1's samples");
        std::puts("mpeg pcm tracks: the callback's channel picks the track for the game and the sound, passed");
        return 0;
    }
    catch (const std::exception &e)
    {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
