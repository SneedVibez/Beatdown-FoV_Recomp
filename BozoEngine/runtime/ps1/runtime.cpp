// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target's runtime (docs/ps1-target.md): the dispatcher (non-local returns, code modules), the kernel's
// A0/B0/C0 functions answered natively, events, interrupts and the VBlank, the register stand-ins no library answers
// yet (each access logged once), the per-frame record, and run(). No BIOS image is used.
#include "bozo/ps1/ps1.h"
#include "disc.h"
#include "internal.h"
#include "bozo/ps1/scene.h"
#include "bozo/state.h"
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

uint8_t g_ram[kRamSize];
uint32_t g_fnStack[1024];
uint32_t g_raStack[1024];
uint32_t g_fnDepth = 0;
bool g_rtResume = false;
uint8_t g_scratch[1024];

namespace
{
    struct StopRun { int code; };
    struct ProgramSwitch { std::string name; uint32_t sp; }; // the BIOS's LoadExec
    struct ExceptionReturn {};
    struct LongJump { uint32_t buf; uint32_t value; };
    struct LoadState {}; // a save state to load: run() takes it from g_loadArchive

    FILE *g_log = stderr;
    std::string g_outDir;
    uint32_t g_frameLimit = 0;
    const FuncEntry *g_table = nullptr; // the lifted executable (bozo::ps1::Program)
    unsigned g_tableSize = 0;
    uint32_t g_textLo = 0, g_textHi = 0;
    const bozo::ps1::Options *g_options = nullptr;
    bozo::ps1::LibpressData g_libpress; // the running program's
    std::atomic<uint64_t> g_vblanks{0};
    std::vector<uint32_t> g_picture(1024 * 512);
    int32_t g_ticksPerFrame = 20000;
    uint32_t g_frame = 0;
    uint32_t g_lastVSync = 0;   // the VBlank count at the last VSync (native::VSync)
    uint64_t g_vsyncTicks = 0;  // the checkpoints then

    // cop0
    uint32_t g_sr = 0, g_cause = 0, g_epc = 0;
    // interrupts
    uint32_t g_istat = 0, g_imask = 0;
    bool g_inIrq = false;
    // BIOS state
    uint32_t g_hook = 0;                       // HookEntryInt buffer
    std::map<uint32_t, std::vector<uint32_t>> g_irqChains; // priority -> structs
    struct Event { uint32_t cls, spec, mode, func; bool enabled, ready; };
    std::vector<Event> g_events;
    uint32_t g_padBuf[2] = {0, 0}, g_padSize[2] = {0, 0};
    bool g_padStarted = false;
    uint32_t g_randSeed = 0x24040001u;
    // DMA
    uint32_t g_dma[7][3]; // MADR, BCR, CHCR
    uint32_t g_dpcr = 0x07654321u, g_dicr = 0;
    // GPU
    uint32_t g_gpustat = 0x1C802000u; // ready for commands, DMA and VRAM reads (no GPU timing: always ready)
    std::vector<uint32_t> g_gp0;   // the current packet
    uint32_t g_gp0Need = 0, g_imageWords = 0;
    struct GpuFrameStats { uint32_t words = 0, polys = 0, rects = 0, lines = 0, fills = 0, loads = 0, env = 0, otags = 0; } g_gs;
    FILE *g_gpuDump = nullptr;
    uint32_t g_gpuDumpFrames = 0, g_gpuDumpHeader = 0;
    std::set<uint32_t> g_gpuDumpExtra;
    std::set<uint32_t> g_pngFrames; // PS1_PNG
    std::set<uint32_t> g_ramDumpFrames; // PS1_RAMDUMP
    uint32_t g_sceneDumpFrame = 0;  // PS1_SCENEDUMP
    bool g_vramPng = false;         // PS1_VRAMPNG=1
    uint32_t g_firstDrawFrame = 0;
    FILE *g_frames = nullptr;
    // other I/O: remembered values
    std::map<uint32_t, uint32_t> g_ioMem;
    std::set<uint64_t> g_ioSeen;
    // Root counters 0-2 (psx-spx "Timers"). Time here is checkpoints: a VBlank every g_ticksPerFrame of them (or
    // sooner, VSync), a counter's clock counting its units of the VBlank's 1/60 s evenly over the frame's checkpoints:
    // the system clock (564,480 a VBlank), a counter 2's eighth of it, counter 1's lines (263) or counter 0's dots
    // (320 pixels wide). A counter's interrupt, at its target (mode bit 4) or at 0xFFFF (bit 5; with both, the target),
    // once or repeated (bit 6), raises its I_STAT bit (4-6) at its time: the checkpoint budget runs out there, and a
    // VBlank first raises those the frame had left. The sync modes (bits 0-2) are not followed.
    struct RootCounter
    {
        uint16_t mode = 0, target = 0;
        uint64_t start = 0;  // the clock (checkpoints) its value was 0 at
        uint64_t fired = 0;  // its interrupts raised since its mode was written
        uint16_t reached = 0; // mode bits 11 / 12 since the mode was last read
    };
    RootCounter g_counters[3];
    uint64_t g_vblankTicks = 0, g_vblankClock = 0; // the checkpoints and the clock at the last VBlank
    Ctx *g_ctx = nullptr;

    std::map<uint32_t, std::pair<Fn, const char *>> g_overrides;
    struct ModuleOverride
    {
        std::string module;
        uint32_t offset;
        Fn fn;
        const char *name;
    };
    std::vector<ModuleOverride> g_moduleOverrides; // bozo::ps1::bindModule

    // Save states (docs/ps1-target.md "Save states")
    int g_nativeDepth = 0; // natives (BIOS calls, bound functions) running: a state is saved inside VSync's alone
    struct NativeScope
    {
        NativeScope() { ++g_nativeDepth; }
        ~NativeScope() { --g_nativeDepth; }
    };
    struct StateAsk
    {
        bool load = false;
        std::string path;
        bozo::ps1::StateDone done;
        int tries = 0;
    };
    std::mutex g_stateMutex;
    std::deque<StateAsk> g_stateAsks;
    std::atomic<bool> g_stateAsked{false};
    // The calls a state was saved in, outermost first: each frame's function, the ra it was entered with, and the key
    // of the call it was in (the ra its callee was entered with; the innermost's: VSync's)
    struct ResumeFrame { uint32_t fn, ra, key; };
    std::vector<ResumeFrame> g_plan;
    Ctx g_resumeCtx;                                     // the registers at the end of that VSync
    std::unique_ptr<bozo::state::Archive> g_loadArchive; // a state read, for run() to load
    StateAsk g_loadAsk;
    size_t g_programIndex = 0;                           // the program running (run()'s programs)
    const std::vector<bozo::ps1::Program> *g_programs = nullptr;

    std::vector<const ModuleDesc *> &modules()
    {
        static std::vector<const ModuleDesc *> m;
        return m;
    }
    const ModuleDesc *g_active = nullptr; // the module whose base is set and still matches

    uint32_t phys(uint32_t a) { return a & 0x1FFFFFu; }

    bool module_matches(const ModuleDesc *m, uint32_t base)
    {
        for (unsigned k = 0; k < m->nident; ++k)
            if (rd32(base + m->ident[k][0]) != m->ident[k][1])
                return false;
        return true;
    }
    // a call into a lifted module: the active one's range, or a module recognised at its entry (offset 0)
    const FuncEntry *find_module(uint32_t a)
    {
        auto lookup = [](const ModuleDesc *m, uint32_t off) -> const FuncEntry * {
            const FuncEntry *b = m->table, *e = m->table + m->count;
            const FuncEntry *it = std::lower_bound(b, e, off, [](const FuncEntry &f, uint32_t v) { return f.addr < v; });
            return (it != e && it->addr == off) ? it : nullptr;
        };
        if (g_active)
        {
            const uint32_t base = *g_active->base;
            if (phys(a) >= phys(base) && phys(a) < phys(base) + g_active->size)
            {
                if (phys(a) == phys(base) && !module_matches(g_active, base))
                    g_active = nullptr; // another module loaded there
                else
                    return lookup(g_active, phys(a) - phys(base));
            }
        }
        for (const ModuleDesc *m : modules())
            if (module_matches(m, a))
            {
                *m->base = a;
                g_active = m;
                rt_log("module %s recognised at %08x (%u bytes, %u entries)", m->name, a, m->size, m->count);
                return lookup(m, 0);
            }
        return nullptr;
    }

    const FuncEntry *find(uint32_t a)
    {
        if ((a & 0x1FFFFFFFu) < 0x800000u) a = 0x80000000u | (a & 0x1FFFFFu); // RAM through any segment
        if (a < g_textLo || a >= g_textHi) return nullptr;
        const FuncEntry *b = g_table, *e = g_table + g_tableSize;
        const FuncEntry *it = std::lower_bound(b, e, a, [](const FuncEntry &f, uint32_t v) { return f.addr < v; });
        return (it != e && it->addr == a) ? it : nullptr;
    }

    void stop(int code) { throw StopRun{code}; }

    uint32_t fnv(const uint8_t *p, size_t n, uint32_t h = 2166136261u)
    {
        for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 16777619u;
        return h;
    }

