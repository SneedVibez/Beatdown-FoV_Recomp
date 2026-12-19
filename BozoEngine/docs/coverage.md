# Coverage matrix (engine 0.7.5, 2026-12-01)

Which PS2 libraries and IOP modules the engine answers natively, which games link them, and what is not there at all.
Source: this engine at release 0.7.5, its specs (`docs/specs/libraries.md`, `docs/native-irx.md`, `docs/save-states.md`),
and the symbol maps of six ports.

## How to read this

- **"Registered" = the engine answers that call by name** (counted from the engine's call tables). It does not say a game *uses* the call.
- **"Linked by" = the call's name is in the game's ELF symbol map** (`recomp/*_symbols.txt`, made by `symbolmap`). Six ports have such a
  map: Amplitude, JC2, Steambot, Shinobido, SC3, TTA. TMB, DC, Onimusha, VP2S and BoFDQ have none in that form: not surveyed.
- **Linked is not exercised.** Proof that a port really calls and survives a function needs its call log (the engine has one: `docs/specs/calllog.md`).
  This page does not claim proof for any port.
- Some `sce*` names in an ELF are the SDK's own C code (`sceVu0*` matrix maths, `sceGifPk*` packet builders): they are recompiled with the
  game and need no engine answer. They are listed separately, not as gaps.

## A. EE-side SDK libraries

| Library | Engine file | Calls registered | Linked by (of 6 surveyed) | Notes from the engine's own spec |
|---|---|---|---|---|
| libpad, libmtap, libdbc, pad2, vibration | `libs/pad.cpp`, `pad2.cpp` | 46 + 12 | all 6 (12-35 calls each) | DualShock 2, multitap slots, pressure, actuators; input from a frame-keyed script or the PC's devices |
| libmc (memory cards) | `libs/mc.cpp` | 21 | all 6 | card contents kept in memory/host files; `sceMcUdCheckNewCard` not registered |
| libcdvd + file I/O (`sce Open/Read/Lseek...`) | `libs/cd.cpp` | 35 | all 6 | disc image read natively; streaming (`sceCdSt*`) registered; drive timing modelled (spec 8.2) |
| libmpeg + libipu | `libs/mpeg.cpp`, `ipu_stream.cpp`, `mpeg_ffmpeg.cpp` | 12 | all 6 | movies through FFmpeg. 14 linked `sceMpeg*` names are NOT registered (decode mode, RAW8 pictures, ref buffers): spec 9.8 "Open" |
| libgs (GS library helpers) | `libs/gs.cpp` | 14 | all 6 | draw/display env, load/store image; ExecStoreImage readback fails explicitly when unsupported |
| libdma | `libs/io.cpp` | 15 | 4 of 6 with 13-15 calls (JC2, Steambot, Shinobido, SC3); 1 in Amplitude, none in TTA | |
| libsif (SIF RPC, IOP heap, module loading) | `libs/sif.cpp` | 33 | all 6 | EE-side `sceSifRegisterRpc` family is "unwritten until a game reaches it" (spec 14.2a); `sceSifSendCmd` path needs a port-supplied producer |
| libc / libm | `libs/libc.cpp`, `libm.cpp` | 21 + 4 | all 6 | `sceDeci2*` answers -1; `scePrintf`/tty native |
| libkernel (threads, semaphores, interrupts, timers) | `ee/kernel.cpp`, `libs/timer.cpp` | all kernel functions of the reference boot are native (spec 4) | all | save states cover threads, semaphores, handlers, deadlines |
| VU0 microprograms | `libs/vu0.cpp` | 8 programs | n/a | **Twisted Metal: Black's** programs only (the file says so), written into the engine: not a general VU0 library. How the other ports handle their own VU0 code is not surveyed here |
| 989SND sound driver | `libs/snd.cpp`, `snd989.cpp` | RPC commands (spec 15.3) | n/a (IOP side) | the biggest single piece (3,000 lines); native mixer and libsd under it |

## B. IOP side (compiled disc libraries, "native IRX")

The engine does not run an IOP. A disc's `.IRX` can be relocated and statically translated to C++ offline (`tools/native_irx`),
and its SDK imports are bound to native services (`docs/native-irx.md`).

| IOP library | Status |
|---|---|
| loadcore, stdio, sysclib, sysmem, thbase, intrman, timrman, sifman/sifcmd, ioman | native, "strict subset" (unimplemented imports fail explicitly) |
| cdvdman | partial: read, sync, error, callback, seek, standby, stop, pause, disk type/ready, tray, clock, status, media mode; everything else rejected |
| libsd (sound) + the mixer | native; compiled modules' libsd imports reach it without a LIBSD image |
| 989SND.IRX | native model (spec 15) |
| ADX driver (CRI), used by Soulcalibur III | works through the native IRX path (configured with module arguments) |
| mcman/mcserv, padman | answered at the EE-library level (A above), not as IOP modules |
| **USBD, USB device drivers (e.g. EyeToy's OV519.IRX)** | **none.** No USB, camera, keyboard, microphone or USB mass storage in the engine (searched `runtime/`, `recompiler/`, `tools/`, `docs/`: no reference) |
| **DEV9 / network (inet, netcnf), HDD, i.LINK** | **none** in the engine. `boubou666/PS2_Network_Recomp` is a separate survey tool, not engine code |
| SIO2 (multitap/memory card bus) | not needed: pad and cards are answered above the bus |
| Device registers | "not available" by design: no GS/VIF/DMA/SPU2 hardware backend |

## C. Linked by the six ports but not registered (156 names; needs per-call verification)

| Group | Count | Reading |
|---|---|---|
| `sceVu0*` (38), `sceVpu0Reset`, `sceGif*` packet helpers (4), `sceGsSwapDBuff*`/`sceGsSetDefDBuff`/`sceGsGetGParam`/`sceGszbufaddr` | ~48 | SDK C code or helper code the game carries: likely recompiled, not gaps |
| `sceSif*` (30: command handlers, RPC server loop, ELF loading, reboot notify, module stop/unload) | 30 | game-side RPC servers and loaders; the engine says it writes these "when a game reaches it" |
| `sceMpeg*` (14), `sceIpu*` (3) | 17 | movie features not yet needed (see A) |
| `sceDeci2*` (11) | 11 | debug transport: answered -1 as one family in `libc.cpp` |
| Directory and file-management I/O: `sceDopen/Dread/Dclose`, `sceMkdir/Rmdir/Remove/Rename`, `sceMount/Umount/Format/Sync`, `sceChdir/Chstat`, `sceAddDrv/DelDrv`, `sceSymlink/Readlink`, `sceLseek64/Ioctl2` | ~17 | not registered. Probably unused at run time (games read the disc and use memory cards), but unverified |
| `sceScf*` (8): language, aspect, time zone, SPDIF | 8 | console settings reads; not registered. Games that show a language or aspect choice may call them |
| `sceCd*` extras (7): `Standby`, `Pause`, `TrayReq`, `PowerOffCallback`... | 7 | the native IRX path supports some of these; the EE path does not register them |
| `sceSd*` remote (6) | 6 | IOP-side sound remote; reached through native libsd for compiled modules |
| `sceMSIn_*` (6) | 6 | names from one game's ELF, purpose not checked |
| `scePadGetButtonMask`, `sceMcUdCheckNewCard` | 2 | single missing calls |

## D. What this tells us

1. The engine covers the whole common path every surveyed game links: pad, memory cards, disc and files, movies, GS helpers, SIF, libc/libm,
   kernel, sound (989SND + libsd + mixer), and it can save and restore the whole running game (`docs/save-states.md`).
2. The first real gap by game is **USB** (EyeToy, plus any game with a USB keyboard, mouse, headset or camera) and **network** (online games).
   Both need new IOP-side services, and the engine's own rule is that a service must "implement a reusable SDK contract, not recognize a
   particular game". A camera game (the EyeToy camera's `OV519.IRX` is a USB driver) is the clearest case.
3. The only VU0 microprograms in the engine are Twisted Metal's. Whether other games' VU0 code is recompiled as ordinary code or needs
   native programs of its own is the next thing to check per port.
4. There is a doc-writing habit worth keeping: the specs list their own "Open" points and the engine's policy is to write a call only when a
   game reaches it. The matrix should follow it: a missing call is "not reached yet", not "unsupported".

## E. To make it authoritative (open work)

- Generate the registered list from the engine's tables on each release, so the matrix cannot go stale.
- Ask each port session to run its game headless with the engine's call log on, and aggregate "called by" per call (replaces "linked by").
- Survey the ports without a symbol map in that form.
