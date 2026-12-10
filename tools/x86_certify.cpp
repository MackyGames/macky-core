// x86 instruction certifier: generated forms × states, against a real x86 CPU (Rosetta).
//
// Mechanism taken from daisy (tests/arm64/certify.py, only studied; our own code): each instruction form
// runs with N random states (registers, flags, 16 bytes of memory) and is compared register by register,
// defined flag by defined flag and byte by byte. Unlike tools/x86_difftest.cpp (hand-written list, interpreter
// only), here the forms are generated per family (width 8/16/32, register or memory, immediates) and TWO
// engines are certified: the interpreter and the lifter's ARM64 code (LiftModule compiled with clang).
//
// Each form is an x86 function valid in 32 and 64 bits (no 0x40-0x4F, no register push/pop, memory only
// through [edi+disp32] and [edi+ebx+disp32]); Rosetta runs it as x86_64 and gives the expected result.
//
//   build/x86_certify_native out.bin N     (x86_64, launched by x86_certify with arch -x86_64)
//   build/x86_certify [--states 16] [--forms REGEX] [--interp-only] [--known F] [--work DIR]
//
// Exit 0: no new failures and the self-test (a forced failure) was detected. 1: new failures. 77: no Rosetta.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <vector>

#ifdef CERTIFY_NATIVE
#include <sys/mman.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>
#include "macky/pe_loader.hpp"
#include "macky/x86_hybrid.hpp"
#include "macky/x86_lifter.hpp"
#endif

namespace {

// ---- flags -------------------------------------------------------------------------------------
constexpr uint32_t CF = 0x1, PF = 0x4, AF = 0x10, ZF = 0x40, SF = 0x80, OF = 0x800;
constexpr uint32_t ALL = CF | PF | AF | ZF | SF | OF;

// ---- layout of the data area (offsets from edi) --------------------------------------------------
constexpr uint32_t kCur = 0x00, kEnd = 0x04, kMem = 0x10, kOutFix = 0x20, kSlots = 0x100, kSlot = 96;
constexpr uint32_t kIn = 0, kOut = 48;           // inside a slot: 6 regs, flags, 4 mem dwords (44 bytes)
constexpr int kRegCodes[6] = {0, 1, 2, 3, 5, 6}; // eax ecx edx ebx ebp esi (esp and edi are never operands)
int RegIdx(int code) { return code < 4 ? code : code - 1; }

struct St {
    uint32_t r[6];
    uint32_t fl;
    uint32_t m[4];
};

enum class K { Arith, Logic, Keep, Mul, Div, IDiv, Shift, Bt, Bsf, Shd, Sahf };

struct Form {
    std::string name;
    std::vector<uint8_t> bytes;
    K k = K::Keep;
    int w = 32;          // operand width
    int rm = -1;         // r/m operand: register code, 8 = memory [edi+kMem]
    int reg = -1;        // reg operand (dest for bsf/cmov/movzx, src for shld/xadd...)
    int shop = 0;        // shift /digit
    int cnt = -1;        // fixed shift count (1 or imm), -1 = cl
    bool bt_mem_reg = false, cmpxchg = false;
};

uint64_t rng = 0x9E3779B97F4A7C15ull;
uint32_t Rand() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return static_cast<uint32_t>(rng); }
uint32_t Interesting() {
    static const uint32_t v[] = {0, 1, 2, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0xFFFF, 0x10000, 0x7FFFFFFF,
                                 0x80000000u, 0x80000001u, 0xFFFFFFFFu, 0xFFFFFFFEu, 31, 32, 33, 0x00FF00FFu};
    return (Rand() & 3) ? Rand() : v[Rand() % (sizeof(v) / sizeof(v[0]))];
}

