// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).

// The window's pictures through a DXGI flip-model swap chain (Windows), not OpenGL's own swap.
//
// OpenGL's swap on Windows bypasses the desktop's compositor once a window covers its monitor (full screen, borderless):
// the driver shows the picture itself, which on an HDR desktop shows an SDR picture wrong (washed out, dimmed, or HDR
// turned off; VP2S report 201377, RTX 5080; Godot's OpenGL renderer has the same bug, its issue 98453). A flip-model
// swap chain tells Windows what the picture is (SDR, sRGB) in every mode, as Direct3D games do: windowed, borderless
// and full screen alike look right on an HDR desktop, and Windows' own features for games (Auto HDR, RTX HDR, variable
// refresh, independent flip) apply.
//
// The frame is drawn into the window's offscreen picture as before, copied into a Direct3D 11 texture shared with
// OpenGL (WGL_NV_DX_interop2, which NVIDIA, AMD and Intel drivers have), which Direct3D copies into the swap chain's
// buffer and presents. Anything missing or failing (the extension, Direct3D 11, a lock, a present: a removed device)
// and the window goes back to OpenGL's swap for the rest of the run. BOZO_PRESENT=gl: OpenGL's swap always (=dxgi:
// also for a hidden window, which otherwise keeps it: the tests).
#pragma once

struct SDL_Window;

namespace bozo::app
{
    class DxgiPresenter
    {
    public:
        DxgiPresenter() = default;
        DxgiPresenter(const DxgiPresenter &) = delete;
        DxgiPresenter &operator=(const DxgiPresenter &) = delete;
        ~DxgiPresenter() { shutdown(); }

        // With the window's OpenGL context current; `renderer` is its GL_RENDERER (the Direct3D adapter of that name).
        bool start(SDL_Window *window, const char *renderer);
        bool active() const { return m_impl != nullptr; }
        // The shared picture as a framebuffer of `width` x `height` (the swap chain resized when needed), locked for
        // OpenGL: 0 when it failed (the presenter is shut down: OpenGL's swap from then on). Rows top first (Direct3D's).
        unsigned begin(int width, int height);
        // Unlocks the picture, copies it into the swap chain and presents; interval 1: on the vsync (then waits, as OpenGL's swap with a
        // glFinish, until the monitor takes it), 0: at once (tearing where the system allows it). False when it failed.
        bool present(int interval);
        void shutdown();

    private:
        struct Impl;
        Impl *m_impl = nullptr;
    };
}
