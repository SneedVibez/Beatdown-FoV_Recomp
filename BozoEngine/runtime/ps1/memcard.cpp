// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The memory cards: the BIOS's card and file functions (psx-spx "BIOS Memory Card Functions", "BIOS File Functions")
// over a card image of the player's, raw, 128 KiB, as emulators keep them (psx-spx "Memory Card Data Format").
//
// The image: 16 blocks of 8 KiB, 64 frames of 128 bytes each. Block 0 is the card's own:
//   frame 0        "MC", zeros, the checksum (the XOR of bytes 0 to 126) in byte 127
//   frames 1-15    one directory entry for each of blocks 1 to 15: its state (A0h free; 51h a file's first block, 52h
//                  a middle one, 53h its last; A1h-A3h the same, deleted), the file's size in bytes (first block only),
//                  the next block of the file (block - 1; FFFFh: none), the file's name (first block only), checksum
//   frames 16-35   the broken sectors' list (FFFFFFFFh: none)
//   frame 63       the write test frame (a copy of frame 0 when formatted)
// A file is its blocks, in that chain; its data starts at its first block (the save's own header, then its data).
//
// The game sees a card in a slot when the port gives that slot an image (Options::memoryCard, insertMemoryCard). A
// missing image file is a new, formatted card, written at the first change. Each change is written to the file at
// once (through a temporary file), so nothing is lost when the game stops.
#include "bozo/ps1/ps1.h"
#include "internal.h"
#include "bozo/state.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace
{
    constexpr size_t kCardSize = 128 * 1024, kBlockSize = 8192, kFrameSize = 128;
    constexpr int kBlocks = 16;
    // The kernel's events for the card (its libraries' SwCARD and HwCARD classes) and their results
    constexpr uint32_t kSwCard = 0xF4000001u, kHwCard = 0xF0000011u;
    constexpr uint32_t kIoe = 0x0004u, kTimeout = 0x0100u;
    // open()'s mode
    constexpr uint32_t kRead = 1, kWrite = 2, kCreate = 0x200;

    struct Card
    {
        std::string path;   // empty: no card in the slot
        std::vector<uint8_t> image;
        bool readable = true; // false: the file is not a card image (the slot shows no card, the file is kept)
    };
    std::array<Card, 2> g_cards;

    struct OpenFile
    {
        bool used = false;
        int slot = 0;
        int first = 0;      // its first block (1-15)
        uint32_t size = 0;
        uint32_t pos = 0;
    };
    std::array<OpenFile, 16> g_files; // fd = index + 2 (the kernel's first two are the console's)

    struct Search
    {
        int slot = -1;
        std::string pattern;
        int next = 1; // the block to look at next
    } g_search;

    uint8_t *frame(Card &card, int block, int f) { return card.image.data() + block * kBlockSize + f * kFrameSize; }
    void sealFrame(uint8_t *p)
    {
        uint8_t x = 0;
        for (size_t k = 0; k < kFrameSize - 1; ++k) x ^= p[k];
        p[kFrameSize - 1] = x;
    }
    uint8_t *entry(Card &card, int block) { return frame(card, 0, block); } // block 1-15's directory entry
    uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
    uint32_t rd32le(const uint8_t *p) { return (uint32_t)p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
    void wr16le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
    void wr32le(uint8_t *p, uint32_t v) { for (int k = 0; k < 4; ++k) p[k] = (uint8_t)(v >> (8 * k)); }

    void format(Card &card)
    {
        card.image.assign(kCardSize, 0);
        uint8_t *head = frame(card, 0, 0);
        head[0] = 'M', head[1] = 'C';
        sealFrame(head);
        for (int b = 1; b < kBlocks; ++b)
        {
            uint8_t *e = entry(card, b);
            e[0] = 0xA0;
            wr16le(e + 8, 0xFFFF);
            sealFrame(e);
        }
        for (int f = 16; f < 36; ++f)
        {
            uint8_t *p = frame(card, 0, f);
            wr32le(p, 0xFFFFFFFFu);
            wr16le(p + 8, 0xFFFF);
            sealFrame(p);
        }
        std::memcpy(frame(card, 0, 63), head, kFrameSize);
    }

    // The image to its file, through a temporary file
    void save(Card &card)
    {
        if (card.path.empty() || !card.readable) return;
        const std::string tmp = card.path + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out.write((const char *)card.image.data(), (std::streamsize)card.image.size()))
            {
                rt_log("memory card: cannot write %s", tmp.c_str());
                return;
            }
        }
        std::error_code ec;
        std::filesystem::rename(tmp, card.path, ec);
        if (ec)
        {
            std::filesystem::remove(card.path, ec);
            std::filesystem::rename(tmp, card.path, ec);
        }
        if (ec) rt_log("memory card: cannot replace %s (%s)", card.path.c_str(), ec.message().c_str());
    }

    bool present(int slot) { return slot >= 0 && slot < 2 && !g_cards[slot].path.empty() && g_cards[slot].readable; }
    int portSlot(uint32_t port) { return (port >> 4) & 1; } // 00h slot 1, 10h slot 2

    std::string guestString(uint32_t a, size_t most = 64)
    {
        std::string s;
        for (size_t k = 0; k < most; ++k)
        {
            const char ch = (char)rd8(a + (uint32_t)k);
            if (!ch) break;
            s += ch;
        }
        return s;
    }
    // "bu00:NAME" / "bu10:NAME": the slot (-1: not a card) and the name
    int device(const std::string &path, std::string &name)
    {
        if (path.size() < 5 || path.compare(0, 2, "bu") != 0 || path[4] != ':') return -1;
        name = path.substr(5);
        return path[2] == '1' ? 1 : 0;
    }
    std::string entryName(Card &card, int block)
    {
        const uint8_t *e = entry(card, block);
        std::string s;
        for (int k = 0; k < 20 && e[0x0A + k]; ++k) s += (char)e[0x0A + k];
        return s;
    }
    int findFile(Card &card, const std::string &name)
    {
        for (int b = 1; b < kBlocks; ++b)
            if (entry(card, b)[0] == 0x51 && entryName(card, b) == name) return b;
        return 0;
    }
    // The file's n-th block (0: past its end)
    int blockOf(Card &card, int first, uint32_t n)
    {
        int b = first;
        for (uint32_t k = 0; k < n && b; ++k)
        {
            const uint16_t next = rd16le(entry(card, b) + 8);
            b = next == 0xFFFF ? 0 : next + 1;
            if (b >= kBlocks) b = 0;
        }
        return b;
    }
    // psx-spx: '?' matches any one character, '*' the rest
    bool matches(const std::string &pattern, const std::string &name)
    {
        for (size_t k = 0; k < pattern.size(); ++k)
        {
            if (pattern[k] == '*') return true;
            if (k >= name.size()) return false;
            if (pattern[k] != '?' && pattern[k] != name[k]) return false;
        }
        return pattern.size() == name.size();
    }
    // A directory entry for the game (psx-spx struct DIRENTRY: name[20], attr, size, next, head, system[4])
    uint32_t fillDirent(Card &card, int block, uint32_t at)
    {
        const std::string name = entryName(card, block);
        for (uint32_t k = 0; k < 20; ++k) wr8(at + k, k < name.size() ? (uint8_t)name[k] : 0);
        wr32(at + 20, 0x51);
        wr32(at + 24, rd32le(entry(card, block) + 4));
        wr32(at + 28, 0);
        wr32(at + 32, (uint32_t)block);
        wr32(at + 36, 0);
        return at;
    }
    uint32_t nextMatch(uint32_t dirent)
    {
        if (!present(g_search.slot)) return 0;
        Card &card = g_cards[g_search.slot];
        for (; g_search.next < kBlocks; ++g_search.next)
            if (entry(card, g_search.next)[0] == 0x51 && matches(g_search.pattern, entryName(card, g_search.next)))
                return fillDirent(card, g_search.next++, dirent);
        return 0;
    }

    OpenFile *file(uint32_t fd) { return fd >= 2 && fd < 2 + g_files.size() && g_files[fd - 2].used ? &g_files[fd - 2] : nullptr; }

    int32_t openFile(const std::string &path, uint32_t mode)
    {
        std::string name;
        const int slot = device(path, name);
        if (!present(slot) || name.empty() || name.size() > 20) return -1;
        Card &card = g_cards[slot];
        int first = findFile(card, name);
        if (mode & kCreate)
        {
            if (first) return -1; // it exists
            const int need = (int)(mode >> 16) ? (int)(mode >> 16) : 1;
            std::vector<int> blocks;
            for (int b = 1; b < kBlocks && (int)blocks.size() < need; ++b)
                if ((entry(card, b)[0] & 0xF0) == 0xA0) blocks.push_back(b);
            if ((int)blocks.size() < need) return -1; // the card is full
            for (size_t k = 0; k < blocks.size(); ++k)
            {
                uint8_t *e = entry(card, blocks[k]);
                std::memset(e, 0, kFrameSize);
                const bool last = k + 1 == blocks.size();
                e[0] = k == 0 ? 0x51 : last ? 0x53 : 0x52;
                if (k == 0)
                {
                    wr32le(e + 4, (uint32_t)(need * kBlockSize));
                    std::memcpy(e + 0x0A, name.data(), name.size());
                }
                wr16le(e + 8, last ? 0xFFFF : (uint16_t)(blocks[k + 1] - 1));
                sealFrame(e);
            }
            first = blocks[0];
            save(card);
            rt_log("memory card %d: %s created (%d blocks)", slot + 1, name.c_str(), need);
        }
        else if (!first || !(mode & (kRead | kWrite)))
            return -1;
        for (size_t k = 0; k < g_files.size(); ++k)
            if (!g_files[k].used)
            {
                g_files[k] = {true, slot, first, rd32le(entry(card, first) + 4), 0};
                return (int32_t)(k + 2);
            }
        return -1;
    }

    int32_t transfer(OpenFile &f, uint32_t guest, uint32_t len, bool write)
    {
        Card &card = g_cards[f.slot];
        uint32_t done = 0;
        while (done < len && f.pos < f.size)
        {
            const int block = blockOf(card, f.first, f.pos / kBlockSize);
            if (!block) break;
            const uint32_t in = f.pos % kBlockSize;
            const uint32_t n = std::min<uint32_t>({len - done, (uint32_t)kBlockSize - in, f.size - f.pos});
            uint8_t *p = card.image.data() + block * kBlockSize + in;
            for (uint32_t k = 0; k < n; ++k)
            {
                if (write)
                    p[k] = (uint8_t)rd8(guest + done + k);
                else
                    wr8(guest + done + k, p[k]);
            }
            done += n;
            f.pos += n;
        }
        if (write && done) save(card);
        return (int32_t)done;
    }

    bool sameSlotFile(const std::string &path, int &slot, int &block, std::string &name)
    {
        slot = device(path, name);
        if (!present(slot)) return false;
        block = findFile(g_cards[slot], name);
        return block != 0;
    }
}

