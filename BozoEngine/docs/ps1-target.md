# The PS1 target

BozoEngine's second machine: PlayStation games recompiled to native code, beside the PS2 (EE) machine and sharing
its platform layer (the window, the pads, frame pacing, the present path). Nothing in the EE runtime, the
recompiler or the EE libraries changes for it. A PS2 port links exactly what it linked before.

The first game is Ninja: Shadow of Darkness (SLUS-00435). Its port lives in the game's own repository and builds
BozoEngine as a subdirectory, as the PS2 ports do. This document describes the engine side. The game's notes
(`docs/RECOMP_NOTES.md` in the port) describe what is particular to that game.

Clean room, as for the rest of the engine. The hardware facts come from psx-spx (nocash) only. No emulator source
was read, translated or copied. No BIOS image is used. The library semantics described here come from observing
the game's own calls (arguments, the memory they change, what callers expect) and from psx-spx.

## 1. Layers

| Layer | Where | What |
|---|---|---|
| Lifter | `tools/ps1/` | R3000A (MIPS I + GTE) to C++, one function per guest function. Python, moved from the proof of concept as it is. `--namespace` puts a program's functions in a C++ namespace, so two programs of one disc link together (without it the output is unchanged). bozo-recomp's R3000A profile (`recompiler/src/r3000a.cpp`, `--profile r3000a` / `r3000a-module`) does the same in C++: its output is this lifter's, line for line but the first comment. |
| CPU runtime | `runtime/ps1/runtime.cpp`, `bozo/ps1/recomp.h` | the guest context, the memory map, the dispatcher, non-local returns, code modules loaded at run time |
| Kernel | `runtime/ps1/runtime.cpp` | the BIOS's A0/B0/C0 functions answered natively, events, the interrupt chain, the VBlank, LoadExec as a switch between a port's programs |
| Save states | `runtime/ps1/runtime.cpp`, `bozo/state.h` | the whole state saved at the end of a VSync call and loaded by entering the saved calls again (section 3) |
| Memory cards | `runtime/ps1/memcard.cpp` | the BIOS's card and file functions on `bu00:` / `bu10:` over a raw 128 KiB card image of the player's |
| GTE | `runtime/ps1/gte.cpp` | the geometry coprocessor's registers and commands |
| libetc | `runtime/ps1/runtime.cpp` | VSync, the pads (StartPAD / the pad buffers) |
| libcd | `runtime/ps1/libcd.cpp`, `disc.cpp` | CdInit, CdControl(F/B), CdSync, CdReady, CdRead(Sync), CdMix, CdSearchFile, over a model of the drive's position (CD-DA play, reports) read from the player's .cue/.bin; the streaming library (StSetRing, StSetStream, CdRead2, StGetNext, StFreeRing) and its XA-ADPCM audio |
| libpress | `runtime/ps1/libpress.cpp` | libpress's driver (MDEC_reset, MDEC_in, MDEC_out, their syncs, status): the MDEC's decoding done natively |
| libgpu | `runtime/ps1/libgpu.cpp` | libgpu's driver: the table of functions its public calls reach the GPU through (queue, GP1, packets, ordering tables, image load/store, clear, reset, sync, status), answered natively, its primitives handed to a backend |
| libspu | `runtime/ps1/libspu.cpp` | the functions of libspu that reach the sound processor (its set-up, transfers, the internal register setters, voice attributes, keys and their status, voice and main volumes), answered on the engine's native mixer (`bozo/audio/mixer.h`); the processor's registers for the code that writes them itself (reverb, the SPU's IRQ, DMA4); CD-DA from the drive's play position |
| Soft backend | `runtime/ps1/soft_gpu.cpp` | the first backend: a software rasteriser over a 1024 x 512 16-bit picture memory, the authority on picture memory |
| GL picture | `runtime/ps1/scene.cpp`, `bozo/ps1/scene.h` | what libgpu draws into the displayed area, recorded as the engine renderer's draws, so the window draws it at its own resolution |
| Presenting | `runtime/ps1/window.cpp` (BOZO_APP) | the displayed area drawn by the renderer each VSync (the GL picture), or as RGBA through `Renderer::setBackdrop`; the pads from `app::DevicePad`; the sound on `app::AudioDevice` |

## 2. Answering at the call

The rule is the engine's: the game's library calls are answered, the hardware is not emulated. For the PS1 that
means the following.

- **The game binds its library functions by address.** A port lists which guest function is which library call
  (`ps1::bind(0x80058150, ps1::libgpu::DrawOTagEnv)`). The dispatcher answers a bound address natively before any
  lifted code. The lifter routes every call to a bound address through the dispatcher (`--externals`).
- **libgpu, at its driver.** libgpu's public functions (ResetGraph, LoadImage, PutDrawEnv, DrawOTagEnv...) keep their
  bookkeeping: the DRAWENV and DISPENV records they keep, the packets they build, the state other library functions
  read back. They reach the hardware only through a table of driver functions inside the library, which is where
  the hardware starts.
  - Natives answer that table instead. The first game's table holds: the command queue, a GP1 write and its
    read-back, a packet, an ordering table, image load and store, the clear, the GPU information, reset, sync and
    status.
  - The queue runs each command at once, so DrawSync never waits.
  - Primitives go to the backend as they are asked for.
  - Images are copied directly into or out of picture memory.
  - Nothing goes through DMA or the GPU's ports.
  - Answering the public functions instead would mean redoing their bookkeeping in native code and keeping it in
    step with the game's own records. Answering the driver keeps the library's semantics exactly as the game's code
    has them.
- **VSync** (libetc's public function) is answered natively. Each VSync the game asks for is a display frame:
  - the VBlank goes to the game's interrupt handlers, which count it;
  - the pads are read;
  - the drive moves 1/60 s;
  - the picture is published, and the frame is held to 60 a second in a window.
  - A loop that never calls VSync (a load) still gets a VBlank every 20,000 checkpoints of lifted code.
- **libspu, at the functions that reach the sound processor.** libspu has no driver table: its functions write the
  processor's registers themselves, through a pointer to them. The ones that do are answered natively, and the rest of
  libspu (the sound memory allocator, the transfer mode and callback bookkeeping, the event set-up) stays the game's
  code. In the first game that is 13 functions:
  - `_spu_init`, the processor's start state (silent voices on libspu's looping silent block);
  - the transfers: by I/O, and libspu's transfer function (its address, direction and the transfer itself). The
    transfer is copied at once, then the DMA channel's end interrupt is raised so libspu's end callback runs. That
    callback is a native too: it calls the game's transfer callback, or delivers libspu's transfer event;
  - the internal setters libspu writes one register through (by index: a value, or an address in 8-byte units);
  - `_SpuSetVoiceAttr` (an SpuVoiceAttr's fields by its mask, the note converted with libspu's own integer
    arithmetic), SpuSetKey, SpuGetKeyStatus and SpuGetAllKeysStatus, and the voice volume, voice pitch and main volume
    calls.

  Each answer acts on the mixer's voice state, the one the PS2's libsd plays on. The PS1's 24 voices are one of the
  mixer's groups, with the same ADPCM blocks, envelopes, volume sweeps and Gaussian interpolation. The mixer runs at
  the processor's own rate, 44.1 kHz: 735 samples each VBlank, so a pitch of 0x1000 plays one sample per output
  sample. What a call sets takes effect from the next VBlank's samples. A status read sees the voices as of the last
  VBlank. A port gives the addresses of the three libspu variables these natives share with the rest of libspu
  (`ps1::LibspuData`).
- **The sound processor's registers** (psx-spx "SPU"), for code that writes them itself: a libspu whose functions
  are not bound, or libsnd, which stays the game's code and reaches the processor through libspu and the registers.
  Every register at 0x1F801C00-0x1F801FFF reads back what was last written, except the ones the processor itself
  moves: a voice's envelope (ENVX) and current volumes, the ended voices (ENDX), the main volume and SPUSTAT. They
  act on the same mixer group as the natives:
  - the voices' settings, key on and off, the main volume, the CD volume and SPUCNT's CD bit;
  - transfers through the FIFO (the transfer address, then halfwords at 0x1F801DA8) and through DMA channel 4, in
    both directions;
  - the reverb: its 32 registers (dAPF1 to vRIN) as written, the work area from mBASE to the end of sound memory,
    vLOUT / vROUT, EON, and SPUCNT's bit 7. The mixer runs them as written: the Room settings written register by
    register give the same samples as the mixer's own Room mode;
  - the SPU's IRQ: the IRQ address with SPUCNT's bit 6. A voice reading the address's block, a transfer writing over
    it, or the capture buffers' position (bytes 0x000-0xFFF) reaching it sets SPUSTAT's bit 6 and raises interrupt 9.
    Clearing SPUCNT's bit 6 acknowledges it;
  - not played: noise and pitch modulation (logged once when set).
- **Root counters** (psx-spx "Timers"). The three counters count from the checkpoints of lifted code, at the
  VBlank's rate: 564,480 system clock cycles, 263 lines and 111,860 dots a VBlank (the system clock / 8 for counter
  2's source). A counter's value, target and mode read back; its interrupt at the target or at 0xFFFF (mode bits 4
  and 5, once or repeated) is raised as interrupts 4 to 6, at its time between two VBlanks: the budget of lifted code
  ends at the next counter interrupt as at the VBlank. The kernel's own timer handlers are kept: a counter's
  interrupt delivers its event (class F2000000h + n, EvSpINT), and is acknowledged there when such an event is
  enabled. Otherwise it goes to the interrupt handlers the game queued (SysEnqIntRP) or its hook. More than 256
  interrupts between two checks have the rest dropped, logged once.
- **CD-DA** plays from the drive model's position: the raw sectors of the track playing (any file of the .cue), 588
  samples a sector, 735 a VBlank, at the CD volume libcd's initialisation sets. Native CdInit sets that volume, as
  libcd's reset does, and libspu's `_spu_init` turns the CD input off, so the result follows the game's
  initialisation order. CdMix's four attenuations apply to the CD's sound; CdInit puts them back to 0x80 (left to
  left, right to right), as libcd's reset does.
- **Movies: libcd's streaming, at its public calls.** StSetRing, StSetStream, CdRead2, StGetNext, StFreeRing and
  StUnSetRing are answered natively. A read with the streaming bit moves through the file at the drive's speed (150
  sectors a second at double speed) and puts each video sector of a frame in the library's ring, as the library lays
  it out: a 32-byte header a slot (its first halfword the slot's state), then the slots' 2,016-byte data. StGetNext
  hands out a whole frame; StFreeRing frees it. Audio sectors that pass the Setfilter file and channel are decoded
  as XA-ADPCM (psx-spx "CDROM XA Audio ADPCM Compression": the four filters, 4- and 8-bit, mono and stereo, 37.8 and
  18.9 kHz), resampled to 44.1 kHz and played as the CD input, after 3,000 stereo pairs are there. A frame that
  finds the ring full is dropped; each stream's end is logged with its frames delivered and dropped.
- **Movies: libpress, at its driver.** libpress's DecDCTin, DecDCTout and their callbacks stay the game's code; they
  reach the MDEC only through MDEC_reset, MDEC_in, MDEC_out, their syncs and status, which are answered natively.
  MDEC_in decodes the command it is given (psx-spx "MDEC"): the quantisation tables, or macroblocks (run-length
  codes, zigzag order, dequantisation, the inverse DCT, YUV to RGB) to 24, 15, 8 or 4-bit pixels. MDEC_out copies
  the next pixels and delivers DMA1's end interrupt at once, so libpress's out callback runs as on the hardware.
  MDEC_reset(0) sends the library's two default commands; a port gives their addresses (`ps1::LibpressData`).
- **Several programs.** A disc may start with a program that runs another through LoadExec (A0:51), a movie player
  in front of the game for instance. A port lifts each program (the lifter's `--namespace` keeps their names apart)
  and gives `ps1::run` the list, each with its executable's name and its bindings. LoadExec ends the running
  program: the kernel's state (handlers, events, interrupt masks, DMA, pads, root counters, the module seen last)
  and libcd are reset, the overrides cleared, and the named program is bound, loaded from the disc and started with
  the stack LoadExec gives.
- **Memory cards.** The BIOS's card functions are answered over a card image per slot (`Options::memoryCard`,
  `insertMemoryCard`): a raw 128 KiB image, as emulators keep them (psx-spx "Memory Card Data Format"). A missing
  file is a new, formatted card. Each change is written to the file at once, through a temporary file.
  - `_card_info` and `_card_load` answer at once with the SwCARD event: EvSpIOE when a card is there, EvSpTIMOUT
    when the slot is empty.
  - `_card_read` and `_card_write` move one 128-byte frame and answer with the HwCARD event. `_new_card` does
    nothing.
  - The file functions are synchronous: `open` (FCREAT with its block count), `lseek`, `read`, `write`, `close`,
    `firstfile` / `nextfile` (`?` and `*`), `rename`, `erase`, `format`.
  - Not answered: the asynchronous file mode (a game waiting for the HwCARD event after `read` or `write`), and the
    "new card" answer, which a console gives once after a card is inserted. A test run has no card unless it gives
    one, so its frames are a console's with no card.
- **Sound output.** Each VBlank's samples go to the port (`Options::onAudio`), to a WAV file, or to the window's sound
  device at 44.1 kHz (`app::AudioOptions::rate`; the device converts the rate). Each frame's record carries their
  digest, so the per-frame regression runs cover the sound too.
- **What is not answered yet** still reaches the register stand-ins left from the proof of concept. This covers the
  interrupt and DMA controls the kernel stand-in uses and one CD controller initialisation. Each register access is
  logged once, so the list of what remains is visible in every run. A GPU, DMA2 or DMA6 access is reported as an error and counted on the run's last line: libgpu
  is answered entirely, and the first game reaches none.

## 3. The CPU runtime

- One context: `r[32]`, `hi`, `lo`. GTE state is in `gte.cpp`.
- **Memory.** 2 MB of RAM, mirrored through KUSEG/KSEG0/KSEG1, and the 1 KB scratchpad.
- **Calls.**
  - A `jal` to a known function is a direct C++ call.
  - `jalr`, jump tables that leave the function, and calls into code loaded at run time go through the dispatcher.
- **Non-local returns.** A function may return somewhere other than where it was called from (a `jr` through a copy
  of `ra`, a `j` into another function's epilogue). The runtime handles this as follows:
  - Each call records where control actually returned (`Ctx::ret`).
  - Each caller checks it against the return address it expected.
  - If they differ, the caller unwinds to the frame that expects it.
- **Code modules.** Overlays such as a level's code, read from the disc at run time, are lifted at offset 0 against
  a module base. They are registered with a few identity words. The dispatcher recognises a module where the game
  first calls its entry. The lift may route some of a module's own functions through the dispatcher (its
  `externals`), so that a port can answer them.
- **Save states.** `requestSaveState(path)` / `requestLoadState(path)` from any thread; F5 / F7 in the window, by
  the slot F6 picks. The game thread acts at the end of a VSync call.
  - **When.** A state is saved at the end of a VSync call made from lifted code, with no other native running
    (a BIOS call, a bound function) and no interrupt handler. Then the host stack holds only lifted functions, each
    stopped at a call. A save asked elsewhere waits for the next such VSync, for up to 600 VBlanks.
  - **What.** The program running (by its file on the disc), its calls (each frame's function, the `ra` it was
    entered with, the call it is in), the registers, RAM and scratchpad, the kernel's state (interrupts, events,
    the pad buffers, DMA, the GPU packet), and each part's own: the GTE, libcd's drive, stream and XA decoder,
    the mixer and libspu's settings, libgpu's read-back, picture memory and the GPU's settings, the MDEC, the
    memory cards' open files, the GL picture's 2D walk. Then a port's own sections (`Options::stateSections`).
    The card images are the player's files, and are not in a state.
  - **Loading.** A load throws out of the VSync to `run()`, which puts the state back and enters the saved calls
    again from the outermost. The lifter gives each function a resume check at its start: while a state is being
    resumed, the function goes straight to the call it was in. The call is keyed by the `ra` its callee was
    entered with. From there it calls the next frame. A frame whose callee was entered with the frame's own `ra`
    left by a tail jump: it calls the next frame and returns. The innermost frame's VSync call returns the saved
    registers, and the game goes on.
  - **Checks at save time.** Each frame's key must be one of its function's call sites. The lift lists them in
    the function table (`FuncEntry::resume`). A state that would not resume is not written.
  - **Not covered.** A `jalr` that links into a register other than `ra` and then goes on is taken for a tail
    jump. No game seen so far does this.