const char* kN8[8] = {"al", "cl", "dl", "bl", "ah", "ch", "dh", "bh"};
const char* kN16[8] = {"ax", "cx", "dx", "bx", "sp", "bp", "si", "di"};
const char* kN32[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
std::string RegName(int code, int w) { return w == 8 ? kN8[code] : w == 16 ? kN16[code] : kN32[code]; }
std::string RmName(int rm, int w) {
    if (rm != 8) return RegName(rm, w);
    return std::string(w == 8 ? "byte" : w == 16 ? "word" : "dword") + " [m]";
}

void Put32(std::vector<uint8_t>& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
void PutImm(std::vector<uint8_t>& b, uint32_t v, int bytes) { for (int i = 0; i < bytes; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }

// prefix 66 for 16-bit, opcode bytes, ModRM with reg field and r/m (register or [edi+kMem]).
std::vector<uint8_t> Enc(int w, std::vector<uint8_t> op, int regf, int rm) {
    std::vector<uint8_t> b;
    if (w == 16) b.push_back(0x66);
    b.insert(b.end(), op.begin(), op.end());
    if (rm == 8) { b.push_back(static_cast<uint8_t>(0x80 | (regf << 3) | 7)); Put32(b, kMem); }
    else b.push_back(static_cast<uint8_t>(0xC0 | (regf << 3) | rm));
    return b;
}

uint32_t ImmFor(size_t i, int bytes) {
    static const uint32_t v[] = {0x01, 0x7F, 0x80, 0xFF, 0x1234, 0x8001, 0x7FFFFFFF, 0x80000000u, 0x5A5A5A5A, 0xFFFFFFF0u};
    const uint32_t x = v[i % (sizeof(v) / sizeof(v[0]))];
    return bytes == 4 ? x : bytes == 2 ? (x & 0xFFFF) : (x & 0xFF);
}

std::vector<Form> Forms() {
    std::vector<Form> f;
    auto add = [&](std::string n, std::vector<uint8_t> b, K k, int w, int rm, int reg) {
        Form x; x.name = std::move(n); x.bytes = std::move(b); x.k = k; x.w = w; x.rm = rm; x.reg = reg;
        f.push_back(x); return &f.back();
    };
    const int widths[3] = {8, 16, 32};
    const std::vector<std::pair<int, int>> P32 = {{0, 1}, {1, 2}, {2, 3}, {3, 5}, {5, 6}, {6, 0}, {1, 1}};
    const std::vector<std::pair<int, int>> P8 = {{0, 4}, {4, 1}, {2, 7}, {7, 3}, {5, 6}, {6, 5}, {3, 3}};
    auto pairs = [&](int w) { auto p = w == 8 ? P8 : P32; p.push_back({2, 8}); return p; }; // last: memory
    auto ops1 = [&](int w) { return w == 8 ? std::vector<int>{1, 3, 7, 8} : std::vector<int>{1, 3, 6, 8}; };
    size_t imm_i = 0;

    // 1. ALU binary ops: add or adc sbb and sub xor cmp, both directions, accumulator + imm.
    const char* alu[8] = {"add", "or", "adc", "sbb", "and", "sub", "xor", "cmp"};
    for (int o = 0; o < 8; ++o) {
        const K k = (o == 1 || o == 4 || o == 6) ? K::Logic : K::Arith;
        for (int w : widths) {
            const uint8_t base = static_cast<uint8_t>(o * 8 + (w == 8 ? 0 : 1));
            for (auto [r, m] : pairs(w)) {
                add(std::string(alu[o]) + " " + RmName(m, w) + "," + RegName(r, w), Enc(w, {base}, r, m), k, w, m, r);
                add(std::string(alu[o]) + " " + RegName(r, w) + "," + RmName(m, w), Enc(w, {static_cast<uint8_t>(base + 2)}, r, m), k, w, r, m);
            }
            std::vector<uint8_t> b;
            if (w == 16) b.push_back(0x66);
            b.push_back(static_cast<uint8_t>(o * 8 + (w == 8 ? 4 : 5)));
            const int ib = w / 8;
            const uint32_t imm = ImmFor(imm_i++, ib);
            PutImm(b, imm, ib);
            char nm[64]; std::snprintf(nm, sizeof nm, "%s %s,0x%x", alu[o], RegName(0, w).c_str(), imm);
            add(nm, b, k, w, 0, -1);
            // 80 / 81 / 83 group
            for (int rm : ops1(w)) {
                for (int form83 = 0; form83 < (w == 8 ? 1 : 2); ++form83) {
                    const int ibytes = (w == 8 || form83) ? 1 : w / 8;
                    const uint8_t opc = w == 8 ? 0x80 : form83 ? 0x83 : 0x81;
                    auto e = Enc(w, {opc}, o, rm);
                    const uint32_t iv = ImmFor(imm_i++, ibytes);
                    PutImm(e, iv, ibytes);
                    std::snprintf(nm, sizeof nm, "%s %s,0x%x (%02x)", alu[o], RmName(rm, w).c_str(), iv, opc);
                    add(nm, e, k, w, rm, -1);
                }
            }
        }
    }
    // 2. F6/F7 group and inc/dec (FE/FF).
    for (int w : widths) {
        const uint8_t g = w == 8 ? 0xF6 : 0xF7;
        for (int rm : ops1(w)) {
            auto e = Enc(w, {g}, 0, rm);
            const uint32_t iv = ImmFor(imm_i++, w / 8);
            PutImm(e, iv, w / 8);
            add("test " + RmName(rm, w) + ",imm", e, K::Logic, w, rm, -1);
            add("not " + RmName(rm, w), Enc(w, {g}, 2, rm), K::Keep, w, rm, -1);
            add("neg " + RmName(rm, w), Enc(w, {g}, 3, rm), K::Arith, w, rm, -1);
            add("mul " + RmName(rm, w), Enc(w, {g}, 4, rm), K::Mul, w, rm, -1);
            add("imul " + RmName(rm, w), Enc(w, {g}, 5, rm), K::Mul, w, rm, -1);
            add("div " + RmName(rm, w), Enc(w, {g}, 6, rm), K::Div, w, rm, -1);
            add("idiv " + RmName(rm, w), Enc(w, {g}, 7, rm), K::IDiv, w, rm, -1);
            add("inc " + RmName(rm, w), Enc(w, {static_cast<uint8_t>(w == 8 ? 0xFE : 0xFF)}, 0, rm), K::Arith, w, rm, -1);
            add("dec " + RmName(rm, w), Enc(w, {static_cast<uint8_t>(w == 8 ? 0xFE : 0xFF)}, 1, rm), K::Arith, w, rm, -1);
        }
    }
    // 3. Shifts and rotates: by 1, by imm8, by cl (never on ecx itself).
    const char* sh[8] = {"rol", "ror", "rcl", "rcr", "shl", "shr", "sal", "sar"};
    for (int s = 0; s < 8; ++s) {
        if (s == 6) continue; // /6 is an undocumented alias
        for (int w : widths) {
            const std::vector<int> rms = w == 8 ? std::vector<int>{0, 7, 8} : std::vector<int>{0, 3, 8};
            for (int rm : rms) {
                Form* x = add(std::string(sh[s]) + " " + RmName(rm, w) + ",1", Enc(w, {static_cast<uint8_t>(w == 8 ? 0xD0 : 0xD1)}, s, rm), K::Shift, w, rm, -1);
                x->shop = s; x->cnt = 1;
                x = add(std::string(sh[s]) + " " + RmName(rm, w) + ",cl", Enc(w, {static_cast<uint8_t>(w == 8 ? 0xD2 : 0xD3)}, s, rm), K::Shift, w, rm, -1);
                x->shop = s; x->cnt = -1;
                for (int c : {5, 20}) {
                    auto e = Enc(w, {static_cast<uint8_t>(w == 8 ? 0xC0 : 0xC1)}, s, rm);
                    e.push_back(static_cast<uint8_t>(c));
                    x = add(std::string(sh[s]) + " " + RmName(rm, w) + "," + std::to_string(c), e, K::Shift, w, rm, -1);
                    x->shop = s; x->cnt = c;
                }
            }
        }
    }
    // 4. Two-byte opcodes.
    for (int w : {16, 32}) {
        for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 1}, {3, 6}, {2, 2}, {5, 8}})
            add("imul " + RegName(r, w) + "," + RmName(m, w), Enc(w, {0x0F, 0xAF}, r, m), K::Mul, w, r, m);
        for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 1}, {6, 8}}) {
            auto e = Enc(w, {0x69}, r, m); PutImm(e, ImmFor(imm_i++, w / 8), w / 8);
            add("imul " + RegName(r, w) + "," + RmName(m, w) + ",imm", e, K::Mul, w, r, m);
            e = Enc(w, {0x6B}, r, m); e.push_back(static_cast<uint8_t>(ImmFor(imm_i++, 1)));
            add("imul " + RegName(r, w) + "," + RmName(m, w) + ",imm8", e, K::Mul, w, r, m);
        }
        const char* bt[4] = {"bt", "bts", "btr", "btc"};
        const uint8_t btr[4] = {0xA3, 0xAB, 0xB3, 0xBB};
        for (int i = 0; i < 4; ++i) {
            for (auto [r, m] : std::vector<std::pair<int, int>>{{1, 0}, {2, 6}, {3, 8}}) {
                Form* x = add(std::string(bt[i]) + " " + RmName(m, w) + "," + RegName(r, w), Enc(w, {0x0F, btr[i]}, r, m), i ? K::Bt : K::Bt, w, m, r);
                x->bt_mem_reg = (m == 8);
            }
            for (int m : {0, 8}) for (int c : {7, 35}) {
                auto e = Enc(w, {0x0F, 0xBA}, 4 + i, m); e.push_back(static_cast<uint8_t>(c));
                add(std::string(bt[i]) + " " + RmName(m, w) + "," + std::to_string(c), e, K::Bt, w, m, -1);
            }
        }
        for (int i = 0; i < 2; ++i)
            for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 1}, {3, 6}, {5, 8}})
                add(std::string(i ? "bsr " : "bsf ") + RegName(r, w) + "," + RmName(m, w), Enc(w, {0x0F, static_cast<uint8_t>(0xBC + i)}, r, m), K::Bsf, w, r, m);
        for (int i = 0; i < 2; ++i) for (int m : {0, 8}) {
            const char* nm = i ? "shrd " : "shld ";
            for (int c : {4, 20}) {
                auto e = Enc(w, {0x0F, static_cast<uint8_t>(i ? 0xAC : 0xA4)}, 2, m); e.push_back(static_cast<uint8_t>(c));
                Form* x = add(nm + RmName(m, w) + "," + RegName(2, w) + "," + std::to_string(c), e, K::Shd, w, m, 2);
                x->cnt = c;
            }
            Form* x = add(nm + RmName(m, w) + "," + RegName(2, w) + ",cl", Enc(w, {0x0F, static_cast<uint8_t>(i ? 0xAD : 0xA5)}, 2, m), K::Shd, w, m, 2);
            x->cnt = -1;
        }
        for (int cc = 0; cc < 16; ++cc) {
            char nm[48];
            std::snprintf(nm, sizeof nm, "cmov%x %s,%s", cc, RegName(0, w).c_str(), RegName(2, w).c_str());
            add(nm, Enc(w, {0x0F, static_cast<uint8_t>(0x40 + cc)}, 0, 2), K::Keep, w, 0, 2);
            if (w == 32) {
                std::snprintf(nm, sizeof nm, "cmov%x ebx,[m]", cc);
                add(nm, Enc(w, {0x0F, static_cast<uint8_t>(0x40 + cc)}, 3, 8), K::Keep, w, 3, 8);
            }
        }
    }
    for (int cc = 0; cc < 16; ++cc) {
        char nm[32];
        std::snprintf(nm, sizeof nm, "set%x cl", cc);
        add(nm, Enc(8, {0x0F, static_cast<uint8_t>(0x90 + cc)}, 0, 1), K::Keep, 8, 1, -1);
        std::snprintf(nm, sizeof nm, "set%x [m]", cc);
        add(nm, Enc(8, {0x0F, static_cast<uint8_t>(0x90 + cc)}, 0, 8), K::Keep, 8, 8, -1);
    }
    for (int w : {16, 32}) {
        for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 4}, {3, 1}, {5, 8}}) {
            add("movzx " + RegName(r, w) + "," + RmName(m, 8), Enc(w, {0x0F, 0xB6}, r, m), K::Keep, w, r, m);
            add("movsx " + RegName(r, w) + "," + RmName(m, 8), Enc(w, {0x0F, 0xBE}, r, m), K::Keep, w, r, m);
        }
    }
    for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 3}, {6, 8}}) {
        add("movzx " + RegName(r, 32) + "," + RmName(m, 16), Enc(32, {0x0F, 0xB7}, r, m), K::Keep, 32, r, m);
        add("movsx " + RegName(r, 32) + "," + RmName(m, 16), Enc(32, {0x0F, 0xBF}, r, m), K::Keep, 32, r, m);
    }
    for (int r : kRegCodes) add(std::string("bswap ") + kN32[r], {0x0F, static_cast<uint8_t>(0xC8 + r)}, K::Keep, 32, r, -1);
    for (int w : widths) {
        const auto ps = w == 8 ? std::vector<std::pair<int, int>>{{1, 0}, {7, 4}, {2, 8}} : std::vector<std::pair<int, int>>{{1, 0}, {6, 3}, {2, 8}};
        for (auto [r, m] : ps) {
            add("xadd " + RmName(m, w) + "," + RegName(r, w), Enc(w, {0x0F, static_cast<uint8_t>(w == 8 ? 0xC0 : 0xC1)}, r, m), K::Arith, w, m, r);
            Form* x = add("cmpxchg " + RmName(m, w) + "," + RegName(r, w), Enc(w, {0x0F, static_cast<uint8_t>(w == 8 ? 0xB0 : 0xB1)}, r, m), K::Arith, w, m, r);
            x->cmpxchg = true;
            add("xchg " + RmName(m, w) + "," + RegName(r, w), Enc(w, {static_cast<uint8_t>(w == 8 ? 0x86 : 0x87)}, r, m), K::Keep, w, m, r);
            add("test " + RmName(m, w) + "," + RegName(r, w), Enc(w, {static_cast<uint8_t>(w == 8 ? 0x84 : 0x85)}, r, m), K::Logic, w, m, r);
            add("mov " + RmName(m, w) + "," + RegName(r, w), Enc(w, {static_cast<uint8_t>(w == 8 ? 0x88 : 0x89)}, r, m), K::Keep, w, m, r);
            add("mov " + RegName(r, w) + "," + RmName(m, w), Enc(w, {static_cast<uint8_t>(w == 8 ? 0x8A : 0x8B)}, r, m), K::Keep, w, r, m);
        }
        auto e = Enc(w, {static_cast<uint8_t>(w == 8 ? 0xC6 : 0xC7)}, 0, 8); PutImm(e, ImmFor(imm_i++, w / 8), w / 8);
        add("mov " + RmName(8, w) + ",imm", e, K::Keep, w, 8, -1);
    }
    for (int r : {1, 2, 3, 5, 6}) add(std::string("xchg eax,") + kN32[r], {static_cast<uint8_t>(0x90 + r)}, K::Keep, 32, 0, r);
    // lea with SIB (no memory access): [base + index*scale + disp8]
    struct L { int dst, base, index, scale; int8_t d; int w; };
    for (L l : {L{0, 1, 2, 2, 0x7F, 32}, L{6, 3, 5, 1, -8, 32}, L{5, 6, 6, 3, 1, 32}, L{2, 0, 0, 0, -128, 32}, L{0, 1, 2, 2, 0x7F, 16}}) {
        std::vector<uint8_t> b;
        if (l.w == 16) b.push_back(0x66);
        b.push_back(0x8D); b.push_back(static_cast<uint8_t>(0x44 | (l.dst << 3)));
        b.push_back(static_cast<uint8_t>((l.scale << 6) | (l.index << 3) | l.base)); b.push_back(static_cast<uint8_t>(l.d));
        char nm[64]; std::snprintf(nm, sizeof nm, "lea %s,[%s+%s*%d%+d]", RegName(l.dst, l.w).c_str(), kN32[l.base], kN32[l.index], 1 << l.scale, l.d);
        add(nm, b, K::Keep, l.w, l.dst, -1);
    }
    add("cwde", {0x98}, K::Keep, 32, 0, -1);
    add("cbw", {0x66, 0x98}, K::Keep, 16, 0, -1);
    add("cdq", {0x99}, K::Keep, 32, 0, -1);
    add("cwd", {0x66, 0x99}, K::Keep, 16, 0, -1);
    add("sahf", {0x9E}, K::Sahf, 8, 0, -1);
    add("lahf", {0x9F}, K::Keep, 8, 0, -1);
    add("cmc", {0xF5}, K::Keep, 32, -1, -1);
    add("clc", {0xF8}, K::Keep, 32, -1, -1);
    add("stc", {0xF9}, K::Keep, 32, -1, -1);
    return f;
}

