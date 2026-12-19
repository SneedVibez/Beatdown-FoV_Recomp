// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The texture dump, the start of a texture pack (docs/texture-replace.md, "Making a pack"): a port gives it the textures
// it decodes as its art, and each is written once to a folder as <identity>.png (textureIdentity, the name a pack's file
// takes), with a line in index.tsv. The files are the player's, made on their PC from their own disc: never part of the
// engine, a port or a release.
//
// - Off unless asked: PS2X_TEXTURE_DUMP (read at the first use) or configure(). Off, note() costs an atomic load.
// - Only Texture::asset textures (what a pack can replace); movie frames, render targets and frame reads never.
// - The PNG holds the texels exactly as the Texture has them, alpha included as the port decoded it (a PS2 game's GS
//   alpha: 0x80 opaque, up to 0xff), so the file read back has the same identity.
// - Written on the caller's thread (stored deflate: no compression to wait for), once per identity and run; a file
//   already in the folder (an earlier run's) is kept, so a dump grows over several sessions.
#pragma once

#include "bozo/render/texture.h"

#include <cstdint>
#include <memory>
#include <string>

namespace bozo::render
{
    class TextureDump
    {
    public:
        static TextureDump &instance();

        // A setting as PS2X_TEXTURE_DUMP takes it: "" or "0" off; "1" the default folder; anything else the folder.
        // The folder is made now; false with error set (and the dump off) when it cannot be.
        bool configure(const std::string &setting, std::string *error = nullptr);
        // Where "1" writes: the user folder's texture_dump (bozo_app sets it when it makes the user folder). Without one,
        // $PS2X_USER_DIR/texture_dump, else the current folder's texture_dump.
        void setDefaultFolder(const std::string &folder);
        // The names of a port's own columns in index.tsv, after the engine's (tab-separated: "psm\ttex0\ttexa"). Before the
        // first file of a new index.
        void setSourceColumns(const std::string &names);

        // Whether a folder is set (PS2X_TEXTURE_DUMP read at the first call when configure was not).
        bool active();
        std::string folder() const;

        // Writes the texture as <identity>.png and its index line (identity, width, height, the largest alpha, then
        // `source`: the port's columns, tab-separated; line breaks become spaces). True when a file was written; false
        // when off, not an asset, empty, already written or on disk, or the write failed (logged once).
        bool note(const Texture &texture, const std::string &source = {});
        uint64_t written() const;

    private:
        TextureDump();
        struct State;
        std::shared_ptr<State> m_state;
    };
}