    std::string guest_string(uint32_t a)
    {
        std::string s;
        for (uint32_t i = 0; i < 1024; ++i)
        {
            const uint8_t ch = (uint8_t)rd8(a + i);
            if (!ch) break;
            s += (char)ch;
        }
        return s;
    }

    // printf with guest arguments: a0 the format, then a1..a3, then the stack (sp + 16...)
    std::string guest_printf(Ctx *c, uint32_t fmtAddr, int firstArg)
    {
        const std::string fmt = guest_string(fmtAddr);
        int arg = firstArg;
        auto next = [&]() -> uint32_t {
            uint32_t v = arg < 4 ? c->r[4 + arg] : rd32(c->r[29] + 4u * arg);
            ++arg;
            return v;
        };
        std::string out;
        for (size_t i = 0; i < fmt.size(); ++i)
        {
            if (fmt[i] != '%') { out += fmt[i]; continue; }
            size_t j = i + 1;
            while (j < fmt.size() && std::strchr("-+ #0123456789.lh", fmt[j])) ++j;
            if (j >= fmt.size()) break;
            std::string spec = fmt.substr(i, j - i);
            spec.erase(std::remove(spec.begin(), spec.end(), 'l'), spec.end());
            spec.erase(std::remove(spec.begin(), spec.end(), 'h'), spec.end());
            char buf[512];
            const char conv = fmt[j];
            if (conv == '%') out += '%';
            else if (conv == 's') { std::snprintf(buf, sizeof buf, (spec + "s").c_str(), guest_string(next()).c_str()); out += buf; }
            else if (conv == 'c') { out += (char)next(); }
            else if (std::strchr("dixXuop", conv)) { std::snprintf(buf, sizeof buf, (spec + conv).c_str(), next()); out += buf; }
            else out += spec + conv;
            i = j;
        }
        return out;
    }

    // ---- GPU: GP0 packets are recorded, nothing is drawn ---------------------------------------------------------
    uint32_t gp0_size(uint32_t w)
    {
        const uint32_t cmd = w >> 24;
        if (cmd >= 0x20 && cmd < 0x40)
        {
            const uint32_t n = (cmd & 8) ? 4 : 3, tex = (cmd & 4) ? 1 : 0, gour = (cmd & 0x10) ? 1 : 0;
            return 1 + n * (1 + tex) + (gour ? n - 1 : 0);
        }
        if (cmd >= 0x40 && cmd < 0x60)
            return (cmd & 8) ? 0xFFFF : ((cmd & 0x10) ? 4 : 3); // polylines: until the terminator
        if (cmd >= 0x60 && cmd < 0x80)
            return 2 + ((cmd & 4) ? 1 : 0) + (((cmd >> 3) & 3) == 0 ? 1 : 0);
        if (cmd >= 0x80 && cmd < 0xA0) return 4;
        if (cmd >= 0xA0 && cmd < 0xC0) return 3;
        if (cmd >= 0xC0 && cmd < 0xE0) return 3;
        if (cmd == 0x02) return 3;
        return 1;
    }
    void gp0_packet(const std::vector<uint32_t> &p)
    {
        const uint32_t cmd = p[0] >> 24;
        if (cmd >= 0x20 && cmd < 0x40) ++g_gs.polys;
        else if (cmd >= 0x40 && cmd < 0x60) ++g_gs.lines;
        else if (cmd >= 0x60 && cmd < 0x80) ++g_gs.rects;
        else if (cmd == 0x02) ++g_gs.fills;
        else if (cmd >= 0xA0 && cmd < 0xC0) ++g_gs.loads;
        else if (cmd >= 0xE1 && cmd <= 0xE6) ++g_gs.env;
        if ((cmd >= 0x20 && cmd < 0x80) && !g_firstDrawFrame)
        {
            g_firstDrawFrame = g_frame ? g_frame : 1;
            rt_log("first draw primitive: GP0 %08x in frame %u", p[0], g_frame);
        }
        // the first 8 frames that draw, and the frames PS1_GP0FRAMES lists
        const uint32_t cur = g_frame + 1;
        if (g_gpuDump && (g_gpuDumpFrames < 8 || g_gpuDumpExtra.count(cur)))
        {
            if (g_gpuDumpHeader != cur)
            {
                g_gpuDumpHeader = cur;
                if (g_gpuDumpExtra.count(cur) == 0) ++g_gpuDumpFrames;
                std::fprintf(g_gpuDump, "frame %u\n", cur);
            }
            std::fprintf(g_gpuDump, "  ");
            for (size_t i = 0; i < p.size() && i < 16; ++i) std::fprintf(g_gpuDump, "%08x ", p[i]);
            std::fprintf(g_gpuDump, "\n");
        }
    }
    void gp0_word(uint32_t w)
    {
        ++g_gs.words;
        if (g_imageWords)
        {
            --g_imageWords;
            gpu_image_word(w);
            return;
        }
        g_gp0.push_back(w);
        if (g_gp0.size() == 1)
            g_gp0Need = gp0_size(w);
        if (g_gp0Need == 0xFFFF)
        {
            if (g_gp0.size() > 2 && (w & 0xF000F000u) == 0x50005000u)
                g_gp0Need = (uint32_t)g_gp0.size();
            else
                return;
        }
        if (g_gp0.size() < g_gp0Need)
            return;
        const uint32_t cmd = g_gp0[0] >> 24;
        if (cmd >= 0xA0 && cmd < 0xC0) // CPU to VRAM: the image data follows
        {
            const uint32_t wh = g_gp0[2];
            const uint32_t w2 = ((wh & 0xFFFF) - 1) % 1024 + 1, h2 = ((wh >> 16) - 1) % 512 + 1;
            g_imageWords = (w2 * h2 + 1) / 2;
        }
        gp0_packet(g_gp0);
        gpu_packet(g_gp0.data(), g_gp0.size());
        g_gp0.clear();
    }

    // A GPU register (GP0, GP1, GPUREAD, GPUSTAT) or the GPU's DMA reached: libgpu's driver is answered natively, so
    // nothing should. Counted (the run's last line) and logged the first times.
    uint64_t g_gpuRegisterAccesses = 0;
    void gpu_register_error(const char *what, uint32_t a, uint32_t v)
    {
        if (g_gpuRegisterAccesses++ >= 8) return;
        std::string calls;
        char b[16];
        for (uint32_t k = g_fnDepth > 4 ? g_fnDepth - 4 : 0; k < g_fnDepth && k < 1024; ++k)
        {
            std::snprintf(b, sizeof b, " %08x", g_fnStack[k]);
            calls += b;
        }
        rt_log("ERROR: %s %08x (value %08x) reached: libgpu's driver should answer this; calls%s", what, a, v, calls.c_str());
    }

    // ---- DMA: transfers complete at once ------------------------------------------------------------------------
    void raise_irq(int bit) { g_istat |= 1u << bit; }

