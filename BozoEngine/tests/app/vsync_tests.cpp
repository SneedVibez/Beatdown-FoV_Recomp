// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).

#include "bozo/app/video_settings.h"
#include <chrono>
#include <cstdlib>
#include <filesystem>

namespace
{
    void set(const char *key, const char *value)
    {
#ifdef _WIN32
        _putenv_s(key, value);
#else
        setenv(key, value, 1);
#endif
    }
}

int main()
{
    namespace video = bozo::app::video;
    set("XDG_SESSION_TYPE", "wayland");
    set("WAYLAND_DISPLAY", "");
    if (!video::defaultVsync())
        return 1;
    set("WAYLAND_DISPLAY", "wayland-0");
#if defined(__linux__) || defined(_WIN32)
    if (video::defaultVsync())
        return 2;
#endif
    set("XDG_SESSION_TYPE", "x11");
    if (!video::defaultVsync())
        return 3;

    const auto path = std::filesystem::temp_directory_path() /
                      ("bozo-vsync-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    set("PS2X_VIDEO_CONFIG", path.string().c_str());
    set("PS2X_VSYNC", "");
    video::loadAtStartup(640, 480);
    video::edited().vsync = false;
    if (!video::save())
        return 4;
    video::loadAtStartup(640, 480);
    const bool savedOff = !video::current().vsync;
    set("PS2X_VSYNC", "on");
    video::loadAtStartup(640, 480);
    std::filesystem::remove(path);
    return savedOff && video::current().vsync ? 0 : 5;
}
