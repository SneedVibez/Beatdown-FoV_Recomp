// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The R3000A profile: a PS-X EXE (or a code module linked at 0) to C++ for the PS1 runtime, one C++ function per guest
// function. The rules are the PS1 lifter's (tools/ps1/ps1_lift.py, docs/ps1-target.md section 3), and so is the
// output, line for line but the first comment:
// - Functions: the entry, every `jal` target, and code pointers that sit at a plausible function start (after the
//   previous function's `jr ra; delay`): stack frames opened there, words of the image, `lui` + `addiu`/`ori`
//   addresses, and the addresses a port's modules call or hold. A function's body is what is reachable from its start
//   before the next start; jumps into a body from elsewhere become extra entries.
// - Delay slots: a branch's condition first, then the delay slot, then the branch. Load delays: loads in order; an
//   instruction in a load's delay slot that reads the loaded register is reported (load_delay_hazards).
// - `jr ra` returns; `jal` is a C++ call (checked for where it returned); `jalr`, jumps leaving the function and `jr`
//   through another register go through the runtime's dispatcher, a jump table's `jr` to its labels.
// - A checkpoint (rt_tick) on every backward branch and every call. Call sites are save states' resume points.
// Instructions: the MIPS I set (R3000 manuals), COP0's moves and rfe, the GTE's moves and commands (psx-spx).
#include "r3000a.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace bozo::r3000a
{
    namespace
    {
        const char *const kReg[32] = {"zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2",
                                      "t3",   "t4", "t5", "t6", "t7", "s0", "s1", "s2", "s3", "s4", "s5",
                                      "s6",   "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};

        const char *gteName(uint32_t funct)
        {
            switch (funct)
            {
            case 0x01: return "rtps";
            case 0x06: return "nclip";
            case 0x0C: return "op";
            case 0x10: return "dpcs";
            case 0x11: return "intpl";
            case 0x12: return "mvmva";
            case 0x13: return "ncds";
            case 0x14: return "cdp";
            case 0x16: return "ncdt";
            case 0x1B: return "nccs";
            case 0x1C: return "cc";
            case 0x1E: return "ncs";
            case 0x20: return "nct";
            case 0x28: return "sqr";
            case 0x29: return "dcpl";
            case 0x2A: return "dpct";
            case 0x2D: return "avsz3";
            case 0x2E: return "avsz4";
            case 0x30: return "rtpt";
            case 0x3D: return "gpf";
            case 0x3E: return "gpl";
            case 0x3F: return "ncct";
            default: return nullptr;
            }
        }

        const char *specialName(uint32_t funct)
        {
            switch (funct)
            {
            case 0x00: return "sll";
            case 0x02: return "srl";
            case 0x03: return "sra";
            case 0x04: return "sllv";
            case 0x06: return "srlv";
            case 0x07: return "srav";
            case 0x08: return "jr";
            case 0x09: return "jalr";
            case 0x0C: return "syscall";
            case 0x0D: return "break";
            case 0x10: return "mfhi";
            case 0x11: return "mthi";
            case 0x12: return "mflo";
            case 0x13: return "mtlo";
            case 0x18: return "mult";
            case 0x19: return "multu";
            case 0x1A: return "div";
            case 0x1B: return "divu";
            case 0x20: return "add";
            case 0x21: return "addu";
            case 0x22: return "sub";
            case 0x23: return "subu";
            case 0x24: return "and";
            case 0x25: return "or";
            case 0x26: return "xor";
            case 0x27: return "nor";
            case 0x2A: return "slt";
            case 0x2B: return "sltu";
            default: return nullptr;
            }
        }

        const char *primaryName(uint32_t o)
        {
            switch (o)
            {
            case 0x02: return "j";
            case 0x03: return "jal";
            case 0x04: return "beq";
            case 0x05: return "bne";
            case 0x06: return "blez";
            case 0x07: return "bgtz";
            case 0x08: return "addi";
            case 0x09: return "addiu";
            case 0x0A: return "slti";
            case 0x0B: return "sltiu";
            case 0x0C: return "andi";
            case 0x0D: return "ori";
            case 0x0E: return "xori";
            case 0x0F: return "lui";
            case 0x20: return "lb";
            case 0x21: return "lh";
            case 0x22: return "lwl";
            case 0x23: return "lw";
            case 0x24: return "lbu";
            case 0x25: return "lhu";
            case 0x26: return "lwr";
            case 0x28: return "sb";
            case 0x29: return "sh";
            case 0x2A: return "swl";
            case 0x2B: return "sw";
            case 0x2E: return "swr";
            case 0x32: return "lwc2";
            case 0x3A: return "swc2";
            default: return nullptr;
            }
        }

        bool in(const std::string &op, std::initializer_list<const char *> set)
        {
            for (const char *s : set)
                if (op == s) return true;
            return false;
        }
        bool isLoad(const std::string &op) { return in(op, {"lb", "lh", "lwl", "lw", "lbu", "lhu", "lwr"}); }
        bool isStore(const std::string &op) { return in(op, {"sb", "sh", "swl", "sw", "swr"}); }
        bool isBranch(const std::string &op)
        {
            return in(op, {"beq", "bne", "blez", "bgtz", "bltz", "bgez", "bltzal", "bgezal"});
        }
        bool isJump(const std::string &op) { return in(op, {"j", "jal", "jr", "jalr"}); }
        bool isControl(const std::string &op) { return isBranch(op) || isJump(op); }
        bool isSpecial(const std::string &op)
        {
            for (uint32_t f = 0; f < 64; ++f)
                if (const char *n = specialName(f); n && op == n) return true;
            return false;
        }

        struct Ins
        {
            uint32_t addr = 0, word = 0;
            std::string op;
            uint32_t rs = 0, rt = 0, rd = 0, sa = 0, funct = 0, imm = 0;
            int32_t simm = 0;
            bool hasTarget = false;
            uint32_t target = 0;

            Ins() = default;
            Ins(uint32_t a, uint32_t w) : addr(a), word(w)
            {
                const uint32_t o = w >> 26;
                rs = (w >> 21) & 31;
                rt = (w >> 16) & 31;
                rd = (w >> 11) & 31;
                sa = (w >> 6) & 31;
                funct = w & 63;
                imm = w & 0xFFFF;
                simm = static_cast<int16_t>(imm);
                if (o == 0)
                {
                    const char *n = specialName(funct);
                    op = n ? n : "?";
                    if (w == 0) op = "nop";
                }
                else if (o == 1)
                {
                    op = rt == 0x00 ? "bltz" : rt == 0x01 ? "bgez" : rt == 0x10 ? "bltzal" : rt == 0x11 ? "bgezal" : "?";
                }
                else if (o == 2 || o == 3)
                {
                    op = primaryName(o);
                    hasTarget = true;
                    target = ((a + 4) & 0xF0000000u) | ((w & 0x3FFFFFFu) << 2);
                }
                else if (o == 0x10 || o == 0x12)
                {
                    const uint32_t cop = o - 0x10;
                    if (w & (1u << 25))
                    {
                        if (o == 0x10)
                            op = funct == 0x10 ? "rfe" : "cop0?";
                        else if (const char *g = gteName(funct))
                            op = std::string("gte.") + g;
                        else
                            op = std::format("gte.?{:02x}", funct);
                    }
                    else
                    {
                        const char *m = rs == 0 ? "mfc" : rs == 2 ? "cfc" : rs == 4 ? "mtc" : rs == 6 ? "ctc" : "cop?";
                        op = std::string(m) + std::to_string(cop);
                    }
                }
                else
                {
                    const char *n = primaryName(o);
                    op = n ? n : "?";
                }
                if (isBranch(op))
                {
                    hasTarget = true;
                    target = a + 4 + (static_cast<uint32_t>(simm) << 2);
                }
            }

            // the disassembly: "word  op      operands" (the lifter's comments, without the address)
            std::string text() const
            {
                std::string a;
                if (op == "nop")
                    a = "";
                else if (op == "j" || op == "jal")
                    a = std::format("{:08x}", target);
                else if (op == "beq" || op == "bne")
                    a = std::format("{}, {}, {:08x}", kReg[rs], kReg[rt], target);
                else if (isBranch(op))
                    a = std::format("{}, {:08x}", kReg[rs], target);
                else if (isLoad(op) || isStore(op))
                    a = std::format("{}, {}({})", kReg[rt], simm, kReg[rs]);
                else if (op == "lwc2" || op == "swc2")
                    a = std::format("gte{}, {}({})", rt, simm, kReg[rs]);
                else if (op == "lui")
                    a = std::format("{}, 0x{:04x}", kReg[rt], imm);
                else if (in(op, {"andi", "ori", "xori"}))
                    a = std::format("{}, {}, 0x{:04x}", kReg[rt], kReg[rs], imm);
                else if (in(op, {"addi", "addiu", "slti", "sltiu"}))
                    a = std::format("{}, {}, {}", kReg[rt], kReg[rs], simm);
                else if (in(op, {"sll", "srl", "sra"}))
                    a = std::format("{}, {}, {}", kReg[rd], kReg[rt], sa);
                else if (op == "jr")
                    a = kReg[rs];
                else if (op == "jalr")
                    a = std::format("{}, {}", kReg[rd], kReg[rs]);
                else if (op == "mfhi" || op == "mflo")
                    a = kReg[rd];
                else if (op == "mthi" || op == "mtlo")
                    a = kReg[rs];
                else if (in(op, {"mult", "multu", "div", "divu"}))
                    a = std::format("{}, {}", kReg[rs], kReg[rt]);
                else if (op == "syscall" || op == "break")
                    a = std::format("0x{:x}", (word >> 6) & 0xFFFFF);
                else if (in(op.substr(0, 3), {"mfc", "mtc", "cfc", "ctc"}))
                    a = std::format("{}, ${}", kReg[rt], rd);
                else if (op.starts_with("gte."))
                    a = std::format("0x{:07x}", word & 0x1FFFFFF);
                else if (isSpecial(op))
                    a = std::format("{}, {}, {}", kReg[rd], kReg[rs], kReg[rt]);
                else
                    a = std::format("{:08x}", word);
                return std::format("{:08x}  {:<8}{}", word, op, a);
            }
            std::string str() const { return std::format("{:08x}: {}", addr, text()); }
        };

        // the registers an instruction reads (for the load delay check)
        std::set<uint32_t> reads(const Ins &i)
        {
            const std::string &o = i.op;
            if (in(o, {"nop", "j", "jal", "lui", "mfhi", "mflo", "?", "rfe", "syscall", "break"}) || o.starts_with("gte."))
                return {};
            if (in(o, {"sll", "srl", "sra"})) return {i.rt};
            if (in(o, {"jr", "jalr", "mthi", "mtlo", "bltz", "bgez", "blez", "bgtz", "bltzal", "bgezal"})) return {i.rs};
            if (in(o, {"addiu", "addi", "andi", "ori", "xori", "slti", "sltiu", "lwc2", "swc2"})) return {i.rs};
            if (isLoad(o))
            {
                if (o == "lwl" || o == "lwr") return {i.rs, i.rt};
                return {i.rs};
            }
            if (in(o, {"mtc2", "ctc2", "mtc0"})) return {i.rt};
            if (in(o, {"mfc2", "cfc2", "mfc0"})) return {};
            return {i.rs, i.rt};
        }

        // The image: a PS-X EXE's text at its load address, or a module at 0. Each word decoded once.
        struct Image
        {
            std::vector<uint8_t> data;
            uint32_t base = 0, end = 0, entry = 0;
            std::string name;
            std::vector<Ins> decoded;

            void init()
            {
                end = base + static_cast<uint32_t>(data.size());
                decoded.clear();
                for (size_t o = 0; o + 4 <= data.size(); o += 4)
                    decoded.emplace_back(base + static_cast<uint32_t>(o), word(base + static_cast<uint32_t>(o)));
            }
            bool contains(int64_t a) const { return a >= base && a < end; }
            // the word at a (an address below the image counts from its end, as the Python lifter reads it)
            uint32_t word(uint32_t a) const
            {
                int64_t o = static_cast<int64_t>(a) - base;
                if (o < 0) o += static_cast<int64_t>(data.size());
                if (o < 0 || o + 4 > static_cast<int64_t>(data.size())) return 0;
                return data[o] | (data[o + 1] << 8) | (data[o + 2] << 16) | (static_cast<uint32_t>(data[o + 3]) << 24);
            }
            Ins ins(uint32_t a) const
            {
                int64_t o = static_cast<int64_t>(a) - base;
                if (o >= 0 && (o & 3) == 0 && static_cast<size_t>(o / 4) < decoded.size()) return decoded[o / 4];
                return Ins(a, word(a));
            }
        };

        struct Func
        {
            uint32_t start = 0, end = 0;
            std::set<uint32_t> seen, labels, exits, entries;
            bool bad = false;
            std::vector<uint32_t> resume;
        };

        // the relocation of a module's word: kind (word / hi / lo / j) and K (the value is the base + K)
        struct Reloc
        {
            std::string kind;
            uint32_t k = 0;
        };

        class Lifter
        {
        public:
            Image img;
            std::set<uint32_t> externals;
            std::vector<std::string> warn;
            std::vector<std::pair<std::string, std::string>> hazards;
            std::set<uint32_t> setjmpPoints;
            std::map<uint32_t, std::vector<uint32_t>> tables; // jr address -> targets
            std::vector<uint32_t> starts;
            std::map<uint32_t, Func> funcs;
            // a module's own: its relocations, name prefix, and that its addresses are MB + offset
            std::map<uint32_t, Reloc> reloc;
            std::string pfx;
            bool module = false;

            std::string fname(uint32_t a) const { return std::format("{}f_{:08x}", pfx, a); }
            std::string ename(uint32_t a) const { return std::format("{}e_{:08x}", pfx, a); }
            std::string bname(uint32_t a) const { return std::format("{}b_{:08x}", pfx, a); }
            std::string aexpr(uint32_t a) const { return module ? std::format("(MB + 0x{:x}u)", a) : std::format("0x{:08x}u", a); }

            // (target, internal) of a j / jal
            std::pair<uint32_t, bool> jtarget(const Ins &i) const
            {
                if (module)
                {
                    auto r = reloc.find(i.addr);
                    if (r != reloc.end() && r->second.kind == "j") return {r->second.k, true};
                    return {0x80000000u | ((i.word & 0x3FFFFFFu) << 2), false};
                }
                return {i.target, img.contains(i.target)};
            }

            bool plausible(uint32_t a) const
            {
                if (static_cast<int64_t>(a) - 8 < img.base) return false;
                const Ins p = img.ins(a - 8);
                return p.op == "jr" && p.rs == 31 && img.ins(a).op != "?";
            }

            uint32_t nextStart(uint32_t a) const
            {
                auto it = std::upper_bound(starts.begin(), starts.end(), a);
                return it != starts.end() ? *it : img.end;
            }
            bool owner(uint32_t a, uint32_t &o) const
            {
                auto it = std::upper_bound(starts.begin(), starts.end(), a);
                if (it == starts.begin()) return false;
                o = *(it - 1);
                return true;
            }

            // ---- discovery (the executable's) ----
            void discover(const std::set<uint32_t> &calls, const std::set<uint32_t> &pointers)
            {
                std::set<uint32_t> s = {img.entry};
                for (const Ins &i : img.decoded)
                    if (i.op == "jal" && img.contains(i.target)) s.insert(i.target);
                std::set<uint32_t> setjmpStubs;
                for (const Ins &i : img.decoded)
                    if (i.op == "addiu" && i.rs == 0 && i.rt == 10 && i.imm == 0xA0)
                    {
                        const Ins n1 = img.ins(i.addr + 4), n2 = img.ins(i.addr + 8);
                        if (n1.op == "jr" && n1.rs == 10 && n2.op == "addiu" && n2.rt == 9 && n2.imm == 0x13)
                            setjmpStubs.insert(i.addr);
                    }
                for (const Ins &i : img.decoded)
                    if (i.op == "jal" && setjmpStubs.count(i.target)) setjmpPoints.insert(i.addr + 8);
                for (const Ins &i : img.decoded)
                    if (i.op == "addiu" && i.rs == 29 && i.rt == 29 && i.simm < 0 && !s.count(i.addr) && plausible(i.addr))
                        s.insert(i.addr);
                for (uint32_t t : pointers)
                    if (img.contains(t) && t % 4 == 0 && !s.count(t) && plausible(t)) s.insert(t);
                for (uint32_t t : calls)
                    if (img.contains(t) && !s.count(t))
                    {
                        if (plausible(t))
                            s.insert(t);
                        else
                            setjmpPoints.insert(t);
                    }
                // jump tables: `lw rX, lo(rY)` with rY built by `lui` (+ addiu) shortly before `jr rX`
                std::set<uint32_t> tableWords;
                for (const Ins &i : img.decoded)
                {
                    if (i.op != "jr" || i.rs == 31) continue;
                    bool haveLo = false, haveBase = false;
                    int64_t lo = 0, base = 0;
                    uint32_t lwreg = 0;
                    for (int k = 1; k < 12; ++k)
                    {
                        const Ins p = img.ins(i.addr - 4u * static_cast<uint32_t>(k));
                        if (!haveLo && p.op == "lw" && p.rt == i.rs)
                        {
                            lo = p.simm;
                            lwreg = p.rs;
                            haveLo = true;
                        }
                        else if (haveLo && p.op == "lui" && p.rt == lwreg)
                        {
                            base = (static_cast<int64_t>(p.imm) << 16) + lo;
                            haveBase = true;
                            break;
                        }
                        else if (haveLo && p.op == "addiu" && p.rt == lwreg && p.rs == lwreg)
                            lo += p.simm;
                    }
                    if (!haveBase || !img.contains(base)) continue;
                    std::vector<uint32_t> targets;
                    uint32_t a = static_cast<uint32_t>(base);
                    while (img.contains(a) && targets.size() < 512)
                    {
                        const uint32_t t = img.word(a);
                        const int64_t dist = static_cast<int64_t>(t) - i.addr;
                        if (!(img.contains(t) && t % 4 == 0 && std::llabs(dist) < 0x4000)) break;
                        targets.push_back(t);
                        tableWords.insert(a);
                        a += 4;
                    }
                    if (!targets.empty()) tables[i.addr] = targets;
                }
                // code pointers stored in the image, not jump-table entries
                for (size_t o = 0; o + 3 < img.data.size(); o += 4)
                {
                    const uint32_t w = img.word(img.base + static_cast<uint32_t>(o));
                    if (tableWords.count(img.base + static_cast<uint32_t>(o))) continue;
                    if (img.contains(w) && w % 4 == 0 && !s.count(w) && plausible(w)) s.insert(w);
                }
                // code addresses built in code (lui + addiu / ori)
                std::map<uint32_t, std::pair<uint32_t, uint32_t>> hi;
                for (const Ins &i : img.decoded)
                {
                    if (i.op == "lui")
                        hi[i.rt] = {i.imm << 16, i.addr};
                    else if ((i.op == "addiu" || i.op == "ori") && hi.count(i.rs) && i.addr - hi[i.rs].second <= 40)
                    {
                        const uint32_t w = i.op == "addiu" ? hi[i.rs].first + static_cast<uint32_t>(i.simm) : hi[i.rs].first | i.imm;
                        if (img.contains(w) && w % 4 == 0 && !s.count(w) && plausible(w)) s.insert(w);
                    }
                }
                starts.assign(s.begin(), s.end());
            }

            // ---- discovery (a module's) ----
            void discoverModule()
            {
                std::set<uint32_t> s = {0};
                for (const auto &[off, r] : reloc)
                    if (r.kind == "j" && img.ins(off).op == "jal") s.insert(r.k);
                for (const auto &[off, r] : reloc)
                    if ((r.kind == "word" || r.kind == "lo") && r.k % 4 == 0 && img.contains(r.k) && plausible(r.k))
                        s.insert(r.k);
                for (const Ins &i : img.decoded)
                {
                    if (i.op != "jr" || i.rs == 31) continue;
                    for (int back = 1; back < 12; ++back)
                    {
                        const Ins p = img.ins(i.addr - 4u * static_cast<uint32_t>(back));
                        auto r = reloc.find(p.addr);
                        if (p.op == "lw" && p.rt == i.rs && r != reloc.end() && r->second.kind == "lo")
                        {
                            std::vector<uint32_t> targets;
                            uint32_t a = r->second.k;
                            while (img.contains(a) && targets.size() < 512)
                            {
                                auto w = reloc.find(a);
                                if (w == reloc.end() || w->second.kind != "word") break;
                                const uint32_t t = w->second.k;
                                if (std::llabs(static_cast<int64_t>(t) - i.addr) >= 0x4000) break;
                                targets.push_back(t);
                                a += 4;
                            }
                            if (!targets.empty()) tables[i.addr] = targets;
                            break;
                        }
                    }
                }
                starts.clear();
                for (uint32_t x : s)
                    if (img.contains(x)) starts.push_back(x);
            }

            Func analyse(uint32_t start, const std::set<uint32_t> &entries)
            {
                Func f;
                f.start = start;
                f.end = nextStart(start);
                const uint32_t end = f.end;
                std::set<uint32_t> visited, delay;
                f.labels = entries;
                f.labels.insert(start);
                std::vector<uint32_t> work = {start};
                work.insert(work.end(), entries.begin(), entries.end());
                while (!work.empty())
                {
                    uint32_t a = work.back();
                    work.pop_back();
                    while (start <= a && a < end && !visited.count(a))
                    {
                        const Ins i = img.ins(a);
                        if (i.op == "?" || i.op == "cop?0" || i.op == "cop?2" || i.op == "cop0?" || i.op.starts_with("gte.?"))
                        {
                            warn.push_back(std::format("{:08x}: undecodable word {:08x} at {:08x} reached", start, i.word, a));
                            f.bad = true;
                            break;
                        }
                        visited.insert(a);
                        if (isControl(i.op))
                        {
                            delay.insert(a + 4);
                            const Ins ds = img.ins(a + 4);
                            if (isControl(ds.op)) warn.push_back(std::format("branch in delay slot at {:08x}", a + 4));
                            if (isBranch(i.op) || i.op == "j")
                            {
                                auto [tgt, internal] = i.op == "j" ? jtarget(i) : std::pair<uint32_t, bool>{i.target, true};
                                if (internal && start <= tgt && tgt < end)
                                {
                                    f.labels.insert(tgt);
                                    work.push_back(tgt);
                                }
                                else if (internal && !i.op.ends_with("al"))
                                    f.exits.insert(tgt);
                            }
                            else if (i.op == "jr" && i.rs != 31)
                            {
                                auto t = tables.find(a);
                                if (t != tables.end())
                                {
                                    for (uint32_t p : t->second)
                                        if (start <= p && p < end)
                                        {
                                            f.labels.insert(p);
                                            work.push_back(p);
                                        }
                                }
                                else
                                    warn.push_back(std::format("{:08x}: jr {} at {:08x} with no table found", start, kReg[i.rs], a));
                            }
                            if (i.op == "j" || i.op == "jr") break;
                            if (isBranch(i.op) && i.rs == 0 && i.rt == 0 && (i.op == "beq" || i.op == "bgez")) break;
                            f.labels.insert(a + 8);
                            a += 8;
                            continue;
                        }
                        a += 4;
                    }
                }
                f.seen = visited;
                f.seen.insert(delay.begin(), delay.end());
                if (!f.seen.empty() && *f.seen.rbegin() + 4 >= end) f.exits.insert(end);
                f.entries = entries;
                return f;
            }

            // ---- emission ----
            std::string body(const Ins &i) const
            {
                const std::string &o = i.op;
                auto R = [](uint32_t n) { return n == 0 ? std::string("0u") : std::format("c->r[{}]", n); };
                const std::string s = R(i.rs), t = R(i.rt);
                const uint32_t d = i.rd;
                auto wd = [&](const std::string &e) { return d == 0 ? std::string() : std::format("c->r[{}] = {};", d, e); };
                auto wt = [&](const std::string &e) { return i.rt == 0 ? std::string() : std::format("c->r[{}] = {};", i.rt, e); };
                const Reloc *rel = nullptr;
                if (auto r = reloc.find(i.addr); r != reloc.end()) rel = &r->second;
                std::string SIMM = std::format("(uint32_t){}", i.simm), IMM = std::format("0x{:x}u", i.imm);
                if (rel && rel->kind == "lo")
                {
                    SIMM = std::format("(uint32_t)(int32_t)(int16_t)((MB + 0x{:x}u) & 0xFFFFu)", rel->k);
                    IMM = std::format("((MB + 0x{:x}u) & 0xFFFFu)", rel->k);
                }
                const std::string ea = rel ? std::format("{} + {}", s, SIMM)
                                           : (i.simm >= 0 ? std::format("{} + {}u", s, i.simm) : std::format("{} - {}u", s, -i.simm));
                if (o == "nop") return "";
                if (o == "addiu" || o == "addi") return wt(std::format("{} + {}", s, SIMM));
                if (o == "slti") return wt(std::format("(int32_t){} < (int32_t){} ? 1u : 0u", s, SIMM));
                if (o == "sltiu") return wt(std::format("{} < {} ? 1u : 0u", s, SIMM));
                if (o == "andi") return wt(std::format("{} & {}", s, IMM));
                if (o == "ori") return wt(std::format("{} | {}", s, IMM));
                if (o == "xori") return wt(std::format("{} ^ {}", s, IMM));
                if (o == "lui")
                {
                    if (rel && rel->kind == "hi") return wt(std::format("(MB + 0x{:x}u + 0x8000u) & 0xFFFF0000u", rel->k));
                    return wt(std::format("0x{:x}u", i.imm << 16));
                }
                if (o == "sll") return wd(std::format("{} << {}", t, i.sa));
                if (o == "srl") return wd(std::format("{} >> {}", t, i.sa));
                if (o == "sra") return wd(std::format("(uint32_t)((int32_t){} >> {})", t, i.sa));
                if (o == "sllv") return wd(std::format("{} << ({} & 31)", t, s));
                if (o == "srlv") return wd(std::format("{} >> ({} & 31)", t, s));
                if (o == "srav") return wd(std::format("(uint32_t)((int32_t){} >> ({} & 31))", t, s));
                if (o == "add" || o == "addu") return wd(std::format("{} + {}", s, t));
                if (o == "sub" || o == "subu") return wd(std::format("{} - {}", s, t));
                if (o == "and") return wd(std::format("{} & {}", s, t));
                if (o == "or") return wd(std::format("{} | {}", s, t));
                if (o == "xor") return wd(std::format("{} ^ {}", s, t));
                if (o == "nor") return wd(std::format("~({} | {})", s, t));
                if (o == "slt") return wd(std::format("(int32_t){} < (int32_t){} ? 1u : 0u", s, t));
                if (o == "sltu") return wd(std::format("{} < {} ? 1u : 0u", s, t));
                if (o == "mfhi") return wd("c->hi");
                if (o == "mflo") return wd("c->lo");
                if (o == "mthi") return std::format("c->hi = {};", s);
                if (o == "mtlo") return std::format("c->lo = {};", s);
                if (o == "mult")
                    return std::format("{{ int64_t m = (int64_t)(int32_t){} * (int32_t){}; c->lo = (uint32_t)m; c->hi = (uint32_t)(m >> 32); }}", s, t);
                if (o == "multu")
                    return std::format("{{ uint64_t m = (uint64_t){} * {}; c->lo = (uint32_t)m; c->hi = (uint32_t)(m >> 32); }}", s, t);
                if (o == "div") return std::format("rt_div(c, {}, {});", s, t);
                if (o == "divu") return std::format("rt_divu(c, {}, {});", s, t);
                if (o == "lb") return wt(std::format("(uint32_t)(int8_t)rd8({})", ea));
                if (o == "lbu") return wt(std::format("rd8({})", ea));
                if (o == "lh") return wt(std::format("(uint32_t)(int16_t)rd16({})", ea));
                if (o == "lhu") return wt(std::format("rd16({})", ea));
                if (o == "lw") return wt(std::format("rd32({})", ea));
                if (o == "lwl") return wt(std::format("rt_lwl({}, {})", ea, t));
                if (o == "lwr") return wt(std::format("rt_lwr({}, {})", ea, t));
                if (o == "sb") return std::format("wr8({}, (uint8_t){});", ea, t);
                if (o == "sh") return std::format("wr16({}, (uint16_t){});", ea, t);
                if (o == "sw") return std::format("wr32({}, {});", ea, t);
                if (o == "swl") return std::format("rt_swl({}, {});", ea, t);
                if (o == "swr") return std::format("rt_swr({}, {});", ea, t);
                if (o == "mfc0") return wt(std::format("rt_mfc0(c, {})", i.rd));
                if (o == "mtc0") return std::format("rt_mtc0(c, {}, {});", i.rd, t);
                if (o == "rfe") return "rt_rfe(c);";
                if (o == "mfc2") return wt(std::format("gte_read_data(c, {})", i.rd));
                if (o == "cfc2") return wt(std::format("gte_read_ctrl(c, {})", i.rd));
                if (o == "mtc2") return std::format("gte_write_data(c, {}, {});", i.rd, t);
                if (o == "ctc2") return std::format("gte_write_ctrl(c, {}, {});", i.rd, t);
                if (o == "lwc2") return std::format("gte_write_data(c, {}, rd32({}));", i.rt, ea);
                if (o == "swc2") return std::format("wr32({}, gte_read_data(c, {}));", ea, i.rt);
                if (o.starts_with("gte.")) return std::format("gte_command(c, 0x{:07x}u);", i.word & 0x1FFFFFF);
                if (o == "syscall") return std::format("c->pc = 0x{:08x}u; rt_syscall(c);", i.addr);
                if (o == "break") return std::format("c->pc = 0x{:08x}u; rt_break(c, 0x{:x}u);", i.addr, (i.word >> 6) & 0xFFFFF);
                throw std::runtime_error("no translation for " + i.str());
            }

            void checkLoadDelay(const Ins &i, const Ins &nxt)
            {
                if ((isLoad(i.op) || in(i.op, {"mfc2", "cfc2", "mfc0"})) && i.rt != 0)
                {
                    const bool pair = (i.op == "lwl" || i.op == "lwr") && (nxt.op == "lwl" || nxt.op == "lwr");
                    if (reads(nxt).count(i.rt) && !pair) hazards.push_back({i.str(), nxt.str()});
                }
            }

            std::string emit(Func &f)
            {
                const uint32_t start = f.start, end = f.end;
                const std::set<uint32_t> &seen = f.seen;
                std::set<uint32_t> &labels = f.labels;
                const std::vector<uint32_t> ents(f.entries.begin(), f.entries.end());
                std::vector<std::string> out;
                std::string switchLine;
                if (!ents.empty())
                {
                    out = {std::format("static void {}(Ctx *c, uint32_t entry_)", bname(start)), "{",
                           std::format("    FnScope scope_(c, {});", aexpr(start))};
                    switchLine = "    switch (entry_) { ";
                    for (size_t k = 0; k < ents.size(); ++k)
                        switchLine += std::format("{}case 0x{:08x}u: goto L_{:08x};", k ? " " : "", ents[k], ents[k]);
                    switchLine += " default: break; }";
                }
                else
                    out = {std::format("void {}(Ctx *c)", fname(start)), "{", std::format("    FnScope scope_(c, {});", aexpr(start))};
                const std::vector<uint32_t> addrs(seen.begin(), seen.end());
                out.push_back("    const uint32_t ra0_ = c->r[31];");
                // `jal f` with `addiu ra, ra, K` in its delay slot: f returns K bytes further on
                std::map<uint32_t, uint32_t> raSkip;
                for (uint32_t x : addrs)
                    if (img.ins(x).op == "jal")
                    {
                        const Ins d = img.ins(x + 4);
                        if (d.op == "addiu" && d.rt == 31 && d.rs == 31)
                        {
                            raSkip[x] = x + 8 + static_cast<uint32_t>(d.simm);
                            labels.insert(x + 8 + static_cast<uint32_t>(d.simm));
                        }
                    }
                // save states' resume points: call sites, keyed by the ra the callee is entered with
                std::map<uint32_t, std::pair<uint32_t, bool>> resume;
                for (uint32_t x : addrs)
                {
                    if (seen.count(x - 4) && isControl(img.ins(x - 4).op)) continue; // in a delay slot
                    const Ins i = img.ins(x), d = img.ins(x + 4);
                    if (isControl(d.op)) continue;
                    if (i.op == "jal")
                    {
                        auto r = raSkip.find(x);
                        const uint32_t key = r != raSkip.end() ? r->second : x + 8;
                        resume.emplace(key, std::pair<uint32_t, bool>{key, true});
                    }
                    else if (i.op == "jalr" && i.rd == 31)
                        resume.emplace(x + 8, std::pair<uint32_t, bool>{x + 8, true});
                    else if (i.op == "bltzal" || i.op == "bgezal")
                        resume.emplace(x + 8, std::pair<uint32_t, bool>{x + 8, false});
                }
                for (const auto &[k, v] : resume) labels.insert(v.first);
                f.resume.clear();
                std::string conds;
                for (const auto &[k, v] : resume)
                {
                    f.resume.push_back(k);
                    conds += std::format("{}if (k_ == {}) goto RS_{:08x};", conds.empty() ? "" : " ", aexpr(k), k);
                }
                out.push_back(std::format("    if (g_rtResume) {{ const uint32_t k_ = rt_resume_key(); if (k_ == ra0_) {{ rt_resume_call(c); return; }} "
                                          "{}{}rt_resume_fail(c); return; }}",
                                          conds, conds.empty() ? "" : " "));
                if (!ents.empty()) out.push_back(switchLine);
                std::set<uint32_t> skip;
                auto check = [&](uint32_t expect) {
                    return std::format("if (c->ret != {}) {{ if (c->ret == ra0_ || rt_ret_outer(c)) return; rt_jump(c, c->ret); return; }}", aexpr(expect));
                };
                auto tail = [&](uint32_t target) { return std::format("{{ rt_jump(c, {}); return; }}", aexpr(target)); };
                uint32_t cur = 0;
                auto go = [&](uint32_t target) {
                    if (start <= target && target < end && labels.count(target))
                        return std::format("{{ {}goto L_{:08x}; }}", target <= cur ? "rt_tick(c); " : "", target);
                    return tail(target);
                };
                for (uint32_t a : addrs)
                {
                    if (skip.count(a)) continue;
                    cur = a;
                    const Ins i = img.ins(a);
                    if (labels.count(a)) out.push_back(std::format("L_{:08x}:", a));
                    if (seen.count(a + 4)) checkLoadDelay(i, img.ins(a + 4));
                    const std::string com = "  // " + i.text();
                    if (isControl(i.op))
                    {
                        const Ins ds = img.ins(a + 4);
                        const std::string delay = !isControl(ds.op) ? body(ds) : "/*branch in delay slot*/";
                        if (!labels.count(a + 4)) skip.insert(a + 4);
                        std::string after;
                        if (labels.count(a + 4))
                        {
                            after = std::format(" goto L_{:08x};", a + 8);
                            labels.insert(a + 8);
                        }
                        const std::string &o = i.op;
                        auto R = [](uint32_t n) { return n == 0 ? std::string("0u") : std::format("c->r[{}]", n); };
                        if (isBranch(o))
                        {
                            std::string cond;
                            if (o == "beq") cond = std::format("{} == {}", R(i.rs), R(i.rt));
                            else if (o == "bne") cond = std::format("{} != {}", R(i.rs), R(i.rt));
                            else if (o == "blez") cond = std::format("(int32_t){} <= 0", R(i.rs));
                            else if (o == "bgtz") cond = std::format("(int32_t){} > 0", R(i.rs));
                            else if (o == "bltz" || o == "bltzal") cond = std::format("(int32_t){} < 0", R(i.rs));
                            else cond = std::format("(int32_t){} >= 0", R(i.rs));
                            if (o.ends_with("al"))
                            {
                                const std::string link = std::format("c->r[31] = {}; ", aexpr(a + 8));
                                const std::string act = std::format("rt_call(c, {});", aexpr(i.target));
                                out.push_back(std::format("    {{ const bool b = {}; {}{} if (b) {{ {} }} }}{}{}", cond, link, delay, act, after, com));
                            }
                            else
                                out.push_back(std::format("    {{ const bool b = {}; {} if (b) {} }}{}{}", cond, delay, go(i.target), after, com));
                        }
                        else if (o == "j")
                        {
                            auto [tgt, internal] = jtarget(i);
                            const std::string g = internal ? go(tgt) : std::format("{{ rt_jump(c, 0x{:08x}u); return; }}", tgt);
                            out.push_back(std::format("    {} {}{}", delay, g, com));
                        }
                        else if (o == "jal")
                        {
                            auto [tgt, internal] = jtarget(i);
                            std::string call;
                            if (internal && funcs.count(tgt) && !externals.count(tgt))
                                call = std::format("{}(c);", fname(tgt));
                            else
                                call = std::format("rt_call(c, {});", internal ? aexpr(tgt) : std::format("0x{:08x}u", tgt));
                            uint32_t expect = a + 8;
                            if (auto r = raSkip.find(a); r != raSkip.end())
                            {
                                after = std::format(" goto L_{:08x};", r->second);
                                expect = r->second;
                            }
                            out.push_back(std::format("    c->r[31] = {}; {} rt_tick(c); {} {}{}{}", aexpr(a + 8), delay, call, check(expect), after, com));
                        }
                        else if (o == "jalr")
                        {
                            const std::string link = i.rd ? std::format("c->r[{}] = {}; ", i.rd, aexpr(a + 8)) : "";
                            const std::string chk = i.rd == 31 ? check(a + 8) : "";
                            out.push_back(std::format("    {{ const uint32_t t = {}; {}{} rt_tick(c); rt_call(c, t); {}}}{}{}", R(i.rs), link, delay, chk, after, com));
                        }
                        else if (o == "jr" && i.rs == 31)
                            out.push_back(std::format("    {{ const uint32_t t = c->r[31]; {} c->ret = t; return; }}{}", delay, com));
                        else
                        {
                            std::string cases;
                            auto t = tables.find(a);
                            if (t != tables.end())
                            {
                                const std::set<uint32_t> ls(t->second.begin(), t->second.end());
                                for (uint32_t l : ls)
                                    if (start <= l && l < end)
                                        cases += std::format("{}if (t == {}) goto L_{:08x};", cases.empty() ? "" : " ", aexpr(l), l);
                            }
                            const std::string ret = t != tables.end() ? "" : "if (t == ra0_) { c->ret = t; return; } ";
                            out.push_back(std::format("    {{ const uint32_t t = {}; {} {} {}rt_jump(c, t); return; }}{}", R(i.rs), delay, cases, ret, com));
                        }
                        continue;
                    }
                    out.push_back(std::format("    {}{}", body(i), com));
                }
                out.push_back(std::format("    rt_jump(c, {}); return;", aexpr(end)));
                for (const auto &[k, v] : resume)
                    out.push_back(std::format("RS_{:08x}: rt_resume_call(c); {}goto L_{:08x};", k, v.second ? check(v.first) + " " : "", v.first));
                out.push_back("}");
                std::string text;
                for (size_t k = 0; k < out.size(); ++k) text += (k ? "\n" : "") + out[k];
                // labels referenced but never emitted (a delay slot's re-entry past the end): defined at the end
                std::vector<uint32_t> missing;
                for (uint32_t l : labels)
                    if (text.find(std::format("goto L_{:08x}", l)) != std::string::npos && text.find(std::format("L_{:08x}:", l)) == std::string::npos)
                        missing.push_back(l);
                if (!missing.empty())
                {
                    text.resize(text.size() - 2);
                    text += "\n";
                    for (size_t k = 0; k < missing.size(); ++k)
                        text += std::format("{}L_{:08x}: rt_jump(c, {}); return;", k ? "\n" : "", missing[k], aexpr(missing[k]));
                    text += "\n}";
                }
                if (!ents.empty())
                {
                    text += std::format("\nvoid {}(Ctx *c) {{ {}(c, 0); }}", fname(start), bname(start));
                    for (uint32_t e : ents) text += std::format("\nvoid {}(Ctx *c) {{ {}(c, 0x{:08x}u); }}", ename(e), bname(start), e);
                }
                return text;
            }

            // the functions analysed to the fixpoint of their extra entries (jumps into another function's body)
            void analyseAll(std::map<uint32_t, std::set<uint32_t>> &entries)
            {
                std::set<uint32_t> todo(starts.begin(), starts.end());
                while (!todo.empty())
                {
                    for (uint32_t st : todo) funcs[st] = analyse(st, entries[st]);
                    todo.clear();
                    for (const auto &[st, f] : funcs)
                        for (uint32_t t : f.exits)
                        {
                            uint32_t o;
                            if (owner(t, o) && t != o && !entries[o].count(t) && img.contains(t))
                            {
                                entries[o].insert(t);
                                todo.insert(o);
                            }
                        }
                }
            }
        };

        std::vector<uint8_t> readFile(const std::string &path)
        {
            std::ifstream f(path, std::ios::binary);
            if (!f) throw std::runtime_error("cannot read " + path);
            return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        }

        // written only when its contents change (an unchanged file keeps its date and is not compiled again)
        void writeIfChanged(const std::filesystem::path &path, const std::string &text)
        {
            {
                std::ifstream f(path, std::ios::binary);
                if (f)
                {
                    const std::string old((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                    if (old == text) return;
                }
            }
            std::ofstream f(path, std::ios::binary);
            if (!f) throw std::runtime_error("cannot write " + path.string());
            f << text;
        }

        std::string join(const std::vector<std::string> &lines, const char *sep)
        {
            std::string s;
            for (size_t k = 0; k < lines.size(); ++k) s += (k ? sep : "") + lines[k];
            return s;
        }

        // hex words, one per line or with `#` comments, the first word of each line (an externals file: "ADDR name")
        std::set<uint32_t> readWords(const std::string &path, bool firstOnly)
        {
            std::set<uint32_t> out;
            std::ifstream f(path);
            if (!f) throw std::runtime_error("cannot read " + path);
            std::string line;
            while (std::getline(f, line))
            {
                line = line.substr(0, line.find('#'));
                std::istringstream ss(line);
                std::string w;
                while (ss >> w)
                {
                    out.insert(static_cast<uint32_t>(std::stoul(w, nullptr, 16)));
                    if (firstOnly) break;
                }
            }
            return out;
        }

        int usageExe()
        {
            std::fprintf(stderr, "usage: bozo-recomp --profile r3000a <exe> <out dir> [--prefix game] [--files 8] [--namespace ns]\n"
                                 "                   [--externals file] [--calls files...] [--pointers files...]\n");
            return 2;
        }
        int usageModule()
        {
            std::fprintf(stderr, "usage: bozo-recomp --profile r3000a-module <binary> <out dir> --name name --relocs file\n"
                                 "                   [--externals file]\n");
            return 2;
        }
    }

    int runExecutable(int argc, char **argv)
    {
        std::vector<std::string> pos, callFiles, pointerFiles;
        std::string prefix = "game", ns, externalsFile;
        int nfiles = 8;
        for (int k = 1; k < argc; ++k)
        {
            const std::string a = argv[k];
            auto value = [&]() -> std::string {
                if (k + 1 >= argc) throw std::runtime_error(a + " needs a value");
                return argv[++k];
            };
            auto many = [&](std::vector<std::string> &into) {
                while (k + 1 < argc && std::string(argv[k + 1]).rfind("--", 0) != 0) into.push_back(argv[++k]);
            };
            if (a == "--prefix") prefix = value();
            else if (a == "--files") nfiles = std::stoi(value());
            else if (a == "--namespace") ns = value();
            else if (a == "--externals") externalsFile = value();
            else if (a == "--calls") many(callFiles);
            else if (a == "--pointers") many(pointerFiles);
            else if (a.rfind("--", 0) == 0) return usageExe();
            else pos.push_back(a);
        }
        if (pos.size() != 2 || nfiles < 1) return usageExe();
        const std::string exePath = pos[0];
        const std::filesystem::path outdir = pos[1];

        Lifter L;
        const std::vector<uint8_t> d = readFile(exePath);
        if (d.size() < 0x800 || std::string(d.begin(), d.begin() + 8) != "PS-X EXE") throw std::runtime_error(exePath + ": not a PS-X EXE");
        auto u32 = [&](size_t o) { return d[o] | (d[o + 1] << 8) | (d[o + 2] << 16) | (static_cast<uint32_t>(d[o + 3]) << 24); };
        const uint32_t pc = u32(0x10), text = u32(0x18), size = u32(0x1C);
        L.img.data.assign(d.begin() + 0x800, d.begin() + std::min<size_t>(d.size(), 0x800 + size));
        L.img.base = text;
        L.img.entry = pc;
        L.img.name = exePath;
        L.img.init();
        if (!externalsFile.empty()) L.externals = readWords(externalsFile, true);
        std::set<uint32_t> calls, pointers;
        for (const std::string &f : callFiles)
        {
            auto w = readWords(f, false);
            calls.insert(w.begin(), w.end());
        }
        for (const std::string &f : pointerFiles)
        {
            auto w = readWords(f, false);
            pointers.insert(w.begin(), w.end());
        }
        L.discover(calls, pointers);

        std::map<uint32_t, std::set<uint32_t>> entries;
        for (uint32_t st : L.starts) entries[st];
        for (uint32_t p : L.setjmpPoints)
        {
            uint32_t o;
            if (L.owner(p, o) && p != o) entries[o].insert(p);
        }
        L.analyseAll(entries);
        std::vector<std::string> bodies;
        for (uint32_t st : L.starts) bodies.push_back(L.emit(L.funcs[st]));

        std::filesystem::create_directories(outdir);
        const std::string base = std::filesystem::path(exePath).filename().string();
        std::vector<std::string> hdr = {std::format("// generated by bozo-recomp (r3000a) from {}: do not commit", base), "#pragma once",
                                        "#include \"bozo/ps1/recomp.h\""};
        if (!ns.empty())
        {
            hdr.push_back("namespace " + ns);
            hdr.push_back("{");
        }
        for (uint32_t s : L.starts) hdr.push_back(std::format("void f_{:08x}(Ctx *c);", s));
        for (uint32_t st : L.starts)
            for (uint32_t e : L.funcs[st].entries) hdr.push_back(std::format("void e_{:08x}(Ctx *c);", e));
        if (!ns.empty()) hdr.push_back("}");
        writeIfChanged(outdir / (prefix + "_funcs.h"), join(hdr, "\n") + "\n");
        const size_t per = (bodies.size() + nfiles - 1) / nfiles;
        for (int k = 0; k < nfiles; ++k)
        {
            std::vector<std::string> chunk;
            for (size_t j = k * per; j < std::min(bodies.size(), (k + 1) * per); ++j) chunk.push_back(bodies[j]);
            std::string src = std::format("#include \"{}_funcs.h\"\n#pragma GCC diagnostic ignored \"-Wunused-label\"\n\n", prefix);
            src += (ns.empty() ? "" : "namespace " + ns + "\n{\n") + join(chunk, "\n\n") + "\n" + (ns.empty() ? "" : "}\n");
            writeIfChanged(outdir / std::format("{}_{:02d}.cpp", prefix, k), src);
        }
        std::vector<std::string> tab = {std::format("#include \"{}_funcs.h\"", prefix), std::format("extern const FuncEntry {}_table[];", prefix),
                                        std::format("extern const unsigned {}_table_size;", prefix)};
        const std::string q = ns.empty() ? "" : ns + "::";
        std::vector<std::pair<uint32_t, std::string>> rows;
        for (uint32_t st : L.starts) rows.push_back({st, std::format("{}f_{:08x}", q, st)});
        for (uint32_t st : L.starts)
            for (uint32_t e : L.funcs[st].entries) rows.push_back({e, std::format("{}e_{:08x}", q, e)});
        std::sort(rows.begin(), rows.end());
        std::set<uint32_t> rk;
        for (uint32_t st : L.starts)
        {
            const auto &r = L.funcs[st].resume;
            if (r.empty()) continue;
            rk.insert(st);
            std::vector<std::string> keys;
            for (uint32_t x : r) keys.push_back(std::format("0x{:08x}u", x));
            tab.push_back(std::format("static const uint32_t rk_{:08x}[] = {{{}u, {}}};", st, r.size(), join(keys, ", ")));
        }
        tab.push_back(std::format("const FuncEntry {}_table[] = {{", prefix));
        for (const auto &[a, n] : rows)
            tab.push_back(std::format("    {{0x{:08x}u, {}, {}}},", a, n, rk.count(a) ? std::format("rk_{:08x}", a) : "nullptr"));
        tab.push_back("};");
        tab.push_back(std::format("const unsigned {}_table_size = {};", prefix, rows.size()));
        std::vector<std::string> routed;
        for (uint32_t a : L.externals) routed.push_back(std::format("0x{:08x}u", a));
        tab.push_back(std::format("extern const uint32_t {}_routed[];", prefix));
        tab.push_back(std::format("extern const unsigned {}_routed_size;", prefix));
        tab.push_back(std::format("const uint32_t {}_routed[] = {{{}{}}};", prefix, join(routed, ", "), routed.empty() ? "0" : ""));
        tab.push_back(std::format("const unsigned {}_routed_size = {};", prefix, routed.size()));
        writeIfChanged(outdir / (prefix + "_table.cpp"), join(tab, "\n") + "\n");

        size_t ins = 0, extra = 0;
        for (uint32_t st : L.starts)
        {
            ins += L.funcs[st].seen.size();
            extra += L.funcs[st].entries.size();
        }
        std::printf("functions %zu, extra entries %zu, instructions %zu, files %d\n", L.starts.size(), extra, ins, nfiles);
        std::printf("load_delay_hazards %zu\n", L.hazards.size());
        for (size_t k = 0; k < L.hazards.size() && k < 20; ++k)
            std::printf("  hazard %s | %s\n", L.hazards[k].first.c_str(), L.hazards[k].second.c_str());
        std::printf("warnings %zu\n", L.warn.size());
        for (size_t k = 0; k < L.warn.size() && k < 30; ++k) std::printf("   %s\n", L.warn[k].c_str());
        return 0;
    }

    int runModule(int argc, char **argv)
    {
        std::vector<std::string> pos;
        std::string name, relocFile, externalsFile;
        for (int k = 1; k < argc; ++k)
        {
            const std::string a = argv[k];
            auto value = [&]() -> std::string {
                if (k + 1 >= argc) throw std::runtime_error(a + " needs a value");
                return argv[++k];
            };
            if (a == "--name") name = value();
            else if (a == "--relocs") relocFile = value();
            else if (a == "--externals") externalsFile = value();
            else if (a.rfind("--", 0) == 0) return usageModule();
            else pos.push_back(a);
        }
        if (pos.size() != 2 || name.empty() || relocFile.empty()) return usageModule();
        const std::filesystem::path outdir = pos[1];

        Lifter L;
        L.module = true;
        L.pfx = std::format("m_{}_", name);
        L.img.data = readFile(pos[0]);
        L.img.data.resize(L.img.data.size() + (-L.img.data.size() & 3u)); // the tail is data: whole words
        L.img.base = 0;
        L.img.entry = 0;
        L.img.name = name;
        L.img.init();
        if (!externalsFile.empty()) L.externals = readWords(externalsFile, true);
        // the relocations: "OFFSET KIND K" lines (hex), in the port's order (a later line for an offset replaces it)
        std::vector<uint32_t> relocOrder;
        {
            std::ifstream f(relocFile);
            if (!f) throw std::runtime_error("cannot read " + relocFile);
            std::string line;
            while (std::getline(f, line))
            {
                std::istringstream ss(line.substr(0, line.find('#')));
                std::string off, kind, k;
                if (!(ss >> off >> kind >> k)) continue;
                const uint32_t o = static_cast<uint32_t>(std::stoul(off, nullptr, 16));
                if (kind != "word" && kind != "hi" && kind != "lo" && kind != "j") throw std::runtime_error("relocation kind " + kind);
                if (!L.reloc.count(o)) relocOrder.push_back(o);
                L.reloc[o] = {kind, static_cast<uint32_t>(std::stoul(k, nullptr, 16))};
            }
        }
        L.discoverModule();

        std::map<uint32_t, std::set<uint32_t>> entries;
        for (uint32_t st : L.starts) entries[st];
        L.analyseAll(entries);
        std::vector<std::string> bodies;
        for (uint32_t st : L.starts) bodies.push_back(L.emit(L.funcs[st]));

        // absolute calls and jumps into the executable (its lift's --calls)
        std::set<uint32_t> outCalls;
        for (uint32_t st : L.starts)
            for (uint32_t a : L.funcs[st].seen)
            {
                const Ins i = L.img.ins(a);
                if (i.op == "j" || i.op == "jal")
                {
                    auto [t, internal] = L.jtarget(i);
                    if (!internal) outCalls.insert(t);
                }
            }
        std::filesystem::create_directories(outdir);
        std::string calls;
        for (uint32_t t : outCalls) calls += std::format("{:08x}\n", t);
        writeIfChanged(outdir / (name + ".calls"), calls);
        // unrelocated words pointing into RAM: maybe callbacks into the executable (its lift's --pointers)
        std::set<uint32_t> outPtrs;
        for (size_t o = 0; o + 3 < L.img.data.size(); o += 4)
        {
            if (L.reloc.count(static_cast<uint32_t>(o))) continue;
            const uint32_t w = L.img.word(static_cast<uint32_t>(o));
            if (w >= 0x80010000u && w < 0x80200000u) outPtrs.insert(w);
        }
        std::string ptrs;
        for (uint32_t t : outPtrs) ptrs += std::format("{:08x}\n", t);
        writeIfChanged(outdir / (name + ".pointers"), ptrs);

        std::vector<std::pair<uint32_t, std::string>> rows;
        for (uint32_t st : L.starts) rows.push_back({st, L.fname(st)});
        for (uint32_t st : L.starts)
            for (uint32_t e : L.funcs[st].entries) rows.push_back({e, L.ename(e)});
        std::vector<std::pair<uint32_t, uint32_t>> ident;
        for (uint32_t o = 0; o < std::min<size_t>(L.img.data.size(), 0x2000) && ident.size() < 48; o += 4)
            if (!L.reloc.count(o)) ident.push_back({o, L.img.word(o)});
        const std::string &p = L.pfx;
        std::vector<std::string> src = {std::format("// generated by bozo-recomp (r3000a) from {}: do not commit", name), "#include \"bozo/ps1/recomp.h\"",
                                        "#pragma GCC diagnostic ignored \"-Wunused-label\"", std::format("uint32_t g_modbase_{};", p),
                                        std::format("#define MB g_modbase_{}", p)};
        for (const auto &[a, n] : rows) src.push_back(std::format("void {}(Ctx *c);", n));
        src.insert(src.end(), bodies.begin(), bodies.end());
        std::set<uint32_t> rk;
        for (uint32_t st : L.starts)
        {
            const auto &r = L.funcs[st].resume;
            if (r.empty()) continue;
            rk.insert(st);
            std::vector<std::string> keys;
            for (uint32_t x : r) keys.push_back(std::format("0x{:x}u", x));
            src.push_back(std::format("static const uint32_t {}rk_{:x}[] = {{{}u, {}}};", p, st, r.size(), join(keys, ", ")));
        }
        src.push_back(std::format("static const FuncEntry {}table[] = {{", p));
        auto sorted = rows;
        std::sort(sorted.begin(), sorted.end());
        for (const auto &[a, n] : sorted)
            src.push_back(std::format("    {{0x{:x}u, {}, {}}},", a, n, rk.count(a) ? std::format("{}rk_{:x}", p, a) : "nullptr"));
        src.push_back("};");
        std::vector<std::string> idents;
        for (const auto &[o, w] : ident) idents.push_back(std::format("{{0x{:x}u, 0x{:08x}u}}", o, w));
        src.push_back(std::format("static const uint32_t {}ident[][2] = {{{}}};", p, join(idents, ", ")));
        std::string routed;
        if (!L.externals.empty())
        {
            std::vector<std::string> r;
            for (uint32_t o : L.externals) r.push_back(std::format("0x{:x}u", o));
            src.push_back(std::format("static const uint32_t {}routed[] = {{{}}};", p, join(r, ", ")));
            routed = std::format(", {}routed, {}u", p, L.externals.size());
        }
        src.push_back(std::format("static const ModuleDesc {}desc = {{\"{}\", {}u, {}table, {}u, {}ident, {}u, &g_modbase_{}{}}};", p, name,
                                  L.img.data.size(), p, rows.size(), p, ident.size(), p, routed));
        src.push_back(std::format("static const bool {}registered = (rt_register_module(&{}desc), true);", p, p));
        writeIfChanged(outdir / ("mod_" + name + ".cpp"), join(src, "\n") + "\n");

        size_t ins = 0;
        for (uint32_t st : L.starts) ins += L.funcs[st].seen.size();
        std::vector<std::string> kindOrder;
        std::map<std::string, size_t> kinds;
        for (uint32_t o : relocOrder)
        {
            const std::string &k = L.reloc[o].kind;
            if (!kinds[k]++) kindOrder.push_back(k);
        }
        std::vector<std::string> kd;
        for (const std::string &k : kindOrder) kd.push_back(std::format("'{}': {}", k, kinds[k]));
        std::printf("%s: %zu bytes, relocations {%s}, functions %zu, entries %zu, instructions %zu, jump tables %zu, "
                    "load_delay_hazards %zu, warnings %zu\n",
                    name.c_str(), L.img.data.size(), join(kd, ", ").c_str(), L.starts.size(), rows.size() - L.starts.size(), ins,
                    L.tables.size(), L.hazards.size(), L.warn.size());
        for (size_t k = 0; k < L.warn.size() && k < 5; ++k) std::printf("    %s\n", L.warn[k].c_str());
        return 0;
    }
}