    // ---- root counters ----------------------------------------------------------------------------------------------
    uint64_t clock_now(const Ctx *c) { return g_vblankClock + (c->ticks - g_vblankTicks); }
    uint64_t counter_rate(int n, uint16_t mode) // its units a VBlank
    {
        const uint32_t source = (mode >> 8) & 3u;
        if (n == 0) return (source & 1u) ? 111860u : 564480u;
        if (n == 1) return (source & 1u) ? 263u : 564480u;
        return (source & 2u) ? 70560u : 564480u;
    }
    uint64_t counter_units(int n, uint64_t clock) // units counted at clock
    {
        const RootCounter &rc = g_counters[n];
        return clock <= rc.start ? 0 : (clock - rc.start) * counter_rate(n, rc.mode) / (uint64_t)g_ticksPerFrame;
    }
    uint64_t counter_period(const RootCounter &rc) { return (rc.mode & 8u) ? (uint64_t)rc.target + 1u : 0x10000u; }
    // its k-th interrupt's clock (~0: none)
    uint64_t counter_event(int n, uint64_t k)
    {
        const RootCounter &rc = g_counters[n];
        if (!(rc.mode & 0x30u) || (!(rc.mode & 0x40u) && k > 0)) return ~0ull;
        const uint64_t first = (rc.mode & 0x10u) ? rc.target : 0xFFFFu;
        if (!(rc.mode & 0x10u) && (rc.mode & 8u) && rc.target < 0xFFFFu) return ~0ull; // reset before 0xFFFF
        const uint64_t unit = first + k * counter_period(rc), rate = counter_rate(n, rc.mode);
        return rc.start + (unit * (uint64_t)g_ticksPerFrame + rate - 1) / rate;
    }
    uint64_t next_counter_event(int &which)
    {
        uint64_t next = ~0ull;
        which = -1;
        for (int n = 0; n < 3; ++n)
            if (const uint64_t at = counter_event(n, g_counters[n].fired); at < next)
            {
                next = at;
                which = n;
            }
        return next;
    }
    // the checkpoints to the next VBlank or counter interrupt
    void set_budget(Ctx *c)
    {
        const uint64_t now = clock_now(c), since = c->ticks - g_vblankTicks;
        int64_t budget = since < (uint64_t)g_ticksPerFrame ? (int64_t)g_ticksPerFrame - (int64_t)since : 1;
        int which;
        const uint64_t next = next_counter_event(which);
        if (next != ~0ull) budget = std::min<int64_t>(budget, next > now ? (int64_t)(next - now) : 1);
        c->budget = (int32_t)std::max<int64_t>(budget, 1);
    }
    void deliver_irq(Ctx *c);
    // the counters' interrupts due by clock `until`, each raised and delivered in turn (at most 256 a call: a counter
    // faster than that has the rest dropped)
    void fire_counters(Ctx *c, uint64_t until)
    {
        for (int k = 0; k < 256; ++k)
        {
            int n;
            const uint64_t at = next_counter_event(n);
            if (n < 0 || at > until) return;
            RootCounter &rc = g_counters[n];
            ++rc.fired;
            rc.reached |= (rc.mode & 0x10u) ? 0x800u : 0x1000u;
            raise_irq(4 + n);
            deliver_irq(c);
        }
        for (int n = 0; n < 3; ++n) // dropped
            while (counter_event(n, g_counters[n].fired) <= until) ++g_counters[n].fired;
        static bool logged = false;
        if (!logged) rt_log("root counters: more than 256 interrupts between two checks, the rest dropped (logged once)");
        logged = true;
    }
    uint32_t counter_read(int n, int reg)
    {
        RootCounter &rc = g_counters[n];
        if (reg == 0) return (uint32_t)((g_ctx ? counter_units(n, clock_now(g_ctx)) : 0) % counter_period(rc)) & 0xFFFFu;
        if (reg == 2) return rc.target;
        const uint32_t v = rc.mode | 0x400u | rc.reached; // bit 10: no interrupt request pending
        rc.reached = 0;
        return v;
    }
    void counter_write(int n, int reg, uint32_t v)
    {
        RootCounter &rc = g_counters[n];
        const uint64_t now = g_ctx ? clock_now(g_ctx) : 0;
        if (reg == 0) // the value: counted from there
            rc.start = now - std::min<uint64_t>(now, (uint64_t)(v & 0xFFFFu) * (uint64_t)g_ticksPerFrame / counter_rate(n, rc.mode));
        else if (reg == 1) // the mode: the value back to 0, its interrupts afresh
        {
            rc.mode = (uint16_t)(v & 0x3FFu);
            rc.start = now;
            rc.fired = 0;
            rc.reached = 0;
            if (rc.mode & 0x30u) rt_log("root counter %d: mode %03x target %04x (interrupts on)", n, rc.mode, rc.target);
        }
        else
            rc.target = (uint16_t)(v & 0xFFFFu);
        if (reg != 1) // the interrupts already past (at the new target or value) are not raised
        {
            rc.fired = 0;
            while (counter_event(n, rc.fired) <= now) ++rc.fired;
        }
        if (g_ctx) set_budget(g_ctx);
    }
}

// A channel's transfer ended (a DMA started here, or a library's transfer answered natively): its interrupt, as DICR
// enables it.
void dma_complete(int ch)
{
    if (g_dicr & (1u << (16 + ch)))
    {
        g_dicr |= 1u << (24 + ch);
        if ((g_dicr & 0x800000u))
        {
            g_dicr |= 0x80000000u;
            raise_irq(3);
        }
    }
}

namespace
{
    void dma_start(int ch)
    {
        uint32_t &madr = g_dma[ch][0], bcr = g_dma[ch][1], &chcr = g_dma[ch][2];
        if (ch == 2 || ch == 6) // the GPU's and the ordering tables': libgpu's driver is answered natively (libgpu.cpp)
            gpu_register_error("DMA", 0x1F801080u + 16u * ch, chcr);
        else if (ch == 4) // the SPU's: blocks of BCR's low half in words, its high half of them (psx-spx "DMA Channels")
        {
            const uint32_t size = bcr & 0xFFFFu, blocks = bcr >> 16;
            const uint32_t words = ((chcr >> 9) & 3u) == 0 ? (size ? size : 0x10000u) : size * (blocks ? blocks : 1u);
            spu_dma(madr, words, (chcr & 1u) != 0);
            madr += words * 4u;
        }
        else
        {
            const uint64_t key = 0x1000000000ull | ch;
            if (g_ioSeen.insert(key).second)
                rt_log("DMA%d started (chcr %08x madr %08x bcr %08x) in fn %08x: completed with no transfer", ch, chcr, madr, bcr, 0);
        }
        chcr &= ~0x01000000u & ~0x10000000u;
        dma_complete(ch);
    }

    // ---- interrupts and VSync -------------------------------------------------------------------------------------
    bool irq_enabled() { return (g_sr & 1u) && (g_sr & 0x400u); }

    void run_guest(Ctx *c, uint32_t at) { rt_call(c, at); }

    void deliver_irq(Ctx *c)
    {
        if (g_inIrq || !(g_istat & g_imask) || !irq_enabled())
            return;
        // The kernel's own timer handlers (psx-spx "BIOS Events"): a root counter's interrupt delivers its event
        // (class F2000000h + n, EvSpINT), and is acknowledged when an event of that class is open
        for (int n = 0; n < 3; ++n)
            if (g_istat & g_imask & (1u << (4 + n)))
            {
                const uint32_t cls = 0xF2000000u | (uint32_t)n;
                rt_deliver_event(c, cls, 0x0002u);
                for (const Event &e : g_events)
                    if (e.cls == cls && e.enabled) g_istat &= ~(1u << (4 + n));
            }
        if (!(g_istat & g_imask)) return;
        g_inIrq = true;
        const Ctx saved = *c;
        const uint32_t savedSr = g_sr;
        g_epc = c->pc;
        g_sr = (g_sr & ~0x3Fu) | ((g_sr << 2) & 0x3Cu); // push the interrupt-enable stack: interrupts off
        try
        {
            if (g_hook)
            {
                // the BIOS jumps to the hook buffer as longjmp would: ra, sp, fp, s0-s7, gp from the buffer
                c->r[31] = rd32(g_hook + 0);
                c->r[29] = rd32(g_hook + 4);
                c->r[30] = rd32(g_hook + 8);
                for (int i = 0; i < 8; ++i) c->r[16 + i] = rd32(g_hook + 12 + 4 * i);
                c->r[28] = rd32(g_hook + 44);
                c->r[2] = 1;
                run_guest(c, c->r[31]);
            }
            else
            {
                for (auto &[prio, list] : g_irqChains)
                    for (uint32_t s : list)
                    {
                        const uint32_t first = rd32(s + 8), second = rd32(s + 4);
                        if (!first) continue;
                        c->r[29] = saved.r[29] - 0x100;
                        c->r[31] = 0;
                        run_guest(c, first);
                        if (c->r[2] && second)
                        {
                            c->r[4] = c->r[2];
                            run_guest(c, second);
                        }
                    }
            }
        }
        catch (const ExceptionReturn &)
        {
        }
        *c = saved;
        g_sr = savedSr;
        g_inIrq = false;
    }

    // PS1_PAD="from-to:mask,..." holds buttons on port 1 over frame ranges. mask bits (psx-spx "Controllers"):
    // 0001 Select, 0008 Start, 0010 Up, 0020 Right, 0040 Down, 0080 Left, 0100 L2, 0200 R2, 0400 L1, 0800 R1,
    // 1000 Triangle, 2000 Circle, 4000 Cross, 8000 Square
    struct PadPress { uint32_t from, to, mask; };
    std::vector<PadPress> g_padScript;

    // PS1_POKE="frame:address=value,...": a RAM word written at that frame's VBlank, before the game's handlers run (a
    // test reaching a scene directly, e.g. a game's start-level variable). Hex address and value, decimal frame.
    struct Poke { uint32_t frame, address, value; };
    std::vector<Poke> g_pokes;

    void poke_vblank()
    {
        for (const Poke &p : g_pokes)
            if (g_frame == p.frame)
            {
                wr32(p.address, p.value);
                rt_log("poke: %08x <- %08x", p.address, p.value);
            }
    }

    void pad_vblank()
    {
        uint32_t held = 0;
        for (const PadPress &p : g_padScript)
            if (g_frame >= p.from && g_frame <= p.to) held |= p.mask;
        if (g_options && g_options->pad)
            held |= g_options->pad(g_frame);
        for (int k = 0; k < 2; ++k)
            if (g_padStarted && g_padBuf[k])
            {
                wr8(g_padBuf[k] + 0, k == 0 ? 0x00 : 0xFF); // port 1: a digital pad; port 2: none
                wr8(g_padBuf[k] + 1, 0x41);
                wr8(g_padBuf[k] + 2, k == 0 ? ~held & 0xFF : 0xFF);        // buttons are active low
                wr8(g_padBuf[k] + 3, k == 0 ? ~(held >> 8) & 0xFF : 0xFF);
            }
    }

