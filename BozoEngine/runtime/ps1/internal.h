// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PS1 target's runtime: what its parts tell each other (not for ports).
#pragma once

#include <cstddef>
#include <cstdint>

#include "bozo/ps1/recomp.h"

// GTE (gte.cpp)
uint32_t gte_read_data(Ctx *c, uint32_t r);
void gte_write_data(Ctx *c, uint32_t r, uint32_t v);
uint32_t gte_read_ctrl(Ctx *c, uint32_t r);
void gte_write_ctrl(Ctx *c, uint32_t r, uint32_t v);
void gte_command(Ctx *c, uint32_t cmd);
void gte_reset();
uint32_t gte_state_hash();
// Widescreen (scene.cpp, setWidescreen): RTPS / RTPT narrow X by 3/4 around the projection centre; the perspective
// transforms done so far (the recorder tells a 3D frame by them).
void gte_set_widescreen(bool on);
uint64_t gte_projections();

// The soft backend (soft_gpu.cpp): picture memory, the rasteriser, the display area, PNG output
void gpu_packet(const uint32_t *p, size_t n);
void gpu_image_word(uint32_t w);
uint32_t gpu_read();
void gpu_gp1(uint32_t v);
uint32_t gpu_vram_hash();
bool gpu_write_png(const char *path, bool wholeVram);
uint32_t gpu_texpage(); // the drawing mode (E1's bits 0-10, as GPUSTAT shows them)
// The displayed area as RGBA (R low, alpha 0x80) into out (at least 1024 x 512 words): its size; false when the display
// is off.
bool gpu_display_rgba(uint32_t *out, uint32_t &width, uint32_t &height);
// Picture memory, 512 rows of 1024 pixels (read only), and the displayed area: false when the display is off.
const uint16_t *gpu_vram();
bool gpu_display_rect(int &x, int &y, int &w, int &h, bool &rgb24);

// The GL picture's recorder (scene.cpp, bozo/ps1/scene.h). The soft backend calls it, when recording, before it draws
// a primitive (with the primitive as it parsed it) and after a write that is not a primitive; and when the display moves.
struct GpuVertex
{
    int x = 0, y = 0;          // picture memory pixels, the drawing offset added
    uint8_t r = 0, g = 0, b = 0;
    uint8_t u = 0, v = 0;
};
struct GpuPrimitive
{
    enum Kind : uint8_t { Polygon, Line, Rect } kind = Polygon;
    bool textured = false, raw = false, semi = false, gouraud = false;
    uint32_t page = 0;   // E1's bits 0-8 (base, semi-transparency mode, colour depth) in force for it
    uint32_t clut = 0;   // the CLUT word (x / 16, y)
    uint32_t window = 0; // E2's bits 0-19
    int clip[4] = {0, 0, 1023, 511}; // the drawing area, inclusive
    int count = 0;       // vertices: polygon 3 or 4, line 2, rect 1 (with w, h)
    int w = 0, h = 0;
    GpuVertex v[4];
};
extern bool g_sceneOn;
void scene_primitive(const GpuPrimitive &p);
void scene_written(int x, int y, int w, int h);
void scene_copied(int sx, int sy, int dx, int dy, int w, int h); // a copy in picture memory (scene_written of its destination too)
void scene_display();
void scene_dump(const char *dir); // PS1_SCENEDUMP
// libgpu's ordering table walk: the primitives from here on are the 2D (setUiSlots), until set back.
void scene_set_ui(bool on);
int scene_ui_slots();

// The primitive stream (runtime.cpp): words of primitives in GP0's format, split into packets (an image transfer's
// words after its packet) for the backend, counted in the per-frame record; and an ordering table drawn
void gp0_write(uint32_t w);
void gpu_note_draw_list();

// libcd (libcd.cpp): the drive's play position and reports, each VBlank
void libcd_vblank(Ctx *c);
// libcd's CD-DA (libcd.cpp): up to `frames` stereo samples of the playing track for this VBlank (0 when none plays)
size_t libcd_audio(int16_t *out, size_t frames);
// libcd (libcd.cpp): play and streaming stopped (LoadExec)
void libcd_stop();
// libcd (libcd.cpp, tests): an XA-ADPCM sector decoded to the CD input, and the stereo pairs waiting there
void libcd_xa_sector(const uint8_t *raw);
size_t libcd_xa_pending();

// libspu (libspu.cpp): the mixer from the run's start, each VBlank's samples, the frame record's digest of them, and
// libcd's set-up of the CD's sound input (native CdInit)
namespace bozo::ps1 { struct LibspuData; struct LibpressData; struct Options; }
void spu_start(const bozo::ps1::LibspuData &data);
void spu_vblank();
uint64_t spu_audio_hash();
void spu_cd_reset();
const int16_t *spu_last_frames(size_t &count); // the last VBlank's samples (tests)
uint16_t spu_note_pitch(uint32_t centerNote, uint32_t centerFine, uint32_t note, uint32_t fine); // libspu's note to pitch

// The runtime (runtime.cpp): a DMA channel's end interrupt, a kernel event delivered, the run's options
void dma_complete(int ch);
void rt_deliver_event(Ctx *c, uint32_t cls, uint32_t spec);
// The memory cards (memcard.cpp): the BIOS's card and file functions (key: table << 8 | function); false for any other.
// memcard_reset closes the open files (LoadExec).
bool memcard_bios(Ctx *c, uint32_t key);
void memcard_reset();
const bozo::ps1::Options *rt_options();
// The runtime (runtime.cpp): a pending interrupt delivered now when interrupts are on (a native's transfer that ends as
// the call returns), and the running program's libpress data
void rt_deliver_irq(Ctx *c);
bozo::ps1::LibpressData rt_libpress();

// libpress (libpress.cpp): the decoded words waiting for MDEC_out (tests)
size_t mdec_pending_words();

// Save states (runtime.cpp): each part's state, both ways (bozo/state.h). After a load, each also drops what it derived
// from the old state (the GL picture's buffers and decoded pages, the CD input's queued samples).
namespace bozo::state
{
    class Archive;
}
void gte_serialize(bozo::state::Archive &a);
void libcd_serialize(bozo::state::Archive &a);
void spu_serialize(bozo::state::Archive &a);
void libgpu_serialize(bozo::state::Archive &a);
void gpu_serialize(bozo::state::Archive &a);
void mdec_serialize(bozo::state::Archive &a);
void memcard_serialize(bozo::state::Archive &a);
void scene_serialize(bozo::state::Archive &a);

// The SPU's registers (libspu.cpp): index in halfwords from 0x1F801C00; its DMA channel (4), at libspu's transfer
// address. An interrupt raised (runtime.cpp): its I_STAT bit, delivered at the next event check.
uint16_t spu_register_read(uint32_t index);
void spu_register_write(uint32_t index, uint16_t value);
void spu_dma(uint32_t madr, uint32_t words, bool toSpu);
void rt_raise_irq(int bit);
// A VBlank now (runtime.cpp; VSync's wait): the root counters' interrupts the frame had left, then the VBlank's events
void rt_vblank(Ctx *c);