## 4. Presenting and pacing

`window.cpp` runs the game on `app::runWindow`'s game thread. At each VSync it takes the following steps.

1. It draws the displayed area with the renderer, at the window's resolution (the GL picture, below), when what is
   shown was drawn by primitives since the window opened.
2. Otherwise it converts the displayed area of picture memory to RGBA, in 15-bit or 24-bit colour as the DISPENV
   says (alpha 0x80, opaque for the renderer), and publishes it with `Renderer::setBackdrop` (held, so a load keeps
   the last picture). `WindowRun::glPicture` off always does this.
3. It holds the frame to 60 Hz with `app::FramePacer`.
4. It reads the pad through `libs::PadInput` (`app::DevicePad`). The bit order of `libs::PadButton` is the PS1's
   digital pad order. The pad buffer gets the PS1's active-low bytes.

Headless, the same steps run without the window. A run can also write the displayed area or all of picture memory
as PNG at given frames, to scratch folders only.

### The GL picture

The soft backend keeps drawing every primitive into picture memory: it stays the authority for what the game reads
back, for textures and for the per-frame records, so a headless run and its baselines do not change. In the window,
the recorder (`scene.cpp`) also takes each primitive as the soft backend parses it, and keeps it as a draw for the
engine renderer:

- **Display buffers.** Each area the display has shown is a buffer. A primitive drawn into a buffer is kept for it,
  after a backdrop: the buffer's pixels before its first draw, at 1x, drawn first. When the display moves to
  another buffer, the one it leaves starts over. At each VSync the shown buffer's draws are drawn, its screen the
  displayed area in picture memory, at the window's size times the render scale.