    void end_frame(Ctx *c)
    {
        ++g_frame;
        const uint32_t ramHash = fnv(g_ram, kRamSize);
        if (g_frames)
            std::fprintf(g_frames, "frame %u ram %08x scratch %08x gte %08x gp0words %u polys %u rects %u lines %u fills %u loads %u otags %u gteops %llu ticks %llu fn %08x vram %08x audio %016llx\n",
                         g_frame, ramHash, fnv(g_scratch, sizeof g_scratch), gte_state_hash(), g_gs.words, g_gs.polys, g_gs.rects,
                         g_gs.lines, g_gs.fills, g_gs.loads, g_gs.otags, (unsigned long long)c->gte_ops,
                         (unsigned long long)c->ticks, c->fn, gpu_vram_hash(),
                         (unsigned long long)spu_audio_hash());
        // PS1_PNG="201,451": the display area at these frames' VSync (and PS1_VRAMPNG: all of VRAM), scratch only
        if (g_pngFrames.count(g_frame))
        {
            char name[64];
            std::snprintf(name, sizeof name, "/frame_%04u.png", g_frame);
            gpu_write_png((g_outDir + name).c_str(), false);
            if (g_vramPng)
            {
                std::snprintf(name, sizeof name, "/vram_%04u.png", g_frame);
                gpu_write_png((g_outDir + name).c_str(), true);
            }
        }
        // PS1_RAMDUMP="1500,1600": main RAM (2 MB) at these frames' VSync, as ram_<frame>.bin, scratch only (finding a
        // game's variables by comparing dumps)
        if (g_ramDumpFrames.count(g_frame) && !g_outDir.empty())
        {
            char name[64];
            std::snprintf(name, sizeof name, "/ram_%04u.bin", g_frame);
            if (FILE *f = std::fopen((g_outDir + name).c_str(), "wb"))
            {
                std::fwrite(g_ram, 1, kRamSize, f);
                std::fclose(f);
            }
        }
        // PS1_SCENEDUMP=frame: the GL picture's draws for the shown buffer at that frame (recording on), scratch only
        if (g_sceneDumpFrame && g_frame == g_sceneDumpFrame && !g_outDir.empty()) scene_dump(g_outDir.c_str());
        if (g_frames && (g_frame % 30 == 0 || g_frame < 3))
        {
            std::fprintf(g_frames, "  stack:");
            for (uint32_t i = 0; i < g_fnDepth && i < 1024; ++i) std::fprintf(g_frames, " %08x", g_fnStack[i]);
            std::fprintf(g_frames, "\n");
        }
        g_gs = GpuFrameStats{};
        g_vblanks.store(g_frame, std::memory_order_relaxed);
        if (g_options && g_options->onVBlank)
        {
            bozo::ps1::Picture picture;
            picture.enabled = gpu_display_rgba(g_picture.data(), picture.width, picture.height);
            picture.rgba = g_picture.data();
            g_options->onVBlank(g_frame, picture);
        }
        if ((g_frameLimit && g_frame >= g_frameLimit) || (g_options && g_options->stop && g_options->stop->load()))
            stop(0);
    }
} // namespace

void gp0_write(uint32_t w) { gp0_word(w); }
void gpu_note_draw_list() { ++g_gs.otags; }

void rt_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(g_log, "[%5u] ", g_frame);
    std::vfprintf(g_log, fmt, ap);
    std::fprintf(g_log, "\n");
    va_end(ap);
    std::fflush(g_log);
}

// The budget ran out: the root counters' interrupts due, or the VBlank
void rt_events(Ctx *c)
{
    if (c->ticks - g_vblankTicks < (uint64_t)g_ticksPerFrame)
    {
        fire_counters(c, clock_now(c));
        set_budget(c);
        return;
    }
    rt_vblank(c);
}

// A VBlank: the counters' interrupts the frame had left, then the VBlank interrupt, the pad, the frame's end
void rt_vblank(Ctx *c)
{
    g_vblankClock += (uint64_t)g_ticksPerFrame;
    fire_counters(c, g_vblankClock);
    g_vblankTicks = c->ticks;
    raise_irq(0);
    g_gpustat ^= 0x80000000u;
    pad_vblank();
    poke_vblank();
    spu_vblank();
    libcd_vblank(c);
    end_frame(c);
    set_budget(c);
    deliver_irq(c);
}

// A native's transfer just ended (libpress): its interrupt now, as the hardware would raise it while the call returns
void rt_deliver_irq(Ctx *c) { deliver_irq(c); }
void rt_raise_irq(int bit) { raise_irq(bit); }
bozo::ps1::LibpressData rt_libpress() { return g_libpress; }

// ---- I/O -----------------------------------------------------------------------------------------------------------

// ---- debugging: store watch (PS1_WATCH=lo-hi, or lo-hi@frame: from that frame on) ---------------------------------
uint32_t g_watchLo = 0, g_watchLen = 0, g_watchFrom = 0;
void rt_watch(uint32_t a, uint32_t v, int size)
{
    static int n = 0;
    if (g_frame < g_watchFrom) return;
    uint32_t old = 0;
    std::memcpy(&old, host_ptr(a), size); // called before the store: log only changes
    const uint32_t mask = size == 4 ? 0xFFFFFFFFu : (1u << (8 * size)) - 1;
    if (((old ^ v) & mask) == 0) return;
    if (n++ < 300)
        rt_log("watch: store%d %08x <- %08x, was %08x (fn %08x, ra %08x)", size * 8, a, v & mask, old & mask,
               g_ctx ? g_ctx->fn : 0, g_ctx ? g_ctx->r[31] : 0);
}

