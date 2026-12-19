// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The memory cards (runtime/ps1/memcard.cpp) through the BIOS calls a game makes: no card, then a new card image,
// a file created, written, listed, read back after the image is read again from its file, erased; a full card.
#include "bozo/ps1/ps1.h"
#include "bozo/ps1/recomp.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <vector>

namespace
{
    Ctx g_c;
    constexpr uint32_t kName = 0x80010000u, kData = 0x80020000u, kBack = 0x80030000u, kDirent = 0x80040000u;

    uint32_t bios(uint32_t table, uint32_t n, std::initializer_list<uint32_t> args)
    {
        int i = 0;
        for (uint32_t a : args) g_c.r[4 + i++] = a;
        g_c.r[9] = n;
        g_c.r[31] = 0x80000000u;
        rt_call(&g_c, table);
        return g_c.r[2];
    }
    void putString(uint32_t at, const std::string &s)
    {
        for (size_t k = 0; k <= s.size(); ++k) wr8(at + (uint32_t)k, k < s.size() ? (uint8_t)s[k] : 0);
    }
    uint32_t openEvent(uint32_t cls, uint32_t spec)
    {
        const uint32_t e = bios(0xB0, 0x08, {cls, spec, 0x2000, 0});
        bios(0xB0, 0x0C, {e});
        return e;
    }
    bool test(uint32_t event) { return bios(0xB0, 0x0B, {event}) == 1; }
    std::string direntName()
    {
        std::string s;
        for (uint32_t k = 0; k < 20 && rd8(kDirent + k); ++k) s += (char)rd8(kDirent + k);
        return s;
    }
}

int main(int argc, char **argv)
{
    int failures = 0;
    auto check = [&](bool ok, const char *what)
    {
        if (!ok)
        {
            std::fprintf(stderr, "FAIL: %s\n", what);
            ++failures;
        }
    };
    const std::filesystem::path path = std::filesystem::path(argc > 1 ? argv[1] : ".") / "memcard_test.mcd";
    std::error_code ec;
    std::filesystem::remove(path, ec);
    g_c.r[29] = 0x801FFFF0u;
    g_c.budget = 1 << 30;
    const uint32_t swIoe = openEvent(0xF4000001u, 0x0004), swTimeout = openEvent(0xF4000001u, 0x0100);
    const uint32_t hwIoe = openEvent(0xF0000011u, 0x0004);

    // no card
    bozo::ps1::insertMemoryCard(0, "");
    bios(0xA0, 0xAB, {0x00});
    check(test(swTimeout) && !test(swIoe), "no card: _card_info answers EvSpTIMOUT");
    putString(kName, "bu00:TEST");
    check(bios(0xB0, 0x32, {kName, 1}) == 0xFFFFFFFFu, "no card: open fails");

    // a new card: formatted, empty, not written before a change
    bozo::ps1::insertMemoryCard(0, path.string());
    bios(0xA0, 0xAB, {0x00});
    check(test(swIoe) && !test(swTimeout), "a card: _card_info answers EvSpIOE");
    bios(0xA0, 0xAC, {0x00});
    check(test(swIoe), "a card: _card_load answers EvSpIOE");
    putString(kName, "bu00:*");
    check(bios(0xB0, 0x42, {kName, kDirent}) == 0, "a new card has no file");
    check(!std::filesystem::exists(path), "a new card is not written before a change");
    putString(kName, "bu10:*");
    check(bios(0xB0, 0x42, {kName, kDirent}) == 0, "no card in slot 2");

    // a file: created (one block), written, closed
    putString(kName, "bu00:BASLUS-00000-TEST");
    check(bios(0xB0, 0x32, {kName, 1}) == 0xFFFFFFFFu, "open of a file not there fails");
    const uint32_t fd = bios(0xB0, 0x32, {kName, (1u << 16) | 0x200});
    check(fd != 0xFFFFFFFFu, "open with FCREAT creates the file");
    for (uint32_t k = 0; k < 0x400; ++k) wr8(kData + k, (uint8_t)(k * 7 + 3));
    check(bios(0xB0, 0x35, {fd, kData, 0x400}) == 0x400, "write: all of it");
    check(bios(0xB0, 0x36, {fd}) == fd, "close");
    check(bios(0xB0, 0x32, {kName, (1u << 16) | 0x200}) == 0xFFFFFFFFu, "FCREAT of a file there fails");
    check(std::filesystem::exists(path) && std::filesystem::file_size(path) == 128 * 1024, "the card is written: 128 KiB");

    // listed
    putString(kName, "bu00:BASLUS*");
    check(bios(0xB0, 0x42, {kName, kDirent}) == kDirent, "firstfile finds it");
    check(direntName() == "BASLUS-00000-TEST", "its name");
    check(rd32(kDirent + 24) == 8192, "its size: one block");
    check(bios(0xB0, 0x43, {kDirent}) == 0, "nextfile: no other");

    // read back from the file on disk
    bozo::ps1::insertMemoryCard(0, path.string());
    putString(kName, "bu00:BASLUS-00000-TEST");
    const uint32_t rfd = bios(0xB0, 0x32, {kName, 1});
    check(rfd != 0xFFFFFFFFu, "open for reading, the card read again from its file");
    check(bios(0xB0, 0x34, {rfd, kBack, 0x400}) == 0x400, "read: all of it");
    bool same = true;
    for (uint32_t k = 0; k < 0x400; ++k) same = same && rd8(kBack + k) == rd8(kData + k);
    check(same, "the data read is the data written");
    bios(0xB0, 0x36, {rfd});
    {
        std::ifstream in(path, std::ios::binary);
        std::vector<uint8_t> img((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        uint8_t x = 0;
        for (int k = 0; k < 127; ++k) x ^= img[128 + k];
        check(img[0] == 'M' && img[1] == 'C' && img[128] == 0x51 && img[128 + 127] == x,
              "the image: its header, block 1 the file's first, the entry's checksum");
    }

    // raw frames: _card_write then _card_read, with the HwCARD event
    for (uint32_t k = 0; k < 128; ++k) wr8(kData + k, (uint8_t)(255 - k));
    bios(0xB0, 0x4E, {0x00, 63, kData});
    check(test(hwIoe), "_card_write answers EvSpIOE (HwCARD)");
    bios(0xB0, 0x4F, {0x00, 63, kBack});
    check(test(hwIoe) && rd8(kBack + 5) == 250, "_card_read reads the frame written");

    // erased; then a full card
    check(bios(0xB0, 0x45, {kName}) == 1, "erase");
    putString(kName, "bu00:*");
    check(bios(0xB0, 0x42, {kName, kDirent}) == 0, "no file once erased");
    putString(kName, "bu00:BIG");
    const uint32_t big = bios(0xB0, 0x32, {kName, (15u << 16) | 0x200});
    check(big != 0xFFFFFFFFu, "a 15-block file fills the card (the erased block reused)");
    bios(0xB0, 0x36, {big});
    putString(kName, "bu00:MORE");
    check(bios(0xB0, 0x32, {kName, (1u << 16) | 0x200}) == 0xFFFFFFFFu, "a full card: no more files");

    std::filesystem::remove(path, ec);
    if (failures == 0)
        std::printf("ps1 memory card: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
