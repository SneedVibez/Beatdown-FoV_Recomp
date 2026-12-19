// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
#pragma once

// A file mapped read-only into memory: its pages are read from the disk when first touched and belong to the system's
// file cache, which can drop them again under memory pressure. The packs (mesh_pack.h, texture_pack.h) keep theirs
// mapped instead of read whole into memory: a game's packs ran to gigabytes of the process's own memory (Soulcalibur III:
// 3.1 GB) though a play touches a fraction of them.
#include <cstddef>
#include <cstdint>
#include <string>

namespace bozo::render
{
    class MappedFile
    {
    public:
        MappedFile() = default;
        ~MappedFile() { close(); }
        MappedFile(const MappedFile &) = delete;
        MappedFile &operator=(const MappedFile &) = delete;
        MappedFile(MappedFile &&other) noexcept { *this = static_cast<MappedFile &&>(other); }
        MappedFile &operator=(MappedFile &&other) noexcept;

        // False when the file cannot be opened or mapped (an empty file maps to no bytes, true).
        bool open(const std::string &path);
        void close();

        const uint8_t *data() const { return m_data; }
        size_t size() const { return m_size; }

    private:
        const uint8_t *m_data = nullptr;
        size_t m_size = 0;
        void *m_file = nullptr, *m_mapping = nullptr; // Windows handles (null elsewhere)
    };
}