uint32_t g_breakFn = 0xFFFFFFFFu;
void rt_break_hit(Ctx *c)
{
    static int n = 0;
    if (n++ >= 12) return;
    static const char *names[32] = {"zr", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
                                    "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};
    std::string out;
    char b[160];
    for (int r = 1; r < 32; ++r)
    {
        const uint32_t v = c->r[r];
        std::snprintf(b, sizeof b, "\n    %s=%08x", names[r], v);
        out += b;
        if (host_ptr(v) && (v & 3) == 0 && (v & 0x1FFFFFFFu) >= 0x10000u)
        {
            std::snprintf(b, sizeof b, "  -> %08x %08x %08x %08x %08x %08x", rd32(v), rd32(v + 4), rd32(v + 8), rd32(v + 12),
                          rd32(v + 16), rd32(v + 20));
            out += b;
        }
    }
    rt_log("break at %08x (hit %d):%s", g_breakFn, n, out.c_str());
}

// debugging: PS1_IOPROFILE=1 counts register accesses by function and 256-byte register page, logged at the end
bool g_ioProfile = false;
std::map<std::pair<uint32_t, uint32_t>, uint64_t> g_ioCounts; // (function, page | 1 for writes) -> accesses

static void io_note(const char *what, uint32_t a, uint32_t v, int size)
{
    if (g_ioProfile) ++g_ioCounts[{g_ctx ? g_ctx->fn : 0, (a & ~0xFFu) | (what[0] == 'w' ? 1u : 0u)}];
    const uint64_t key = ((uint64_t)(what[0]) << 40) | a;
    if (g_ioSeen.insert(key).second)
        rt_log("io %s %08x size %d value %08x (fn %08x)", what, a, size, v, g_ctx ? g_ctx->fn : 0);
    // the first access to unmapped space (past RAM's mirrors, past the 1 KB scratchpad): registers and calls
    static bool dumped = false;
    if (!dumped && g_ctx && (a < 0x1F000000u || (a >= 0x1F800400u && a < 0x1F801000u)))
    {
        dumped = true;
        static const char *names[32] = {"zr", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
                                        "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};
        std::string regs, calls;
        char b[32];
        for (int r = 0; r < 32; ++r) { std::snprintf(b, sizeof b, " %s=%08x", names[r], g_ctx->r[r]); regs += b; }
        for (uint32_t k = 0; k < g_fnDepth && k < 1024; ++k) { std::snprintf(b, sizeof b, " %08x", g_fnStack[k]); calls += b; }
        rt_log("unmapped access: registers%s", regs.c_str());
        rt_log("unmapped access: calls%s", calls.c_str());
        if (FILE *f = g_outDir.empty() ? nullptr : std::fopen((g_outDir + "/ram_at_unmapped.bin").c_str(), "wb")) // scratch output, not for the repo
        {
            std::fwrite(g_ram, 1, kRamSize, f);
            std::fwrite(g_scratch, 1, sizeof g_scratch, f);
            std::fclose(f);
        }
    }
}

uint32_t io_read(uint32_t a, int size)
{
    const uint32_t p = a & 0x1FFFFFFFu;
    uint32_t v = 0;
    if (p == 0x1F801070) v = g_istat;
    else if (p == 0x1F801074) v = g_imask;
    else if (p >= 0x1F801080 && p < 0x1F8010F0) v = g_dma[(p - 0x1F801080) >> 4][((p & 0xF) >> 2) % 3];
    else if (p == 0x1F8010F0) v = g_dpcr;
    else if (p == 0x1F8010F4) v = g_dicr;
    else if (p == 0x1F801810 || p == 0x1F801814) { gpu_register_error("read", p, 0); v = p == 0x1F801814 ? g_gpustat : 0; }
    else if (p >= 0x1F801100 && p < 0x1F801130 && (p & 0xF) < 0xC) v = counter_read((p - 0x1F801100) >> 4, (p & 0xF) >> 2);
    else if (p >= 0x1F801C00 && p < 0x1F802000) // the SPU (libspu.cpp)
    {
        v = spu_register_read((p - 0x1F801C00) >> 1);
        if (size == 4) v |= (uint32_t)spu_register_read(((p - 0x1F801C00) >> 1) + 1) << 16;
        else if (p & 1) v >>= 8;
    }
    else
    {
        auto it = g_ioMem.find(p);
        v = it == g_ioMem.end() ? 0 : it->second;
    }
    io_note("read", p, v, size);
    if (size == 1) v &= 0xFF;
    else if (size == 2) v &= 0xFFFF;
    return v;
}

uint32_t g_ioTrace = 0; // debugging: PS1_IOTRACE=addr logs writes to that register with the call stack

void io_write(uint32_t a, uint32_t v, int size)
{
    const uint32_t p = a & 0x1FFFFFFFu;
    if (p == g_ioTrace)
    {
        static int n = 0;
        if (n++ < 40)
        {
            std::string calls;
            char b[16];
            for (uint32_t k = 0; k < g_fnDepth && k < 1024; ++k) { std::snprintf(b, sizeof b, " %08x", g_fnStack[k]); calls += b; }
            rt_log("iotrace: %08x <- %08x, calls%s", p, v, calls.c_str());
        }
    }
    if (p == 0x1F801070) { g_istat &= v; return; }
    if (p >= 0x1F801100 && p < 0x1F801130 && (p & 0xF) < 0xC)
    {
        io_note("write", p, v, size);
        counter_write((p - 0x1F801100) >> 4, (p & 0xF) >> 2, v);
        return;
    }
    if (p == 0x1F801074) { g_imask = v; return; }
    if (p >= 0x1F801080 && p < 0x1F8010F0)
    {
        const int ch = (p - 0x1F801080) >> 4, reg = ((p & 0xF) >> 2) % 3;
        g_dma[ch][reg] = v;
        if (reg == 2 && (v & 0x01000000u))
            dma_start(ch);
        return;
    }
    if (p == 0x1F8010F0) { g_dpcr = v; return; }
    if (p == 0x1F8010F4)
    {
        g_dicr = (g_dicr & 0x7F000000u & ~(v & 0x7F000000u)) | (v & 0x00FFFFFFu);
        return;
    }
    if (p == 0x1F801810 || p == 0x1F801814)
    {
        gpu_register_error("write", p, v);
        return;
    }
    if (p >= 0x1F801C00 && p < 0x1F802000) // the SPU (libspu.cpp); a byte write keeps its halfword's other byte
    {
        io_note("write", p, v, size);
        const uint32_t index = (p - 0x1F801C00) >> 1;
        if (size == 1)
        {
            const uint32_t old = spu_register_read(index);
            v = (p & 1) ? (old & 0xFFu) | ((v & 0xFFu) << 8) : (old & 0xFF00u) | (v & 0xFFu);
        }
        spu_register_write(index, (uint16_t)v);
        if (size == 4) spu_register_write(index + 1, (uint16_t)(v >> 16));
        return;
    }
    io_note("write", p, v, size);
    g_ioMem[p] = v;
}

// ---- dispatcher ----------------------------------------------------------------------------------------------------
static void deliver_event(Ctx *c, uint32_t cls, uint32_t spec);
void rt_deliver_event(Ctx *c, uint32_t cls, uint32_t spec) { deliver_event(c, cls, spec); }
const bozo::ps1::Options *rt_options() { return g_options; }

static void deliver_event(Ctx *c, uint32_t cls, uint32_t spec)
{
    for (auto &e : g_events)
        if (e.enabled && e.cls == cls && e.spec == spec)
        {
            if (e.mode == 0x2000) e.ready = true;
            else if (e.func) { Ctx s = *c; rt_call(c, e.func); *c = s; }
        }
}

static void bios(Ctx *c, uint32_t table, uint32_t n);

void rt_call(Ctx *c, uint32_t target)
{
    if (target == 0xA0 || target == 0xB0 || target == 0xC0)
    {
        NativeScope native;
        bios(c, target, c->r[9]);
        c->ret = c->r[31];
        return;
    }
    if (!g_overrides.empty())
    {
        auto o = g_overrides.find(target);
        if (o != g_overrides.end())
        {
            NativeScope native;
            o->second.first(c);
            c->ret = c->r[31];
            return;
        }
    }
    const FuncEntry *f = find(target);
    if (!f)
    {
        f = find_module(target);
        if (f && g_active && !g_moduleOverrides.empty())
        {
            const uint32_t off = phys(target) - phys(*g_active->base);
            for (const ModuleOverride &o : g_moduleOverrides)
                if (o.offset == off && o.module == g_active->name)
                {
                    NativeScope native;
                    o.fn(c);
                    c->ret = c->r[31];
                    return;
                }
        }
    }
    if (f)
    {
        f->fn(c);
        return;
    }
    std::string calls;
    char b[16];
    for (uint32_t k = 0; k < g_fnDepth && k < 1024; ++k) { std::snprintf(b, sizeof b, " %08x", g_fnStack[k]); calls += b; }
    rt_log("FATAL: call or jump to %08x (no function there), from fn %08x, ra %08x, ret %08x, calls%s", target, c->fn,
           c->r[31], c->ret, calls.c_str());
    stop(3);
}

void rt_jump(Ctx *c, uint32_t target) { rt_call(c, target); }

void rt_syscall(Ctx *c)
{
    // the libraries' syscall(n): a0 = 1 EnterCriticalSection, 2 ExitCriticalSection
    switch (c->r[4])
    {
    case 0: break;
    case 1:
        c->r[2] = irq_enabled() ? 1 : 0;
        g_sr &= ~0x401u;
        break;
    case 2:
        g_sr |= 0x401u;
        deliver_irq(c);
        break;
    default:
        rt_log("syscall a0=%u at %08x", c->r[4], c->pc);
    }
}

void rt_break(Ctx *c, uint32_t code)
{
    rt_log("FATAL: break %x at %08x", code, c->pc);
    stop(4);
}
uint32_t rt_mfc0(Ctx *, uint32_t r) { return r == 12 ? g_sr : r == 13 ? g_cause : r == 14 ? g_epc : 0; }
void rt_mtc0(Ctx *, uint32_t r, uint32_t v)
{
    if (r == 12) g_sr = v;
    else if (r == 13) g_cause = (g_cause & ~0x300u) | (v & 0x300u);
}
void rt_rfe(Ctx *) { g_sr = (g_sr & ~0xFu) | ((g_sr >> 2) & 0xFu); }

// ---- BIOS functions (psx-spx "BIOS Function Summary"), answered natively ------------------------------------------
static void bios(Ctx *c, uint32_t table, uint32_t n)
{
    uint32_t &v0 = c->r[2];
    const uint32_t a0 = c->r[4], a1 = c->r[5], a2 = c->r[6], a3 = c->r[7];
    const uint32_t key = (table << 8) | n;
    static std::set<uint32_t> seen;
    if (seen.insert(key).second)
        rt_log("BIOS %02X:%02X first call from fn %08x (a0 %08x a1 %08x a2 %08x)", table, n, c->fn, a0, a1, a2);
    if (memcard_bios(c, key)) return; // the memory cards (memcard.cpp)
    switch (key)
    {
    case 0xA013: // setjmp(buf)
        wr32(a0 + 0, c->r[31]); wr32(a0 + 4, c->r[29]); wr32(a0 + 8, c->r[30]);
        for (int i = 0; i < 8; ++i) wr32(a0 + 12 + 4 * i, c->r[16 + i]);
        wr32(a0 + 44, c->r[28]);
        v0 = 0;
        return;
    case 0xA014: throw LongJump{a0, a1};
    case 0xA017: { int r = std::strcmp(guest_string(a0).c_str(), guest_string(a1).c_str()); v0 = (uint32_t)(r < 0 ? -1 : r > 0); return; }
    case 0xA018: { int r = std::strncmp(guest_string(a0).c_str(), guest_string(a1).c_str(), a2); v0 = (uint32_t)(r < 0 ? -1 : r > 0); return; }
    case 0xA01B: v0 = (uint32_t)guest_string(a0).size(); return;
    case 0xA025: v0 = (a0 >= 'a' && a0 <= 'z') ? a0 - 32 : a0 & 0xFF; return;
    case 0xA02A: for (uint32_t i = 0; i < a2; ++i) wr8(a0 + i, rd8(a1 + i)); v0 = a0; return;
    case 0xA02E: { v0 = 0; for (uint32_t i = 0; i < a2; ++i) if ((rd8(a0 + i) & 0xFF) == (a1 & 0xFF)) { v0 = a0 + i; break; } return; }
    case 0xA02F: g_randSeed = g_randSeed * 1103515245u + 12345u; v0 = (g_randSeed >> 16) & 0x7FFF; return;
    case 0xA030: g_randSeed = a0; return;
    case 0xA039: rt_log("InitHeap(%08x, %u)", a0, a1); return;
    case 0xA03F: { std::string s = guest_printf(c, a0, 1); rt_log("printf: %s", s.c_str()); v0 = (uint32_t)s.size(); return; }
    case 0xA044: return; // FlushCache: nothing cached here
    case 0xA051: // LoadExec(name, stack base, stack offset): run() loads it and starts it
        rt_log("LoadExec(%s, %08x, %08x)", guest_string(a0).c_str(), a1, a2);
        throw ProgramSwitch{guest_string(a0), a1 + a2};
    case 0xA049: gp0_write(a0); return; // GPU_cw: one word of primitives
    case 0xA070: case 0xA071: case 0xA072: return; // _bu_init, _96_init, _96_remove: the kernel's own drivers
    case 0xB007: deliver_event(c, a0, a1); return; // DeliverEvent(class, spec)
    case 0xB008: g_events.push_back({a0, a1, a2, a3, false, false}); v0 = 0xF1000000u | (uint32_t)(g_events.size() - 1); return;
    case 0xB009: v0 = 1; return;
    case 0xB00B: { auto &e = g_events[a0 & 0xFFFF]; v0 = e.ready ? 1 : 0; e.ready = false; return; }
    case 0xB00C: g_events[a0 & 0xFFFF].enabled = true; v0 = 1; return;
    case 0xB00D: g_events[a0 & 0xFFFF].enabled = false; v0 = 1; return;
    case 0xB012: g_padBuf[0] = a0; g_padSize[0] = a1; g_padBuf[1] = a2; g_padSize[1] = a3; v0 = 1; return;
    case 0xB013: g_padStarted = true; v0 = 1; return;
    case 0xB017: throw ExceptionReturn{};
    case 0xB018: g_hook = 0; return;
    case 0xB019: g_hook = a0; rt_log("HookEntryInt(%08x): handler at %08x", a0, rd32(a0)); return;
    case 0xB03F: rt_log("puts: %s", guest_string(a0).c_str()); return;
    case 0xB04A: case 0xB04B: v0 = 1; return; // InitCard, StartCard
    case 0xB05B: return;                      // ChangeClearPad
    // The pad and card libraries patch the BIOS's B0/C0 tables. There is no BIOS: they get tables in low RAM
    // (where the real kernel keeps them) whose entries point at zeroed RAM. The patches land there, unexecuted.
    case 0xB056: v0 = 0x674; return; // GetC0Table
    case 0xB057: v0 = 0x874; return; // GetB0Table
    case 0xC002: g_irqChains[a0].push_back(a1); rt_log("SysEnqIntRP(%u, %08x)", a0, a1); v0 = 0; return;
    case 0xC003: { auto &l = g_irqChains[a0]; l.erase(std::remove(l.begin(), l.end(), a1), l.end()); v0 = 0; return; }
    case 0xC00A: v0 = 1; return;              // ChangeClearRCnt
    default:
        rt_log("FATAL: BIOS %02X:%02X not answered (from fn %08x)", table, n, c->fn);
        stop(5);
    }
}

// LoadExec: the kernel's state back to the start for the next program (its interrupt handlers, events, the pad buffers
// and the DMA channels' set-up belonged to the last one)
static void kernel_reset()
{
    g_hook = 0;
    g_irqChains.clear();
    g_events.clear();
    g_istat = g_imask = 0;
    g_inIrq = false;
    g_dicr = 0;
    for (auto &ch : g_dma) ch[0] = ch[1] = ch[2] = 0;
    g_padStarted = false;
    g_padBuf[0] = g_padBuf[1] = g_padSize[0] = g_padSize[1] = 0;
    for (RootCounter &rc : g_counters) rc = RootCounter{};
    g_active = nullptr;
    memcard_reset();
}

void rt_register_module(const ModuleDesc *m) { modules().push_back(m); }

// ---- save states ------------------------------------------------------------------------------------------------------
// A state is taken at the end of a VSync call made from lifted code, with no other native and no interrupt handler
// running: the guest's whole state is then its registers, memory and the runtime's parts, plus the calls it is in. The
// host stack holds only those calls (lifted functions, each at a call site), so a load unwinds the host stack, puts the
// state back, and enters the calls again from the outermost (rt_resume_key, rt_resume_call): each goes straight to its
// call site, the innermost's VSync call returns, and the game goes on.

// does lifted function `fn` have a call whose callee is entered with ra `key`? (the active module's: by offset)
static bool resumable(uint32_t fn, uint32_t key)
{
    const FuncEntry *f = find(fn);
    uint32_t k = key;
    if (!f && g_active && (f = find_module(fn)) != nullptr) k = phys(key) - phys(*g_active->base);
    if (!f || !f->resume) return false;
    for (uint32_t i = 1; i <= f->resume[0]; ++i)
        if (f->resume[i] == k) return true;
    return false;
}

static void runtime_serialize(bozo::state::Archive &a, Ctx &ctx)
{
    using bozo::state::fields;
    using bozo::state::pod;
    a.begin("runtime");
    uint64_t n = bozo::state::count(a, g_plan.size());
    if (a.loading()) g_plan.resize(n);
    for (ResumeFrame &f : g_plan) fields(a, f.fn, f.ra, f.key);
    pod(a, ctx);
    a.raw(g_ram, kRamSize);
    a.raw(g_scratch, sizeof g_scratch);
    uint64_t vblanks = g_vblanks.load();
    fields(a, g_frame, vblanks, g_lastVSync, g_vsyncTicks, g_sr, g_cause, g_epc, g_istat, g_imask, g_inIrq, g_hook, g_irqChains);
    if (a.loading()) g_vblanks.store(vblanks);
    n = bozo::state::count(a, g_events.size());
    if (a.loading()) g_events.resize(n);
    for (Event &e : g_events) fields(a, e.cls, e.spec, e.mode, e.func, e.enabled, e.ready);
    fields(a, g_padBuf, g_padSize, g_padStarted, g_randSeed);
    a.raw(g_dma, sizeof g_dma);
    fields(a, g_dpcr, g_dicr, g_gpustat, g_gp0, g_gp0Need, g_imageWords);
    pod(a, g_gs);
    fields(a, g_ioMem, g_firstDrawFrame, g_vblankTicks, g_vblankClock);
    for (RootCounter &rc : g_counters) fields(a, rc.mode, rc.target, rc.start, rc.fired, rc.reached);
    std::string module = g_active ? g_active->name : "";
    uint32_t base = g_active ? *g_active->base : 0;
    fields(a, module, base);
    if (a.loading())
    {
        g_active = nullptr;
        for (const ModuleDesc *m : modules())
            if (module == m->name) g_active = m;
        if (!module.empty() && !g_active) throw bozo::state::Error("save state: the code module " + module + " is not lifted here");
        if (g_active) *g_active->base = base;
    }
    a.end();
}

// every part's state after the program's index, both ways
static void serialize_parts(bozo::state::Archive &a, Ctx &ctx)
{
    runtime_serialize(a, ctx);
    gte_serialize(a);
    libcd_serialize(a);
    spu_serialize(a);
    libgpu_serialize(a);
    gpu_serialize(a);
    mdec_serialize(a);
    memcard_serialize(a);
    scene_serialize(a);
    if (g_options && g_options->stateSections)
        for (bozo::state::Section &sec : g_options->stateSections->all())
        {
            a.begin(sec.name.c_str());
            sec.serialize(a);
            a.end();
        }
}

static const std::string &state_tag()
{
    static const std::string none = "ps1";
    return g_options ? g_options->stateTag : none;
}

// the save, at a state point: "" when written; else why not, and whether it may work at a later VSync
static std::string save_state(Ctx *c, uint32_t site, const std::string &path, bool &later)
{
    later = true;
    if (g_nativeDepth != 1 || g_inIrq) return "the game is inside a native or an interrupt handler";
    const uint32_t depth = g_fnDepth;
    if (depth == 0 || depth > 1024) return "the calls are too deep";
    std::vector<ResumeFrame> plan(depth);
    for (uint32_t k = 0; k < depth; ++k)
    {
        plan[k] = {g_fnStack[k], g_raStack[k], k + 1 < depth ? g_raStack[k + 1] : site};
        if (plan[k].key != plan[k].ra && !resumable(plan[k].fn, plan[k].key))
        {
            char b[96];
            std::snprintf(b, sizeof b, "function %08x cannot be resumed at its call returning to %08x", plan[k].fn, plan[k].key);
            return b;
        }
    }
    if (g_options && g_options->stateSections)
        for (bozo::state::Section &sec : g_options->stateSections->all())
            if (sec.unsaveable)
                if (std::string why = sec.unsaveable(); !why.empty()) return why;
    later = false;
    try
    {
        g_plan = std::move(plan);
        bozo::state::Archive a;
        std::string exe = g_programs ? (*g_programs)[g_programIndex].exe : ""; // the program, by its file on the disc
        a.begin("program");
        bozo::state::io(a, exe);
        a.end();
        serialize_parts(a, *c);
        bozo::state::writeFile(path, state_tag(), a);
    }
    catch (const std::exception &e)
    {
        return e.what();
    }
    rt_log("save state: %s saved (%u calls deep)", path.c_str(), depth);
    return "";
}

static void state_done(StateAsk &ask, bool ok, const std::string &message)
{
    if (!ok) rt_log("save state: %s: %s", ask.path.c_str(), message.c_str());
    if (ask.done) ask.done(ok, message);
}

// VSync's end: the saves and loads asked for
static void state_point(Ctx *c, uint32_t site)
{
    if (!g_stateAsked.load(std::memory_order_acquire)) return;
    StateAsk ask;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_stateAsks.empty())
        {
            g_stateAsked.store(false);
            return;
        }
        ask = std::move(g_stateAsks.front());
        g_stateAsks.pop_front();
        g_stateAsked.store(!g_stateAsks.empty());
    }
    if (ask.load)
    {
        try
        {
            g_loadArchive = std::make_unique<bozo::state::Archive>(bozo::state::readFile(ask.path, state_tag()));
        }
        catch (const std::exception &e)
        {
            state_done(ask, false, e.what());
            return;
        }
        g_loadAsk = std::move(ask);
        throw LoadState{};
    }
    bool later = false;
    const std::string why = save_state(c, site, ask.path, later);
    if (why.empty())
        state_done(ask, true, "saved");
    else if (later && ++ask.tries < 600)
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_stateAsks.push_front(std::move(ask));
        g_stateAsked.store(true);
    }
    else
        state_done(ask, false, why);
}

