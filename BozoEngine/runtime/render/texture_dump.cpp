// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The texture dump (bozo/render/texture_dump.h), from the two ports that wrote their own (TMB_Recomp's tmb_texture_dump,
// Shinobido_WOTN_Recomp's shino_texture_dump).
#include "bozo/render/texture_dump.h"

#include "bozo/render/png_write.h"
#include "bozo/render/texture_replace.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace bozo::render
{
    namespace fs = std::filesystem;

    namespace
    {
        // Paths as the engine's others (texture_replace.cpp, video_settings.cpp): narrow strings (UTF-8 in a port
        // whose manifest makes UTF-8 its code page).
        fs::path pathOf(const std::string &text) { return fs::path(text); }
        std::string stringOf(const fs::path &path) { return path.string(); }
    }

    struct TextureDump::State
    {
        mutable std::mutex mutex;
        std::atomic<int> mode{-1}; // -1 not read yet, 0 off, 1 on
        fs::path folder;
        std::string defaultFolder;
        std::string sourceColumns;
        std::unordered_set<uint64_t> seen;
        uint64_t written = 0;
        bool warned = false;

        bool configure(const std::string &setting, std::string *error)
        {
            seen.clear();
            folder.clear();
            if (setting.empty() || setting == "0")
            {
                mode = 0;
                return true;
            }
            fs::path chosen;
            if (setting != "1")
                chosen = pathOf(setting);
            else if (!defaultFolder.empty())
                chosen = pathOf(defaultFolder);
            else if (const char *user = std::getenv("PS2X_USER_DIR"); user && *user)
                chosen = pathOf(user) / "texture_dump";
            else
                chosen = fs::path("texture_dump");
            std::error_code ec;
            fs::create_directories(chosen, ec);
            if (ec || !fs::is_directory(chosen, ec))
            {
                if (error)
                    *error = "cannot make " + stringOf(chosen) + (ec ? ": " + ec.message() : std::string());
                std::fprintf(stderr, "[render] texture dump: cannot make %s (no dump)\n", stringOf(chosen).c_str());
                mode = 0;
                return false;
            }
            folder = chosen;
            mode = 1;
            std::fprintf(stderr, "[render] texture dump: writing the textures to %s\n", stringOf(folder).c_str());
            return true;
        }

        void resolve()
        {
            if (mode.load() >= 0)
                return;
            const char *setting = std::getenv("PS2X_TEXTURE_DUMP");
            configure(setting ? setting : "", nullptr);
        }
    };

    TextureDump::TextureDump() : m_state(std::make_shared<State>()) {}

    TextureDump &TextureDump::instance()
    {
        static TextureDump s_dump;
        return s_dump;
    }

    bool TextureDump::configure(const std::string &setting, std::string *error)
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        return m_state->configure(setting, error);
    }

    void TextureDump::setDefaultFolder(const std::string &folder)
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->defaultFolder = folder;
    }

    void TextureDump::setSourceColumns(const std::string &names)
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->sourceColumns = names;
    }

    bool TextureDump::active()
    {
        State &s = *m_state;
        if (const int mode = s.mode.load(); mode >= 0)
            return mode == 1;
        std::lock_guard<std::mutex> lock(s.mutex);
        s.resolve();
        return s.mode.load() == 1;
    }

    std::string TextureDump::folder() const
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        return stringOf(m_state->folder);
    }

    uint64_t TextureDump::written() const
    {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        return m_state->written;
    }

    bool TextureDump::note(const Texture &texture, const std::string &source)
    {
        if (!active() || !texture.asset || texture.width == 0u || texture.height == 0u ||
            texture.rgba.size() != static_cast<size_t>(texture.width) * texture.height)
            return false;
        const uint64_t identity = textureIdentity(texture);
        State &s = *m_state;
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.mode.load() != 1 || !s.seen.insert(identity).second)
            return false;
        char name[24];
        std::snprintf(name, sizeof(name), "%016llx", static_cast<unsigned long long>(identity));
        const fs::path file = s.folder / (std::string(name) + ".png");
        std::error_code ec;
        if (fs::exists(file, ec)) // an earlier run's (its index line is there too)
            return false;

        std::vector<uint8_t> bytes(texture.rgba.size() * 4u);
        uint32_t maxAlpha = 0;
        for (size_t i = 0; i < texture.rgba.size(); ++i)
        {
            const uint32_t c = texture.rgba[i];
            maxAlpha = std::max(maxAlpha, c >> 24);
            bytes[i * 4u + 0u] = static_cast<uint8_t>(c);
            bytes[i * 4u + 1u] = static_cast<uint8_t>(c >> 8);
            bytes[i * 4u + 2u] = static_cast<uint8_t>(c >> 16);
            bytes[i * 4u + 3u] = static_cast<uint8_t>(c >> 24); // as the port has it: lossless
        }
        if (!writePng(stringOf(file), bytes.data(), texture.width, texture.height, true))
        {
            if (!s.warned)
                std::fprintf(stderr, "[render] texture dump: cannot write %s\n", stringOf(file).c_str());
            s.warned = true;
            return false;
        }

        const fs::path index = s.folder / "index.tsv";
        const bool fresh = !fs::exists(index, ec);
        std::ofstream out(index, std::ios::binary | std::ios::app);
        if (fresh)
            out << "identity\twidth\theight\tmax_alpha" << (s.sourceColumns.empty() ? "" : "\t") << s.sourceColumns << '\n';
        std::string columns = source;
        std::replace(columns.begin(), columns.end(), '\n', ' ');
        std::replace(columns.begin(), columns.end(), '\r', ' ');
        out << name << '\t' << texture.width << '\t' << texture.height << '\t' << maxAlpha << (columns.empty() ? "" : "\t")
            << columns << '\n';
        ++s.written;
        return true;
    }
}