- **Writes that are not primitives** (an image load, a copy, a fill) into a buffer with draws fold them into a new
  backdrop: what is shown then is the soft picture at 1x, until the next frame. So is a buffer drawn into while it
  is shown, from its second VSync in a row.
- **Positions** are picture memory pixels, the drawing offset added, then half a pixel right and down: the hardware
  samples a pixel at its integer point and GL at its centre, so the shift puts the two on the same spot. At 1x they
  then cover the same pixels and pick the same texels, but for the hardware's edge rules on slanted edges. Lines are
  drawn through the pixels' centres. A triangle or line 1024 pixels wide or 512 high or more is not drawn, as on
  the hardware (psx-spx "GPU Render Polygon Commands").
- **Textures** are 256 x 256 pages decoded from picture memory when the primitive is drawn: the page at its colour
  depth, through its CLUT and the texture window, colour 0 transparent (alpha test). A decode is kept while picture
  memory under its page and CLUT is unchanged (cells of 64 x 16 pixels, stamped at each write). Each page, CLUT,
  window and variant has its own GPU copy (`Material::tex0`). Sampling is point, as on the PS1.
- **Semi-transparency**: B/2 + F/2, B + F, B - F and B + F/4 as the GS blend (A - B) * C + D with a fixed C. A
  textured semi-transparent primitive is drawn twice: its texels without the semi-transparency bit opaque, then
  those with it blended.