uint32_t rt_resume_key()
{
    const uint32_t k = g_fnDepth - 1;
    return k < g_plan.size() ? g_plan[k].key : 0;
}

void rt_resume_call(Ctx *c)
{
    const uint32_t k = g_fnDepth - 1;
    if (k + 1 < g_plan.size())
    {
        c->r[31] = g_plan[k + 1].ra;
        rt_call(c, g_plan[k + 1].fn);
        return;
    }
    // the innermost frame: its VSync call returns, with the registers it returned with
    *c = g_resumeCtx;
    c->ret = c->r[31];
    g_rtResume = false;
    rt_log("save state: resumed (%u calls deep)", (unsigned)g_plan.size());
}

void rt_resume_fail(Ctx *c)
{
    const uint32_t k = g_fnDepth - 1;
    rt_log("FATAL: save state: function %08x (frame %u) has no call returning to %08x", c->fn, k, rt_resume_key());
    stop(10);
}

void rt_override(uint32_t addr, Fn fn, const char *name) { g_overrides[addr] = {fn, name}; }

namespace bozo::ps1
{
    void bind(uint32_t addr, Fn fn, const char *name)
    {
        if ((addr & 0x1FFFFFFFu) < 0x800000u) addr = 0x80000000u | (addr & 0x1FFFFFu);
        rt_override(addr, fn, name);
    }