// ---- operand access on a state -----------------------------------------------------------------
uint32_t Mask(int w) { return w == 32 ? 0xFFFFFFFFu : (1u << w) - 1u; }
uint32_t GetOp(const St& s, int code, int w) {
    if (code == 8) { uint32_t v; std::memcpy(&v, s.m, 4); return v & Mask(w); }
    if (w == 8 && code >= 4) return (s.r[RegIdx(code - 4)] >> 8) & 0xFF;
    return s.r[RegIdx(code)] & Mask(w);
}
void SetOp(St& s, int code, int w, uint32_t v) {
    v &= Mask(w);
    if (code == 8) { uint32_t x; std::memcpy(&x, s.m, 4); x = (x & ~Mask(w)) | v; std::memcpy(s.m, &x, 4); return; }
    if (w == 8 && code >= 4) { uint32_t& r = s.r[RegIdx(code - 4)]; r = (r & ~0xFF00u) | (v << 8); return; }
    uint32_t& r = s.r[RegIdx(code)];
    r = (r & ~Mask(w)) | v;
}
int32_t Sext(uint32_t v, int w) { return w == 32 ? static_cast<int32_t>(v) : static_cast<int32_t>(v << (32 - w)) >> (32 - w); }

St MakeState(const Form& f) {
    St s;
    for (auto& r : s.r) r = Interesting();
    for (auto& m : s.m) m = Interesting();
    s.fl = Rand() & ALL;
    if (f.k == K::Div || f.k == K::IDiv) {
        const int w = f.w;
        uint32_t d = GetOp(s, f.rm, w);
        if (f.k == K::Div) {
            if (!d) { d = 1 + (Rand() % 77); SetOp(s, f.rm, w, d); }
            if (w == 8) SetOp(s, 4, 8, GetOp(s, 4, 8) % d); else SetOp(s, 2, w, GetOp(s, 2, w) % d);
        } else {
            if (!d || Sext(d, w) == -1) { d = 3 + (Rand() % 50); SetOp(s, f.rm, w, d); }
            const uint32_t lo = GetOp(s, 0, w);
            const uint32_t hi = Sext(lo, w) < 0 ? Mask(w) : 0;
            if (w == 8) SetOp(s, 4, 8, hi); else SetOp(s, 2, w, hi);
        }
    }
    if ((f.k == K::Shift || f.k == K::Shd) && f.cnt < 0) s.r[1] = (s.r[1] & ~0xFFu) | (Rand() % 40);
    if (f.bt_mem_reg) SetOp(s, f.reg, f.w, Rand() % 128);
    if (f.cmpxchg && (Rand() & 1)) SetOp(s, 0, f.w, GetOp(s, f.rm, f.w));
    return s;
}