- **Not reproduced**: the mask bit (set and check), dithering, the 24-bit display (shown by the soft picture), the
  sub-pixel positions the GTE computes (vertices are whole pixels, as libgpu has them).

### Widescreen

`bozo/ps1/scene.h`'s `setWidescreen(on)` shows the GL picture 16:9 (`SceneFrame::wide`, `app::setPictureAspect`).
The soft picture, the game state and the per-frame records do not change; with it off, nothing changes.

- **The game's culling sees 16:9.** RTPS and RTPT narrow the projected X by 3/4 around the screen's centre
  (`gte.cpp`), so what a game clips or culls against its 4:3 screen covers the wider view. The recorder then
  stretches each 3D primitive's X by 4/3 from the buffer's left edge, and the screen is 4/3 as wide.
- **The 2D keeps its proportions.** A port names how many of its ordering table's last entries hold its 2D
  (`setUiSlots`; a table of fewer than 64 empty entries has none). GpuDrawList walks the table twice: first to count
  its empty entries, then marking the primitives after the given one as 2D. Lines stay 3D (a game's rain). 2D
  primitives that touch (8 pixels or less apart, in any order) form a group, placed by the third of the screen its
  centre is in: left groups stay at the left edge, centre ones move by half the added width, right ones by all of
  it. A group of 98% of the width and 90% of the height or more (a full-screen picture) is stretched instead.
- **Backdrops.** Picture memory narrowed by the GTE is tracked in cells of 64 x 16: a cell is marked by a 3D
  primitive drawn while the GTE projected within the last 30 VBlanks, cleared by a fill or load covering it, carried
  by copies (`scene_copied`). A backdrop half or more marked is stretched; another, on a wide frame, stays 4:3 and
  centred.
- **A game that stops drawing its 3D** (a pause over the last frame) gets the buffer as it was before its 2D: each
  buffer keeps a clean copy taken when the walk reaches the 2D after 3D, with that frame's 2D. While only 2D is
  drawn, the clean copy is the backdrop and the kept 2D is replayed, placed as above (its textures kept under their
  own keys). A whole-buffer copy carries both to the other buffer.

`WindowRun::widescreen` sets it at the start. With `WindowRun::videoSettings` and `video::offerWidescreen(true)` it
then follows the player's setting (the Video tab, `video::post`) at each VBlank.

### The player's settings and a port's own options

`WindowRun::videoSettings` gives the window the player's video settings (`bozo/app/video_settings.h`: video.ini, the
F2 Video tab, a port's menu through `video::post`); the port calls `video::loadAtStartup` first. A test run leaves
it off and gets the defaults.

A port's own `Options::onVBlank` still runs at each VBlank in the window, before the picture (the game thread: it may
write the game's RAM, for cheats). Its `Options::stop`, once set, ends the run as closing the window does (a Quit in
its menu). A port answers a game function of its own with `bind` (its address in the lift's `--externals`), and may
call the game's functions from it with `rt_call` (its registers saved and restored around the call).

A function of a code module is answered the same way with `bindModule(module, offset, ...)`, wherever the game
loads the module. The module's lift routes that offset through the dispatcher (`ps1_lift_module.py`'s `externals`),
and `run()` refuses to start if it does not. The native reads the module's own variables at `moduleBase(module)` +
offset. The first game answers its front end's OPTIONS menu this way.

