// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The texture dump and the PNG writer (bozo/render/texture_dump.h, png_write.h), with no GPU: a written PNG read back
// (png_read.h) is the same picture, so it names the same texture; each texture written once, assets only; the index;
// the settings; and the dumped file taken back as a texture pack's replacement.
#include "bozo/render/png_read.h"
#include "bozo/render/png_write.h"
#include "bozo/render/texture_dump.h"
#include "bozo/render/texture_replace.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace bozo::render;
namespace fs = std::filesystem;

namespace
{
    void check(bool ok, const char *what)
    {
        if (!ok)
            throw std::runtime_error(what);
    }

    // A texture with every alpha a PS2 game's texels have (0, the GS's 0x80 opaque, up to 0xff) and odd sizes.
    std::shared_ptr<Texture> texture(uint32_t w, uint32_t h, uint32_t seed, bool asset = true)
    {
        auto t = std::make_shared<Texture>();
        t->width = w;
        t->height = h;
        t->asset = asset;
        t->rgba.resize(size_t(w) * h);
        for (uint32_t i = 0; i < t->rgba.size(); ++i)
        {
            const uint32_t alpha = (i % 3u == 0u) ? 0x80u : (i % 3u == 1u) ? 0u : 0xffu;
            t->rgba[i] = ((i * 37u + seed * 101u) & 0xffu) | ((i * 11u + seed) & 0xffu) << 8 | ((seed * 7u) & 0xffu) << 16 | alpha << 24;
        }
        return t;
    }

    std::string name(uint64_t identity)
    {
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(identity));
        return buf;
    }

    std::vector<std::string> lines(const fs::path &file)
    {
        std::ifstream in(file, std::ios::binary);
        std::vector<std::string> out;
        for (std::string line; std::getline(in, line);)
            out.push_back(line);
        return out;
    }

    // As the engine's paths: narrow strings (UTF-8 in a port, whose manifest makes UTF-8 its code page; ASCII here).
    std::string str(const fs::path &p) { return p.string(); }
}

