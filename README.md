# Beat Down: Fists of Vengeance — native PC port (BozoEngine)

A work-in-progress native Windows port of *Beat Down: Fists of Vengeance* (PlayStation 2, USA, SLUS-21150).

The game's own code is statically recompiled to C++ and its calls are answered with native PC code. There is no PS2
hardware emulation: no GS, no VU, no VIF/GIF, no SPU2. The game's RenderWare driver is answered directly by an OpenGL
renderer.

**This repository contains no game code or data.** You need your own copy of the disc. The recompiled code, the
extracted game files and the built program are made on your PC from that disc and are never committed.

## Credits

This port stands on the work of **[The Bozos](https://github.com/TheBozos)** (boubou666 and Arzaroth).

- **[BozoEngine](https://github.com/TheBozos/BozoEngine)** (v0.7.63, MIT licence) is the base for everything here: the static recompiler, the native kernel and
  libraries, the renderer, the sound mixer, the window, controller and settings layers. A copy is in `BozoEngine/`
  with its licence; a few small local fixes are listed in `docs/CROSSOVER_NOTES.txt`.
- The structure of the port follows The Bozos' own game ports, in particular *Steambot Chronicles*.
- Their other ports and their progress are listed on [RecompWatcher](https://thebozos.github.io/RecompWatcher/).

Thanks also to [LemonHaze420/beatdown](https://github.com/LemonHaze420/beatdown), whose reimplementation work on the
game's formats was the starting point for this project.

### The game

*Beat Down: Fists of Vengeance* was developed by **cavia** and published by **Capcom** (2005). All credit for the game
itself — its design, code, art, sound and writing — belongs to them. Beat Down: Fists of Vengeance is © Capcom Co., Ltd.
and © cavia. This project is not affiliated with or endorsed by either company.

**No game code is used in this project.** Nothing here was copied from the game: the repository holds only original
port code, BozoEngine, and lists of function names and addresses. The game's program and data are read from your own
disc on your own PC when you build and play, and none of that output is ever part of this repository.

## Status

Tested on Windows 11 with an NVIDIA RTX 2060 and an Xbox 360 controller, USA disc only.

"Tested by script" means an automated run with scripted controller input, checked by pictures and logs.
"Played" means a person played it in the window.

### Working

| Area | State | How it was tested |
|---|---|---|
| Boot, logos, title menu | Working | Played and by script |
| New game, character select | Working | Played and by script |
| Opening prologue and both opening cutscenes, with subtitles and voice | Working | Played; pictures compared with a PS2-accurate reference build |
| First fights and the streets after them, 60 frames/s | Working | Played (about 15 minutes); fights by script |
| Enemy behaviour, animation, HUD, minimap | Working | Played |
| Controller, with sticks reshaped for PC pads (light push walks, about 80% runs) | Working | By script with simulated sticks; feel not yet confirmed by hand |
| Sound effects, music, voice | Working | Recorded and compared between runs; not yet judged by ear after the latest changes |
| Saving and loading (memory card as a folder on the PC) | Working | By script: new save, overwrite, full card, load after restarting the program |
| Pause menu, including QUIT GAME back to the title | Working | By script: six quits in a row, then a fight |
| Loading screens | Shortened from 46 s to about 1 s in total up to the first fight | Measured by script |
| Fire, dust and hit flashes hidden by walls and characters | Working | By script, on the street where the fault was reported |
| Motion blur without smearing text | Working | By script |

### Not working or not done

- **Videos (FMV)** are skipped, not played.
- **PAL discs** are not supported yet. The addresses in `recomp/` and `runtime/` are for the USA program.
- **VS modes and options menus** have not been tested.
- **Anything after the first street area** has not been tested: later districts, shops, the story beyond the opening.
- Two particle drawing routines of the game (0x20c430, 0x20e1a0) have no native answer; an effect that uses them
  would not be drawn.

### Known differences that are also in the original

- City lights in the prologue change brightness every other frame.
- Hit flashes can be partly hidden behind the fighter nearest the camera.

## Building

Requirements: Windows, [MSYS2](https://www.msys2.org/) (UCRT64) with GCC, CMake and Ninja, Python 3, and your own
USA disc image.

Setting up from a disc is not yet a one-step process. In outline:

1. Extract the game's program (`SLUS_211.50`) and IOP modules from the disc and prepare them with the scripts in
   `tools/` (`split_elf.py`, `split_modules.py`, `irx_images.py`) into `game/`.
2. Build BozoEngine's tools (`bozo-recomp`, `bozo-externals`) and run `regen.sh` to generate `gen/` from `game/`.
   The script currently expects those tools in a sibling folder; adjust the two paths at its top.
3. Run `b.sh` to build `build/beatdown.exe`.
4. Place the disc image beside the project folder, or pass `--iso <path>`.

`regen.sh` must be run again after any change to `recomp/overrides.txt` or `recomp/manual.map`.

## Running

```
build/beatdown.exe [--iso <path>] [--fullscreen] [--mute]
```

- F2 opens the engine's settings window (video, controller).
- Saves, settings and logs are kept in `%APPDATA%\Beatdown_Bozo`.
- `--ps2-loads` restores the console's loading times.

## Layout

| Folder | Contents |
|---|---|
| `runtime/` | The port: native RenderWare driver, sound attachment, overrides, main program |
| `recomp/` | Symbol maps and the list of overridden game functions |
| `tools/` | Scripts for preparing the disc's files and comparing pictures |
| `docs/CROSSOVER_NOTES.txt` | Working notes: what was learnt about the game and how each fault was fixed |
| `BozoEngine/` | A copy of [the engine](https://github.com/TheBozos/BozoEngine) (The Bozos, MIT) |

## Licence

BozoEngine is under the MIT licence (`BozoEngine/LICENSE`). No licence has been chosen yet for the port's own code
in `runtime/`, `recomp/` and `tools/`.