// Flags the instruction defines (or leaves untouched) for this input; the rest is undefined.
uint32_t FlagMask(const Form& f, const St& in) {
    switch (f.k) {
        case K::Arith:
            // cmpxchg: Rosetta sets CF/SF/AF/PF/OF from dest − eax; Intel (and Bochs, QEMU, KVM, and we) from eax − dest.
            // When they differ only ZF is checked (see the CMPXCHG row of docs/sintomas.md).
            if (f.cmpxchg && GetOp(in, 0, f.w) != GetOp(in, f.rm, f.w)) return ZF;
            return ALL;
        case K::Keep: case K::Sahf: return ALL;
        case K::Logic: return ALL & ~AF;
        case K::Mul: return CF | OF;
        case K::Div: case K::IDiv: return 0;
        case K::Bt: return CF | ZF;
        case K::Bsf: return ZF;
        case K::Shift: case K::Shd: {
            const uint32_t c = (f.cnt >= 0 ? static_cast<uint32_t>(f.cnt) : (in.r[1] & 0xFF)) & 31u;
            if (c == 0) return ALL;
            if (f.k == K::Shd) return c > static_cast<uint32_t>(f.w) ? 0 : (CF | SF | ZF | PF | (c == 1 ? OF : 0));
            if (f.shop <= 1) return CF | SF | ZF | PF | AF | (c == 1 ? OF : 0); // rol/ror: SF ZF PF AF untouched
            if (f.shop <= 3) {
                const uint32_t eff = f.w < 32 ? c % (f.w + 1) : c;
                if (eff == 0) return ALL & ~OF;
                return CF | SF | ZF | PF | AF | (c == 1 ? OF : 0);
            }
            if (c >= static_cast<uint32_t>(f.w)) return SF | ZF | PF;
            return CF | SF | ZF | PF | (c == 1 ? OF : 0);
        }
    }
    return ALL;
}

