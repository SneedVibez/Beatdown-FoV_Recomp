// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
#include "bozo/app/frame_waits.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace bozo::app
{
SystemSample SystemSample::now() noexcept
{
    SystemSample s;
#if defined(_WIN32)
    FILETIME idle{}, kernel{}, user{};
    const auto value = [](const FILETIME &t) { return uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime; };
    if (!GetSystemTimes(&idle, &kernel, &user))
        return s;
    s.idle = value(idle);
    s.kernel = value(kernel);
    s.user = value(user);
    PROCESS_MEMORY_COUNTERS memory{};
    memory.cb = sizeof memory;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof memory))
        s.pageFaults = memory.PageFaultCount;
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof status;
    if (GlobalMemoryStatusEx(&status))
        s.freeMemory = status.ullAvailPhys;
    s.valid = true;
#endif
    return s;
}

void SystemSample::describe(const SystemSample &from, const SystemSample &to, char *out, size_t size) noexcept
{
    if (size)
        *out = '\0';
    if (!from.valid || !to.valid || to.kernel + to.user <= from.kernel + from.user)
        return;
    const double total = double((to.kernel - from.kernel) + (to.user - from.user));
    const double busy = 1.0 - double(to.idle - from.idle) / total;
    std::snprintf(out, size, "; PC busy %.0f%%, %llu page faults, %.1f GB free", 100.0 * busy,
                  static_cast<unsigned long long>(to.pageFaults - from.pageFaults), double(to.freeMemory) / (1024.0 * 1024.0 * 1024.0));
}
}
