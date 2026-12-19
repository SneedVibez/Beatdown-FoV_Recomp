// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// Read-only access to the player's .cue/.bin (raw 2352-byte sectors: track 1 MODE2, the audio tracks CD-DA) and its
// ISO 9660 file system. For the PS1 target's libcd and its loader. The disc is the .cue's files one after the other
// (each file starts with its track's pregap, INDEX 00 at 00:00:00).
#include "disc.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <algorithm>
#include <cctype>
#include <cstdint>

// 64-bit seeks (a .bin past 2 GB): the C runtime's own on Windows, POSIX fseeko / ftello elsewhere (64-bit off_t on
// the 64-bit hosts the engine builds for).
static int seek64(FILE *f, int64_t offset, int whence)
{
#ifdef _WIN32
    return _fseeki64(f, offset, whence);
#else
    return fseeko(f, static_cast<off_t>(offset), whence);
#endif
}
static int64_t tell64(FILE *f)
{
#ifdef _WIN32
    return _ftelli64(f);
#else
    return static_cast<int64_t>(ftello(f));
#endif
}

static FILE *g_bin;
static std::vector<std::string> g_trackFiles;
struct TrackFile
{
    uint32_t start = 0, sectors = 0; // the file's first sector on the disc and its length
    FILE *file = nullptr;            // opened when first read (track 1: g_bin)
};
static std::vector<TrackFile> g_layout;

static void layout()
{
    if (!g_layout.empty()) return;
    uint32_t lba = 0;
    for (const std::string &path : g_trackFiles)
    {
        TrackFile t;
        t.start = lba;
        if (FILE *f = std::fopen(path.c_str(), "rb"))
        {
            seek64(f, 0, SEEK_END);
            t.sectors = (uint32_t)((uint64_t)tell64(f) / 2352);
            std::fclose(f);
        }
        lba += t.sectors;
        g_layout.push_back(t);
    }
    if (!g_layout.empty()) g_layout[0].file = g_bin;
}

bool disc_open(const std::string &cue)
{
    FILE *f = std::fopen(cue.c_str(), "rb");
    if (!f)
        return false;
    std::string dir = cue.substr(0, cue.find_last_of("/\\") + 1);
    char line[1024];
    while (std::fgets(line, sizeof line, f))
    {
        const char *p = std::strstr(line, "FILE \"");
        if (!p)
            continue;
        p += 6;
        const char *q = std::strchr(p, '"');
        if (q)
            g_trackFiles.push_back(dir + std::string(p, q));
    }
    std::fclose(f);
    if (g_trackFiles.empty())
        return false;
    g_bin = std::fopen(g_trackFiles[0].c_str(), "rb");
    return g_bin != nullptr;
}

size_t disc_track_count() { return g_trackFiles.size(); }

bool disc_read_raw(uint32_t lba, uint8_t out[2352])
{
    layout();
    for (size_t k = 0; k < g_layout.size(); ++k)
    {
        TrackFile &t = g_layout[k];
        if (lba < t.start || lba - t.start >= t.sectors) continue;
        if (!t.file) t.file = std::fopen(g_trackFiles[k].c_str(), "rb");
        if (!t.file || seek64(t.file, (int64_t)(lba - t.start) * 2352, SEEK_SET) != 0) return false;
        return std::fread(out, 1, 2352, t.file) == 2352;
    }
    return false;
}

bool disc_read_user(uint32_t lba, uint8_t out[2048])
{
    uint8_t raw[2352];
    if (!disc_read_raw(lba, raw))
        return false;
    std::memcpy(out, raw + 24, 2048); // mode 2 form 1: 12 sync + 4 header + 8 subheader
    return true;
}

static bool read_extent(uint32_t lba, uint32_t size, std::vector<uint8_t> &out)
{
    out.resize((size + 2047) / 2048 * 2048);
    for (uint32_t i = 0; i < out.size() / 2048; ++i)
        if (!disc_read_user(lba + i, out.data() + i * 2048))
            return false;
    out.resize(size);
    return true;
}

static uint32_t le32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

bool disc_find(const std::string &path, uint32_t &lba, uint32_t &size)
{
    uint8_t pvd[2048];
    if (!disc_read_user(16, pvd) || std::memcmp(pvd + 1, "CD001", 5) != 0)
        return false;
    uint32_t dlba = le32(pvd + 156 + 2), dsize = le32(pvd + 156 + 10);
    std::string rest = path;
    std::transform(rest.begin(), rest.end(), rest.begin(), [](unsigned char ch) { return ch == '/' ? '\\' : std::toupper(ch); });
    while (!rest.empty() && rest[0] == '\\')
        rest.erase(0, 1);
    while (true)
    {
        const size_t cut = rest.find('\\');
        std::string part = rest.substr(0, cut);
        const bool last = cut == std::string::npos;
        if (last && part.find(';') == std::string::npos)
            part += ";1";
        std::vector<uint8_t> dir;
        if (!read_extent(dlba, dsize, dir))
            return false;
        bool found = false;
        for (size_t off = 0; off < dir.size();)
        {
            const uint8_t len = dir[off];
            if (len == 0)
            {
                off = (off / 2048 + 1) * 2048;
                continue;
            }
            std::string name((const char *)&dir[off + 33], dir[off + 32]);
            if (name == part)
            {
                dlba = le32(&dir[off + 2]);
                dsize = le32(&dir[off + 10]);
                found = true;
                break;
            }
            off += len;
        }
        if (!found)
            return false;
        if (last)
        {
            lba = dlba;
            size = dsize;
            return true;
        }
        rest = rest.substr(cut + 1);
    }
}

bool disc_read_file(const std::string &path, std::vector<uint8_t> &out)
{
    uint32_t lba, size;
    return disc_find(path, lba, size) && read_extent(lba, size, out);
}

// Absolute LBA of track k's INDEX 01 (k from 1): one .bin per track, each audio file starting with its 2-second
// pregap (INDEX 01 at 00:02:00 in this dump's .cue), the data track's at 00:00:00.
uint32_t disc_track_start(size_t k)
{
    uint64_t lba = 0;
    for (size_t i = 0; i + 1 < k && i < g_trackFiles.size(); ++i)
    {
        FILE *f = std::fopen(g_trackFiles[i].c_str(), "rb");
        if (!f) return 0;
        seek64(f, 0, SEEK_END);
        lba += (uint64_t)tell64(f) / 2352;
        std::fclose(f);
    }
    return (uint32_t)lba + (k >= 2 ? 150 : 0);
}
