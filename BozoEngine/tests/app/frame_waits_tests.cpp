// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// What a slow frame waited for (bozo/app/frame_waits.h): a FrameWait counts its wall time only on the thread that ends
// the frames; the PC sample describes a slice (busy share, page faults, memory free) on Windows.
#include "bozo/app/frame_pacer.h"
#include "bozo/app/frame_waits.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

namespace
{
    int g_failures = 0;

    void check(bool ok, const char *what)
    {
        if (!ok)
        {
            std::fprintf(stderr, "FAIL: %s\n", what);
            ++g_failures;
        }
    }
}

int main()
{
    using bozo::app::FrameWait;
    // Before any frame end this thread is not the game's: nothing counts.
    {
        FrameWait wait(FrameWait::Files);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(FrameWait::totals()[FrameWait::Files] == 0.0, "a wait off the game's thread counts nothing");

    bozo::app::FramePacer pacer;
    pacer.setPaced(false);
    pacer.frameEnd();
    check(FrameWait::gameThread(), "frameEnd marks its thread as the game's");
    {
        FrameWait wait(FrameWait::Helpers);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const double helpers = FrameWait::totals()[FrameWait::Helpers];
    check(helpers >= 9.0 && helpers < 1000.0, "a wait on the game's thread counts its wall time");
    check(FrameWait::totals()[FrameWait::Files] == 0.0, "another kind is untouched");

    // Another thread's waits stay its own (thread-local), and it is not the game's.
    std::thread helper([]
                       {
                           FrameWait wait(FrameWait::Renderer);
                           std::this_thread::sleep_for(std::chrono::milliseconds(2));
                           check(!FrameWait::gameThread(), "a helper thread is not the game's");
                       });
    helper.join();
    check(FrameWait::totals()[FrameWait::Renderer] == 0.0, "a helper's wait does not reach the game's totals");

    const auto from = bozo::app::SystemSample::now();
    volatile double spin = 0.0;
    for (int i = 0; i < 2000000; ++i)
        spin = spin + i;
    const auto to = bozo::app::SystemSample::now();
    char text[96];
    bozo::app::SystemSample::describe(from, to, text, sizeof text);
#if defined(_WIN32)
    check(from.valid && to.valid, "the PC can be sampled");
    check(to.freeMemory > 0u, "free memory is known");
    check(std::strstr(text, "; PC busy ") == text || text[0] == '\0', "the slice reads as the PC's state");
#else
    check(text[0] == '\0', "no PC sample off Windows: nothing printed");
#endif
    bozo::app::SystemSample unknown;
    bozo::app::SystemSample::describe(unknown, to, text, sizeof text);
    check(text[0] == '\0', "an unknown sample prints nothing");

    if (g_failures)
        return 1;
    std::puts("frame waits tests passed");
    return 0;
}