## 5. Order of work

1. Done: the proof of concept's runtime moved in, unchanged in behaviour. Its per-frame records matched.
2. Done: libgpu's driver answered natively, and the GPU and DMA2/DMA6 register paths removed. The first game's
   pictures are identical to the proof of concept's at ten frames from boot to its first level.
3. Done: VSync answered natively.
4. Done for scripted input: the window shows the picture at 60 frames a second, and the pad reaches the game through
   `libs::PadInput`. The first game reaches its first level and its player moves. A person playing through that
   level with a keyboard or gamepad is still to be checked.
5. Done: libspu natively, and CD-DA. The first game reaches no SPU register. Its sound plays in the window, and a
   headless run can write it to a WAV file. Its game logic is unchanged: the same GTE operation count over its
   1,500-frame level run. Not yet compared with a console by ear.
6. Done: the GL picture. The first game's window draws its picture at the window's resolution. Its game state is the
   same as with the soft picture, and the two pictures match but for resolution (scenes compared at six VBlanks
   from the menus to the first level).
7. Done: movies (libcd's streaming, XA-ADPCM, libpress's driver) and LoadExec between programs. The first game's
   boot program plays both its movies with their sound and starts the game, which is the same as when started
   alone (its baselines are unchanged).
8. Done: widescreen with the game's culling at 16:9 and its 2D placed at 16:9, the player's video settings, and a
   port's own VBlank work and stop in the window. The first game's levels, title and pause were checked at 16:9
   in PNGs; its baselines are unchanged. A port may also answer a code module's function (the first game's front
   end OPTIONS menu, checked headless).
   Memory cards: the first game saves in its shop, loads from its title menu, and overwrites its save, checked
   headless on a card image; its baselines (no card) are unchanged.