    void bindModule(const char *module, uint32_t offset, Fn fn, const char *name)
    {
        for (ModuleOverride &o : g_moduleOverrides)
            if (o.module == module && o.offset == offset)
            {
                o.fn = fn;
                o.name = name;
                return;
            }
        g_moduleOverrides.push_back({module, offset, fn, name});
    }

    uint32_t moduleBase(const char *module)
    {
        return g_active && std::strcmp(g_active->name, module) == 0 ? *g_active->base : 0;
    }

    uint64_t frames() { return g_vblanks.load(std::memory_order_relaxed); }

    void requestSaveState(const std::string &path, StateDone done)
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_stateAsks.push_back({false, path, std::move(done), 0});
        g_stateAsked.store(true, std::memory_order_release);
    }

    void requestLoadState(const std::string &path, StateDone done)
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_stateAsks.push_back({true, path, std::move(done), 0});
        g_stateAsked.store(true, std::memory_order_release);
    }

    namespace native
    {
        // libpad's StartPAD: the library jumps into a fixed kernel RAM address of the real BIOS to start the pad
        // interrupt. Natively: the pads are read each VBlank (pad_vblank).
        void StartPAD(Ctx *c)
        {
            g_padStarted = true;
            c->r[2] = 1;
        }
        // StopPAD: the same library's stop (through the same kernel RAM): the pads are no longer read
        void StopPAD(Ctx *c)
        {
            g_padStarted = false;
            c->r[2] = 1;
        }

        // libetc's VSync(mode) (psx-spx "Timers" for the line count): mode < 0 the VBlanks so far; 1 the lines since
        // the last VSync; 0 waits for the next VBlank; n > 1 waits until n VBlanks after the last VSync (and at least
        // the next one). A VBlank asked for here happens at once: the frame's events, the game's interrupt handlers,
        // the picture shown (Options::onVBlank). Answers the lines since the last VSync (263 a VBlank, NTSC).
        void VSync(Ctx *c)
        {
            const uint32_t site = c->r[31]; // where it returns: the innermost saved frame's key
            const int32_t mode = (int32_t)c->r[4];
            const uint64_t lines = g_ticksPerFrame > 0 ? (c->ticks - g_vsyncTicks) * 263u / (uint64_t)g_ticksPerFrame : 0;
            if (mode < 0) { c->r[2] = g_frame; return; }
            if (mode == 1) { c->r[2] = (uint32_t)(lines & 0xFFFF); return; }
            const uint32_t target = mode > 0 ? g_lastVSync + (uint32_t)mode - 1 : g_lastVSync;
            while (g_frame < target) rt_vblank(c);
            rt_vblank(c); // and the next VBlank
            g_lastVSync = g_frame;
            g_vsyncTicks = c->ticks;
            c->r[2] = (uint32_t)(lines & 0xFFFF);
            state_point(c, site);
        }
    }

    namespace
    {
        // SYSTEM.CNF's BOOT line: "BOOT = cdrom:\NAME.EXE;1" -> NAME.EXE
        std::string bootName()
        {
            std::vector<uint8_t> cnf;
            if (!disc_read_file("SYSTEM.CNF", cnf)) return "PSX.EXE";
            const std::string text(cnf.begin(), cnf.end());
            const size_t at = text.find("BOOT");
            if (at == std::string::npos) return "PSX.EXE";
            size_t b = text.find_first_of(":\\", at);
            while (b != std::string::npos && b < text.size() && (text[b] == ':' || text[b] == '\\')) ++b;
            size_t e = text.find_first_of(";\r\n", b);
            return b == std::string::npos ? "PSX.EXE" : text.substr(b, e - b);
        }

        std::vector<uint32_t> numberList(const char *text)
        {
            std::vector<uint32_t> out;
            for (const char *q = text; q && *q;)
            {
                char *e = nullptr;
                const unsigned long f = std::strtoul(q, &e, 10);
                if (e == q) break;
                out.push_back((uint32_t)f);
                q = *e ? e + 1 : e;
            }
            return out;
        }
    }

    int run(const Program &program, const Options &options) { return run(std::vector<Program>{program}, options); }

    int run(const std::vector<Program> &programs, const Options &options)
    {
        if (programs.empty()) return 2;
        g_options = &options;
        for (int slot = 0; slot < 2; ++slot) insertMemoryCard(slot, options.memoryCard[slot]);
        spu_start(programs[0].libspu ? *programs[0].libspu : options.libspu);
        g_outDir = options.outDir;
        g_frameLimit = options.frameLimit;
        g_ticksPerFrame = options.ticksPerVBlank > 0 ? options.ticksPerVBlank : 20000;
        if (!g_outDir.empty())
        {
            g_log = std::fopen((g_outDir + "/log.txt").c_str(), "w");
            g_frames = std::fopen((g_outDir + "/frames.txt").c_str(), "w");
            g_gpuDump = std::fopen((g_outDir + "/gp0_dump.txt").c_str(), "w");
            if (!g_log || !g_frames || !g_gpuDump)
            {
                std::fprintf(stderr, "ps1: cannot write to %s\n", g_outDir.c_str());
                return 2;
            }
        }
        if (!disc_open(options.cue))
        {
            rt_log("FATAL: cannot open the disc image %s", options.cue.c_str());
            return 2;
        }
        // A program starting: its natives bound, its file loaded from the disc; its entry point (0: it cannot start)
        auto start = [&](const Program &program) -> uint32_t
        {
            if (program.bind)
            {
                g_overrides.clear();
                g_moduleOverrides.clear();
                program.bind();
            }
            for (const auto &[addr, o] : g_overrides)
                if (std::find(program.routed, program.routed + program.routedCount, addr) == program.routed + program.routedCount)
                {
                    rt_log("FATAL: %s bound at %08x, which the lift does not route through the dispatcher (add it to --externals)",
                           o.second, addr);
                    return 0;
                }
            for (const ModuleOverride &o : g_moduleOverrides)
            {
                const ModuleDesc *m = nullptr;
                for (const ModuleDesc *d : modules())
                    if (o.module == d->name) m = d;
                if (!m || std::find(m->routed, m->routed + m->nrouted, o.offset) == m->routed + m->nrouted)
                {
                    rt_log("FATAL: %s bound at %s+%x, which %s (route it with the module lift's externals)", o.name,
                           o.module.c_str(), o.offset, m ? "the module's lift does not route through the dispatcher"
                                                         : "is no lifted module");
                    return 0;
                }
            }
            g_table = program.table;
            g_tableSize = program.count;
            g_libpress = program.libpress;
            const std::string exeName = !program.exe.empty() ? program.exe : !options.exe.empty() ? options.exe : bootName();
            std::vector<uint8_t> exe;
            if (!disc_read_file(exeName, exe) || exe.size() < 0x800 || std::memcmp(exe.data(), "PS-X EXE", 8) != 0)
            {
                rt_log("FATAL: %s not found on the disc (or not a PS-X EXE)", exeName.c_str());
                return 0;
            }
            uint32_t pc, text, size;
            std::memcpy(&pc, &exe[0x10], 4);
            std::memcpy(&text, &exe[0x18], 4);
            std::memcpy(&size, &exe[0x1C], 4);
            size = std::min<uint32_t>(size, (uint32_t)exe.size() - 0x800);
            std::memcpy(g_ram + (text & 0x1FFFFF), exe.data() + 0x800, size);
            g_textLo = 0x80000000u | (text & 0x1FFFFFu);
            g_textHi = g_textLo + size;
            rt_log("%s loaded: text %08x size %08x entry %08x, %u lifted functions", exeName.c_str(), text, size, pc, g_tableSize);
            for (uint32_t k = 0; k < 0x100; ++k) // kernel tables (B0 at 0x874, C0 at 0x674): entries to empty RAM
            {
                wr32(0x874 + 4 * k, 0x2000 + 0x80 * k);
                if (k < 0x80) wr32(0x674 + 4 * k, 0xA000 + 0x80 * k);
            }
            return pc;
        };
        g_programIndex = 0;
        g_programs = &programs;
        uint32_t pc = start(programs[0]);
        if (!pc) return 2;
        g_plan.clear();
        g_rtResume = false;
        g_loadArchive.reset();
        if (!options.loadState.empty())
        {
            try
            {
                g_loadArchive = std::make_unique<bozo::state::Archive>(bozo::state::readFile(options.loadState, options.stateTag));
                g_loadAsk = StateAsk{true, options.loadState, {}, 0};
            }
            catch (const std::exception &e)
            {
                rt_log("FATAL: save state %s: %s", options.loadState.c_str(), e.what());
                return 9;
            }
        }
        if (const char *w = std::getenv("PS1_WATCH"))
        {
            unsigned lo = 0, hi = 0;
            if (std::sscanf(w, "%x-%x", &lo, &hi) == 2 && hi > lo)
            {
                if (const char *at = std::strchr(w, '@')) g_watchFrom = (uint32_t)std::strtoul(at + 1, nullptr, 10);
                g_watchLo = lo & 0x1FFFFFFFu;
                g_watchLen = hi - lo;
                rt_log("watching stores to %08x-%08x", g_watchLo, g_watchLo + g_watchLen);
            }
        }
        if (const char *b = std::getenv("PS1_BREAK")) g_breakFn = (uint32_t)std::strtoul(b, nullptr, 16);
        for (uint32_t f : numberList(std::getenv("PS1_PNG"))) g_pngFrames.insert(f);
        for (uint32_t f : numberList(std::getenv("PS1_RAMDUMP"))) g_ramDumpFrames.insert(f);
        if (const char *d = std::getenv("PS1_SCENEDUMP"))
        {
            g_sceneDumpFrame = (uint32_t)std::strtoul(d, nullptr, 10);
            if (g_sceneDumpFrame) bozo::ps1::setSceneRecording(true);
        }
        g_vramPng = std::getenv("PS1_VRAMPNG") != nullptr;
        for (uint32_t f : numberList(std::getenv("PS1_GP0FRAMES"))) g_gpuDumpExtra.insert(f);
        if (const char *ps = std::getenv("PS1_PAD"))
        {
            std::string all = ps;
            size_t at = 0;
            while (at < all.size())
            {
                size_t end = all.find(',', at);
                if (end == std::string::npos) end = all.size();
                unsigned from = 0, to = 0, mask = 0;
                if (std::sscanf(all.substr(at, end - at).c_str(), "%u-%u:%x", &from, &to, &mask) == 3)
                {
                    g_padScript.push_back({from, to, mask});
                    rt_log("pad script: frames %u-%u hold %04x", from, to, mask);
                }
                at = end + 1;
            }
        }
        if (const char *ps = std::getenv("PS1_POKE"))
        {
            std::string all = ps;
            size_t at = 0;
            while (at < all.size())
            {
                size_t end = all.find(',', at);
                if (end == std::string::npos) end = all.size();
                unsigned frame = 0, address = 0, value = 0;
                if (std::sscanf(all.substr(at, end - at).c_str(), "%u:%x=%x", &frame, &address, &value) == 3)
                    g_pokes.push_back({frame, address, value});
                at = end + 1;
            }
        }
        g_ioProfile = std::getenv("PS1_IOPROFILE") != nullptr;
        if (const char *t = std::getenv("PS1_IOTRACE")) g_ioTrace = (uint32_t)std::strtoul(t, nullptr, 16) & 0x1FFFFFFFu;
        static Ctx ctx;
        Ctx *c = &ctx;
        g_ctx = c;
        gte_reset();
        c->r[29] = options.stack;
        c->r[30] = c->r[29];
        c->budget = g_ticksPerFrame;
        g_sr = 0x40000000u; // COP2 usable, interrupts off: as LoadExec leaves it
        int code = 0;
        // A state to load (Options::loadState, or asked at a VSync): the program it was saved in, every part's state,
        // then its calls entered again from the outermost
        auto load = [&]() -> bool
        {
            std::unique_ptr<bozo::state::Archive> archive = std::move(g_loadArchive);
            bozo::state::Archive &a = *archive;
            try
            {
                std::string exe;
                a.begin("program");
                bozo::state::io(a, exe);
                a.end();
                size_t index = programs.size();
                for (size_t k = 0; k < programs.size(); ++k)
                    if (programs[k].exe == exe) index = k;
                if (index == programs.size()) throw bozo::state::Error("save state: its program (" + exe + ") is not one of this run's");
                kernel_reset();
                libcd_stop();
                if (index != g_programIndex)
                {
                    const Program &next = programs[index];
                    spu_start(next.libspu ? *next.libspu : options.libspu);
                    if (!start(next)) throw bozo::state::Error("save state: its program cannot start");
                    g_programIndex = index;
                }
                serialize_parts(a, g_resumeCtx);
                if (g_plan.empty()) throw bozo::state::Error("save state: no calls to resume");
            }
            catch (const std::exception &e)
            {
                rt_log("FATAL: save state %s: %s", g_loadAsk.path.c_str(), e.what());
                state_done(g_loadAsk, false, e.what());
                return false;
            }
            g_fnDepth = 0;
            g_nativeDepth = 0;
            *c = g_resumeCtx;
            c->fn = 0;
            c->r[31] = g_plan[0].ra;
            pc = g_plan[0].fn;
            g_rtResume = true;
            rt_log("save state: %s loaded at frame %u", g_loadAsk.path.c_str(), g_frame);
            state_done(g_loadAsk, true, "loaded");
            return true;
        };
        while (true)
        {
            if (g_loadArchive && !load())
            {
                code = 9;
                break;
            }
            try
            {
                rt_call(c, pc);
                rt_log("the program returned from its entry point");
                code = 1;
            }
            catch (const LoadState &)
            {
                continue;
            }
            catch (const ProgramSwitch &p)
            {
                // LoadExec: the program of that name, from its entry, on the stack given; the kernel as at the start
                // (the handlers, events and interrupts the last program set up were its own code's)
                std::string name = p.name;
                const size_t colon = name.find(':');
                if (colon != std::string::npos) name = name.substr(colon + 1);
                const Program *next = nullptr;
                auto same = [](std::string a, std::string b) {
                    auto norm = [](std::string &x) {
                        for (char &ch : x) ch = ch == '/' ? '\\' : (char)std::toupper((unsigned char)ch);
                        while (!x.empty() && x[0] == '\\') x.erase(0, 1);
                        if (const size_t semi = x.find(';'); semi != std::string::npos) x.erase(semi);
                    };
                    norm(a);
                    norm(b);
                    return a == b;
                };
                for (const Program &q : programs)
                    if (!q.exe.empty() && same(q.exe, name)) next = &q;
                if (next) g_programIndex = (size_t)(next - programs.data());
                if (!next)
                {
                    rt_log("FATAL: LoadExec(%s): no lifted program of that name", p.name.c_str());
                    code = 8;
                    break;
                }
                kernel_reset();
                libcd_stop();
                if (next->libspu) spu_start(*next->libspu);
                pc = start(*next);
                if (!pc)
                {
                    code = 2;
                    break;
                }
                const uint64_t ticks = c->ticks, gteOps = c->gte_ops;
                std::memset(c, 0, sizeof *c);
                c->ticks = ticks;
                c->gte_ops = gteOps;
                c->budget = g_ticksPerFrame;
                c->r[29] = p.sp ? p.sp : options.stack;
                c->r[30] = c->r[29];
                g_sr = 0x40000000u;
                continue;
            }
            catch (const StopRun &s)
            {
                code = s.code;
            }
            catch (const LongJump &j)
            {
                rt_log("FATAL: longjmp(%08x) with no setjmp frame to return to", j.buf);
                code = 6;
            }
            catch (const ExceptionReturn &)
            {
                rt_log("FATAL: ReturnFromException outside an interrupt");
                code = 7;
            }
            break;
        }
        rt_log("stopped: code %d after %u frames, %llu checkpoints, %llu GTE ops; first draw in frame %u; in fn %08x; "
               "%llu GPU register accesses",
               code, g_frame, (unsigned long long)c->ticks, (unsigned long long)c->gte_ops, g_firstDrawFrame, c->fn,
               (unsigned long long)g_gpuRegisterAccesses);
        for (const auto &[k, n] : g_ioCounts)
            rt_log("io profile: fn %08x %s page %08x: %llu", k.first, (k.second & 1) ? "writes" : "reads ", k.second & ~1u,
                   (unsigned long long)n);
        g_ioCounts.clear();
        if (g_frames) std::fclose(g_frames);
        if (g_gpuDump) std::fclose(g_gpuDump);
        if (g_log != stderr) std::fclose(g_log);
        g_log = stderr;
        g_frames = g_gpuDump = nullptr;
        g_options = nullptr;
        g_programs = nullptr;
        return code;
    }
}