// ---- code generation --------------------------------------------------------------------------
void Ld(std::vector<uint8_t>& b, int code, uint32_t disp) { b.push_back(0x8B); b.push_back(static_cast<uint8_t>(0x84 | (code << 3))); b.push_back(0x1F); Put32(b, disp); }
void LdFix(std::vector<uint8_t>& b, int code, uint32_t disp) { b.push_back(0x8B); b.push_back(static_cast<uint8_t>(0x87 | (code << 3))); Put32(b, disp); }
void StFix(std::vector<uint8_t>& b, int code, uint32_t disp) { b.push_back(0x89); b.push_back(static_cast<uint8_t>(0x87 | (code << 3))); Put32(b, disp); }

// One function per form: loops over its slots [start, end).
std::vector<uint8_t> FormFunction(const Form& f, uint32_t start, uint32_t end) {
    std::vector<uint8_t> b;
    b.push_back(0xC7); b.push_back(0x87); Put32(b, kCur); Put32(b, start);
    b.push_back(0xC7); b.push_back(0x87); Put32(b, kEnd); Put32(b, end);
    const size_t loop = b.size();
    LdFix(b, 3, kCur);                                            // ebx = slot offset
    for (int k = 0; k < 4; ++k) { Ld(b, 0, kIn + 28 + 4 * k); StFix(b, 0, kMem + 4 * k); }
    Ld(b, 0, kIn + 24); b.push_back(0x50); b.push_back(0x9D);    // flags (moves below keep them)
    for (int i : {0, 1, 2, 4, 5}) Ld(b, kRegCodes[i], kIn + 4 * i);
    Ld(b, 3, kIn + 12);                                           // ebx last
    b.insert(b.end(), f.bytes.begin(), f.bytes.end());
    for (int i = 0; i < 6; ++i) StFix(b, kRegCodes[i], kOutFix + 4 * i);
    b.push_back(0x9C); b.push_back(0x58); StFix(b, 0, kOutFix + 24);
    for (int k = 0; k < 4; ++k) { LdFix(b, 0, kMem + 4 * k); StFix(b, 0, kOutFix + 28 + 4 * k); }
    LdFix(b, 3, kCur);
    for (int j = 0; j < 11; ++j) {
        LdFix(b, 0, kOutFix + 4 * j);
        b.push_back(0x89); b.push_back(0x84); b.push_back(0x1F); Put32(b, kOut + 4 * j);
    }
    b.push_back(0x81); b.push_back(0x87); Put32(b, kCur); Put32(b, kSlot);
    LdFix(b, 0, kCur);
    b.push_back(0x3B); b.push_back(0x87); Put32(b, kEnd);
    b.push_back(0x0F); b.push_back(0x82);
    Put32(b, static_cast<uint32_t>(static_cast<int32_t>(loop) - static_cast<int32_t>(b.size() + 4)));
    b.push_back(0xC3);
    return b;
}

struct Program {
    std::vector<Form> forms;
    std::vector<St> states;              // forms.size() * n
    std::vector<uint8_t> code;           // [mov edi, D (5 bytes, 32-bit only)][calls...][ret][functions]
    std::vector<uint32_t> call_off, fn_off, fn_end;
    std::vector<uint8_t> data;           // inputs filled in
    int n = 16;
};

Program Build(int n) {
    Program p;
    p.n = n;
    p.forms = Forms();
    for (const Form& f : p.forms) for (int i = 0; i < n; ++i) p.states.push_back(MakeState(f));
    const size_t nf = p.forms.size();
    p.code = {0xBF, 0x00, 0x00, 0x60, 0x00};
    const uint32_t driver_end = 5 + 5 * static_cast<uint32_t>(nf) + 1;
    std::vector<std::vector<uint8_t>> fns;
    uint32_t at = driver_end;
    for (size_t i = 0; i < nf; ++i) {
        const uint32_t start = kSlots + static_cast<uint32_t>(i * n) * kSlot;
        fns.push_back(FormFunction(p.forms[i], start, start + static_cast<uint32_t>(n) * kSlot));
        p.fn_off.push_back(at);
        at += static_cast<uint32_t>(fns.back().size());
        p.fn_end.push_back(at);
    }
    for (size_t i = 0; i < nf; ++i) {
        p.call_off.push_back(static_cast<uint32_t>(p.code.size()));
        p.code.push_back(0xE8);
        Put32(p.code, p.fn_off[i] - static_cast<uint32_t>(p.code.size() + 4));
    }
    p.code.push_back(0xC3);
    for (auto& fn : fns) p.code.insert(p.code.end(), fn.begin(), fn.end());
    p.data.assign(kSlots + p.states.size() * kSlot, 0);
    for (size_t i = 0; i < p.states.size(); ++i) std::memcpy(p.data.data() + kSlots + i * kSlot + kIn, &p.states[i], sizeof(St));
    return p;
}

} // namespace

