// Beat Down on BozoEngine: what the port's files share.
#pragma once
#include "bozo/context.h"
#include "bozo/port.h"
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace bozo::host { class FreeHost; }
namespace bozo::ee { class Dispatcher; }

namespace bd
{
    extern bozo::host::FreeHost *g_host;
    extern bozo::ee::Dispatcher *g_dispatcher;
    void install(bozo::port::Registry &r);
    void frameDone(uint64_t frame);
    void report();
    bool loadingScreen(); // the frame that just ended drew "NOW LOADING..." and nothing in 3D

    // The game starting its own program again (LoadExecPS2: the pause menu's quit), answered inside the process: the
    // run ends, and bd_main.cpp starts the next one in the same window with the arguments the game gave.
    // beginRun before install, each run: this run's host, and what the ended run asked for becomes this run's start.
    void beginRun(bozo::host::FreeHost &host, bozo::ee::Dispatcher &dispatcher);
    // After the run: its vblanks join the session's. True when the game asked to be started again.
    bool endRun();
    // The arguments this run was started with, argv[0] first (empty: the first start, as from the disc).
    const std::vector<std::string> &arguments();
    // Display refreshes since the process started, over every run: the clock of the scripted pad and of the test tools.
    uint64_t sessionVblanks();

    constexpr uint32_t kGp = 0x604bf0u;
    // An override's return to its caller.
    inline void leave(R5900Context *ctx, int32_t value)
    {
        setReturnS32(ctx, value);
        ctx->pc = getRegU32(ctx, 31);
    }
    inline void leave(R5900Context *ctx) { ctx->pc = getRegU32(ctx, 31); }
}