namespace bozo::ps1
{
    void insertMemoryCard(int slot, const std::string &path)
    {
        if (slot < 0 || slot > 1) return;
        Card &card = g_cards[slot];
        card = Card{};
        card.path = path;
        if (path.empty()) return;
        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            format(card); // a new card: written at the first change
            rt_log("memory card %d: %s (new, formatted)", slot + 1, path.c_str());
            return;
        }
        card.image.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (card.image.size() != kCardSize || card.image[0] != 'M' || card.image[1] != 'C')
        {
            card.readable = false;
            rt_log("memory card %d: %s is not a raw 128 KiB card image: no card in the slot (the file is kept)", slot + 1,
                   path.c_str());
            return;
        }
        rt_log("memory card %d: %s", slot + 1, path.c_str());
    }
}

void memcard_reset()
{
    for (OpenFile &f : g_files) f.used = false;
    g_search = Search{};
}

bool memcard_bios(Ctx *c, uint32_t key)
{
    uint32_t &v0 = c->r[2];
    const uint32_t a0 = c->r[4], a1 = c->r[5], a2 = c->r[6];
    switch (key)
    {
    // _card_info(port), _card_load(port): done at once; the result is the SwCARD event (EvSpTIMOUT: no card)
    case 0xA0AB:
    case 0xA0AC:
    {
        const bool in = present(portSlot(a0));
        static int s_said[2][2] = {{-1, -1}, {-1, -1}}; // the answer logged last, by function and slot (games poll)
        int &said = s_said[key == 0xA0AB ? 0 : 1][portSlot(a0)];
        if (said != (int)in)
            rt_log("card %s(port %02x): %s", key == 0xA0AB ? "_card_info" : "_card_load", a0, in ? "ready" : "no card");
        said = (int)in;
        rt_deliver_event(c, kSwCard, in ? kIoe : kTimeout);
        v0 = 1;
        return true;
    }
    // _card_write(port, sector, src), _card_read(port, sector, dst): one frame; the result is the HwCARD event
    case 0xB04E:
    case 0xB04F:
    {
        const int slot = portSlot(a0);
        const bool in = present(slot) && a1 < kCardSize / kFrameSize;
        if (in)
        {
            uint8_t *p = g_cards[slot].image.data() + a1 * kFrameSize;
            for (uint32_t k = 0; k < kFrameSize; ++k)
            {
                if (key == 0xB04E)
                    p[k] = (uint8_t)rd8(a2 + k);
                else
                    wr8(a2 + k, p[k]);
            }
            if (key == 0xB04E) save(g_cards[slot]);
        }
        rt_deliver_event(c, kHwCard, in ? kIoe : kTimeout);
        v0 = 1;
        return true;
    }
    case 0xB050: v0 = 1; return true; // _new_card: the next access needs no "new card" answer (none is given here)
    case 0xB032: // open(name, mode)
        v0 = (uint32_t)openFile(guestString(a0), a1);
        rt_log("card open(%s, %x): %d", guestString(a0).c_str(), a1, (int32_t)v0);
        return true;
    case 0xB033: // lseek(fd, offset, how): 0 from the start, 1 from where it is
    {
        OpenFile *f = file(a0);
        if (!f || a2 > 1) { v0 = 0xFFFFFFFFu; return true; }
        const int64_t to = (a2 == 0 ? 0 : (int64_t)f->pos) + (int32_t)a1;
        if (to < 0 || to > (int64_t)f->size) { v0 = 0xFFFFFFFFu; return true; }
        f->pos = (uint32_t)to;
        v0 = f->pos;
        return true;
    }
    case 0xB034: // read(fd, dst, length)
    case 0xB035: // write(fd, src, length)
    {
        OpenFile *f = file(a0);
        v0 = f ? (uint32_t)transfer(*f, a1, a2, key == 0xB035) : 0xFFFFFFFFu;
        rt_log("card %s(%u, %u bytes): %d", key == 0xB035 ? "write" : "read", a0, a2, (int32_t)v0);
        return true;
    }
    case 0xB036: // close(fd)
    {
        OpenFile *f = file(a0);
        if (f) f->used = false;
        v0 = f ? a0 : 0xFFFFFFFFu;
        return true;
    }
    case 0xB041: // format(device)
    {
        std::string name;
        const int slot = device(guestString(a0), name);
        if (!present(slot)) { v0 = 0; return true; }
        format(g_cards[slot]);
        save(g_cards[slot]);
        rt_log("memory card %d: formatted", slot + 1);
        v0 = 1;
        return true;
    }
    case 0xB042: // firstfile(pattern, dirent)
    {
        std::string pattern;
        g_search = Search{};
        g_search.slot = device(guestString(a0), pattern);
        g_search.pattern = pattern;
        v0 = nextMatch(a1);
        return true;
    }
    case 0xB043: v0 = nextMatch(a0); return true; // nextfile(dirent)
    case 0xB044: // rename(old, new)
    {
        int slot = 0, block = 0;
        std::string name, newName;
        const bool found = sameSlotFile(guestString(a0), slot, block, name);
        const int newSlot = device(guestString(a1), newName);
        if (!found || newSlot != slot || newName.empty() || newName.size() > 20 || findFile(g_cards[slot], newName))
        {
            v0 = 0;
            return true;
        }
        uint8_t *e = entry(g_cards[slot], block);
        std::memset(e + 0x0A, 0, 21);
        std::memcpy(e + 0x0A, newName.data(), newName.size());
        sealFrame(e);
        save(g_cards[slot]);
        v0 = 1;
        return true;
    }
    case 0xB045: // erase(name): its blocks marked deleted (A1h, A2h, A3h)
    {
        int slot = 0, block = 0;
        std::string name;
        if (!sameSlotFile(guestString(a0), slot, block, name)) { v0 = 0; return true; }
        Card &card = g_cards[slot];
        for (int b = block, n = 0; b && n < kBlocks; ++n)
        {
            uint8_t *e = entry(card, b);
            const uint16_t next = rd16le(e + 8);
            e[0] = (uint8_t)(0xA0 | (e[0] & 0x0F));
            sealFrame(e);
            b = next == 0xFFFF ? 0 : next + 1;
            if (b >= kBlocks) b = 0;
        }
        save(card);
        rt_log("memory card %d: %s erased", slot + 1, name.c_str());
        v0 = 1;
        return true;
    }
    case 0xB054: case 0xB055: v0 = 0; return true; // _get_errno, _get_error(fd)
    default:
        return false;
    }
}

// Save states: the open files and the directory search. The cards themselves are the player's files, not the state:
// a load keeps them as they are.
void memcard_serialize(bozo::state::Archive &a)
{
    using bozo::state::fields;
    a.begin("memcard");
    for (OpenFile &f : g_files) fields(a, f.used, f.slot, f.first, f.size, f.pos);
    fields(a, g_search.slot, g_search.pattern, g_search.next);
    a.end();
}
