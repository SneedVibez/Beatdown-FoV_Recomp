// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target (docs/ps1-target.md): what lifted R3000A code sees. One guest CPU context, the PS1 memory map, the
// dispatcher. Memory map (psx-spx "Memory Map"): 2 MB RAM mirrored up to 8 MB in KUSEG/KSEG0/KSEG1, 1 KB scratchpad
// at 0x1F800000, I/O at 0x1F801000-0x1F802FFF (registers no library answer covers yet: logged, docs/ps1-target.md
// section 2). Lifted code is generated per game (tools/ps1/ps1_lift.py) and is global C++, hence the plain names.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

struct Ctx
{
    uint32_t r[32];
    uint32_t hi, lo;
    uint32_t pc;       // set only where the runtime needs it (syscall, break, logging)
    uint32_t fn;       // the guest function running (for logs)
    int32_t budget;    // checkpoints left before the runtime's next event check
    uint32_t ret;      // where the last guest return went (checked after each call: non-local returns)
    uint64_t gte_ops;
    uint64_t ticks;
};

using Fn = void (*)(Ctx *);
// Which guest function is running, for the logs (restored on return and on unwinding)
// and the ra each was entered with (to unwind a non-local return to the frame that expects it)
extern uint32_t g_fnStack[1024];
extern uint32_t g_raStack[1024];
extern uint32_t g_fnDepth;
// debugging: PS1_BREAK=addr logs registers (and the words they point to) when that function is entered
extern uint32_t g_breakFn;
void rt_break_hit(struct Ctx *c);
struct FnScope
{
    Ctx *c;
    uint32_t prev;
    FnScope(Ctx *ctx, uint32_t a) : c(ctx), prev(ctx->fn)
    {
        if (a == g_breakFn) rt_break_hit(ctx);
        c->fn = a;
        if (g_fnDepth < 1024) { g_fnStack[g_fnDepth] = a; g_raStack[g_fnDepth] = ctx->r[31]; }
        ++g_fnDepth;
    }
    ~FnScope()
    {
        c->fn = prev;
        --g_fnDepth;
    }
};
// Save states (runtime.cpp, docs/ps1-target.md "Save states"): while a loaded state's calls are entered again, each
// lifted function asks for its frame's key (the ra its callee was entered with) and goes to that call, which calls the
// next frame (the innermost: the saved state back, the call returning). A key the function does not have stops the run.
extern bool g_rtResume;
uint32_t rt_resume_key();
void rt_resume_call(Ctx *c);
void rt_resume_fail(Ctx *c);
// after a call returned to c->ret, not where it was expected: does an enclosing frame expect c->ret? (then unwind)
inline bool rt_ret_outer(const Ctx *c)
{
    for (int k = (int)(g_fnDepth < 1024 ? g_fnDepth : 1024) - 2; k >= 0; --k)
        if (g_raStack[k] == c->ret) return true;
    return false;
}
struct FuncEntry
{
    uint32_t addr;
    Fn fn;
    const uint32_t *resume = nullptr; // save states: the count, then the ra values its calls' callees are entered with
};

constexpr uint32_t kRamSize = 2u * 1024u * 1024u;
extern uint8_t g_ram[kRamSize];
extern uint8_t g_scratch[1024];

uint32_t io_read(uint32_t addr, int size);
void io_write(uint32_t addr, uint32_t v, int size);

inline uint8_t *host_ptr(uint32_t a)
{
    const uint32_t p = a & 0x1FFFFFFFu;
    if (p < 0x800000u)
        return g_ram + (p & (kRamSize - 1));
    if ((p & ~0x3FFu) == 0x1F800000u)
        return g_scratch + (p & 0x3FFu);
    return nullptr;
}

#define PS1_RD(T, NAME)                                                                                               \
    inline uint32_t NAME(uint32_t a)                                                                                   \
    {                                                                                                                  \
        if (uint8_t *p = host_ptr(a))                                                                                  \
        {                                                                                                              \
            T v;                                                                                                       \
            std::memcpy(&v, p, sizeof(T));                                                                             \
            return v;                                                                                                  \
        }                                                                                                              \
        return io_read(a, sizeof(T));                                                                                  \
    }
// debugging: PS1_WATCH=lo-hi (physical addresses) logs the stores that land in that range
extern uint32_t g_watchLo, g_watchLen;
void rt_watch(uint32_t a, uint32_t v, int size);
#define PS1_WR(T, NAME)                                                                                               \
    inline void NAME(uint32_t a, uint32_t v)                                                                           \
    {                                                                                                                  \
        if (uint8_t *p = host_ptr(a))                                                                                  \
        {                                                                                                              \
            if ((a & 0x1FFFFFFFu) - g_watchLo < g_watchLen) rt_watch(a, v, sizeof(T));                                 \
            T t = (T)v;                                                                                                \
            std::memcpy(p, &t, sizeof(T));                                                                             \
            return;                                                                                                    \
        }                                                                                                              \
        io_write(a, v, sizeof(T));                                                                                     \
    }
