// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// What a slow frame waited for: named waits on the game's thread and the state of the PC, for the frame stats
// (FramePacer, PS2X_FRAME_STATS=1). A frame mostly off the processor ("on CPU" low) waited; these say for what.
//
//   bozo::app::FrameWait wait(bozo::app::FrameWait::Files);   // the scope's wall time, if this is the game's thread
//
// A wait counts only on the thread that ends the frames (FramePacer::frameEnd marks it): a scope on a helper thread
// costs a thread-local test. Kinds a game names: Files (assets and saves read or written), Helpers (the game's own
// worker threads: it waits for their results), Renderer (a read-back from the window). What the scopes leave out of
// the time off the processor is the system's: page faults, or another program given the core.
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>

namespace bozo::app
{
class FrameWait
{
public:
    enum Kind : uint8_t { Files, Helpers, Renderer, kKinds };
    static constexpr const char *kNames[kKinds] = {"files", "helper threads", "renderer"};

    explicit FrameWait(Kind kind) noexcept : m_kind(kind)
    {
        if (gameThread())
            m_start = std::chrono::steady_clock::now();
    }
    ~FrameWait()
    {
        if (m_start != std::chrono::steady_clock::time_point{})
            totals()[m_kind] += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_start).count();
    }
    FrameWait(const FrameWait &) = delete;
    FrameWait &operator=(const FrameWait &) = delete;

    // The game's thread (FramePacer::frameEnd sets it on the thread calling it).
    static bool &gameThread() noexcept
    {
        static thread_local bool game = false;
        return game;
    }
    // Milliseconds waited by kind on the game's thread since it started (read and kept by the pacer, that thread only).
    static std::array<double, kKinds> &totals() noexcept
    {
        static thread_local std::array<double, kKinds> sums{};
        return sums;
    }

private:
    Kind m_kind;
    std::chrono::steady_clock::time_point m_start{};
};

// The PC at a point in time; two of them give a slice's busy share and page faults.
struct SystemSample
{
    uint64_t idle = 0, kernel = 0, user = 0; // all processors, 100 ns units (kernel includes idle)
    uint64_t pageFaults = 0;                 // this process's, hard and soft
    uint64_t freeMemory = 0;                 // bytes of physical memory available
    bool valid = false;

    static SystemSample now() noexcept; // frame_waits.cpp
    // "; PC busy 37%, 1200 page faults, 9.1 GB free" into `out` (empty if either sample is unknown).
    static void describe(const SystemSample &from, const SystemSample &to, char *out, size_t size) noexcept;
};
}