int main()
{
    try
    {
        const fs::path root = fs::temp_directory_path() / "bozo-texture-dump-tests";
        fs::remove_all(root);
        fs::create_directories(root);

        // The PNG writer: RGBA read back as written (alpha 0 and 0x80 kept), RGB with alpha 255.
        {
            const auto t = texture(37, 23, 5);
            std::vector<uint8_t> bytes(t->rgba.size() * 4u);
            for (size_t i = 0; i < t->rgba.size(); ++i)
                for (int k = 0; k < 4; ++k)
                    bytes[i * 4u + k] = static_cast<uint8_t>(t->rgba[i] >> (8 * k));
            const std::string file = str(root / "rgba.png");
            check(writePng(file, bytes.data(), 37, 23, true), "write an RGBA PNG");
            uint32_t w = 0, h = 0;
            std::vector<uint32_t> back;
            std::string error;
            check(readPng(file, w, h, back, &error) && w == 37u && h == 23u && back == t->rgba, "the RGBA PNG read back");
            check(writePng(str(root / "rgb.png"), bytes.data(), 37, 23, false), "write an RGB PNG");
            check(readPng(str(root / "rgb.png"), w, h, back, &error) && back[0] == (t->rgba[0] | 0xff000000u) &&
                      back[1] == (t->rgba[1] | 0xff000000u),
                  "the RGB PNG read back, opaque");
            check(!writePng(str(root / "none.png"), nullptr, 4, 4, true) && !writePng(str(root / "zero.png"), bytes.data(), 0, 4, true),
                  "nothing written for no pixels or no size");
        }

        TextureDump &dump = TextureDump::instance();
        const auto a = texture(64, 32, 1), b = texture(16, 128, 2), notAsset = texture(8, 8, 3, false);

        // Off until set: no file.
        check(dump.configure("0") && !dump.active() && !dump.note(*a), "off writes nothing");

        // "1": the default folder.
        const fs::path folder = root / "texture_dump";
        dump.setDefaultFolder(str(folder));
        dump.setSourceColumns("psm\ttex0");
        check(dump.configure("1") && dump.active() && fs::is_directory(folder), "1 makes the default folder");
        check(fs::path(dump.folder()) == folder, "the folder named");

        check(dump.note(*a, "0x14\t0x2005"), "the first texture written");
        check(!dump.note(*a, "0x14\t0x2005"), "the same texture not written again");
        check(dump.note(*b), "a second texture written (no source columns)");
        check(!dump.note(*notAsset), "not an asset: not written");
        auto empty = std::make_shared<Texture>(*a);
        empty->rgba.clear();
        check(!dump.note(*empty), "no texels: not written");
        check(dump.written() == 2u, "two files counted");

        // Each file named by the identity, the picture as it was (so read back, the same identity).
        for (const auto &t : {a, b})
        {
            const fs::path file = folder / (name(textureIdentity(*t)) + ".png");
            check(fs::is_regular_file(file), "the file is named by textureIdentity");
            Texture back;
            std::string error;
            check(readPng(str(file), back.width, back.height, back.rgba, &error), "the dumped PNG reads");
            check(back.rgba == t->rgba && textureIdentity(back) == textureIdentity(*t), "read back, the same identity");
        }

        // The index: a header with the port's columns, a line per file, line breaks in a source turned to spaces.
        const auto c = texture(4, 4, 9);
        check(dump.note(*c, "a\nb"), "a third texture");
        const auto index = lines(folder / "index.tsv");
        check(index.size() == 4u && index[0] == "identity\twidth\theight\tmax_alpha\tpsm\ttex0", "the index's header");
        check(index[1] == name(textureIdentity(*a)) + "\t64\t32\t255\t0x14\t0x2005", "the first line");
        check(index[2] == name(textureIdentity(*b)) + "\t16\t128\t255", "a line without source columns");
        check(index[3] == name(textureIdentity(*c)) + "\t4\t4\t255\ta b", "a source's line break a space");

        // A new run (configured again): the files on disk are kept, not written again.
        check(dump.configure(str(folder)) && !dump.note(*a) && lines(folder / "index.tsv").size() == 4u, "an earlier run's file kept");

        // A folder that cannot be made: off, with an error.
        std::ofstream(root / "a_file") << "x";
        std::string error;
        check(!dump.configure(str(root / "a_file" / "below"), &error) && !error.empty() && !dump.active(), "an impossible folder: off");

        // The dumped file, upscaled 2x (each texel doubled), taken as a texture pack's replacement of the same texture.
        {
            const fs::path pack = root / "texture_pack";
            fs::create_directories(pack);
            Texture big;
            big.width = a->width * 2u;
            big.height = a->height * 2u;
            big.rgba.resize(size_t(big.width) * big.height);
            for (uint32_t y = 0; y < big.height; ++y)
                for (uint32_t x = 0; x < big.width; ++x)
                    big.rgba[size_t(y) * big.width + x] = a->rgba[size_t(y / 2u) * a->width + x / 2u];
            std::vector<uint8_t> bytes(big.rgba.size() * 4u);
            for (size_t i = 0; i < big.rgba.size(); ++i)
                for (int k = 0; k < 4; ++k)
                    bytes[i * 4u + k] = static_cast<uint8_t>(big.rgba[i] >> (8 * k));
            check(writePng(str(pack / (name(textureIdentity(*a)) + ".png")), bytes.data(), big.width, big.height, true), "the pack's file");
            TextureReplacements &r = TextureReplacements::instance();
            r.setFolder(str(pack));
            bool loading = false;
            std::shared_ptr<const Texture> found = r.find(a, loading);
            for (int i = 0; !found && loading && i < 200; ++i)
            {
                r.waitIdle();
                found = r.find(a, loading);
            }
            check(found && found->width == big.width && found->height == big.height && found->rgba == big.rgba,
                  "the dumped texture's name replaces it from a pack");
            r.setFolder("");
        }

        fs::remove_all(root);
        std::printf("texture dump tests: ok\n");
        return 0;
    }
    catch (const std::exception &e)
    {
        std::fprintf(stderr, "texture dump tests: FAILED: %s\n", e.what());
        return 1;
    }
}
