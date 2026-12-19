// Beat Down: Fists of Vengeance (USA): the port's overrides. Every address here is in recomp/overrides.txt.
#include "bd_functions.h"
#include "bd_port.h"
#include "bd_rw.h"
#include "bozo/app/app.h"
#include "bozo/app/determinism.h"
#include "bozo/ee/dispatcher.h"
#include "bozo/ee/kernel.h"
#include "bozo/host/free_host.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace bd
{
    bozo::host::FreeHost *g_host = nullptr;
    bozo::ee::Dispatcher *g_dispatcher = nullptr;
    namespace
    {
        // ---- The game starting its program again ----
        // main (0x1d1810) ends, when its loop does (the pause menu's quit), by keeping its settings (kSettings, 0x248
        // bytes: language, volumes...) in the sound processor's memory, the only one a new program finds as it was left,
        // and calling LoadExecPS2("cdrom0:\\<its own file>", 2, {where they are kept, the byte at 0x60c740}). Started
        // with arguments, main reads the settings back (0x1d15d0) and sets "started again" (gp-0x57e8).
        constexpr uint32_t kLoadExec = 0x118210u, kInitSys = 0x117e58u, kReadSettings = 0x1d15d0u;
        constexpr uint32_t kSettings = 0x60c700u, kSettingsBytes = 0x248u;
        // crt0's argument block (SetupThread's 4th argument): argc, 16 argv, 256 bytes of text.
        constexpr uint32_t kArguments = 0x600880u, kArgumentSlots = 16u, kArgumentText = 256u;
        constexpr uint32_t kRamMask = 0x1ffffffu;
        struct Start
        {
            std::vector<std::string> arguments;
            std::vector<uint8_t> settings;
        };
        Start g_start;            // this run's
        Start g_next;             // what this run asked for
        bool g_restart = false;
        uint64_t g_vblanksBefore = 0; // the ended runs'
        struct
        {
            bool begun = false, over = false;
        } g_saveScreen;

        std::string text(const uint8_t *ram, uint32_t a)
        {
            std::string out;
            for (a &= kRamMask; a && a <= kRamMask && ram[a] && out.size() < 255; ++a) out += char(ram[a]);
            return out;
        }
        std::string bootPath() { return "cdrom0:\\" + bozo::app::identity().bootElf + ";1"; }
        bool sameFile(std::string a, std::string b)
        {
            auto plain = [](std::string &s) {
                if (s.size() > 2 && s.compare(s.size() - 2, 2, ";1") == 0) s.resize(s.size() - 2);
                for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            };
            plain(a), plain(b);
            return a == b;
        }
        // LoadExecPS2(file, argc, argv): never returns. The console's kernel would load the file over this program and
        // start it with argv[0] = file and the arguments after it; here the run ends and the next begins (bd_main.cpp).
        void loadExec(uint8_t *ram, R5900Context *ctx, Runtime *)
        {
            const std::string file = text(ram, getRegU32(ctx, 4));
            const uint32_t count = getRegU32(ctx, 5), argv = getRegU32(ctx, 6) & kRamMask;
            // Started without arguments (the first start here), the game knows no name for itself and asks for "cdrom0:\".
            if (file != "cdrom0:\\" && !sameFile(file, bootPath()))
                g_host->fault(*g_dispatcher, ctx, "LoadExecPS2(\"" + file + "\"): only the game's own program can be started");
            g_next = {};
            g_next.arguments.push_back(bootPath());
            for (uint32_t k = 0; k < count && k + 1 < kArgumentSlots; ++k)
            {
                uint32_t a;
                std::memcpy(&a, ram + argv + 4 * k, 4);
                g_next.arguments.push_back(text(ram, a));
            }
            g_next.settings.assign(ram + kSettings, ram + kSettings + kSettingsBytes);
            g_restart = true;
            std::string all;
            for (const std::string &a : g_next.arguments) all += (all.empty() ? "" : ", ") + a;
            std::printf("[bd] LoadExecPS2(\"%s\"): the game starts again with %s\n", file.c_str(), all.c_str());
            throw bozo::ee::EndRun{};
        }
        // _InitSys, crt0's call between SetupThread and main, in a run started with arguments (only then registered):
        // the kernel's part of SetupThread that the engine has not, the arguments into crt0's block.
        void initSysWithArguments(uint8_t *ram, R5900Context *ctx, Runtime *)
        {
            const uint32_t count = static_cast<uint32_t>(std::min<size_t>(g_start.arguments.size(), kArgumentSlots));
            std::memset(ram + kArguments, 0, 4 + 4 * kArgumentSlots + kArgumentText);
            std::memcpy(ram + kArguments, &count, 4);
            uint32_t at = kArguments + 4 + 4 * kArgumentSlots;
            const uint32_t end = at + kArgumentText;
            for (uint32_t k = 0; k < count; ++k)
            {
                const std::string &a = g_start.arguments[k];
                if (at + a.size() + 1 > end) break;
                std::memcpy(ram + kArguments + 4 + 4 * k, &at, 4);
                std::memcpy(ram + at, a.c_str(), a.size() + 1);
                at += static_cast<uint32_t>(a.size()) + 1;
            }
            leave(ctx, 0);
        }
        // main's "read the settings back from the sound memory at this address": from where loadExec kept them.
        void readSettings(uint8_t *ram, R5900Context *ctx, Runtime *)
        {
            if (g_start.settings.size() == kSettingsBytes)
                std::memcpy(ram + kSettings, g_start.settings.data(), kSettingsBytes);
            leave(ctx);
        }

        // sceSifSearchModuleByName: every sound module is "loaded".
        void moduleFound(uint8_t *, R5900Context *ctx, Runtime *) { leave(ctx, 1); }
        // The movie player (file, skippable): not native yet, so every movie is over at once.
        void movieSkipped(uint8_t *, R5900Context *ctx, Runtime *) { leave(ctx, 0); }
        // scePrintf (the dev kit's console, where the game's error messages go): as its printf.
        void consolePrint(uint8_t *, R5900Context *ctx, Runtime *rt)
        {
            std::printf("[ee] ");
            g_host->callLibrary(rt, ctx, 0x12cdf8u);
        }
        // The game's clock in milliseconds, from the EE clock the display refreshes are timed by as well.
        void milliseconds(uint8_t *, R5900Context *ctx, Runtime *)
        {
            leave(ctx, static_cast<int32_t>(g_dispatcher->now(ctx) / (bozo::port::kEeClockHz / 1000u)));
        }
        // BD_POKE="vblank:address:value;..." (address and value hex), for tests: words written into the game's memory once.
        void poke(uint8_t *ram)
        {
            struct Poke { unsigned at, address, value; };
            static std::vector<Poke> pokes = [] {
                std::vector<Poke> out;
                for (const char *e = std::getenv("BD_POKE"); e && *e;)
                {
                    Poke p{};
                    if (std::sscanf(e, "%u:%x:%x", &p.at, &p.address, &p.value) == 3) out.push_back(p);
                    const char *next = std::strchr(e, ';');
                    e = next ? next + 1 : nullptr;
                }
                return out;
            }();
            for (Poke &p : pokes)
                if (p.address && sessionVblanks() >= p.at)
                {
                    std::memcpy(ram + (p.address & 0x1fffffcu), &p.value, 4);
                    p.address = 0;
                }
        }
        // BD_SAVE_SCREEN=vblank, for tests: from then on, what the event scripts' "run mode 3" step does each frame until
        // it answers 1: the game's own save screen.
        void saveScreen(uint8_t *ram, R5900Context *ctx, Runtime *rt)
        {
            static const char *e = std::getenv("BD_SAVE_SCREEN");
            static uint64_t from = e ? std::strtoull(e, nullptr, 10) : 0;
            if (!from || g_saveScreen.over || sessionVblanks() < from)
                return;
            const auto limit = ctx->cycleLimit;
            const Gpr128 ra = ctx->r[31];
            ctx->cycleLimit = std::numeric_limits<std::remove_cv_t<decltype(limit)>>::max();
            if (!g_saveScreen.begun)
                func_0x143e50(ram, ctx, rt); // its state: at the start
            g_saveScreen.begun = true;
            func_0x143e70(ram, ctx, rt);
            ctx->r[31] = ra;
            ctx->cycleLimit = limit;
            if (getRegU32(ctx, 2) == 1u)
            {
                std::printf("[bd] the save screen is over, vblank %llu\n", (unsigned long long)sessionVblanks());
                g_saveScreen.over = true;
            }
        }
        // LOADS (docs/CROSSOVER_NOTES.txt, LOADING).
        // Xpec's EE library (ZenAudio_DoWork, 0x34dd00, once a frame from the main loop) gathers its commands for the
        // IOP driver and sends them, with the driver's answer (every file's and sound's state), at two calls in a row
        // and then not again for 100 ms (its stamp, gp-0x4ac0: 0 means "send now"). A file read (ZenFS_ReadNW, 0x34bc20)
        // is such a command and "read" such an answer, so each file of a load waited for two of these rounds whatever
        // the disc did. While a file is being read (the library's files: gp-0x4af4, 0x44 bytes each, state at +0x38, 1
        // is reading) the stamp is cleared here, so the commands go at every frame. BD_LOAD_WAIT=1 leaves the library's
        // own pace.
        // The loading text: three routines draw "NOW LOADING..." (0x2c0ef0, 0x33f810, 0x32b850), each counts its calls
        // for the blink (gp-0x520c, a halfword; gp-0x4b64; gp-0x4c2c). A frame in which one of them moved, and nothing
        // in 3D was drawn, was a loading screen (bd_main.cpp does not hold such a frame to the display's rate).
        // BD_LOADS=1, for tests, prints each loading screen's length when it ends, and in how many of its frames a file
        // was being read.
        bool g_loadingScreen = false;
        void watchLoads(uint8_t *ram)
        {
            static const bool wait = std::getenv("BD_LOAD_WAIT") != nullptr, tell = std::getenv("BD_LOADS") != nullptr;
            const auto word = [&](uint32_t a) { uint32_t w; std::memcpy(&w, ram + (a & 0x1fffffcu), 4); return w; };
            const uint32_t files = word(kGp - 0x4af4u), count = word(kGp - 0x4b00u);
            bool reading = false;
            if (files >= 0x100000u && files < 0x2000000u - 64u * 0x44u && count <= 64u)
                for (uint32_t k = 0; k < count && !reading; ++k) reading = word(files + k * 0x44u + 0x38u) == 1u;
            if (reading && !wait)
            {
                const uint32_t now = 0;
                std::memcpy(ram + kGp - 0x4ac0u, &now, 4);
            }
            static uint32_t blink[3] = {0, 0, 0};
            const uint32_t b[3] = {word(kGp - 0x520cu) & 0xffffu, word(kGp - 0x4b64u), word(kGp - 0x4c2cu)};
            static uint64_t drawn = 0;
            g_loadingScreen = (b[0] != blink[0] || b[1] != blink[1] || b[2] != blink[2]) && rw::draws3d() == drawn;
            std::memcpy(blink, b, sizeof blink);
            drawn = rw::draws3d();
            if (!tell) return;
            static uint32_t frames = 0, readFrames = 0, quiet = 0;
            static uint64_t from = 0, last = 0, lastText = 0;
            static std::chrono::steady_clock::time_point began, lastSeen, lastFrame;
            const uint64_t vblank = sessionVblanks();
            const auto clock = std::chrono::steady_clock::now();
            if (g_loadingScreen)
            {
                if (!frames) from = last, began = lastFrame;
                ++frames, readFrames += reading, quiet = 0, lastText = vblank, lastSeen = clock;
            }
            else if (frames && ++quiet > 3) // a frame that takes long does not draw the text
            {
                std::printf("[bd] loading screen %llu to %llu: %llu refreshes (%.2f s of the game's time), %u frames, a file read in %u; %.2f s on the PC's clock\n",
                            (unsigned long long)from, (unsigned long long)lastText, (unsigned long long)(lastText - from), double(lastText - from) * 1001.0 / 60000.0,
                            frames, readFrames, std::chrono::duration<double>(lastSeen - began).count());
                frames = readFrames = 0;
            }
            last = vblank, lastFrame = clock;
        }
        // RwRasterShowRaster's driver function: the frame's end.
        void showRaster(uint8_t *ram, R5900Context *ctx, Runtime *rt)
        {
            rw::frameEnd();
            poke(ram);
            watchLoads(ram);
            saveScreen(ram, ctx, rt);
            ctx->r[4].ud[0] = 0;
            g_host->callLibrary(rt, ctx, 0x101128u); // sceGsSyncV: waits for the display refresh
            leave(ctx, 1);
            bozo::port::frameEnd(rt, ctx);
        }
    }
    void install(bozo::port::Registry &r)
    {
        r.registerFunction(0x3c4390u, &movieSkipped);
        r.registerFunction(0x1d03e0u, &milliseconds);
        r.registerFunction(0x171f50u, &milliseconds);
        r.registerFunction(0x1107c8u, &consolePrint);
        r.registerFunction(0x116948u, &moduleFound);
        r.registerFunction(0x2838c0u, &showRaster);
        r.registerFunction(kLoadExec, &loadExec);
        r.registerFunction(kReadSettings, &readSettings);
        if (!g_start.arguments.empty())
            r.registerFunction(kInitSys, &initSysWithArguments);
        rw::install(r);
    }
    void beginRun(bozo::host::FreeHost &host, bozo::ee::Dispatcher &dispatcher)
    {
        g_host = &host;
        g_dispatcher = &dispatcher;
        g_start = std::move(g_next);
        g_next = {};
        g_restart = false;
        // Nothing of the run before: its textures and camera pictures were addresses in its memory.
        rw::reset();
        bozo::det::frameCounter().store(0, std::memory_order_relaxed);
        if (g_saveScreen.begun)
            g_saveScreen.over = true; // a test's save screen left by the restart is not opened again
        g_saveScreen.begun = false;
    }
    bool endRun()
    {
        if (g_dispatcher)
            g_vblanksBefore += g_dispatcher->kernel().vblankCount();
        g_host = nullptr;
        g_dispatcher = nullptr;
        return g_restart;
    }
    const std::vector<std::string> &arguments() { return g_start.arguments; }
    uint64_t sessionVblanks() { return g_vblanksBefore + (g_dispatcher ? g_dispatcher->kernel().vblankCount() : 0); }
    void frameDone(uint64_t) {}
    bool loadingScreen() { return g_loadingScreen; }
    void report() { rw::report(); }
}