#ifdef CERTIFY_NATIVE
int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: %s output.bin states\n", argv[0]); return 2; }
    Program p = Build(std::atoi(argv[2]));
    // wrapper: push rbx; push rbp; call body (code+5); pop rbp; pop rbx; ret   (rbx/rbp are callee-saved)
    std::vector<uint8_t> blob = p.code;
    const uint32_t wrap = static_cast<uint32_t>(blob.size());
    blob.insert(blob.end(), {0x53, 0x55, 0xE8});
    Put32(blob, 5u - static_cast<uint32_t>(blob.size() + 4));
    blob.insert(blob.end(), {0x5D, 0x5B, 0xC3});
    void* mem = mmap(nullptr, blob.size(), PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED) { std::perror("mmap"); return 1; }
    std::memcpy(mem, blob.data(), blob.size());
    reinterpret_cast<void (*)(uint8_t*)>(static_cast<uint8_t*>(mem) + wrap)(p.data.data());
    FILE* f = std::fopen(argv[1], "wb");
    if (!f) return 1;
    std::fwrite(p.data.data(), 1, p.data.size(), f);
    std::fclose(f);
    std::printf("%zu forms, %zu cases\n", p.forms.size(), p.states.size());
    return 0;
}
#else
namespace {
namespace fs = std::filesystem;
constexpr uint32_t kText = 0x401000, kData = 0x600000;

void W16(std::vector<uint8_t>& b, size_t o, uint16_t v) { std::memcpy(b.data() + o, &v, 2); }
void W32(std::vector<uint8_t>& b, size_t o, uint32_t v) { std::memcpy(b.data() + o, &v, 4); }

std::vector<uint8_t> BuildPe(const std::vector<uint8_t>& code, uint32_t data_size) {
    const uint32_t text_raw = (static_cast<uint32_t>(code.size()) + 0x1FF) & ~0x1FFu;
    std::vector<uint8_t> pe(0x400 + text_raw, 0);
    W16(pe, 0, 0x5A4D); W32(pe, 0x3C, 0x80); W32(pe, 0x80, 0x4550); W16(pe, 0x84, 0x14C); W16(pe, 0x86, 2); W16(pe, 0x94, 0xE0);
    W16(pe, 0x98, 0x10B);
    W32(pe, 0x98 + 16, 0x1000); W32(pe, 0x98 + 28, 0x400000);
    const uint32_t data_rva = kData - 0x400000;
    W32(pe, 0x98 + 56, data_rva + ((data_size + 0xFFF) & ~0xFFFu)); W32(pe, 0x98 + 92, 16);
    auto sec = [&](int i, const char* n, uint32_t vsize, uint32_t va, uint32_t rsize, uint32_t roff, uint32_t ch) {
        const size_t o = 0x178 + i * 40;
        std::memcpy(pe.data() + o, n, std::strlen(n));
        W32(pe, o + 8, vsize); W32(pe, o + 12, va); W32(pe, o + 16, rsize); W32(pe, o + 20, roff); W32(pe, o + 36, ch);
    };
    sec(0, ".text", text_raw, 0x1000, text_raw, 0x400, 0x60000020u);
    sec(1, ".data", data_size, data_rva, 0, 0, 0xC0000080u);
    std::memcpy(pe.data() + 0x400, code.data(), code.size());
    return pe;
}

struct Engine {
    std::string name;
    std::vector<uint8_t> out;            // data area after the run
    std::map<size_t, std::string> skipped; // form -> why it did not run (unsupported / no native code)
};

// Runs the program; a form that stops the run is NOPed out of the driver and the run repeats.
bool RunEngine(const Program& p, const std::set<size_t>& selected, Engine& e, std::vector<uint8_t> code,
               const std::string& dylib) {
    for (size_t i = 0; i < p.forms.size(); ++i)
        if (!selected.count(i)) std::memset(code.data() + p.call_off[i], 0x90, 5);
    for (size_t attempt = 0; attempt <= p.forms.size(); ++attempt) {
        macky::PeImage pe;
        macky::X86HybridExecutor exec;
        if (!pe.LoadFromBytes(BuildPe(code, static_cast<uint32_t>(p.data.size()))) || !exec.LoadPe(pe, 0x08000000u)) {
            std::fprintf(stderr, "the PE did not load\n");
            return false;
        }
        if (!dylib.empty()) {
            static void* h = nullptr;
            if (!h && !(h = dlopen(dylib.c_str(), RTLD_NOW | RTLD_LOCAL))) { std::fprintf(stderr, "dlopen: %s\n", dlerror()); return false; }
            auto call = reinterpret_cast<macky::X86HybridExecutor::LiftedCallFn>(dlsym(h, "macky_module_call"));
            auto count = reinterpret_cast<size_t (*)()>(dlsym(h, "macky_module_entry_count"));
            auto ents = reinterpret_cast<const uint32_t* (*)()>(dlsym(h, "macky_module_entries"));
            if (!call || !count || !ents) { std::fprintf(stderr, "lifter module without symbols\n"); return false; }
            std::vector<uint32_t> v(ents(), ents() + count());
            v.erase(std::remove(v.begin(), v.end(), kText), v.end()); // the driver stays interpreted (NOPs)
            exec.RegisterLiftedFunctions(call, v);
            for (size_t i = 0; i < p.forms.size(); ++i)
                if (selected.count(i) && !std::count(v.begin(), v.end(), kText + p.fn_off[i])) e.skipped[i] = "no native lifter code";
        }
        exec.WriteGuestBytes(kData, p.data.data(), p.data.size());
        const auto res = exec.RunFromEntry(0);
        if (res.halted_cleanly) {
            if (!dylib.empty()) {
                const auto st = exec.GetLiftedStats();
                std::printf("lifter: %llu native calls, %llu hand-offs to the interpreter\n", static_cast<unsigned long long>(st.native_calls),
                            static_cast<unsigned long long>(st.interp_handoffs));
            }
            e.out.resize(p.data.size());
            exec.ReadGuestBytes(kData, e.out.data(), e.out.size());
            return true;
        }
        const uint32_t eip = res.final_cpu.eip - kText;
        size_t bad = p.forms.size();
        for (size_t i = 0; i < p.forms.size(); ++i) if (eip >= p.fn_off[i] && eip < p.fn_end[i]) bad = i;
        if (bad == p.forms.size()) { std::fprintf(stderr, "%s: the run failed outside a form: %s\n", e.name.c_str(), res.error.c_str()); return false; }
        e.skipped[bad] = "no soportada: " + res.error.substr(0, 80);
        std::memset(code.data() + p.call_off[bad], 0x90, 5);
    }
    return false;
}

std::string Hex(const St& s) {
    char b[160];
    std::snprintf(b, sizeof b, "eax=%08x ecx=%08x edx=%08x ebx=%08x ebp=%08x esi=%08x fl=%03x m=%08x", s.r[0], s.r[1], s.r[2], s.r[3], s.r[4], s.r[5], s.fl & ALL, s.m[0]);
    return b;
}

// Empty if `got` matches `want` on everything defined; else the fields that differ.
std::string Compare(const Form& f, const St& in, const St& want, const St& got) {
    std::string d;
    const uint32_t mask = FlagMask(f, in);
    bool skip_dest = false; // destination undefined: bsf/bsr of 0, shld/shrd past the width
    if (f.k == K::Bsf && GetOp(in, f.reg, f.w) == 0) skip_dest = true;
    if (f.k == K::Shd && mask == 0) skip_dest = true;
    const int dest = f.rm;
    static const char* rn[6] = {"eax", "ecx", "edx", "ebx", "ebp", "esi"};
    for (int i = 0; i < 6; ++i) {
        if (skip_dest && dest != 8 && RegIdx(dest) == i) continue;
        if (want.r[i] != got.r[i]) { char b[64]; std::snprintf(b, sizeof b, " %s %08x≠%08x", rn[i], got.r[i], want.r[i]); d += b; }
    }
    if ((want.fl & mask) != (got.fl & mask)) {
        char b[64]; std::snprintf(b, sizeof b, " flags %03x≠%03x (mask %03x)", got.fl & mask, want.fl & mask, mask); d += b;
    }
    if (!(skip_dest && dest == 8) && std::memcmp(want.m, got.m, sizeof want.m) != 0) {
        char b[64]; std::snprintf(b, sizeof b, " mem %08x≠%08x", got.m[0], want.m[0]); d += b;
    }
    return d;
}

St OutOf(const std::vector<uint8_t>& data, size_t c) { St s; std::memcpy(&s, data.data() + kSlots + c * kSlot + kOut, sizeof s); return s; }

std::string BuildLifted(const Program& p, const std::set<size_t>& selected, const fs::path& dir, std::string& why) {
    macky::PeImage pe;
    pe.LoadFromBytes(BuildPe(p.code, static_cast<uint32_t>(p.data.size())));
    std::vector<uint32_t> roots;
    for (size_t i : selected) roots.push_back(kText + p.fn_off[i]);
    macky::LiftOptions opts;
    opts.native_import_bindings = false;
    macky::X86StaticLifter lifter;
    const auto mod = lifter.LiftModule(pe, roots, opts, 40);
    if (!mod.success) { why = mod.error; return {}; }
    fs::create_directories(dir);
    std::ofstream(dir / "module_common.hpp") << mod.common_header;
    std::vector<std::string> units;
    for (size_t i = 0; i < mod.chunks.size(); ++i) { units.push_back("chunk_" + std::to_string(i)); std::ofstream(dir / (units.back() + ".cpp")) << mod.chunks[i]; }
    units.push_back("dispatch"); std::ofstream(dir / "dispatch.cpp") << mod.dispatch_source;
    std::atomic<size_t> next{0};
    std::atomic<bool> ok{true};
    std::vector<std::thread> pool;
    const unsigned n = std::max(2u, std::thread::hardware_concurrency());
    for (unsigned t = 0; t < n; ++t) pool.emplace_back([&] {
        for (size_t i; (i = next++) < units.size();) {
            const std::string cc = "clang++ -std=c++17 -O1 -w -fPIC -fvisibility=hidden -I\"" + dir.string() + "\" -c \"" +
                                   (dir / (units[i] + ".cpp")).string() + "\" -o \"" + (dir / (units[i] + ".o")).string() + "\"";
            if (std::system(cc.c_str()) != 0) ok = false;
        }
    });
    for (auto& t : pool) t.join();
    if (!ok) { why = "did not compile (sources in " + dir.string() + ")"; return {}; }
    std::string link = "clang++ -shared -fPIC -o \"" + (dir / "certify.dylib").string() + "\"";
    for (auto& u : units) link += " \"" + (dir / (u + ".o")).string() + "\"";
    if (std::system(link.c_str()) != 0) { why = "did not link"; return {}; }
    std::printf("lifter: %zu native functions, %zu blocks to the interpreter, %zu unsupported opcodes\n", mod.entries.size(),
                static_cast<size_t>(mod.stats.fallback_stubs), mod.stats.unsupported_opcodes.size());
    return (dir / "certify.dylib").string();
}
} // namespace

