// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target (docs/ps1-target.md): what a port sees. The port binds its game's library functions to the natives
// below by address and runs its lifted program, headless or in the window (bozo/ps1/window.h).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "bozo/ps1/recomp.h"

namespace bozo::state
{
    class Sections;
}

namespace bozo::ps1
{
    // The natives a port binds (bind below) to the addresses of its game's own library functions. Each takes the
    // guest's arguments from a0-a3 and the stack and answers in v0, as the library function does.
    namespace native
    {
        // libcd (runtime/ps1/libcd.cpp): reads and CD-DA play over the player's .cue/.bin
        void CdInit(Ctx *c);
        void CdControl(Ctx *c);
        void CdControlF(Ctx *c);
        void CdSync(Ctx *c);
        void CdReady(Ctx *c);
        void CdRead(Ctx *c);
        void CdReadSync(Ctx *c);
        void CdReadyCallback(Ctx *c); // (func): reports and the end of a track (AutoPause) are passed to it
        void CdControlB(Ctx *c);      // (com, param, result): CdControl, complete when it returns
        void CdMix(Ctx *c);           // (atv): the CD's sound into the sound processor's input
        void CdSearchFile(Ctx *c);    // (file, name): the file's position and size from the disc's directories
        // libcd's streaming library (runtime/ps1/libcd.cpp): STR movies' frames into the game's ring buffer, their
        // XA-ADPCM sound to the CD input
        void StSetRing(Ctx *c);       // (ring, sectors)
        void StClearRing(Ctx *c);     // ()
        void StUnSetRing(Ctx *c);     // ()
        void StSetStream(Ctx *c);     // (mode, start frame, end frame, func1, func2)
        void CdRead2(Ctx *c);         // (mode): ReadS from the Setloc position
        void StGetNext(Ctx *c);       // (&data, &header): a whole frame
        void StFreeRing(Ctx *c);      // (data)
        void StCdInterrupt(Ctx *c);   // (): the library's sector handler (nothing to do here)
        // libpress's driver (runtime/ps1/libpress.cpp): the functions DecDCTin, DecDCTout, DecDCTReset and
        // DecDCTPutEnv reach the MDEC through. libpress itself (DecDCTvlc included) stays the game's code.
        void MdecReset(Ctx *c);       // (option): 0 with libpress's default tables (LibpressData)
        void MdecIn(Ctx *c);          // (address, words): a command and its parameters
        void MdecOut(Ctx *c);         // (address, words): decoded words out
        void MdecSync(Ctx *c);        // MDEC_in_sync / MDEC_out_sync (mode)
        void MdecStatus(Ctx *c);      // (): the status word
        // libetc / libpad (runtime/ps1/runtime.cpp)
        void StartPAD(Ctx *c);
        void StopPAD(Ctx *c);
        void VSync(Ctx *c);
        // libgpu's driver (runtime/ps1/libgpu.cpp): the table of functions libgpu's public calls reach the hardware
        // through. libgpu itself stays the game's code; these answer what it asks of the GPU.
        void GpuQueue(Ctx *c);       // (func, param, size, arg): runs func(param, arg) now
        void GpuClear(Ctx *c);       // (rect, rgb): ClearImage
        void GpuControl(Ctx *c);     // (word): a display control command
        void GpuControlRead(Ctx *c); // (n): the last display control command n's low byte
        void GpuPacket(Ctx *c);      // (words, n): primitives
        void GpuDrawList(Ctx *c);    // (list): an ordering table's primitives
        void GpuLoadImage(Ctx *c);   // (rect, p)
        void GpuStoreImage(Ctx *c);  // (rect, p)
        void GpuClearList(Ctx *c);   // (ot, n): an empty ordering table
        void GpuInfo(Ctx *c);        // (n): the GPU's information n
        void GpuReset(Ctx *c);       // (mode)
        void GpuSync(Ctx *c);        // (mode)
        void GpuRunQueue(Ctx *c);    // ()
        void GpuStatus(Ctx *c);      // ()
        // libspu (runtime/ps1/libspu.cpp): the functions of libspu that reach the sound processor, answered on the
        // native mixer. The rest of libspu stays the game's code.
        void SpuInitHardware(Ctx *c);       // _spu_init (flag)
        void SpuWriteByIo(Ctx *c);          // _spu_writeByIO (ram, bytes)
        void SpuTransfer(Ctx *c);           // _spu_t (command, ...)
        void SpuTransferEnd(Ctx *c);        // the transfer's end: libspu's DMA channel callback
        void SpuSetRegister(Ctx *c);        // _spu_FsetRXX (index, value, address)
        void SpuSetRegisterAddress(Ctx *c); // _spu_FsetRXXa (index, address)
        void SpuSetVoiceAttrRange(Ctx *c);  // _SpuSetVoiceAttr (attr, first, last, noWait)
        void SpuSetKey(Ctx *c);             // (on, voices)
        void SpuGetKeyStatus(Ctx *c);       // (voice bit)
        void SpuGetAllKeysStatus(Ctx *c);   // (status)
        void SpuSetVoiceVolume(Ctx *c);     // (voice, left, right)
        void SpuSetVoicePitch(Ctx *c);      // (voice, pitch)
        void SpuSetMasterVolume(Ctx *c);    // (left, right)
    }