9. Done: save states. In the first game, a state saved in its first level, in its front end (a code module) and
   during its boot program's movie was loaded in a new process. The 299, 200 and 1,199 VBlanks after it were the
   same as the run that saved it (RAM, picture memory, GTE, sound, checkpoints). Its baselines are unchanged.
   F5 / F7 in a shown window are not checked yet.
10. Done: the sound processor's registers (reverb, the SPU's IRQ, FIFO and DMA4 transfers) and the root counters'
    interrupts, which libsnd needs for its tick. Checked by synthetic tests (below). The first game uses neither
    libsnd nor reverb: its boot program writes some registers itself, and its runs (the baselines and the boot
    program's 1,500 VBlanks) are unchanged. A game with libsnd is not checked yet.
11. Done: the R3000A profile in bozo-recomp. On the first game (its executable, its boot program and its 19 level
    modules) and on the four test programs, its output is the Python lifter's, line for line but the first comment,
    with the same summaries. The Python lifter now analyses its functions and writes its late labels and a module's
    entries in address order (sets were iterated before); the first game's lift is unchanged. The first game's port
    now lifts with the profile: the same files, and its baselines and boot program run are unchanged.

## 6. Tests

These tests run with `BOZO_PS1`.

- `ps1_libgpu`: the driver natives over the soft backend, on a guest RAM of their own. Each case checks what
  psx-spx defines:
  - an image load and store round trip;
  - both clear paths: their exact edges, and the drawing area put back;
  - the ordering table's linked-list format;
  - a flat triangle's coverage and the top-left rule;
  - GP1(10h)'s answers;
  - the GP1 read-back and the queue.
- `ps1_libspu`: the libspu natives on the mixer, on a guest RAM of their own:
  - a transfer into sound memory and back, in whole 64-byte blocks;
  - the address setter's rounding;
  - a voice from an SpuVoiceAttr with every field, keyed on and off, through all four key statuses;
  - the VBlank's samples: full volume on both sides, then one side silenced, then the release;
  - libspu's note-to-pitch conversion: octaves, a semitone, the 0x3FFF limit.
- `ps1_spu_registers`: the sound processor through its registers only, as code with no native bound reaches it:
  - a sample written through the FIFO and read back by DMA4, and a DMA4 write read back;
  - a voice set up and keyed on by its registers: its envelope, ENDX, its samples, its release;
  - the reverb from its registers, work area, EON, vLOUT / vROUT and SPUCNT: each VBlank's samples the same as the
    mixer's own Room mode, a tail after the voice's release, nothing with SPUCNT's bit 7 clear;
  - the IRQ: reached by a voice, by a FIFO write and by the capture buffers' position; SPUSTAT's bit 6 and I_STAT's
    bit 9, acknowledged by SPUCNT's bit 6; nothing while bit 6 is clear;
  - SPUSTAT's mode bits.
- `ps1_scene`: the GL picture's recorder over the soft backend, without a window:
  - a buffer never drawn into, and a display turned off, left to the soft picture;
  - a flip, a clear before the first draw (in the backdrop, not a fold), then a flat triangle, a textured
    semi-transparent rectangle and a Gouraud semi-transparent quad: their positions, colours, texture coordinates
    and clip;
  - a 4-bit page decoded through its CLUT: the opaque, semi-transparent and transparent texels in each variant;
  - the B + F and B - F modes as blends;
  - a primitive outside every buffer not kept;
  - an image loaded over a buffer's draws folding them into its backdrop.
- `ps1_movie`: the movie natives on a guest RAM of their own:
  - a flat macroblock in 24-bit and 15-bit output, every pixel known;
  - a macroblock with one horizontal frequency: the ramp across its first block, the other blocks flat;
  - an XA sector of known samples: its count, the start after 3,000 pairs, the samples and the resampling rate;
  - CdMix silencing the CD's sound, and CdInit putting it back.
- `ps1_lifter`: the lifter run on a hand-assembled program, with the C++ it emits compiled and run. The program
  covers delay slots (a branch's and a call's), a return through a copy of `ra`, the `ra`-skip idiom, and an
  unaligned word through `lwr`/`lwl`.
- `ps1_memcard`: the memory cards through the BIOS calls a game makes. The checks:
  - no card: `_card_info` answers EvSpTIMOUT, and `open` fails;
  - a new card: EvSpIOE, no file, nothing written to disk before a change;
  - a file created with FCREAT, written, listed by `firstfile` (its name and size), and read back after the image
    is read again from its file;
  - the image's header and the directory entry's checksum;
  - `_card_write` / `_card_read` of a frame, with the HwCARD event;
  - `erase`, the erased block reused, and a full card refusing another file.
- `ps1_module`: the module lifter on a hand-assembled module, linked at 0 and placed at a base of its own, whose
  entry calls one of its functions routed as an external. The checks:
  - the module recognised where it is called, and its external reached through the dispatcher;
  - its base known once it is called (and no base for a module not loaded);
  - a native bound with `bindModule` answering the external, and reading the base.
- `ps1_state_save`, `ps1_state_load`, `ps1_state_reload`: save states on a hand-assembled program, lifted and run
  from a one-file disc of its own (`tests/ps1/state_case.py`). Its VSync is three calls deep, with a tail jump
  between, and a counter lives in a register. `run()` runs once a process, so the three tests run in order:
  - a state saved at the VSync after VBlank 10, each VBlank's words recorded;
  - a run started from that state: each VBlank after it as recorded;
  - a load asked during a run: first of a missing file, which fails and changes nothing, then of the state. The
    run goes back to VBlank 10, and each VBlank after it is as recorded.
- `ps1_root_counters`: root counter interrupts on a hand-assembled program, lifted and run from a one-file disc
  (`tests/ps1/rcnt_case.py`). Counter 1 counts lines to 131 and its interrupt goes to a handler the program queued
  with SysEnqIntRP, which counts and acknowledges it. Counter 2 counts the system clock / 8 to 17,640 and its
  interrupt goes to the kernel's timer event, whose function counts. Over 60 frames: 120 and 240 interrupts, one to
  three and three to five each frame.
- `ps1_r3000a_profile`: bozo-recomp's R3000A profile and the Python lifter on the lifter's, the save state test's,
  the root counter test's and the module test's programs: the same files, line for line but the first comment, and
  the same summaries.
- Later: the rasteriser's output for textured, shaded and semi-transparent primitives, and jump tables in the
  lifter's program.

A game's own runs (per-frame hashes through its menus and levels) live in its port, which has the disc.
