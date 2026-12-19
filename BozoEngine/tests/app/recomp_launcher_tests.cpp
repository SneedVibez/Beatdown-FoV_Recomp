// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// RecompLauncher's variables (bozo/app/recomp_launcher.h): present only with RECOMPLAUNCHER=1, Big Picture and the
// controller read from RECOMPLAUNCHER_MODE and RECOMPLAUNCHER_PAD.
#include "bozo/app/recomp_launcher.h"

#include <cstdio>
#include <map>
#include <string>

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

    bozo::app::RecompLauncher parse(const std::map<std::string, std::string> &environment)
    {
        return bozo::app::parseRecompLauncher(
            [&environment](const char *name) -> const char *
            {
                const auto found = environment.find(name);
                return found == environment.end() ? nullptr : found->second.c_str();
            });
    }
}

int main()
{
    using bozo::app::PadStyle;

    const auto none = parse({});
    check(!none.present && !none.bigPicture && none.pad == PadStyle::Unknown, "no variables: not present");

    const auto stray = parse({{"RECOMPLAUNCHER_MODE", "bigpicture"}, {"RECOMPLAUNCHER_PAD", "xbox"}});
    check(!stray.present && !stray.bigPicture && stray.pad == PadStyle::Unknown, "without RECOMPLAUNCHER=1 the rest is ignored");

    const auto zero = parse({{"RECOMPLAUNCHER", "0"}});
    check(!zero.present, "RECOMPLAUNCHER=0: not present");

    const auto big = parse({{"RECOMPLAUNCHER", "1"},
                            {"RECOMPLAUNCHER_VERSION", "0.75.0-beta.1"},
                            {"RECOMPLAUNCHER_MODE", "bigpicture"},
                            {"RECOMPLAUNCHER_PAD", "playstation"}});
    check(big.present && big.version == "0.75.0-beta.1", "present, with its version");
    check(big.bigPicture, "bigpicture: Big Picture");
    check(big.pad == PadStyle::PlayStation, "playstation pad");

    const auto desktop = parse({{"RECOMPLAUNCHER", "1"}, {"RECOMPLAUNCHER_MODE", "desktop"}, {"RECOMPLAUNCHER_PAD", "xbox"}});
    check(desktop.present && !desktop.bigPicture && desktop.pad == PadStyle::Xbox, "desktop with an xbox pad");

    const auto odd = parse({{"RECOMPLAUNCHER", "1"}, {"RECOMPLAUNCHER_MODE", "tv"}, {"RECOMPLAUNCHER_PAD", "switch"}});
    check(odd.present && !odd.bigPicture && odd.pad == PadStyle::Unknown, "unknown values: desktop, unknown pad");

    if (g_failures)
        return 1;
    std::printf("recomp_launcher: all checks passed\n");
    return 0;
}
