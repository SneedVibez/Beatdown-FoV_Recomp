#include "bd_audio.h"
#include <cstdio>
#include <cstring>
#include <memory>

namespace bd::audio
{
    namespace
    {
        constexpr uint32_t kHeapStart = 0x64000u; // irx.sh's "heap start"
        std::unique_ptr<bozo::native::irx::CompiledLibraries> g_host;
        int g_others = 0;

        // A module in the game's buffer is known by its size up to the end of its section table (tools/split_modules.py).
        struct Known { uint32_t size; const char *name; };
        constexpr Known kKnown[] = {{6040, "14380_sdr_driver.irx;1"}, {51084, "16780_SPU2_Synthesizer_Module.irx;1"}, {8488, "25dc0_SE_Sequence_Input_Module.irx;1"},
                                    {6408, "28280_SCARAB_sound_driver.irx;1"}, {95784, "4bc00_XpecSoundDriver.irx;1"}, {163128, "6d1c0_XpecSoundDriver.irx;1"}};
    }

    void detach()
    {
        g_host.reset();
        g_others = 0;
    }
    void attach(bozo::libs::Libraries &l)
    {
        g_others = 0;
        g_host = std::make_unique<bozo::native::irx::CompiledLibraries>(l, kHeapStart);
        auto *h = g_host.get();
        h->useNativeDiscFiles();
        for (auto &image : images()) h->addImage(std::move(image));
        l.sif.bufferLoader = [h](uint32_t address) -> int32_t {
            const auto head = h->allocatedBuffer(address, 52);
            uint32_t shoff;
            uint16_t count;
            std::memcpy(&shoff, &head[32], 4);
            std::memcpy(&count, &head[48], 2);
            const uint32_t size = shoff + 40u * count;
            for (const Known &k : kKnown)
                if (k.size == size)
                {
                    const int32_t id = h->startImage(k.name);
                    std::printf("[iop] started %s: %d\n", k.name, id);
                    return id;
                }
            std::printf("[iop] module of %u bytes: answered natively\n", size);
            return 0x1000 + ++g_others;
        };
        l.sif.transfer = [h](uint32_t a, const uint8_t *data, uint32_t n) { h->writeBuffer(a, data, n); };
        l.sif.allocateBuffer = [h](uint32_t n) { return h->allocateBuffer(n); };
        l.sif.freeBuffer = [h](uint32_t a) { return h->freeBuffer(a); };
        l.sif.resetProvider = [h] { h->reset(); };
        l.audioProvider = [h](uint64_t cycle) { return h->advanceTo(cycle); };
    }
}
