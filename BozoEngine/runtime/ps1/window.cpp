// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target in BozoEngine's window (bozo/ps1/window.h).
#include "bozo/ps1/window.h"
#include "bozo/ps1/scene.h"

#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "bozo/app/audio_device.h"
#include "bozo/app/device_pad.h"
#include "bozo/app/frame_pacer.h"
#include "bozo/app/video_settings.h"
#include "bozo/app/window.h"
#include "bozo/libs/pad.h"
#include "bozo/render/renderer.h"
#include "bozo/render/texture.h"

namespace bozo::ps1
{
    int runWindowed(const Program &program, Options options, const WindowRun &window)
    {
        return runWindowed(std::vector<Program>{program}, std::move(options), window);
    }

    int runWindowed(const std::vector<Program> &programs, Options options, const WindowRun &window)
    {
        app::DevicePad devices;
        app::FramePacer pacer;
        pacer.setCap(60);
        pacer.setPaced(window.paced);
        std::atomic<bool> stop{false};

        render::Renderer &renderer = render::Renderer::instance();
        renderer.setEnabled(true);
        renderer.setPresentsAlone(true); // the window shows only the published picture

        uint64_t version = 0;
        // The port's own VBlank work (its cheats, say) and its way out (a Quit in its menu) still reach the game.
        const std::function<void(uint64_t, const Picture &)> portVBlank = options.onVBlank;
        std::atomic<bool> *const portStop = options.stop;
        options.stop = &stop;
        options.pad = [&](uint64_t frame)
        {
            libs::PadInputState state;
            devices.read(static_cast<uint32_t>(frame), 0, state);
            return state.buttons; // libs::PadButton's order is the PS1 digital pad's
        };
        // The sound: the VBlank's samples (44.1 kHz) to the device, which converts them to its own rate.
        app::AudioOptions audioOptions;
        audioOptions.rate = static_cast<int>(kAudioRate);
        app::AudioDevice audio(audioOptions);
        if (window.sound && audio.open())
        {
            auto port = options.onAudio;
            options.onAudio = [&audio, port](const int16_t *frames, size_t count)
            {
                audio.push(frames, count);
                if (port) port(frames, count);
            };
        }
        // The GL picture: what libgpu drew into the displayed area, drawn by the renderer at its own resolution.
        setSceneRecording(window.glPicture);
        SceneFrame scene;
        bool sceneShown = false;
        static constexpr float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        // Widescreen (bozo/ps1/scene.h): the player's setting (the Video tab, a port's menu) followed at each VBlank,
        // the window's picture 16:9 while a frame is widened
        setWidescreen(window.glPicture && window.widescreen);
        bool shownWide = false;
        auto showWide = [&](bool wide)
        {
            if (wide != shownWide) app::setPictureAspect(wide ? 16.0f / 9.0f : 0.0f);
            shownWide = wide;
        };
        options.onVBlank = [&](uint64_t frame, const Picture &picture)
        {
            if (portVBlank) portVBlank(frame, picture);
            if (portStop && portStop->load(std::memory_order_acquire)) stop.store(true);
            if (window.glPicture && window.videoSettings && app::video::widescreenOffered())
            {
                const app::video::Shared shared = app::video::shared();
                const bool want = shared.open ? shared.applied.widescreen : app::video::edited().widescreen;
                if (want != widescreen()) setWidescreen(want);
            }
            if (takeScene(scene))
            {
                showWide(scene.wide);
                if (!sceneShown) renderer.clearBackdrop();
                sceneShown = true;
                renderer.beginFrame(scene.screen);
                for (const SceneDraw &d : scene.draws)
                {
                    renderer.setClip(d.clip[0], d.clip[1], d.clip[2], d.clip[3]);
                    renderer.draw(d.material, kIdentity, d.vertices.data(), static_cast<uint32_t>(d.vertices.size()), d.texture);
                }
                renderer.clearClip();
                renderer.endFrame();
                pacer.frameEnd();
                return;
            }
            sceneShown = false;
            showWide(false);
            // The displayed area as the screen: GS-style coordinates of the picture's own pixels.
            render::Screen screen;
            screen.originX = 0.0f;
            screen.originY = 0.0f;
            screen.width = static_cast<float>(picture.width);
            screen.height = static_cast<float>(picture.height);
            auto texture = std::make_shared<render::Texture>();
            texture->width = picture.width;
            texture->height = picture.height;
            texture->version = ++version;
            if (picture.enabled)
                texture->rgba.assign(picture.rgba, picture.rgba + static_cast<size_t>(picture.width) * picture.height);
            else
                texture->rgba.assign(static_cast<size_t>(picture.width) * picture.height, 0x80000000u); // display off: black
            renderer.setBackdrop(std::move(texture), screen, 0.0f, 0.0f, screen.width, screen.height, true);
            renderer.beginFrame(screen);
            renderer.endFrame();
            pacer.frameEnd();
        };

        app::WindowOptions windowOptions;
        windowOptions.title = window.title;
        windowOptions.hidden = window.hidden;
        windowOptions.videoSettings = window.videoSettings;
        windowOptions.quitAfterFrames = window.quitAfterFrames;
        windowOptions.aspect = 4.0f / 3.0f;
        windowOptions.captureDir = window.captureDir;
        windowOptions.captureFrames = window.captureFrames;
        windowOptions.captureScene = !window.captureFrames.empty();
        app::Game game;
        game.run = [&] { return run(programs, options); };
        game.stop = [&] { stop.store(true); };
        game.framesEnded = [] { return frames(); };
        // Save states (docs/ps1-target.md "Save states"): F6 picks the slot, F5 saves it, F7 loads it (and the Save
        // states tab); the outcome over the game
        game.saveState = [](int slot)
        {
            requestSaveState(app::stateSlotPath(slot), [slot](bool ok, const std::string &message) {
                app::notify(ok ? "Slot " + std::to_string(slot) + ": saved" : "Save state not saved: " + message);
            });
        };
        game.loadState = [](int slot)
        {
            requestLoadState(app::stateSlotPath(slot), [slot](bool ok, const std::string &message) {
                app::notify(ok ? "Slot " + std::to_string(slot) + ": loaded" : "Save state not loaded: " + message);
            });
        };
        const int code = app::runWindow(windowOptions, game, &devices);
        audio.close();
        setWidescreen(false);
        app::setPictureAspect(0.0f);
        if (window.glPicture)
        {
            const SceneStats stats = sceneStats();
            std::fprintf(stderr, "[ps1] GL picture: %llu VBlanks drawn, %llu soft, %llu folds, %llu primitives, %llu page decodes\n",
                         (unsigned long long)stats.presented, (unsigned long long)stats.soft, (unsigned long long)stats.folds,
                         (unsigned long long)stats.primitives, (unsigned long long)stats.decodes);
            setSceneRecording(false);
        }
        return code;
    }
}