PS1_RD(uint8_t, rd8)
PS1_RD(uint16_t, rd16)
PS1_RD(uint32_t, rd32)
PS1_WR(uint8_t, wr8)
PS1_WR(uint16_t, wr16)
PS1_WR(uint32_t, wr32)

// Unaligned word access (little-endian: lwl fills the high bytes, lwr the low ones)
inline uint32_t rt_lwl(uint32_t a, uint32_t old)
{
    const uint32_t w = rd32(a & ~3u), k = a & 3u;
    const uint32_t sh = (3 - k) * 8;
    return k == 3 ? w : (old & (0xFFFFFFFFu >> ((k + 1) * 8))) | (w << sh);
}
inline uint32_t rt_lwr(uint32_t a, uint32_t old)
{
    const uint32_t w = rd32(a & ~3u), k = a & 3u;
    return k == 0 ? w : (old & ~(0xFFFFFFFFu >> (k * 8))) | (w >> (k * 8));
}
inline void rt_swl(uint32_t a, uint32_t v)
{
    const uint32_t k = a & 3u, w = rd32(a & ~3u);
    const uint32_t keep = k == 3 ? 0u : (0xFFFFFFFFu << ((k + 1) * 8));
    wr32(a & ~3u, (w & keep) | (v >> ((3 - k) * 8)));
}
inline void rt_swr(uint32_t a, uint32_t v)
{
    const uint32_t k = a & 3u, w = rd32(a & ~3u);
    const uint32_t keep = k == 0 ? 0u : (0xFFFFFFFFu >> ((4 - k) * 8));
    wr32(a & ~3u, (w & keep) | (v << (k * 8)));
}

// R3000A division: no exception; division by zero and the 0x80000000 / -1 case give fixed results.
inline void rt_div(Ctx *c, uint32_t s, uint32_t t)
{
    const int32_t a = (int32_t)s, b = (int32_t)t;
    if (b == 0) { c->lo = a >= 0 ? 0xFFFFFFFFu : 1u; c->hi = s; }
    else if (s == 0x80000000u && b == -1) { c->lo = 0x80000000u; c->hi = 0; }
    else { c->lo = (uint32_t)(a / b); c->hi = (uint32_t)(a % b); }
}
inline void rt_divu(Ctx *c, uint32_t s, uint32_t t)
{
    if (t == 0) { c->lo = 0xFFFFFFFFu; c->hi = s; }
    else { c->lo = s / t; c->hi = s % t; }
}

// Control flow and services
void rt_call(Ctx *c, uint32_t target); // a call (jal to an address with no function, jalr, BIOS vectors)
void rt_jump(Ctx *c, uint32_t target); // a jump leaving the function: a tail call
void rt_events(Ctx *c);                // VSync and interrupts, when the budget runs out
inline void rt_tick(Ctx *c)
{
    ++c->ticks;
    if (--c->budget <= 0)
        rt_events(c);
}
void rt_syscall(Ctx *c);
void rt_break(Ctx *c, uint32_t code);
uint32_t rt_mfc0(Ctx *c, uint32_t r);
void rt_mtc0(Ctx *c, uint32_t r, uint32_t v);
void rt_rfe(Ctx *c);
void rt_log(const char *fmt, ...);

// GTE (gte.cpp)
uint32_t gte_read_data(Ctx *c, uint32_t r);
void gte_write_data(Ctx *c, uint32_t r, uint32_t v);
uint32_t gte_read_ctrl(Ctx *c, uint32_t r);
void gte_write_ctrl(Ctx *c, uint32_t r, uint32_t v);
void gte_command(Ctx *c, uint32_t cmd);
void gte_reset();
uint32_t gte_state_hash();

// Native answers to guest functions: a port binds its game's library functions by address (bozo/ps1/ps1.h); rt_call
// answers a bound address before any lifted code.
void rt_override(uint32_t addr, Fn fn, const char *name);

// A code module lifted at offset 0 (tools/ps1/ps1_lift_module.py): found at run time where the game calls it
struct ModuleDesc
{
    const char *name;
    uint32_t size;
    const FuncEntry *table; // by offset
    unsigned count;
    const uint32_t (*ident)[2]; // (offset, word) the unrelocated code must show
    unsigned nident;
    uint32_t *base;             // MB in the generated code
    const uint32_t *routed = nullptr; // offsets its calls reach through the dispatcher (the lift's externals)
    unsigned nrouted = 0;
};
void rt_register_module(const ModuleDesc *m);