    // Where the game's libspu keeps the variables its natives share with the rest of libspu (0: none).
    struct LibspuData
    {
        uint32_t transferAddress = 0;  // u16: the transfer address in 8-byte units (SpuSetTransferStartAddr's)
        uint32_t transferCallback = 0; // u32: the function SpuSetTransferCallback set (0: none)
        uint32_t sampleNotes = 0;      // u16[24]: each voice's sample note (SpuVoiceAttr's sample_note)
    };

    // Where the game's libpress keeps its two default commands to the MDEC (the quantisation tables and the cosine
    // table, each a command word and 32 parameter words), which MDEC_reset(0) sends (0: none).
    struct LibpressData
    {
        uint32_t quantCommand = 0;
        uint32_t scaleCommand = 0;
    };

    // The sound's rate: the PS1's sound processor's, 735 stereo samples a VBlank.
    constexpr uint32_t kAudioRate = 44100u;

    // Answers calls to `addr` (any segment's address of a function in RAM) with `fn` instead of the lifted code.
    void bind(uint32_t addr, Fn fn, const char *name);

    // Answers calls to a function of a lifted code module (`offset` from its base; the module named as its lift names
    // it) with `fn`, wherever the game loads the module. The module's lift must route that offset through the
    // dispatcher (ps1_lift_module.py's externals): run() refuses to start otherwise. Bound by a Program's bind, as
    // bind() is.
    void bindModule(const char *module, uint32_t offset, Fn fn, const char *name);

    // The base of the module `module` while it is the one loaded (0 otherwise): a native bound with bindModule reads
    // the module's own variables at base + offset.
    uint32_t moduleBase(const char *module);

    // The lifted executable: its function table (tools/ps1/ps1_lift.py's <prefix>_table, sorted by address) and the
    // addresses its calls reach through the dispatcher (<prefix>_routed: the lift's --externals). A native bound to an
    // address the lift did not route would be bypassed by direct calls: run() refuses to start then.
    //
    // A disc may hold several: the one SYSTEM.CNF boots, and those it starts with the BIOS's LoadExec. Each names its
    // file on the disc and binds its own natives; run(programs, ...) starts the first and switches at each LoadExec.
    struct Program
    {
        const FuncEntry *table = nullptr;
        unsigned count = 0;
        const uint32_t *routed = nullptr;
        unsigned routedCount = 0;
        std::string exe;                   // its file on the disc (empty: Options::exe, or SYSTEM.CNF's BOOT)
        void (*bind)() = nullptr;          // binds its natives when it starts (null: those bound before run)
        const LibspuData *libspu = nullptr; // its libspu's variables (null: Options::libspu)
        LibpressData libpress;             // its libpress's default commands
    };