int main(int argc, char** argv) {
    int n = 16;
    std::string filter, known_file, native, work = "/tmp/macky_certify";
    bool interp_only = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto val = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        // The old Spanish flags (--estados, --formas, --conocidas, --nativo, --trabajo, --solo-interp) still work.
        if (a == "--states" || a == "--estados") n = std::atoi(val().c_str());
        else if (a == "--forms" || a == "--formas") filter = val();
        else if (a == "--known" || a == "--conocidas") known_file = val();
        else if (a == "--native" || a == "--nativo") native = val();
        else if (a == "--work" || a == "--trabajo") work = val();
        else if (a == "--interp-only" || a == "--solo-interp") interp_only = true;
        else { std::fprintf(stderr, "usage: %s [--states N] [--forms REGEX] [--interp-only] [--known F] [--native BIN] [--work DIR]\n", argv[0]); return 64; }
    }
    if (native.empty()) native = (fs::path(argv[0]).parent_path() / "x86_certify_native").string();
    if (std::system("arch -x86_64 /usr/bin/true 2>/dev/null") != 0) { std::printf("SKIP: without Rosetta there is no reference x86 CPU\n"); return 77; }
    fs::create_directories(work);
    const std::string expected = work + "/expected.bin";
    if (std::system(("arch -x86_64 \"" + native + "\" \"" + expected + "\" " + std::to_string(n) + " >/dev/null").c_str()) != 0) {
        std::fprintf(stderr, "%s failed under Rosetta\n", native.c_str());
        return 1;
    }
    Program p = Build(n);
    std::vector<uint8_t> want(p.data.size());
    {
        std::ifstream f(expected, std::ios::binary);
        if (!f.read(reinterpret_cast<char*>(want.data()), static_cast<std::streamsize>(want.size()))) { std::fprintf(stderr, "expected.bin is short\n"); return 1; }
    }
    std::set<size_t> sel;
    const std::regex rx(filter.empty() ? ".*" : filter);
    for (size_t i = 0; i < p.forms.size(); ++i) if (std::regex_search(p.forms[i].name, rx)) sel.insert(i);
    std::set<std::string> known;
    if (!known_file.empty()) {
        std::ifstream f(known_file);
        for (std::string l; std::getline(f, l);) if (!l.empty() && l[0] != '#') known.insert(l);
    }
    std::printf("certify: %zu forms × %d states = %zu cases; reference: Rosetta (x86_64)\n", sel.size(), n, sel.size() * n);

    std::vector<Engine> engines;
    Engine interp{"interpreter", {}, {}};
    if (!RunEngine(p, sel, interp, p.code, {})) return 1;
    engines.push_back(std::move(interp));
    if (!interp_only) {
        std::string why;
        const std::string dylib = BuildLifted(p, sel, fs::path(work) / "lifter", why);
        if (dylib.empty()) { std::printf("LIFTER: %s\n", why.c_str()); return 1; }
        Engine lift{"lifter", {}, {}};
        if (!RunEngine(p, sel, lift, p.code, dylib)) return 1;
        engines.push_back(std::move(lift));
    }

    int fresh = 0, old = 0, detail = 0;
    std::set<std::string> seen_keys;
    for (auto& e : engines) {
        int bad_forms = 0, bad_cases = 0;
        for (size_t fi : sel) {
            const Form& f = p.forms[fi];
            const std::string key = (e.name == "lifter" ? "lifter " : "interp ") + f.name;
            if (e.skipped.count(fi)) {
                seen_keys.insert(key);
                if (known.count(key)) { ++old; continue; }
                ++fresh; ++bad_forms;
                std::printf("FAIL [%s] %-28s %s\n", e.name.c_str(), f.name.c_str(), e.skipped[fi].c_str());
                continue;
            }
            int bad = 0;
            std::string first;
            for (int k = 0; k < n; ++k) {
                const size_t c = fi * n + k;
                const std::string d = Compare(f, p.states[c], OutOf(want, c), OutOf(e.out, c));
                if (d.empty()) continue;
                if (!bad++) first = "input " + Hex(p.states[c]) + " |" + d;
            }
            if (!bad) continue;
            bad_cases += bad;
            seen_keys.insert(key);
            if (known.count(key)) { ++old; continue; }
            ++fresh; ++bad_forms;
            if (detail++ < 40) std::printf("FAIL [%s] %-28s %d/%d cases; %s\n", e.name.c_str(), f.name.c_str(), bad, n, first.c_str());
        }
        std::printf("%s: %d new forms fail (%d cases)\n", e.name.c_str(), bad_forms, bad_cases);
    }
    for (const auto& k : known) if (!seen_keys.count(k)) std::printf("PASSES NOW (remove it from the known list): %s\n", k.c_str());

    // Self-test: the comparator must see a forced failure (add -> sub in the first register add form).
    bool auto_ok = true;
    for (size_t fi = 0; fi < p.forms.size(); ++fi) {
        if (p.forms[fi].name != "add ecx,eax") continue;
        std::vector<uint8_t> code = p.code;
        const uint32_t at = p.fn_off[fi];
        const auto& fn_bytes = p.forms[fi].bytes;
        auto it = std::search(code.begin() + at, code.begin() + p.fn_end[fi], fn_bytes.begin(), fn_bytes.end());
        *it = 0x29; // sub ecx, eax
        Engine forced{"forced", {}, {}};
        auto_ok = RunEngine(p, {fi}, forced, code, {});
        int seen = 0;
        for (int k = 0; auto_ok && k < n; ++k) seen += !Compare(p.forms[fi], p.states[fi * n + k], OutOf(want, fi * n + k), OutOf(forced.out, fi * n + k)).empty();
        auto_ok = auto_ok && seen > 0;
        std::printf("self-test: forced failure %s (%d/%d cases)\n", auto_ok ? "detected" : "NOT DETECTED", seen, n);
    }
    // Forced failures per field: one bit flipped in a register, in a defined flag and in the expected memory.
    int forced_bits = 0, seen_bits = 0;
    for (size_t fi : sel) {
        if (p.forms[fi].name != "add ecx,eax" && p.forms[fi].name != "add dword [m],edx" && p.forms[fi].name != "sub eax,ecx") continue;
        const size_t c = fi * n;
        const St in = p.states[c], ok = OutOf(want, c);
        for (int field = 0; field < 3; ++field) {
            St bad = ok;
            if (field == 0) bad.r[3] ^= 0x100;
            else if (field == 1) bad.fl ^= OF;
            else bad.m[2] ^= 0x8000;
            ++forced_bits;
            seen_bits += !Compare(p.forms[fi], in, ok, bad).empty();
        }
    }
    if (forced_bits) std::printf("self-test: %d/%d forced bits (register, flag, memory) detected\n", seen_bits, forced_bits);
    auto_ok = auto_ok && seen_bits == forced_bits;
    std::printf("%d new failures, %d already known\n", fresh, old);
    return (fresh || !auto_ok) ? 1 : 0;
}
#endif
