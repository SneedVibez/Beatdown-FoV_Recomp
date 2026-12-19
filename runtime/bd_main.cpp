// Beat Down: Fists of Vengeance on BozoEngine: the window (default) and the headless runner (--headless).
// Modelled on Steambot_Chronicles_Recomp's sbc_main.cpp (MIT, The Bozos and contributors).
#include "bd_audio.h"
#include "bd_functions.h"
#include "bd_port.h"
#include "bozo/app/app.h"
#include "bozo/app/audio_device.h"
#include "bozo/app/device_pad.h"
#include "bozo/app/frame_pacer.h"
#include "bozo/app/video_settings.h"
#include "bozo/app/window.h"
#include "bozo/audio/wav.h"
#include "bozo/ee/dispatcher.h"
#include "bozo/ee/kernel.h"
#include "bozo/host/free_host.h"
#include "bozo/render/renderer.h"
#include <algorithm>
#include <chrono>
#include <atomic>
#include <cmath>
#include "bd_sticks.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace
{
    // BD_STICK="from:until:lx:ly:rx:ry;...": sticks held where a hand would hold a PC controller's (-1 to 1), in vblanks.
    struct Held { unsigned from, until; float v[4]; };
    std::vector<Held> heldSticks()
    {
        std::vector<Held> out;
        for (const char *e = std::getenv("BD_STICK"); e && *e;)
        {
            Held h{};
            if (std::sscanf(e, "%u:%u:%f:%f:%f:%f", &h.from, &h.until, &h.v[0], &h.v[1], &h.v[2], &h.v[3]) == 6) out.push_back(h);
            const char *next = std::strchr(e, ';');
            e = next ? next + 1 : nullptr;
        }
        return out;
    }
    // Where the game waits when no frame ends any more: once, to the log. Runs at the dispatcher's safe point, where
    // every thread's registers are in its frame.
    void reportWait(const bozo::host::FreeHost &host, bozo::ee::Dispatcher &d, double seconds)
    {
        const uint8_t *ram = d.runtime().memory.ram();
        std::fprintf(stderr, "[hang] no game frame has ended for %.0f s: frame %llu, vblank %llu, running thread %d\n", seconds,
                     (unsigned long long)host.framesEnded(), (unsigned long long)d.kernel().vblankCount(), d.kernel().running());
        for (int id = 1; id < 64; ++id)
        {
            const bozo::ee::Thread *t = d.kernel().thread(id);
            if (!t || t->frames.empty()) continue;
            const R5900Context &c = t->frames.front()->ctx;
            std::fprintf(stderr, "[hang] thread %d: state %u, priority %u, waits for %u (object %u), entry 0x%x, pc 0x%x (%s), ra 0x%x (%s)\n[hang]   calls", id,
                         unsigned(t->state), t->priority, t->waitReason, t->waitObject, t->entry, c.pc, host.functionAt(c.pc).c_str(), c.r[31].uw[0],
                         host.functionAt(c.r[31].uw[0]).c_str());
            // Return addresses on its stack: words that follow a call.
            uint32_t found = 0;
            for (uint32_t sp = c.r[29].uw[0] & 0x1FFFFF8u, n = 0; n < 600 && found < 24 && sp < 0x1FFFFF8u; ++n, sp += 8)
            {
                uint32_t w[2], call;
                std::memcpy(w, ram + sp, 8);
                if (w[1] || w[0] < 0x100008u || w[0] >= 0x3E4000u || (w[0] & 3u)) continue;
                std::memcpy(&call, ram + w[0] - 8, 4);
                if (call >> 26 == 3 || (call >> 26 == 0 && (call & 63) == 9)) std::fprintf(stderr, " < 0x%x", w[0]), ++found;
            }
            std::fprintf(stderr, "\n");
        }
    }
    // A scripted pad keyed to display refreshes, as the trial's, so that both runs take the same script.
    struct VblankPad final : bozo::libs::PadInput
    {
        bozo::libs::ScriptInput script;
        void read(uint32_t, int player, bozo::libs::PadInputState &out) override
        {
            const uint32_t now = static_cast<uint32_t>(bd::sessionVblanks()); // over the game's restarts
            script.read(now, player, out);
            static const std::vector<Held> held = heldSticks();
            if (player == 0)
                for (const Held &h : held)
                    if (now >= h.from && now < h.until)
                    {
                        uint8_t *to[4] = {&out.lx, &out.ly, &out.rx, &out.ry};
                        for (int k = 0; k < 4; ++k) *to[k] = static_cast<uint8_t>(std::lround(127.5f + h.v[k] * 127.5f));
                        static bd::Sticks sticks;
                        sticks.shape(out);
                    }
        }
    } g_script;
}

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    bozo::app::setIdentity({"Beat Down: Fists of Vengeance", "Beatdown_Bozo", "beatdown-bozo", "SLUS_211.50"});
    const std::string root = BD_ROOT;
    bozo::host::FreeOptions opt;
    opt.gameTag = "SLUS-21150";
    opt.elf = root + "/game/SLUS_211.50.split";
    opt.symbolMap = root + "/recomp/all.map";
    opt.iso = root + "/../Beatdown - Fists of Vengeance (USA) [SLUS-21150].iso";
    opt.printGameOutput = true;
    opt.stallFields = 0;
    opt.advanceLibrariesWhileStalled = true;
    bozo::app::WindowOptions wo;
    wo.title = "Beat Down: Fists of Vengeance";
    wo.width = 1280;
    wo.height = 960;
    std::string script, wav, dump;
    uint64_t stopVblanks = 0;
    bool window = true, mute = false, fast = false;
    for (int k = 1; k < argc; ++k)
    {
        const std::string a = argv[k];
        auto v = [&]() -> std::string { return k + 1 < argc ? argv[++k] : ""; };
        if (a == "--headless") window = false;
        else if (a == "--hidden") wo.hidden = true;
        else if (a == "--fast") fast = true;
        else if (a == "--mute") mute = true;
        else if (a == "--ps2-loads") // loads as long as the console's (docs/CROSSOVER_NOTES.txt, LOADING)
        {
            _putenv_s("BD_LOAD_WAIT", "1");
            _putenv_s("BD_LOAD_PACED", "1");
        }
        else if (a == "--fullscreen") wo.fullscreen = true;
        else if (a == "--frames") opt.frames = std::stoul(v());
        else if (a == "--vblanks") stopVblanks = std::stoull(v());
        else if (a == "--iso") opt.iso = v();
        else if (a == "--pad-script") // the script itself, or a file that holds it
        {
            script = v();
            if (std::ifstream f{script}) { std::stringstream all; all << f.rdbuf(); script = all.str(); }
        }
        else if (a == "--profile-io") opt.profileIo = true;
        else if (a == "--wav") wav = v();
        else if (a == "--dump-ram") dump = v();
        else if (a == "--card") opt.cardDir = v(); // the memory cards' folder, for tests
        else if (a == "--capture-dir") wo.captureDir = v();
        else if (a == "--capture") // FIRST:LAST:STEP in game frames
        {
            unsigned long long f = 0, l = 0, s = 0;
            if (std::sscanf(v().c_str(), "%llu:%llu:%llu", &f, &l, &s) == 3 && s)
                for (; f <= l; f += s) wo.captureFrames.push_back(f);
        }
        else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    const bool played = window && !wo.hidden && script.empty();
    const char *hangSeconds = std::getenv("BD_HANG"); // the hang report's wait in seconds (a played game: 10)
    if (!played) _putenv_s("PS2X_NO_DIALOGS", "1");
    if (played)
    {
        bozo::app::startLogging();
        std::atexit([] { bozo::app::flushLog(); });
        bozo::app::installCrashHandler();
        opt.cardDir = bozo::app::userDirectory().string();
    }
    opt.realTime = window && !fast;
    if (!window) opt.stallFields = 900;

    // What lasts the session: the window, the devices, the sound output, the recording. The game itself (its host, its
    // memory, its sound modules) lasts one run: when it starts its program again (LoadExecPS2, the pause menu's quit:
    // bd_port.cpp), the run ends and the next begins here, in the same window.
    bozo::app::DevicePad devices;
    bd::ShapedPad shaped(devices);
    bozo::app::AudioDevice audio;
    std::string error;
    if (!script.empty() && !g_script.script.load(0, script, error)) std::fprintf(stderr, "pad script: %s\n", error.c_str());
    bozo::audio::WavWriter recording;
    if (!wav.empty()) recording.open(wav);
    const double hangAfter = hangSeconds ? std::atof(hangSeconds) : played ? 10.0 : 0.0;
    bozo::app::FramePacer pacer;
    pacer.setPaced(window && !fast);
    const bool pacedLoads = std::getenv("BD_LOAD_PACED") != nullptr;
    // The window's thread asks the run in progress; between two runs there is none.
    std::mutex current;
    bozo::host::FreeHost *running = nullptr;
    uint64_t framesBefore = 0; // the ended runs'
    std::atomic<bool> stopAsked{false};

    // One run of the game. 0 or 1 as the process's result, 2 for a set-up that failed; `again`: it asked for the next.
    auto runOnce = [&](bool &again) -> int {
        bozo::host::FreeOptions o = opt;
        if (o.frames)
        {
            if (o.frames <= framesBefore) return 0;
            o.frames -= static_cast<uint32_t>(framesBefore);
        }
        bozo::host::FreeHost host(o);
        bozo::ee::Dispatcher d(host);
        bd::beginRun(host, d);
        // Whatever ends the run, in this order: the sound modules before the libraries they use, the window's view of
        // the run before the run.
        struct Ended
        {
            std::function<void()> f;
            ~Ended() { f(); }
        } ended{[&] {
            bd::audio::detach();
            std::lock_guard<std::mutex> lock(current);
            if (running) framesBefore += running->framesEnded();
            running = nullptr;
        }};
        d.setFunctions(bd_function_table, bd_function_count, bd_resume_table, bd_resume_count);
        bozo::port::Registry registry;
        bd::install(registry);
        for (uint32_t a : bozo::port::undeclared(registry, bd_external_table, bd_external_count))
        {
            std::fprintf(stderr, "override 0x%x is not in recomp/overrides.txt: add it and run regen.sh\n", a);
            bd::endRun();
            return 2;
        }
        if (!host.setUp(d, bd_external_table, bd_external_count, &registry, error))
        {
            std::fprintf(stderr, "%s\n", error.c_str());
            bd::endRun();
            return 2;
        }
        bd::audio::attach(host.libraries());
        host.libraries().cd.hostClock = played;
        host.libraries().syncVWaitsForVblank = true;
        if (!script.empty()) host.libraries().pad.input = &g_script;
        else if (window) host.libraries().pad.input = &shaped;
        bool heard = false, hurry = false; // this frame's sound is not silence; the last frame was not held to the display
        host.onAudio = [&](uint64_t, const int16_t *pcm, size_t count) {
            for (size_t k = 0; k < 2 * count && !heard; ++k) heard = pcm[k] > 8 || pcm[k] < -8;
            if (recording.isOpen()) recording.write(pcm, count);
            if (window && !mute && audio.isOpen()) audio.push(pcm, count);
        };
        std::atomic<bool> hangDue{false}, hangEnd{false};
        d.safePoint = [&, then = d.safePoint] {
            if (hangDue.exchange(false)) reportWait(host, d, hangAfter);
            if (then) then();
        };
        const auto watchForHang = [&] {
            uint64_t frame = 0;
            auto since = std::chrono::steady_clock::now();
            bool told = false;
            while (!hangEnd)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                const auto now = std::chrono::steady_clock::now();
                // A paused game, or one held in the background, ends no frame either.
                if (bozo::app::FramePacer::userPause() || bozo::app::FramePacer::backgroundHold()) { since = now; continue; }
                if (const uint64_t f = host.framesEnded(); f != frame || !f) { frame = f; since = now; told = false; continue; }
                if (told || std::chrono::duration<double>(now - since).count() < hangAfter) continue;
                told = true;
                hangDue = true;
                d.safePointDue = true;
            }
        };
        uint64_t last = 0;
        host.onFrame = [&](uint64_t f, const R5900Context *) {
            const uint64_t cycles = d.now();
            const double fields = cycles > last ? (cycles - last) / (294912000.0 * 1001.0 / 60000.0) : 1.0;
            pacer.setCap(60u / static_cast<uint32_t>(std::clamp(std::lround(fields), 1l, 4l)));
            // BD_GAPS=1, for tests: the frames that took more than two display refreshes of the game's time.
            if (static const bool gaps = std::getenv("BD_GAPS") != nullptr; gaps && fields > 2.5)
                std::printf("gap: frame %llu vblank %llu fields %.1f\n", (unsigned long long)f, (unsigned long long)bd::sessionVblanks(), fields);
            // A loading screen is not held to the display's rate: its frames go as fast as the PC makes them, as long
            // as they are silent (what the game computes is the same, frame for frame; the sound made faster than real
            // time is dropped by the host, so only silence may be). --ps2-loads or BD_LOAD_PACED=1: the console's pace.
            const bool hurried = window && !fast && !pacedLoads && bd::loadingScreen() && !heard;
            if (hurried != hurry && std::getenv("BD_LOADS"))
                std::printf("[bd] loading screen %s, vblank %llu\n", hurried ? "not held to the display" : heard ? "held again (a sound)" : "held again", (unsigned long long)bd::sessionVblanks());
            // The host gives a frame the sound its own time allows and squeezes or cuts the rest (FreeHost::holdToHostTime).
            // The hurried frames took all they were allowed, so the frames after them had no reserve left and every one
            // that came a little early had its sound squeezed (the first cutscene's voice: 153 of 570 frames, up to 5 %
            // each, where a load held to the display leaves it untouched). The wait a slow frame of a held load used to
            // be is given back here, once, at the end of a hurried screen, while nothing sounds: three refreshes.
            // (A screen that ends because a sound began is left alone: a wait there would be heard.)
            if (hurry && !hurried && !heard) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            hurry = hurried;
            heard = false;
            pacer.setPaced(window && !fast && !hurried);
            last = cycles;
            pacer.frameEnd();
            bd::frameDone(f);
            if (stopVblanks && bd::sessionVblanks() >= stopVblanks) host.requestStop();
        };
        {
            std::lock_guard<std::mutex> lock(current);
            running = &host;
        }
        if (stopAsked) host.requestStop(); // asked between two runs
        const auto t0 = std::chrono::steady_clock::now();
        uint64_t frames = 0;
        std::thread hangWatch;
        if (hangAfter > 0) hangWatch = std::thread(watchForHang);
        const auto endWatch = [&] { hangEnd = true; if (hangWatch.joinable()) hangWatch.join(); };
        try { frames = host.run(); }
        catch (const std::exception &e) { endWatch(); bd::endRun(); std::fprintf(stderr, "stopped: %s\n", e.what()); return 1; }
        endWatch();
        const uint64_t vblanks = d.kernel().vblankCount();
        const bool fault = host.endReason().rfind("FAULT:", 0) == 0;
        again = bd::endRun() && !fault && !stopAsked;
        const auto &s = host.stats();
        std::printf("\nend: %s\n%llu frames, %llu vblanks, %.1f s of game time in %.1f s\n%llu library, %llu kernel, %llu override calls, "
                    "%llu register accesses (%llu unknown)\n",
                    again ? "the game starts again" : host.endReason().c_str(), (unsigned long long)frames, (unsigned long long)vblanks, d.now() / 294912000.0,
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), (unsigned long long)s.libraryCalls,
                    (unsigned long long)s.kernelCalls, (unsigned long long)s.overrideCalls, (unsigned long long)s.ioAccesses, (unsigned long long)s.ioUnknown);
        for (const auto &[n, c] : s.unanswered) std::printf("  NO ANSWER %s %llu\n", n.c_str(), (unsigned long long)c);
        for (const auto &[k, c] : s.ioSites)
            std::printf("  io pc 0x%x addr 0x%x r%llu w%llu\n", k.first, k.second, (unsigned long long)c[0], (unsigned long long)c[1]);
        bd::report();
        if (!again && !dump.empty())
            if (std::FILE *f = std::fopen(dump.c_str(), "wb"))
            {
                std::fwrite(d.runtime().memory.ram(), 1, 0x2000000u, f);
                std::fclose(f);
            }
        if (again)
            for (int player = 0; player < 4 && window; ++player) devices.rumble(player, false, 0); // no motor left running
        return fault ? 1 : 0;
    };
    auto run = [&]() -> int {
        if (window && !mute) audio.open();
        for (unsigned runs = 1;; ++runs)
        {
            bool again = false;
            const int result = runOnce(again);
            if (!again) return result;
            std::printf("[bd] run %u begins (vblank %llu of the session)\n", runs + 1, (unsigned long long)bd::sessionVblanks());
        }
    };
    if (!window) return run();
    if (!played) _putenv_s("PS2X_VIDEO_CONFIG", (root + "/build/test_video.ini").c_str());
    bozo::app::video::loadAtStartup(wo.width, wo.height);
    wo.videoSettings = true;
    bozo::app::Game game;
    game.run = run;
    game.stop = [&] {
        stopAsked = true;
        std::lock_guard<std::mutex> lock(current);
        if (running) running->requestStop();
    };
    game.framesEnded = [&] {
        std::lock_guard<std::mutex> lock(current);
        return framesBefore + (running ? running->framesEnded() : 0);
    };
    const int result = bozo::app::runWindow(wo, game, &devices);
    recording.close();
    return result;
}