    // What one VBlank shows: the displayed area of picture memory as RGBA (R in the low byte, alpha 0x80), rows of
    // width. Valid during the onVBlank call only.
    struct Picture
    {
        const uint32_t *rgba = nullptr;
        uint32_t width = 0, height = 0;
        bool enabled = false; // the display is on (SetDispMask)
    };

    struct Options
    {
        std::string cue;                   // the player's disc image
        std::string exe;                   // the executable on the disc (empty: SYSTEM.CNF's BOOT)
        uint32_t stack = 0x801FFFF0u;      // the stack pointer the program starts with (SYSTEM.CNF's STACK)
        std::string outDir;                // the log and the per-frame records (a scratch folder; empty: stderr, none)
        uint32_t frameLimit = 0;           // stop after this many VBlanks (0: none)
        int32_t ticksPerVBlank = 20000;    // lifted-code checkpoints between VBlanks
        // Called at each VBlank (the game thread), after the frame's events: the picture to show. A window presents and
        // paces here; null: nothing shown.
        std::function<void(uint64_t frame, const Picture &picture)> onVBlank;
        // The pad in port 1 at each VBlank: PS1 digital pad buttons, bit set = pressed (bozo::libs::PadButton's order).
        // Null: no buttons (or the PS1_PAD script).
        std::function<uint16_t(uint64_t frame)> pad;
        // libspu's variables (LibspuData).
        LibspuData libspu;
        // Called at each VBlank (the game thread) with its sound: stereo 16-bit samples at kAudioRate, interleaved.
        // Null: mixed (the game reads its voices back) but not heard.
        std::function<void(const int16_t *frames, size_t count)> onAudio;
        // Set from any thread: the run ends at the next VBlank.
        std::atomic<bool> *stop = nullptr;
        // The memory cards in slots 1 and 2: a raw 128 KiB card image each, as emulators keep them (a missing file is a
        // new card, written at the first save). Empty: no card in the slot.
        std::string memoryCard[2];
        // Save states (requestSaveState): the game's tag in a state's header (a state of another game is refused), the
        // port's own sections saved after the runtime's (null: none), and a state loaded before the first instruction
        // runs (empty: none; a state that cannot be loaded stops the run, code 9).
        std::string stateTag = "ps1";
        state::Sections *stateSections = nullptr;
        std::string loadState;
    };

    // Loads the executable from the disc, runs it from its entry point until it stops (frameLimit, stop, or a fault),
    // and returns the exit code: 0 stopped as asked, otherwise a fault (the log says which).
    int run(const Program &program, const Options &options);
    // Runs programs[0]; the BIOS's LoadExec(name, ...) loads the program whose exe is that name and starts it at its
    // entry with the stack LoadExec gives, the kernel's state (handlers, events, interrupts) as at the start.
    int run(const std::vector<Program> &programs, const Options &options);

    // Puts the card image at `path` in slot 0 (slot 1) or 1 (slot 2), or takes the card out (empty path). run() does
    // this with Options::memoryCard.
    void insertMemoryCard(int slot, const std::string &path);

    // The VBlanks so far (any thread).
    uint64_t frames();

    // Save states (docs/ps1-target.md "Save states"), asked from any thread. The game thread saves at the end of a
    // VSync call made from lifted code (no native between, no interrupt handler running): the next where that holds,
    // for up to 600 VBlanks. A load happens at the next VSync: the run goes on from the state. `done` (optional) is
    // called on the game thread with the outcome.
    using StateDone = std::function<void(bool ok, const std::string &message)>;
    void requestSaveState(const std::string &path, StateDone done = {});
    void requestLoadState(const std::string &path, StateDone done = {});
}
