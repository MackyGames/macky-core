// x86-64 instruction certifier: generated forms × states, against a real x86-64 CPU (Rosetta).
//
// Same mechanism as tools/x86_certify.cpp (studied in daisy, tests/arm64/certify.py; our own code), in 64-bit
// mode: REX.W, r8–r14, high bytes without REX (ah..bh) and with REX (bpl, sil, r9b), memory through [r15+disp32].
// Each form runs with N random states and is compared register by register, defined flag by defined flag and
// byte by byte. TWO engines are certified: the X64HybridExecutor interpreter and the X64Lifter native module
// (compiled with clang and loaded with LoadNativeModule).
//
//   build/x64_certify_native out.bin N     (x86_64, launched by x64_certify with arch -x86_64)
//   build/x64_certify [--states 16] [--forms REGEX] [--interp-only] [--work DIR]
//
// Exit 0: no failures and the self-test (a forced failure) was detected. 1: failures. 77: no Rosetta.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <regex>
#include <set>
#include <thread>
#include <string>
#include <tuple>
#include <vector>

#ifdef CERTIFY_NATIVE
#include <sys/mman.h>
#else
#include <mach-o/dyld.h>
#include <filesystem>
#include <fstream>
#include "macky/x64_recomp/pe64_loader.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_lifter.hpp"
#endif

namespace {

constexpr uint64_t CF = 0x1, PF = 0x4, AF = 0x10, ZF = 0x40, SF = 0x80, OF = 0x800;
constexpr uint64_t ALL = CF | PF | AF | ZF | SF | OF;

// State registers, in slot order. rdi is never touched, rsp is the stack, r15 points at the data area.
constexpr int kNRegs = 13;
constexpr int kRegCodes[kNRegs] = {0, 1, 2, 3, 5, 6, 8, 9, 10, 11, 12, 13, 14};
constexpr int MEM = 16; // r/m operand: [r15 + kMem]
int RegIdx(int code) {
    for (int i = 0; i < kNRegs; ++i) if (kRegCodes[i] == code) return i;
    return -1;
}

// Data area (offsets from r15).
constexpr uint32_t kCur = 0x00, kEnd = 0x08, kMem = 0x10, kOutFix = 0x40, kSlots = 0x200;
// Vector registers of the state: ymm0, ymm1, ymm9, ymm14 (32 bytes each: VEX.128 zeroes bits 255:128, legacy SSE
// keeps them, VEX.256 uses them).
constexpr int kNX = 4;
constexpr int kXCodes[kNX] = {0, 1, 9, 14};
constexpr uint32_t kStSize = 8 * (kNRegs + 1 + 4 + 4 * kNX); // regs, flags, 4 memory qwords, 4 ymm = 272
constexpr uint32_t kIn = 0, kOut = kStSize, kSlot = 2 * kStSize;
constexpr uint32_t kFlOff = 8 * kNRegs, kMemOff = 8 * (kNRegs + 1), kXOff = 8 * (kNRegs + 5);

struct St {
    uint64_t r[kNRegs];
    uint64_t fl;
    uint64_t m[4];
    uint64_t x[4 * kNX];
};
static_assert(sizeof(St) == kStSize, "slot layout");

enum class K { Arith, Logic, Keep, Mul, Div, IDiv, Shift, Bt, Bsf, Shd, Ptest };

struct Form {
    std::string name;
    std::vector<uint8_t> bytes;
    K k = K::Keep;
    int w = 64;
    int rm = -1, reg = -1;
    bool rex = false; // a REX prefix is present (8-bit regs 4..7 are spl..dil, not ah..bh)
    int shop = 0, cnt = -1;
    bool bt_mem_reg = false, cmpxchg = false;
    int fp = 0; // 32 / 64: vector lanes get special float / double values (zeros, infinities, NaNs, denormals)
    bool sweep = false; // rcp / rsqrt: every vector lane takes the next step of their table instead
};

uint64_t rng = 0x9E3779B97F4A7C15ull;
uint64_t Rand() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
uint64_t Interesting() {
    static const uint64_t v[] = {0, 1, 2, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0xFFFF, 0x10000, 0x7FFFFFFF, 0x80000000ull,
                                 0xFFFFFFFFull, 0x100000000ull, 0x7FFFFFFFFFFFFFFFull, 0x8000000000000000ull,
                                 0xFFFFFFFFFFFFFFFFull, 0xFFFFFFFFFFFFFFFEull, 31, 32, 63, 64, 0x00FF00FF00FF00FFull};
    return (Rand() & 3) ? Rand() : v[Rand() % (sizeof(v) / sizeof(v[0]))];
}

const char* kN64[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
std::string RegName(int code, int w, bool rex) {
    static const char* n8[8] = {"al", "cl", "dl", "bl", "ah", "ch", "dh", "bh"};
    static const char* n8r[8] = {"al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil"};
    if (code == MEM) return std::string(w == 8 ? "byte" : w == 16 ? "word" : w == 32 ? "dword" : "qword") + " [m]";
    std::string b = kN64[code];
    if (code >= 8) return b + (w == 8 ? "b" : w == 16 ? "w" : w == 32 ? "d" : "");
    if (w == 8) return rex ? n8r[code] : n8[code];
    if (w == 64) return b;
    std::string s = b.substr(1);
    return w == 32 ? "e" + s : s;
}

void Put32(std::vector<uint8_t>& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
void PutImm(std::vector<uint8_t>& b, uint64_t v, int bytes) { for (int i = 0; i < bytes; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }

// [66] [REX] op ModRM [disp32]. rm == MEM: [r15 + kMem]. force_rex: 8-bit forms on bpl/sil.
std::vector<uint8_t> Enc(int w, std::vector<uint8_t> op, int regf, int rm, bool force_rex = false, bool* rex_out = nullptr) {
    std::vector<uint8_t> b;
    if (w == 16) b.push_back(0x66);
    uint8_t rex = 0x40;
    if (w == 64) rex |= 8;
    if (regf >= 8) rex |= 4;
    if (rm == MEM || rm >= 8) rex |= 1;
    const bool need = rex != 0x40 || force_rex;
    if (need) b.push_back(rex);
    if (rex_out) *rex_out = need;
    b.insert(b.end(), op.begin(), op.end());
    if (rm == MEM) { b.push_back(static_cast<uint8_t>(0x80 | ((regf & 7) << 3) | 7)); Put32(b, kMem); }
    else b.push_back(static_cast<uint8_t>(0xC0 | ((regf & 7) << 3) | (rm & 7)));
    return b;
}

uint64_t ImmFor(size_t i, int bytes) {
    static const uint64_t v[] = {0x01, 0x7F, 0x80, 0xFF, 0x1234, 0x8001, 0x7FFFFFFF, 0x80000000ull, 0x5A5A5A5A, 0xFFFFFFF0ull};
    const uint64_t x = v[i % (sizeof(v) / sizeof(v[0]))];
    return bytes >= 4 ? (x & 0xFFFFFFFFull) : bytes == 2 ? (x & 0xFFFF) : (x & 0xFF);
}

std::vector<Form> Forms() {
    std::vector<Form> f;
    auto add = [&](const std::string& n, std::vector<uint8_t> b, K k, int w, int rm, int reg, bool rex) {
        Form x; x.name = n; x.bytes = std::move(b); x.k = k; x.w = w; x.rm = rm; x.reg = reg; x.rex = rex;
        f.push_back(x); return &f.back();
    };
    const int widths[4] = {8, 16, 32, 64};
    // (reg, rm) pairs; for 8 bits, the first ones run without REX (ah..bh), the rest with REX.
    auto pairs = [&](int w) {
        if (w == 8) return std::vector<std::pair<int, int>>{{1, 4}, {4, 0}, {2, 7}, {5, 9}, {6, 14}, {13, 3}, {2, MEM}, {12, MEM}};
        return std::vector<std::pair<int, int>>{{0, 1}, {9, 2}, {3, 13}, {14, 8}, {1, 1}, {5, MEM}, {11, MEM}};
    };
    auto ops1 = [&](int w) { return w == 8 ? std::vector<int>{1, 5, 10, MEM} : std::vector<int>{1, 6, 12, MEM}; };
    auto f8rex = [](int w, int a, int b) { return w == 8 && (a == 5 || a == 6 || b == 5 || b == 6); };
    size_t imm_i = 0;

    const char* alu[8] = {"add", "or", "adc", "sbb", "and", "sub", "xor", "cmp"};
    for (int o = 0; o < 8; ++o) {
        const K k = (o == 1 || o == 4 || o == 6) ? K::Logic : K::Arith;
        for (int w : widths) {
            const uint8_t base = static_cast<uint8_t>(o * 8 + (w == 8 ? 0 : 1));
            for (auto [r, m] : pairs(w)) {
                bool rex = false;
                auto e = Enc(w, {base}, r, m, f8rex(w, r, m), &rex);
                add(std::string(alu[o]) + " " + RegName(m, w, rex) + "," + RegName(r, w, rex), e, k, w, m, r, rex);
                e = Enc(w, {static_cast<uint8_t>(base + 2)}, m == MEM ? r : m, m == MEM ? MEM : r, f8rex(w, r, m), &rex);
                if (m == MEM) add(std::string(alu[o]) + " " + RegName(r, w, rex) + ",[m]", e, k, w, r, MEM, rex);
            }
            std::vector<uint8_t> b;
            if (w == 16) b.push_back(0x66);
            if (w == 64) b.push_back(0x48);
            b.push_back(static_cast<uint8_t>(o * 8 + (w == 8 ? 4 : 5)));
            const int ib = w == 8 ? 1 : w == 16 ? 2 : 4;
            const uint64_t imm = ImmFor(imm_i++, ib);
            PutImm(b, imm, ib);
            add(std::string(alu[o]) + " " + RegName(0, w, false) + ",imm", b, k, w, 0, -1, w == 64);
            for (int rm : ops1(w)) {
                for (int form83 = 0; form83 < (w == 8 ? 1 : 2); ++form83) {
                    const int ibytes = (w == 8 || form83) ? 1 : (w == 16 ? 2 : 4);
                    const uint8_t opc = w == 8 ? 0x80 : form83 ? 0x83 : 0x81;
                    bool rex = false;
                    auto e = Enc(w, {opc}, o, rm, f8rex(w, rm, -1), &rex);
                    PutImm(e, ImmFor(imm_i++, ibytes), ibytes);
                    char nm[64]; std::snprintf(nm, sizeof nm, "%s %s,imm (%02x)", alu[o], RegName(rm, w, rex).c_str(), opc);
                    add(nm, e, k, w, rm, -1, rex);
                }
            }
        }
    }
    for (int w : widths) {
        const uint8_t g = w == 8 ? 0xF6 : 0xF7;
        for (int rm : ops1(w)) {
            bool rex = false;
            auto e = Enc(w, {g}, 0, rm, false, &rex);
            PutImm(e, ImmFor(imm_i++, w == 8 ? 1 : w == 16 ? 2 : 4), w == 8 ? 1 : w == 16 ? 2 : 4);
            add("test " + RegName(rm, w, rex) + ",imm", e, K::Logic, w, rm, -1, rex);
            add("not " + RegName(rm, w, rex), Enc(w, {g}, 2, rm, false, &rex), K::Keep, w, rm, -1, rex);
            add("neg " + RegName(rm, w, rex), Enc(w, {g}, 3, rm, false, &rex), K::Arith, w, rm, -1, rex);
            add("mul " + RegName(rm, w, rex), Enc(w, {g}, 4, rm, false, &rex), K::Mul, w, rm, -1, rex);
            add("imul " + RegName(rm, w, rex), Enc(w, {g}, 5, rm, false, &rex), K::Mul, w, rm, -1, rex);
            if (rm != 2 && !(w == 8 && rm == 1)) {
                add("div " + RegName(rm, w, rex), Enc(w, {g}, 6, rm, false, &rex), K::Div, w, rm, -1, rex);
                add("idiv " + RegName(rm, w, rex), Enc(w, {g}, 7, rm, false, &rex), K::IDiv, w, rm, -1, rex);
            }
            const uint8_t id = w == 8 ? 0xFE : 0xFF;
            add("inc " + RegName(rm, w, rex), Enc(w, {id}, 0, rm, false, &rex), K::Arith, w, rm, -1, rex);
            add("dec " + RegName(rm, w, rex), Enc(w, {id}, 1, rm, false, &rex), K::Arith, w, rm, -1, rex);
        }
    }
    const char* sh[8] = {"rol", "ror", "rcl", "rcr", "shl", "shr", "sal", "sar"};
    for (int s = 0; s < 8; ++s) {
        if (s == 6) continue;
        for (int w : widths) {
            const std::vector<int> rms = w == 8 ? std::vector<int>{0, 9, MEM} : std::vector<int>{0, 13, MEM};
            for (int rm : rms) {
                bool rex = false;
                auto e = Enc(w, {static_cast<uint8_t>(w == 8 ? 0xD0 : 0xD1)}, s, rm, false, &rex);
                Form* x = add(std::string(sh[s]) + " " + RegName(rm, w, rex) + ",1", e, K::Shift, w, rm, -1, rex);
                x->shop = s; x->cnt = 1;
                e = Enc(w, {static_cast<uint8_t>(w == 8 ? 0xD2 : 0xD3)}, s, rm, false, &rex);
                x = add(std::string(sh[s]) + " " + RegName(rm, w, rex) + ",cl", e, K::Shift, w, rm, -1, rex);
                x->shop = s; x->cnt = -1;
                for (int c : {5, 20, 40}) {
                    e = Enc(w, {static_cast<uint8_t>(w == 8 ? 0xC0 : 0xC1)}, s, rm, false, &rex);
                    e.push_back(static_cast<uint8_t>(c));
                    x = add(std::string(sh[s]) + " " + RegName(rm, w, rex) + "," + std::to_string(c), e, K::Shift, w, rm, -1, rex);
                    x->shop = s; x->cnt = c;
                }
            }
        }
    }
    for (int w : {16, 32, 64}) {
        for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 1}, {9, 3}, {12, MEM}}) {
            bool rex = false;
            add("imul " + RegName(r, w, false) + "," + RegName(m, w, false), Enc(w, {0x0F, 0xAF}, r, m, false, &rex), K::Mul, w, m, r, rex);
            auto e = Enc(w, {0x69}, r, m, false, &rex); PutImm(e, ImmFor(imm_i++, w == 16 ? 2 : 4), w == 16 ? 2 : 4);
            add("imul " + RegName(r, w, false) + "," + RegName(m, w, false) + ",imm", e, K::Mul, w, m, r, rex);
            e = Enc(w, {0x6B}, r, m, false, &rex); e.push_back(static_cast<uint8_t>(ImmFor(imm_i++, 1)));
            add("imul " + RegName(r, w, false) + "," + RegName(m, w, false) + ",imm8", e, K::Mul, w, m, r, rex);
        }
        for (auto [r, m] : std::vector<std::pair<int, int>>{{1, 0}, {10, 6}, {3, MEM}}) {
            bool rex = false;
            Form* x = add("bt " + RegName(m, w, false) + "," + RegName(r, w, false), Enc(w, {0x0F, 0xA3}, r, m, false, &rex), K::Bt, w, m, r, rex);
            x->bt_mem_reg = m == MEM;
            x = add("bts " + RegName(m, w, false) + "," + RegName(r, w, false), Enc(w, {0x0F, 0xAB}, r, m, false, &rex), K::Bt, w, m, r, rex);
            x->bt_mem_reg = m == MEM;
            add("bsf " + RegName(r, w, false) + "," + RegName(m, w, false), Enc(w, {0x0F, 0xBC}, r, m, false, &rex), K::Bsf, w, r, m, rex);
            add("bsr " + RegName(r, w, false) + "," + RegName(m, w, false), Enc(w, {0x0F, 0xBD}, r, m, false, &rex), K::Bsf, w, r, m, rex);
        }
        for (auto [r, m] : std::vector<std::pair<int, int>>{{1, 0}, {10, 6}, {3, MEM}}) {
            bool rex = false;
            const std::pair<uint8_t, const char*> bm[] = {{0xB3, "btr "}, {0xBB, "btc "}};
            for (auto [op, nm] : bm) {
                Form* x = add(nm + RegName(m, w, false) + "," + RegName(r, w, false), Enc(w, {0x0F, op}, r, m, false, &rex), K::Bt, w, m, r, rex);
                x->bt_mem_reg = m == MEM;
            }
            const char* bi[] = {"bt ", "bts ", "btr ", "btc "};
            for (int k = 0; k < 4; ++k)
                for (int im : {0, 7, 31, 45}) {
                    auto e = Enc(w, {0x0F, 0xBA}, 4 + k, m, false, &rex);
                    e.push_back(static_cast<uint8_t>(im));
                    add(bi[k] + RegName(m, w, false) + "," + std::to_string(im), e, K::Bt, w, m, -1, rex);
                }
            const std::pair<uint8_t, const char*> cnt[] = {{0xBC, "tzcnt "}, {0xBD, "lzcnt "}, {0xB8, "popcnt "}};
            for (auto [op, nm] : cnt) {
                auto e = Enc(w, {0x0F, op}, r, m, false, &rex);
                e.insert(e.begin() + (w == 16 ? 1 : 0), 0xF3);
                add(nm + RegName(r, w, false) + "," + RegName(m, w, false), e, op == 0xB8 ? K::Arith : K::Bsf, w, r, m, rex);
            }
        }
        for (int m : {0, MEM}) {
            bool rex = false;
            for (uint8_t op : {uint8_t(0xA4), uint8_t(0xAC)}) {
                const std::string n = op == 0xA4 ? "shld " : "shrd ";
                for (int c : {0, 1, 2, w - 1, w}) {
                    auto b = Enc(w, {0x0F, op}, 9, m, false, &rex); b.push_back(static_cast<uint8_t>(c));
                    add(n + RegName(m, w, false) + ",r9," + std::to_string(c), b, K::Shd, w, m, 9, rex)->cnt = c;
                }
                auto b = Enc(w, {0x0F, static_cast<uint8_t>(op + 1)}, 9, m, false, &rex);
                add(n + RegName(m, w, false) + ",r9,cl", b, K::Shd, w, m, 9, rex)->cnt = -1;
            }
            auto e = Enc(w, {0x0F, 0xA4}, 2, m, false, &rex); e.push_back(7);
            Form* x = add("shld " + RegName(m, w, false) + ",dx,7", e, K::Shd, w, m, 2, rex);
            x->cnt = 7;
            x = add("shrd " + RegName(m, w, false) + ",dx,cl", Enc(w, {0x0F, 0xAD}, 2, m, false, &rex), K::Shd, w, m, 2, rex);
            x->cnt = -1;
        }
        for (int cc = 0; cc < 16; ++cc) {
            char nm[48];
            bool rex = false;
            std::snprintf(nm, sizeof nm, "cmov%x %s", cc, RegName(9, w, false).c_str());
            add(nm, Enc(w, {0x0F, static_cast<uint8_t>(0x40 + cc)}, 9, 2, false, &rex), K::Keep, w, 9, 2, rex);
            if (w != 16) {
                std::snprintf(nm, sizeof nm, "cmov%x %s,[m]", cc, RegName(3, w, false).c_str());
                add(nm, Enc(w, {0x0F, static_cast<uint8_t>(0x40 + cc)}, 3, MEM, false, &rex), K::Keep, w, 3, MEM, rex);
            }
        }
        for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 1}, {11, MEM}}) {
            bool rex = false;
            add("xchg " + RegName(m, w, false) + "," + RegName(r, w, false), Enc(w, {0x87}, r, m, false, &rex), K::Keep, w, m, r, rex);
            Form* x = add("cmpxchg " + RegName(m, w, false) + "," + RegName(r == 0 ? 5 : r, w, false), Enc(w, {0x0F, 0xB1}, r == 0 ? 5 : r, m, false, &rex), K::Arith, w, m, r == 0 ? 5 : r, rex);
            x->cmpxchg = true;
        }
    }
    for (int cc = 0; cc < 16; ++cc) {
        char nm[32];
        bool rex = false;
        std::snprintf(nm, sizeof nm, "set%x r9b", cc);
        add(nm, Enc(8, {0x0F, static_cast<uint8_t>(0x90 + cc)}, 0, 9, false, &rex), K::Keep, 8, 9, -1, rex);
        std::snprintf(nm, sizeof nm, "set%x ch", cc);
        add(nm, Enc(8, {0x0F, static_cast<uint8_t>(0x90 + cc)}, 0, 5, false, &rex), K::Keep, 8, 5, -1, rex);
        std::snprintf(nm, sizeof nm, "set%x [m]", cc);
        add(nm, Enc(8, {0x0F, static_cast<uint8_t>(0x90 + cc)}, 0, MEM, false, &rex), K::Keep, 8, MEM, -1, rex);
        // jcc over an inc: rax counts the not-taken branches.
        std::snprintf(nm, sizeof nm, "j%x rel8", cc);
        add(nm, {static_cast<uint8_t>(0x70 + cc), 0x03, 0x48, 0xFF, 0xC0}, K::Keep, 64, 0, -1, true);
        std::snprintf(nm, sizeof nm, "j%x rel32", cc);
        add(nm, {0x0F, static_cast<uint8_t>(0x80 + cc), 0x03, 0, 0, 0, 0x49, 0xFF, 0xC1}, K::Keep, 64, 9, -1, true);
    }
    // movzx / movsx / movsxd
    for (int w : {16, 32, 64}) {
        for (auto [op, nm] : std::vector<std::pair<uint8_t, const char*>>{{0xB6, "movzx8"}, {0xB7, "movzx16"}, {0xBE, "movsx8"}, {0xBF, "movsx16"}}) {
            if (w == 16 && (op == 0xB7 || op == 0xBF)) continue;
            for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 1}, {9, 6}, {12, MEM}}) {
                bool rex = false;
                add(std::string(nm) + " " + RegName(r, w, false) + "," + RegName(m, op & 1 ? 16 : 8, w == 64 || r >= 8 || m >= 8),
                    Enc(w, {0x0F, op}, r, m, false, &rex), K::Keep, w, r, m, rex);
            }
        }
    }
    for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 1}, {13, 2}, {3, MEM}}) {
        bool rex = false;
        add("movsxd " + RegName(r, 64, false) + "," + RegName(m, 32, false), Enc(64, {0x63}, r, m, false, &rex), K::Keep, 64, r, m, rex);
    }
    for (int w : widths) {
        for (auto [r, m] : pairs(w)) {
            bool rex = false;
            add("mov " + RegName(m, w, false) + "," + RegName(r, w, false), Enc(w, {static_cast<uint8_t>(w == 8 ? 0x88 : 0x89)}, r, m, f8rex(w, r, m), &rex), K::Keep, w, m, r, rex);
            add("mov " + RegName(r, w, false) + "," + RegName(m, w, false), Enc(w, {static_cast<uint8_t>(w == 8 ? 0x8A : 0x8B)}, r, m, f8rex(w, r, m), &rex), K::Keep, w, r, m, rex);
        }
        bool rex = false;
        auto e = Enc(w, {static_cast<uint8_t>(w == 8 ? 0xC6 : 0xC7)}, 0, MEM, false, &rex);
        PutImm(e, ImmFor(imm_i++, w == 8 ? 1 : w == 16 ? 2 : 4), w == 8 ? 1 : w == 16 ? 2 : 4);
        add("mov [m],imm", e, K::Keep, w, MEM, -1, rex);
    }
    add("mov r10,imm64", {0x49, 0xBA, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x91}, K::Keep, 64, 10, -1, true);
    add("mov r11d,imm32", {0x41, 0xBB, 0x88, 0x77, 0x66, 0xF5}, K::Keep, 32, 11, -1, true);
    add("mov r12b,imm8", {0x41, 0xB4, 0x9A}, K::Keep, 8, 12, -1, true);
    add("mov ch,imm8", {0xB5, 0x9A}, K::Keep, 8, 5, -1, false);
    for (int r : {0, 3, 9, 14}) {
        add(std::string("bswap ") + kN64[r], {static_cast<uint8_t>(0x48 | (r >= 8 ? 1 : 0)), 0x0F, static_cast<uint8_t>(0xC8 + (r & 7))}, K::Keep, 64, r, -1, true);
        std::vector<uint8_t> b;
        if (r >= 8) b.push_back(0x41);
        b.push_back(0x0F); b.push_back(static_cast<uint8_t>(0xC8 + (r & 7)));
        add(std::string("bswap32 ") + kN64[r], b, K::Keep, 32, r, -1, r >= 8);
    }
    // rep stos over [m]: mov ecx, n; lea rdi, [r15 + kMem]; rep stos.
    for (auto [n, op, nm] : std::vector<std::tuple<int, std::vector<uint8_t>, const char*>>{
             {13, {0xF3, 0xAA}, "b"}, {5, {0x66, 0xF3, 0xAB}, "w"}, {4, {0xF3, 0xAB}, "d"}, {2, {0xF3, 0x48, 0xAB}, "q"}, {0, {0xF3, 0xAB}, "d"}, {1, {0xF3, 0xAB}, "d"}}) {
        std::vector<uint8_t> b = {0xB9, static_cast<uint8_t>(n), 0, 0, 0, 0x49, 0x8D, 0xBF};
        Put32(b, kMem);
        b.insert(b.end(), op.begin(), op.end());
        add(std::string("rep stos") + nm + " x" + std::to_string(n), b, K::Keep, 64, MEM, 0, false);
    }
    add("xchg rax,r9", {0x49, 0x91}, K::Keep, 64, 0, 9, true);
    add("xchg eax,ebx", {0x93}, K::Keep, 32, 0, 3, false);
    add("cbw", {0x66, 0x98}, K::Keep, 16, 0, -1, false);
    add("cwde", {0x98}, K::Keep, 32, 0, -1, false);
    add("cdqe", {0x48, 0x98}, K::Keep, 64, 0, -1, true);
    add("cwd", {0x66, 0x99}, K::Keep, 16, 0, -1, false);
    add("cdq", {0x99}, K::Keep, 32, 0, -1, false);
    add("cqo", {0x48, 0x99}, K::Keep, 64, 0, -1, true);
    add("push r9; pop rcx", {0x41, 0x51, 0x59}, K::Keep, 64, 1, 9, true);
    add("push imm8; pop r13", {0x6A, 0x85, 0x41, 0x5D}, K::Keep, 64, 13, -1, true);
    add("push imm32; pop rax", {0x68, 0x78, 0x56, 0x34, 0x92, 0x58}, K::Keep, 64, 0, -1, false);
    add("push [m]; pop r10", {0x41, 0xFF, 0xB7, 0x10, 0, 0, 0, 0x41, 0x5A}, K::Keep, 64, 10, MEM, true);
    add("push rbp; mov rbp,rsp; leave", {0x55, 0x48, 0x89, 0xE5, 0xC9}, K::Keep, 64, 5, -1, true);
    // lea with SIB and REX.X / REX.B, 64 and 32 bits.
    add("lea r8,[r9+r10*4+0x7f]", {0x4F, 0x8D, 0x44, 0x91, 0x7F}, K::Keep, 64, 8, -1, true);
    add("lea eax,[rbx+r13*8-8]", {0x42, 0x8D, 0x44, 0xEB, 0xF8}, K::Keep, 32, 0, -1, true);
    add("lea r12,[rsi+rsi*2+0x12345678]", {0x4C, 0x8D, 0xA4, 0x76, 0x78, 0x56, 0x34, 0x12}, K::Keep, 64, 12, -1, true);
    add("lea cx,[rdx+rbp]", {0x66, 0x8D, 0x0C, 0x2A}, K::Keep, 16, 1, -1, false);
    // SSE (legacy encodings) on xmm0, xmm1, xmm9, xmm14 and [m] (16 bytes at [r15+0x10]).
    {
        auto enc = [](int pfx, std::vector<uint8_t> op, int reg, int rm, bool w, int imm) {
            std::vector<uint8_t> b;
            if (pfx) b.push_back(static_cast<uint8_t>(pfx));
            uint8_t rex = 0x40;
            if (w) rex |= 8;
            if (reg >= 8) rex |= 4;
            if (rm == MEM || rm >= 8) rex |= 1;
            if (rex != 0x40) b.push_back(rex);
            b.insert(b.end(), op.begin(), op.end());
            if (rm == MEM) { b.push_back(static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | 7)); Put32(b, kMem); }
            else b.push_back(static_cast<uint8_t>(0xC0 | ((reg & 7) << 3) | (rm & 7)));
            if (imm >= 0) b.push_back(static_cast<uint8_t>(imm));
            return b;
        };
        auto xn = [](int x) { return x == MEM ? std::string("[m]") : "xmm" + std::to_string(x); };
        const std::vector<std::pair<int, int>> xp = {{0, 1}, {9, 14}, {1, 9}, {14, 0}, {1, 1}, {0, MEM}, {9, MEM}};
        auto pf = [](int p) { return p == 0x66 ? std::string("66 ") : p == 0xF3 ? std::string("f3 ") : p == 0xF2 ? std::string("f2 ") : std::string(); };
        struct Op { int pfx; std::vector<uint8_t> op; const char* n; };
        const std::vector<Op> bin = {
            {0x66, {0x0F, 0x6F}, "movdqa"}, {0xF3, {0x0F, 0x6F}, "movdqu"}, {0, {0x0F, 0x28}, "movaps"}, {0, {0x0F, 0x10}, "movups"},
            {0x66, {0x0F, 0x28}, "movapd"}, {0xF3, {0x0F, 0x10}, "movss"}, {0xF2, {0x0F, 0x10}, "movsd"}, {0xF3, {0x0F, 0x7E}, "movq"},
            {0, {0x0F, 0x54}, "andps"}, {0, {0x0F, 0x55}, "andnps"}, {0, {0x0F, 0x56}, "orps"}, {0, {0x0F, 0x57}, "xorps"},
            {0x66, {0x0F, 0x57}, "xorpd"}, {0x66, {0x0F, 0xEF}, "pxor"}, {0x66, {0x0F, 0xDB}, "pand"}, {0x66, {0x0F, 0xDF}, "pandn"},
            {0x66, {0x0F, 0xEB}, "por"}, {0x66, {0x0F, 0xD4}, "paddq"}, {0x66, {0x0F, 0xFE}, "paddd"}, {0x66, {0x0F, 0xFD}, "paddw"},
            {0x66, {0x0F, 0xFC}, "paddb"}, {0x66, {0x0F, 0xFB}, "psubq"}, {0x66, {0x0F, 0xFA}, "psubd"}, {0x66, {0x0F, 0xF9}, "psubw"},
            {0x66, {0x0F, 0xF8}, "psubb"}, {0x66, {0x0F, 0xF4}, "pmuludq"}, {0x66, {0x0F, 0x74}, "pcmpeqb"}, {0x66, {0x0F, 0x75}, "pcmpeqw"},
            {0x66, {0x0F, 0x76}, "pcmpeqd"}, {0x66, {0x0F, 0x60}, "punpcklbw"}, {0x66, {0x0F, 0x68}, "punpckhbw"},
            {0x66, {0x0F, 0x61}, "punpcklwd"}, {0x66, {0x0F, 0x69}, "punpckhwd"}, {0x66, {0x0F, 0x62}, "punpckldq"},
            {0x66, {0x0F, 0x6A}, "punpckhdq"}, {0x66, {0x0F, 0x6C}, "punpcklqdq"}, {0x66, {0x0F, 0x6D}, "punpckhqdq"},
            {0x66, {0x0F, 0x38, 0x00}, "pshufb"},
        };
        for (const Op& o : bin)
            for (auto [r, m] : xp) add(pf(o.pfx) + o.n + " " + xn(r) + "," + xn(m), enc(o.pfx, o.op, r, m, false, -1), K::Keep, 128, m, r, false);
        // Forms with float semantics (fp = the lane type) or a memory source narrower than the register.
        struct Fo { int pfx; std::vector<uint8_t> op; const char* n; int fp; int imm; };
        std::vector<Fo> fo = {
            {0, {0x0F, 0x14}, "unpcklps", 0, -1}, {0, {0x0F, 0x15}, "unpckhps", 0, -1}, {0x66, {0x0F, 0x14}, "unpcklpd", 0, -1},
            {0x66, {0x0F, 0x15}, "unpckhpd", 0, -1}, {0, {0x0F, 0x16}, "movlhps", 0, -1}, {0, {0x0F, 0x12}, "movhlps", 0, -1},
            {0xF3, {0x0F, 0x12}, "movsldup", 0, -1}, {0xF3, {0x0F, 0x16}, "movshdup", 0, -1}, {0xF2, {0x0F, 0x12}, "movddup", 0, -1},
            {0xF2, {0x0F, 0x7C}, "haddps", 32, -1}, {0x66, {0x0F, 0x7C}, "haddpd", 64, -1}, {0xF2, {0x0F, 0x7D}, "hsubps", 32, -1},
            {0x66, {0x0F, 0x7D}, "hsubpd", 64, -1}, {0, {0x0F, 0x51}, "sqrtps", 32, -1}, {0x66, {0x0F, 0x51}, "sqrtpd", 64, -1},
            {0xF3, {0x0F, 0x51}, "sqrtss", 32, -1}, {0xF2, {0x0F, 0x51}, "sqrtsd", 64, -1}, {0xF3, {0x0F, 0x5A}, "cvtss2sd", 32, -1},
            {0xF2, {0x0F, 0x5A}, "cvtsd2ss", 64, -1}, {0, {0x0F, 0x5A}, "cvtps2pd", 32, -1}, {0x66, {0x0F, 0x5A}, "cvtpd2ps", 64, -1},
            {0, {0x0F, 0x5B}, "cvtdq2ps", 0, -1}, {0xF3, {0x0F, 0x5B}, "cvttps2dq", 32, -1}, {0xF3, {0x0F, 0xE6}, "cvtdq2pd", 0, -1},
            {0x66, {0x0F, 0x64}, "pcmpgtb", 0, -1}, {0x66, {0x0F, 0x65}, "pcmpgtw", 0, -1}, {0x66, {0x0F, 0x66}, "pcmpgtd", 0, -1},
            {0x66, {0x0F, 0xD5}, "pmullw", 0, -1}, {0x66, {0x0F, 0x38, 0x29}, "pcmpeqq", 0, -1}, {0x66, {0x0F, 0x38, 0x37}, "pcmpgtq", 0, -1},
            {0x66, {0x0F, 0x38, 0x38}, "pminsb", 0, -1}, {0x66, {0x0F, 0x38, 0x39}, "pminsd", 0, -1}, {0x66, {0x0F, 0x38, 0x3A}, "pminuw", 0, -1},
            {0x66, {0x0F, 0x38, 0x3B}, "pminud", 0, -1}, {0x66, {0x0F, 0x38, 0x3C}, "pmaxsb", 0, -1}, {0x66, {0x0F, 0x38, 0x3D}, "pmaxsd", 0, -1},
            {0x66, {0x0F, 0x38, 0x3E}, "pmaxuw", 0, -1}, {0x66, {0x0F, 0x38, 0x3F}, "pmaxud", 0, -1}, {0x66, {0x0F, 0x38, 0x40}, "pmulld", 0, -1},
            {0x66, {0x0F, 0x38, 0x10}, "pblendvb", 0, -1}, {0x66, {0x0F, 0x38, 0x14}, "blendvps", 0, -1}, {0x66, {0x0F, 0x38, 0x15}, "blendvpd", 0, -1},
        };
        for (int p = 0; p < 8; ++p) {
            fo.push_back({0, {0x0F, 0xC2}, "cmpps", 32, p});
            fo.push_back({0x66, {0x0F, 0xC2}, "cmppd", 64, p});
            fo.push_back({0xF3, {0x0F, 0xC2}, "cmpss", 32, p});
            fo.push_back({0xF2, {0x0F, 0xC2}, "cmpsd", 64, p});
        }
        for (int im : {0x00, 0x10, 0x1D, 0x62, 0xA8, 0xFF}) fo.push_back({0x66, {0x0F, 0x3A, 0x21}, "insertps", 0, im});
        for (const Fo& o : std::vector<Fo>{
                 {0, {0x0F, 0x52}, "rsqrtps", 32, -1}, {0xF3, {0x0F, 0x52}, "rsqrtss", 32, -1}, {0, {0x0F, 0x53}, "rcpps", 32, -1},
                 {0xF3, {0x0F, 0x53}, "rcpss", 32, -1}, {0x66, {0x0F, 0xE6}, "cvttpd2dq", 64, -1}, {0x66, {0x0F, 0x38, 0x2B}, "packusdw", 0, -1},
                 {0x66, {0x0F, 0x63}, "packsswb", 0, -1}, {0x66, {0x0F, 0x67}, "packuswb", 0, -1}, {0x66, {0x0F, 0x6B}, "packssdw", 0, -1},
                 {0x66, {0x0F, 0xE4}, "pmulhuw", 0, -1}, {0x66, {0x0F, 0xE5}, "pmulhw", 0, -1},
                 {0x66, {0x0F, 0xD8}, "psubusb", 0, -1}, {0x66, {0x0F, 0xD9}, "psubusw", 0, -1}, {0x66, {0x0F, 0xDC}, "paddusb", 0, -1},
                 {0x66, {0x0F, 0xDD}, "paddusw", 0, -1}, {0x66, {0x0F, 0xE8}, "psubsb", 0, -1}, {0x66, {0x0F, 0xE9}, "psubsw", 0, -1},
                 {0x66, {0x0F, 0xEC}, "paddsb", 0, -1}, {0x66, {0x0F, 0xED}, "paddsw", 0, -1}, {0xF2, {0x0F, 0xD0}, "addsubps", 32, -1},
                 {0x66, {0x0F, 0xD0}, "addsubpd", 64, -1}})
            fo.push_back(o);
        for (int im : {0x7F, 0x71, 0xF1, 0xFF, 0x00, 0x5A, 0x31, 0xC6}) {
            fo.push_back({0x66, {0x0F, 0x3A, 0x40}, "dpps", 32, im});
            fo.push_back({0x66, {0x0F, 0x3A, 0x41}, "dppd", 64, im});
        }
        for (int im : {0, 1, 2, 3, 4, 9}) { // 4: MXCSR.RC; 8: no inexact exception
            fo.push_back({0x66, {0x0F, 0x3A, 0x08}, "roundps", 32, im});
            fo.push_back({0x66, {0x0F, 0x3A, 0x09}, "roundpd", 64, im});
            fo.push_back({0x66, {0x0F, 0x3A, 0x0A}, "roundss", 32, im});
            fo.push_back({0x66, {0x0F, 0x3A, 0x0B}, "roundsd", 64, im});
        }
        for (auto [r, m] : xp) add("66 ptest " + xn(r) + "," + xn(m), enc(0x66, {0x0F, 0x38, 0x17}, r, m, false, -1), K::Ptest, 128, m, r, false);
        for (const Fo& o : fo)
            for (auto [r, m] : xp)
                add(pf(o.pfx) + o.n + " " + xn(r) + "," + xn(m) + (o.imm >= 0 ? "," + std::to_string(o.imm) : ""), enc(o.pfx, o.op, r, m, false, o.imm),
                    K::Keep, 128, m, r, false)->fp = o.fp;
        for (int pfx : {0, 0x66}) {
            add(pf(pfx) + "movlps xmm9,[m]", enc(pfx, {0x0F, 0x12}, 9, MEM, false, -1), K::Keep, 128, MEM, 9, false);
            add(pf(pfx) + "movhps xmm0,[m]", enc(pfx, {0x0F, 0x16}, 0, MEM, false, -1), K::Keep, 128, MEM, 0, false);
            add(pf(pfx) + "movlps [m],xmm14", enc(pfx, {0x0F, 0x13}, 14, MEM, false, -1), K::Keep, 128, MEM, 14, false);
            add(pf(pfx) + "movhps [m],xmm1", enc(pfx, {0x0F, 0x17}, 1, MEM, false, -1), K::Keep, 128, MEM, 1, false);
        }
        for (int pfx : {0xF3, 0xF2})
            for (bool w : {false, true})
                for (auto [g, m] : std::vector<std::pair<int, int>>{{1, 0}, {12, 14}, {0, MEM}})
                    add(std::string(pfx == 0xF3 ? "cvttss2si " : "cvttsd2si ") + RegName(g, w ? 64 : 32, false) + "," + xn(m), enc(pfx, {0x0F, 0x2C}, g, m, w, -1),
                        K::Keep, 128, m, g, false)->fp = pfx == 0xF3 ? 32 : 64;
        for (int rc = 0; rc < 4; ++rc) { // conversions that round by MXCSR.RC; [m] sets it, and puts it back
            const auto mxcsr = [&](uint32_t v) {
                std::vector<uint8_t> b = enc(0, {0xC7}, 0, MEM, false, -1);
                for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
                const std::vector<uint8_t> l = enc(0, {0x0F, 0xAE}, 2, MEM, false, -1);
                b.insert(b.end(), l.begin(), l.end());
                return b;
            };
            const auto with = [&](const std::string& n, std::vector<uint8_t> op, int m, int r, int fp) {
                std::vector<uint8_t> b = mxcsr(0x1F80u | static_cast<uint32_t>(rc) << 13);
                b.insert(b.end(), op.begin(), op.end());
                for (const auto& x : {mxcsr(0x1F80), enc(0, {0x0F, 0xAE}, 3, MEM, false, -1)}) b.insert(b.end(), x.begin(), x.end());
                add(n + " rc=" + std::to_string(rc), b, K::Keep, 128, m, r, false)->fp = fp;
            };
            for (bool w : {false, true}) {
                with("cvtss2si " + RegName(1, w ? 64 : 32, false) + ",xmm0", enc(0xF3, {0x0F, 0x2D}, 1, 0, w, -1), 0, 1, 32);
                with("cvtsd2si " + RegName(12, w ? 64 : 32, false) + ",xmm14", enc(0xF2, {0x0F, 0x2D}, 12, 14, w, -1), 14, 12, 64);
            }
            with("cvtps2dq xmm9,xmm1", enc(0x66, {0x0F, 0x5B}, 9, 1, false, -1), 1, 9, 32);
            with("cvtpd2dq xmm9,xmm1", enc(0xF2, {0x0F, 0xE6}, 9, 1, false, -1), 1, 9, 64);
        }
        for (int pfx : {0, 0x66})
            for (auto [g, m] : std::vector<std::pair<int, int>>{{1, 0}, {12, 14}, {0, 9}})
                add(pf(pfx) + "movmskp " + RegName(g, 32, false) + "," + xn(m), enc(pfx, {0x0F, 0x50}, g, m, false, -1), K::Keep, 128, m, g, false);
        for (int im : {0, 1, 2, 3, 7, 13}) { // lanes: extract to and insert from a general register or memory
            const std::string i = "," + std::to_string(im);
            for (auto [x, g] : std::vector<std::pair<int, int>>{{0, 1}, {9, 12}, {14, MEM}}) {
                const std::string gn = g == MEM ? "[m]" : kN64[g];
                const struct { uint8_t op; bool w; const char* n; } ex[] = {{0x14, false, "b"}, {0x15, false, "w"}, {0x16, false, "d"}, {0x16, true, "q"}, {0x17, false, "ps"}};
                for (const auto& o : ex)
                    add(std::string(o.op == 0x17 ? "extract" : "pextr") + o.n + " " + gn + "," + xn(x) + i, enc(0x66, {0x0F, 0x3A, o.op}, x, g, o.w, im), K::Keep, 128, g, x, false);
                add("pinsrb " + xn(x) + "," + gn + i, enc(0x66, {0x0F, 0x3A, 0x20}, x, g, false, im), K::Keep, 128, g, x, false);
                add("pinsrd " + xn(x) + "," + gn + i, enc(0x66, {0x0F, 0x3A, 0x22}, x, g, false, im), K::Keep, 128, g, x, false);
                add("pinsrq " + xn(x) + "," + gn + i, enc(0x66, {0x0F, 0x3A, 0x22}, x, g, true, im), K::Keep, 128, g, x, false);
                add("pinsrw " + xn(x) + "," + gn + i, enc(0x66, {0x0F, 0xC4}, x, g, false, im), K::Keep, 128, g, x, false);
                if (g != MEM) add("pextrw(c5) " + gn + "," + xn(x) + i, enc(0x66, {0x0F, 0xC5}, g, x, false, im), K::Keep, 128, x, g, false);
            }
        }
        for (int x : {0, 9}) {
            add("movntps [m]," + xn(x), enc(0, {0x0F, 0x2B}, x, MEM, false, -1), K::Keep, 128, MEM, x, false);
            add("movntpd [m]," + xn(x), enc(0x66, {0x0F, 0x2B}, x, MEM, false, -1), K::Keep, 128, MEM, x, false);
            add("movntdq [m]," + xn(x), enc(0x66, {0x0F, 0xE7}, x, MEM, false, -1), K::Keep, 128, MEM, x, false);
        }
        add("pause", {0xF3, 0x90}, K::Keep, 64, -1, -1, false);
        const std::vector<Op> st = {{0x66, {0x0F, 0x7F}, "movdqa"}, {0xF3, {0x0F, 0x7F}, "movdqu"}, {0, {0x0F, 0x29}, "movaps"},
                                    {0, {0x0F, 0x11}, "movups"}, {0xF3, {0x0F, 0x11}, "movss"}, {0xF2, {0x0F, 0x11}, "movsd"},
                                    {0x66, {0x0F, 0xD6}, "movq"}};
        for (const Op& o : st)
            for (auto [r, m] : xp) add(pf(o.pfx) + o.n + " " + xn(m) + "," + xn(r), enc(o.pfx, o.op, r, m, false, -1), K::Keep, 128, m, r, false);
        const int imms[] = {0x00, 0x1B, 0x4E, 0xB1, 0xE4, 0xFF};
        for (int im : imms) {
            char h[8]; std::snprintf(h, sizeof h, "%#x", im);
            add(std::string("pshufd xmm9,xmm1,") + h, enc(0x66, {0x0F, 0x70}, 9, 1, false, im), K::Keep, 128, 1, 9, false);
            add(std::string("pshufd xmm0,[m],") + h, enc(0x66, {0x0F, 0x70}, 0, MEM, false, im), K::Keep, 128, MEM, 0, false);
            for (int px : {0xF3, 0xF2}) {
                const std::string n = px == 0xF3 ? "pshufhw " : "pshuflw ";
                add(n + "xmm9,xmm1," + h, enc(px, {0x0F, 0x70}, 9, 1, false, im), K::Keep, 128, 1, 9, false);
                add(n + "xmm0,[m]," + h, enc(px, {0x0F, 0x70}, 0, MEM, false, im), K::Keep, 128, MEM, 0, false);
            }
            add(std::string("shufps xmm14,xmm0,") + h, enc(0, {0x0F, 0xC6}, 14, 0, false, im), K::Keep, 128, 0, 14, false);
            add(std::string("shufpd xmm1,[m],") + h, enc(0x66, {0x0F, 0xC6}, 1, MEM, false, im & 3), K::Keep, 128, MEM, 1, false);
        }
        for (int im : {0x00, 0x01, 0x05, 0x0F, 0x3C, 0x80, 0xAA, 0xF0, 0xFF}) {
            char h[8]; std::snprintf(h, sizeof h, "%#x", im);
            add(std::string("pblendw xmm9,xmm1,") + h, enc(0x66, {0x0F, 0x3A, 0x0E}, 9, 1, false, im), K::Keep, 128, 1, 9, false);
            add(std::string("pblendw xmm0,[m],") + h, enc(0x66, {0x0F, 0x3A, 0x0E}, 0, MEM, false, im), K::Keep, 128, MEM, 0, false);
            add(std::string("blendps xmm14,xmm0,") + h, enc(0x66, {0x0F, 0x3A, 0x0C}, 14, 0, false, im & 15), K::Keep, 128, 0, 14, false);
            add(std::string("blendpd xmm1,[m],") + h, enc(0x66, {0x0F, 0x3A, 0x0D}, 1, MEM, false, im & 3), K::Keep, 128, MEM, 1, false);
        }
        for (int im : {1, 3, 4, 8, 15, 16, 17, 24, 31, 32, 40}) {
            char h[8]; std::snprintf(h, sizeof h, "%d", im);
            add(std::string("palignr xmm9,xmm1,") + h, enc(0x66, {0x0F, 0x3A, 0x0F}, 9, 1, false, im), K::Keep, 128, 1, 9, false);
            add(std::string("palignr xmm0,[m],") + h, enc(0x66, {0x0F, 0x3A, 0x0F}, 0, MEM, false, im), K::Keep, 128, MEM, 0, false);
        }
        const struct { uint8_t op; int ext; const char* n; } sh[] = {
            {0x71, 2, "psrlw"}, {0x71, 4, "psraw"}, {0x71, 6, "psllw"}, {0x72, 2, "psrld"}, {0x72, 4, "psrad"}, {0x72, 6, "pslld"},
            {0x73, 2, "psrlq"}, {0x73, 6, "psllq"}, {0x73, 3, "psrldq"}, {0x73, 7, "pslldq"}};
        for (const auto& x : sh)
            for (int im : {0, 1, 7, 8, 15, 16, 31, 32, 40, 63, 64, 200})
                for (int r : {1, 14}) {
                    char nm[48]; std::snprintf(nm, sizeof nm, "%s xmm%d,%d", x.n, r, im);
                    add(nm, enc(0x66, {0x0F, x.op}, x.ext, r, false, im), K::Keep, 128, r, -1, false);
                }
        const struct { uint8_t op; const char* n; } sx[] = {{0xD1, "psrlw"}, {0xD2, "psrld"}, {0xD3, "psrlq"}, {0xE1, "psraw"},
                                                         {0xE2, "psrad"}, {0xF1, "psllw"}, {0xF2, "pslld"}, {0xF3, "psllq"}};
        for (const auto& x : sx) // the count is the low half of the source: random, then cut to 0..15 and 0..127
            for (int cut : {0, 60, 57}) {
                std::vector<uint8_t> b = cut ? enc(0x66, {0x0F, 0x73}, 2, 1, false, cut) : std::vector<uint8_t>{}; // psrlq xmm1, cut
                const std::vector<uint8_t> o = enc(0x66, {0x0F, x.op}, 9, 1, false, -1);
                b.insert(b.end(), o.begin(), o.end());
                add(std::string(x.n) + " xmm9,xmm1 (count>>" + std::to_string(cut) + ")", b, K::Keep, 128, 1, 9, false);
                if (!cut) add(std::string(x.n) + " xmm0,[m]", enc(0x66, {0x0F, x.op}, 0, MEM, false, -1), K::Keep, 128, MEM, 0, false);
            }
        // movd / movq between xmm and general registers or memory; pmovmskb.
        for (int g : {1, 12, MEM}) {
            const std::string gn = g == MEM ? "[m]" : kN64[g];
            add("movd xmm9," + gn, enc(0x66, {0x0F, 0x6E}, 9, g, false, -1), K::Keep, 128, g, 9, false);
            add("movq xmm0," + gn, enc(0x66, {0x0F, 0x6E}, 0, g, true, -1), K::Keep, 128, g, 0, false);
            add("movd " + gn + ",xmm14", enc(0x66, {0x0F, 0x7E}, 14, g, false, -1), K::Keep, 128, g, 14, false);
            add("movq " + gn + ",xmm1", enc(0x66, {0x0F, 0x7E}, 1, g, true, -1), K::Keep, 128, g, 1, false);
        }
        add("pmovmskb eax,xmm9", enc(0x66, {0x0F, 0xD7}, 0, 9, false, -1), K::Keep, 128, 9, 0, false);
        add("pmovmskb r13d,xmm1", enc(0x66, {0x0F, 0xD7}, 13, 1, false, -1), K::Keep, 128, 1, 13, false);
    }
    // 8-bit xchg / cmpxchg with memory (std::atomic<bool>), then every lockable form with a memory destination again with LOCK.
    for (int r : {1, 11}) {
        bool rex = false;
        add("xchg " + RegName(MEM, 8, false) + "," + RegName(r, 8, r > 7), Enc(8, {0x86}, r, MEM, false, &rex), K::Keep, 8, MEM, r, rex);
        Form* x = add("cmpxchg " + RegName(MEM, 8, false) + "," + RegName(r, 8, r > 7), Enc(8, {0x0F, 0xB0}, r, MEM, false, &rex), K::Arith, 8, MEM, r, rex);
        x->cmpxchg = true;
    }
    {
        static const std::set<std::string> kLockable = {"add", "or", "adc", "sbb", "and", "sub", "xor", "inc", "dec", "not", "neg", "bts", "btr", "btc", "xchg", "cmpxchg"};
        std::vector<Form> locked;
        for (const Form& x : f) {
            const size_t sp = x.name.find(' ');
            if (sp == std::string::npos || !kLockable.count(x.name.substr(0, sp))) continue;
            const std::string dst = x.name.substr(sp + 1, x.name.find(',') - sp - 1);
            if (dst.find("[m]") == std::string::npos) continue;
            locked.push_back(x);
            locked.back().name = "lock " + x.name;
            locked.back().bytes.insert(locked.back().bytes.begin(), 0xF0);
        }
        f.insert(f.end(), locked.begin(), locked.end());
    }
    // xadd 8/16/32/64, register and memory, with and without lock (rm == reg included).
    for (int w : widths) {
        for (auto [r, m] : pairs(w)) {
            bool rex = false;
            auto e = Enc(w, {0x0F, static_cast<uint8_t>(w == 8 ? 0xC0 : 0xC1)}, r, m, f8rex(w, r, m), &rex);
            add("xadd " + RegName(m, w, rex) + "," + RegName(r, w, rex), e, K::Arith, w, m, r, rex);
            if (m == MEM) {
                e.insert(e.begin(), 0xF0);
                add("lock xadd " + RegName(m, w, rex) + "," + RegName(r, w, rex), e, K::Arith, w, m, r, rex);
            }
        }
    }
    // Legacy SSE float arithmetic (translated with the same expressions as the VEX forms).
    {
        auto enc = [](int pfx, uint8_t op, int reg, int rm) {
            std::vector<uint8_t> b;
            if (pfx) b.push_back(static_cast<uint8_t>(pfx));
            uint8_t rex = 0x40;
            if (reg >= 8) rex |= 4;
            if (rm == MEM || rm >= 8) rex |= 1;
            if (rex != 0x40) b.push_back(rex);
            b.push_back(0x0F); b.push_back(op);
            if (rm == MEM) { b.push_back(static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | 7)); Put32(b, kMem); }
            else b.push_back(static_cast<uint8_t>(0xC0 | ((reg & 7) << 3) | (rm & 7)));
            return b;
        };
        const std::pair<uint8_t, const char*> fops[] = {{0x58, "add"}, {0x59, "mul"}, {0x5C, "sub"}, {0x5D, "min"}, {0x5E, "div"}, {0x5F, "max"}};
        const std::pair<int, const char*> sfx[] = {{0, "ps"}, {0x66, "pd"}, {0xF3, "ss"}, {0xF2, "sd"}};
        for (auto [op, nm] : fops)
            for (auto [pfx, sx] : sfx)
                for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 1}, {9, 14}, {1, 1}, {14, MEM}}) {
                    Form* x = add(std::string(nm) + sx + " xmm" + std::to_string(r) + "," + (m == MEM ? std::string("[m]") : "xmm" + std::to_string(m)),
                                  enc(pfx, op, r, m), K::Keep, 128, m, r, false);
                    x->fp = (pfx == 0x66 || pfx == 0xF2) ? 64 : 32;
                }
    }
    // Legacy comiss / ucomiss / comisd / ucomisd and cvtsi2ss / cvtsi2sd.
    {
        auto enc = [](int pfx, uint8_t op, int reg, int rm, bool w) {
            std::vector<uint8_t> b;
            if (pfx) b.push_back(static_cast<uint8_t>(pfx));
            uint8_t rex = 0x40;
            if (w) rex |= 8;
            if (reg >= 8) rex |= 4;
            if (rm == MEM || rm >= 8) rex |= 1;
            if (rex != 0x40) b.push_back(rex);
            b.push_back(0x0F); b.push_back(op);
            if (rm == MEM) { b.push_back(static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | 7)); Put32(b, kMem); }
            else b.push_back(static_cast<uint8_t>(0xC0 | ((reg & 7) << 3) | (rm & 7)));
            return b;
        };
        for (int pfx : {0, 0x66})
            for (uint8_t op : {uint8_t(0x2E), uint8_t(0x2F)})
                for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 1}, {9, 14}, {14, 0}, {1, MEM}}) {
                    Form* x = add(std::string(op == 0x2E ? "ucomis" : "comis") + (pfx ? "d xmm" : "s xmm") + std::to_string(r) + "," +
                                      (m == MEM ? std::string("[m]") : "xmm" + std::to_string(m)),
                                  enc(pfx, op, r, m, false), K::Keep, 128, m, r, false);
                    x->fp = pfx ? 64 : 32;
                }
        for (int pfx : {0xF3, 0xF2})
            for (bool w : {false, true})
                for (auto [r, g] : std::vector<std::pair<int, int>>{{9, 1}, {0, 12}, {14, MEM}}) {
                    Form* x = add(std::string(pfx == 0xF3 ? "cvtsi2ss" : "cvtsi2sd") + (w ? "q xmm" : "l xmm") + std::to_string(r) + "," +
                                      (g == MEM ? std::string("[m]") : std::string(kN64[g])),
                                  enc(pfx, 0x2A, r, g, w), K::Keep, 128, g, r, false);
                    x->fp = pfx == 0xF3 ? 32 : 64;
                }
    }
    // VEX (AVX): three operands, 128 and 256 bits, C5 (2-byte) and C4 (3-byte, VEX.B / VEX.W) prefixes.
    {
        // vvvv: register number, 15 = unused (encoded 1111b, which the CPU reads as register 0; ymm15 is not in the
        // state); rm == MEM: [r15 + kMem].
        auto venc = [](int pp, int map, uint8_t op, int reg, int vvvv, int rm, bool l, bool w, int imm) {
            std::vector<uint8_t> b;
            const bool B = rm == MEM || (rm >= 8 && rm != MEM);
            const int vf = vvvv == 15 ? 15 : (~vvvv & 15);
            const uint8_t tail = static_cast<uint8_t>((w ? 0x80 : 0) | (vf << 3) | (l ? 4 : 0) | (pp & 3));
            if (map == 1 && !B && !w) {
                b.push_back(0xC5);
                b.push_back(static_cast<uint8_t>((reg >= 8 ? 0 : 0x80) | (tail & 0x7F)));
            } else {
                b.push_back(0xC4);
                b.push_back(static_cast<uint8_t>((reg >= 8 ? 0 : 0x80) | 0x40 | (B ? 0 : 0x20) | map));
                b.push_back(tail);
            }
            b.push_back(op);
            if (rm == MEM) { b.push_back(static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | 7)); Put32(b, kMem); }
            else b.push_back(static_cast<uint8_t>(0xC0 | ((reg & 7) << 3) | (rm & 7)));
            if (imm >= 0) b.push_back(static_cast<uint8_t>(imm));
            return b;
        };
        auto xn = [](int x, bool l) { return x == MEM ? std::string("[m]") : std::string(l ? "ymm" : "xmm") + std::to_string(x); };
        const char* ppn[4] = {"", "66 ", "f3 ", "f2 "};
        // Moves: whole register load / store.
        struct Mv { int pp; uint8_t op; const char* n; bool store; };
        const Mv mv[] = {{0, 0x10, "vmovups", false}, {1, 0x10, "vmovupd", false}, {0, 0x28, "vmovaps", false}, {1, 0x28, "vmovapd", false},
                         {1, 0x6F, "vmovdqa", false}, {2, 0x6F, "vmovdqu", false}, {0, 0x11, "vmovups", true}, {1, 0x11, "vmovupd", true},
                         {0, 0x29, "vmovaps", true}, {1, 0x29, "vmovapd", true}, {1, 0x7F, "vmovdqa", true}, {2, 0x7F, "vmovdqu", true}};
        const std::vector<std::pair<int, int>> mp = {{0, 1}, {9, 14}, {14, 0}, {1, 9}, {0, MEM}, {9, MEM}};
        for (const Mv& o : mv)
            for (bool l : {false, true})
                for (auto [r, m] : mp) {
                    const std::string ops = o.store ? xn(m, l) + "," + xn(r, l) : xn(r, l) + "," + xn(m, l);
                    add(std::string(o.n) + " " + ops, venc(o.pp, 1, o.op, r, 15, m, l, false, -1), K::Keep, 128, m, r, false);
                }
        // vmovss / vmovsd: register forms merge with vvvv; memory forms load (zero the rest) or store. VEX.L ignored.
        for (int pp : {2, 3}) {
            const char* n = pp == 2 ? "vmovss" : "vmovsd";
            for (uint8_t op : {uint8_t(0x10), uint8_t(0x11)}) {
                for (auto [r, v, m] : std::vector<std::tuple<int, int, int>>{{0, 1, 9}, {9, 14, 0}, {14, 9, 14}, {1, 1, 1}, {0, 15, MEM}, {9, 15, MEM}})
                    for (bool l : {false, true}) {
                        if (l && m == MEM && r == 9) continue;
                        add(std::string(n) + (op == 0x11 ? " st" : " ld") + (l ? ".L1 " : " ") + xn(r, false) + "," + xn(v, false) + "," + xn(m, false),
                            venc(pp, 1, op, r, v, m, l, false, -1), K::Keep, 128, m, r, false);
                    }
            }
        }
        // Binary operations: dst = op(vvvv, r/m).
        struct Bo { int pp; int map; uint8_t op; const char* n; bool wide; int fp; bool imm; };
        std::vector<Bo> bo = {
            {0, 1, 0x54, "vandps", true, 0, false}, {1, 1, 0x54, "vandpd", true, 0, false}, {0, 1, 0x55, "vandnps", true, 0, false},
            {1, 1, 0x55, "vandnpd", true, 0, false}, {0, 1, 0x56, "vorps", true, 0, false}, {1, 1, 0x56, "vorpd", true, 0, false},
            {0, 1, 0x57, "vxorps", true, 0, false}, {1, 1, 0x57, "vxorpd", true, 0, false},
            {1, 1, 0xEF, "vpxor", true, 0, false}, {1, 1, 0xDB, "vpand", true, 0, false}, {1, 1, 0xDF, "vpandn", true, 0, false},
            {1, 1, 0xEB, "vpor", true, 0, false},
            {1, 1, 0xD4, "vpaddq", false, 0, false}, {1, 1, 0xFE, "vpaddd", false, 0, false}, {1, 1, 0xFD, "vpaddw", false, 0, false},
            {1, 1, 0xFC, "vpaddb", false, 0, false}, {1, 1, 0xFB, "vpsubq", false, 0, false}, {1, 1, 0xFA, "vpsubd", false, 0, false},
            {1, 1, 0xF9, "vpsubw", false, 0, false}, {1, 1, 0xF8, "vpsubb", false, 0, false}, {1, 1, 0xF4, "vpmuludq", false, 0, false},
            {1, 1, 0x74, "vpcmpeqb", false, 0, false}, {1, 1, 0x75, "vpcmpeqw", false, 0, false}, {1, 1, 0x76, "vpcmpeqd", false, 0, false},
            {1, 1, 0x60, "vpunpcklbw", false, 0, false}, {1, 1, 0x68, "vpunpckhbw", false, 0, false}, {1, 1, 0x61, "vpunpcklwd", false, 0, false},
            {1, 1, 0x69, "vpunpckhwd", false, 0, false}, {1, 1, 0x62, "vpunpckldq", false, 0, false}, {1, 1, 0x6A, "vpunpckhdq", false, 0, false},
            {1, 1, 0x6C, "vpunpcklqdq", false, 0, false}, {1, 1, 0x6D, "vpunpckhqdq", false, 0, false}, {1, 2, 0x00, "vpshufb", false, 0, false},
        };
        const std::pair<uint8_t, const char*> fops[] = {{0x58, "vadd"}, {0x59, "vmul"}, {0x5C, "vsub"}, {0x5D, "vmin"}, {0x5E, "vdiv"}, {0x5F, "vmax"}};
        for (auto [op, nm] : fops) {
            bo.push_back({0, 1, op, nullptr, true, 32, false});
            bo.back().n = nm;
            bo.push_back({1, 1, op, nm, true, 64, false});
            bo.push_back({2, 1, op, nm, false, 32, false});
            bo.push_back({3, 1, op, nm, false, 64, false});
        }
        const std::vector<std::tuple<int, int, int>> tri = {{9, 1, 14}, {0, 14, 1}, {14, 0, 0}, {1, 9, MEM}, {0, 0, MEM}};
        for (const Bo& o : bo) {
            std::string n = o.n;
            if (o.fp) n += o.pp == 0 ? "ps" : o.pp == 1 ? "pd" : o.pp == 2 ? "ss" : "sd";
            const bool scalar = o.pp >= 2 && o.fp;
            for (bool l : {false, true}) {
                if (l && !o.wide && !scalar) continue;
                for (auto [r, v, m] : tri) {
                    if (l && scalar && m != MEM) continue; // VEX.L ignored: one memory form per scalar op
                    Form* x = add(n + (l && scalar ? ".L1 " : " ") + xn(r, l) + "," + xn(v, l) + "," + xn(m, l),
                                  venc(o.pp, o.map, o.op, r, v, m, l, false, -1), K::Keep, 128, m, r, false);
                    x->fp = o.fp;
                }
            }
        }
        // Immediates: vshufps / vshufpd (128 and 256), vpshufd, vblend*, vpalignr (128).
        for (int im : {0x00, 0x1B, 0x4E, 0xB1, 0xE4, 0xFF, 0x05, 0x0A}) {
            char h[8]; std::snprintf(h, sizeof h, "%#x", im);
            for (bool l : {false, true}) {
                add(std::string("vshufps ") + xn(14, l) + "," + xn(0, l) + "," + xn(9, l) + "," + h, venc(0, 1, 0xC6, 14, 0, 9, l, false, im), K::Keep, 128, 9, 14, false);
                add(std::string("vshufps ") + xn(1, l) + "," + xn(9, l) + ",[m]," + h, venc(0, 1, 0xC6, 1, 9, MEM, l, false, im), K::Keep, 128, MEM, 1, false);
                add(std::string("vshufpd ") + xn(0, l) + "," + xn(1, l) + "," + xn(14, l) + "," + h, venc(1, 1, 0xC6, 0, 1, 14, l, false, im & 15), K::Keep, 128, 14, 0, false);
                add(std::string("vshufpd ") + xn(9, l) + "," + xn(0, l) + ",[m]," + h, venc(1, 1, 0xC6, 9, 0, MEM, l, false, im & 15), K::Keep, 128, MEM, 9, false);
            }
            add(std::string("vpshufd xmm9,xmm1,") + h, venc(1, 1, 0x70, 9, 15, 1, false, false, im), K::Keep, 128, 1, 9, false);
            add(std::string("vpshufd xmm0,[m],") + h, venc(1, 1, 0x70, 0, 15, MEM, false, false, im), K::Keep, 128, MEM, 0, false);
            for (int pp : {2, 3}) add(std::string(pp == 2 ? "vpshufhw" : "vpshuflw") + " xmm9,xmm1," + h, venc(pp, 1, 0x70, 9, 15, 1, false, false, im), K::Keep, 128, 1, 9, false);
            add(std::string("vpblendw xmm9,xmm14,xmm1,") + h, venc(1, 3, 0x0E, 9, 14, 1, false, false, im), K::Keep, 128, 1, 9, false);
            add(std::string("vblendps xmm0,xmm1,[m],") + h, venc(1, 3, 0x0C, 0, 1, MEM, false, false, im & 15), K::Keep, 128, MEM, 0, false);
            add(std::string("vblendpd xmm14,xmm9,xmm0,") + h, venc(1, 3, 0x0D, 14, 9, 0, false, false, im & 3), K::Keep, 128, 0, 14, false);
        }
        for (int im : {1, 4, 15, 16, 17, 31, 32, 40}) {
            char h[8]; std::snprintf(h, sizeof h, "%d", im);
            add(std::string("vpalignr xmm9,xmm0,xmm1,") + h, venc(1, 3, 0x0F, 9, 0, 1, false, false, im), K::Keep, 128, 1, 9, false);
            add(std::string("vpalignr xmm0,xmm14,[m],") + h, venc(1, 3, 0x0F, 0, 14, MEM, false, false, im), K::Keep, 128, MEM, 0, false);
        }
        // Shifts by immediate: destination vvvv, source r/m.
        for (int op : {0xD1, 0xD2, 0xD3, 0xE1, 0xE2, 0xF1, 0xF2, 0xF3}) // count 0..127
            for (int cut : {60, 57}) {
                std::vector<uint8_t> b = venc(1, 1, 0x73, 2, 1, 1, false, false, cut); // vpsrlq xmm1, xmm1, cut
                const std::vector<uint8_t> o = venc(1, 1, op, 9, 14, 1, false, false, -1);
                b.insert(b.end(), o.begin(), o.end());
                add("vpshift " + std::to_string(op) + " xmm9,xmm14,xmm1 (count>>" + std::to_string(cut) + ")", b, K::Keep, 128, 1, 9, false);
            }
        const struct { uint8_t op; int ext; const char* n; } vsh[] = {
            {0x71, 2, "vpsrlw"}, {0x71, 4, "vpsraw"}, {0x71, 6, "vpsllw"}, {0x72, 2, "vpsrld"}, {0x72, 4, "vpsrad"}, {0x72, 6, "vpslld"},
            {0x73, 2, "vpsrlq"}, {0x73, 6, "vpsllq"}, {0x73, 3, "vpsrldq"}, {0x73, 7, "vpslldq"}};
        for (const auto& x : vsh)
            for (int im : {0, 1, 8, 15, 16, 31, 32, 63, 64, 200})
                for (auto [v, m] : std::vector<std::pair<int, int>>{{9, 1}, {0, 14}, {1, 1}}) {
                    char nm[64]; std::snprintf(nm, sizeof nm, "%s xmm%d,xmm%d,%d", x.n, v, m, im);
                    add(nm, venc(1, 1, x.op, x.ext, v, m, false, false, im), K::Keep, 128, m, -1, false);
                }
        // vmovd / vmovq with general registers and memory, vmovq xmm forms, vpmovmskb.
        for (int g : {1, 12, MEM}) {
            const std::string gn = g == MEM ? "[m]" : kN64[g];
            add("vmovd xmm9," + gn, venc(1, 1, 0x6E, 9, 15, g, false, false, -1), K::Keep, 128, g, 9, false);
            add("vmovq xmm0," + gn, venc(1, 1, 0x6E, 0, 15, g, false, true, -1), K::Keep, 128, g, 0, false);
            add("vmovd " + gn + ",xmm14", venc(1, 1, 0x7E, 14, 15, g, false, false, -1), K::Keep, 128, g, 14, false);
            add("vmovq " + gn + ",xmm1", venc(1, 1, 0x7E, 1, 15, g, false, true, -1), K::Keep, 128, g, 1, false);
        }
        for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 1}, {9, 14}, {14, MEM}}) {
            add("vmovq(f3 7e) " + xn(r, false) + "," + xn(m, false), venc(2, 1, 0x7E, r, 15, m, false, false, -1), K::Keep, 128, m, r, false);
            add("vmovq(66 d6) " + xn(m, false) + "," + xn(r, false), venc(1, 1, 0xD6, r, 15, m, false, false, -1), K::Keep, 128, m, r, false);
        }
        add("vpmovmskb eax,xmm9", venc(1, 1, 0xD7, 0, 15, 9, false, false, -1), K::Keep, 128, 9, 0, false);
        add("vpmovmskb r13d,xmm1", venc(1, 1, 0xD7, 13, 15, 1, false, false, -1), K::Keep, 128, 1, 13, false);
        // vcvtsi2ss / vcvtsi2sd (VEX.W: 64-bit source).
        for (int pp : {2, 3})
            for (bool w : {false, true})
                for (auto [r, v, g] : std::vector<std::tuple<int, int, int>>{{9, 1, 1}, {0, 14, 12}, {14, 0, MEM}}) {
                    const std::string gn = g == MEM ? "[m]" : kN64[g];
                    Form* x = add(std::string(pp == 2 ? "vcvtsi2ss" : "vcvtsi2sd") + (w ? "q " : "l ") + xn(r, false) + "," + xn(v, false) + "," + gn,
                                  venc(pp, 1, 0x2A, r, v, g, false, w, -1), K::Keep, 128, g, r, false);
                    x->fp = pp == 2 ? 32 : 64;
                }
        // vcomiss / vucomiss / vcomisd / vucomisd: ModRM.reg against r/m (vvvv reserved), VEX.L ignored.
        for (int pp : {0, 1})
            for (uint8_t op : {uint8_t(0x2E), uint8_t(0x2F)})
                for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 1}, {9, 14}, {14, 0}, {1, MEM}, {9, MEM}})
                    add(std::string(op == 0x2E ? "vucomis" : "vcomis") + (pp ? "d " : "s ") + xn(r, false) + "," + xn(m, false),
                        venc(pp, 1, op, r, 15, m, false, false, -1), K::Keep, 128, m, r, false)->fp = pp ? 64 : 32;
        for (int pp : {2, 3})
            for (bool w : {false, true})
                for (auto [g, m] : std::vector<std::pair<int, int>>{{1, 0}, {12, 14}, {0, MEM}})
                    add(std::string(pp == 2 ? "vcvttss2si " : "vcvttsd2si ") + RegName(g, w ? 64 : 32, false) + "," + xn(m, false),
                        venc(pp, 1, 0x2C, g, 15, m, false, w, -1), K::Keep, 128, m, g, false)->fp = pp == 2 ? 32 : 64;
        // Three operands; `two`: no first source (vvvv = 1111b). l: 0 = 128 only, 1 = also 256.
        struct Vo { int pp; int map; uint8_t op; const char* n; int fp; int imm; bool l; bool two; };
        std::vector<Vo> vo = {
            {0, 1, 0x14, "vunpcklps", 0, -1, true, false}, {0, 1, 0x15, "vunpckhps", 0, -1, true, false}, {1, 1, 0x14, "vunpcklpd", 0, -1, true, false},
            {1, 1, 0x15, "vunpckhpd", 0, -1, true, false}, {0, 1, 0x16, "vmovlhps", 0, -1, false, false}, {0, 1, 0x12, "vmovhlps", 0, -1, false, false},
            {2, 1, 0x12, "vmovsldup", 0, -1, true, true}, {2, 1, 0x16, "vmovshdup", 0, -1, true, true}, {3, 1, 0x12, "vmovddup", 0, -1, false, true},
            {3, 1, 0x7C, "vhaddps", 32, -1, true, false}, {1, 1, 0x7C, "vhaddpd", 64, -1, true, false}, {0, 1, 0x51, "vsqrtps", 32, -1, true, true},
            {1, 1, 0x51, "vsqrtpd", 64, -1, true, true}, {2, 1, 0x51, "vsqrtss", 32, -1, false, false}, {3, 1, 0x51, "vsqrtsd", 64, -1, false, false},
            {2, 1, 0x5A, "vcvtss2sd", 32, -1, false, false}, {3, 1, 0x5A, "vcvtsd2ss", 64, -1, false, false}, {0, 1, 0x5A, "vcvtps2pd", 32, -1, false, true},
            {1, 1, 0x5A, "vcvtpd2ps", 64, -1, false, true}, {0, 1, 0x5B, "vcvtdq2ps", 0, -1, true, true}, {2, 1, 0x5B, "vcvttps2dq", 32, -1, true, true},
            {2, 1, 0xE6, "vcvtdq2pd", 0, -1, false, true}, {1, 2, 0x39, "vpminsd", 0, -1, false, false}, {1, 2, 0x3D, "vpmaxsd", 0, -1, false, false},
            {1, 2, 0x40, "vpmulld", 0, -1, false, false}, {1, 2, 0x18, "vbroadcastss", 0, -1, true, true},
        };
        for (const Vo& o : std::vector<Vo>{
                 {0, 1, 0x52, "vrsqrtps", 32, -1, true, true}, {2, 1, 0x52, "vrsqrtss", 32, -1, false, false}, {0, 1, 0x53, "vrcpps", 32, -1, true, true},
                 {2, 1, 0x53, "vrcpss", 32, -1, false, false}, {1, 1, 0xE6, "vcvttpd2dq", 64, -1, true, true}, {1, 2, 0x2B, "vpackusdw", 0, -1, false, false},
                 {1, 1, 0x63, "vpacksswb", 0, -1, false, false}, {1, 1, 0x67, "vpackuswb", 0, -1, false, false}, {1, 1, 0x6B, "vpackssdw", 0, -1, false, false},
                 {1, 1, 0xE4, "vpmulhuw", 0, -1, false, false},
                 {1, 1, 0xDC, "vpaddusb", 0, -1, false, false}, {1, 1, 0xDD, "vpaddusw", 0, -1, false, false}, {1, 1, 0xD9, "vpsubusw", 0, -1, false, false},
                 {1, 1, 0xE9, "vpsubsw", 0, -1, false, false}, {1, 1, 0xED, "vpaddsw", 0, -1, false, false}, {3, 1, 0xD0, "vaddsubps", 32, -1, true, false},
                 {1, 1, 0xD0, "vaddsubpd", 64, -1, true, false}, {1, 1, 0x5B, "vcvtps2dq", 32, -1, true, true}, {3, 1, 0xE6, "vcvtpd2dq", 64, -1, true, true}})
            vo.push_back(o);
        for (int im : {0x00, 0x01, 0x20, 0x31, 0x13, 0x02, 0x80, 0x08, 0xFF, 0x21}) {
            if (im < 0x80) vo.push_back({1, 3, 0x0C, "vblendps", 0, im, true, false});
            vo.push_back({1, 3, 0x0C, "vblendps", 0, im ^ 0xA5, true, false});
            vo.push_back({1, 3, 0x0D, "vblendpd", 0, im & 15, true, false});
        }
        for (int im : {0x00, 0x01, 0x20, 0x31, 0x13, 0x02, 0x80, 0x08, 0x21, 0x30})
            for (int m : {1, MEM}) add("vperm2f128 ymm9,ymm14," + xn(m, true) + "," + std::to_string(im), venc(1, 3, 0x06, 9, 14, m, true, false, im), K::Keep, 128, m, 9, false);
        for (uint8_t op : {uint8_t(0x2C), uint8_t(0x2D), uint8_t(0x2E), uint8_t(0x2F)})
            for (bool l : {false, true})
                for (int x : {0, 9})
                    add(std::string(op < 0x2E ? "vmaskmov load " : "vmaskmov store ") + (op & 1 ? "pd " : "ps ") + xn(x, l), venc(1, 2, op, x, 14, MEM, l, false, -1), K::Keep, 128, MEM, x, false);
        for (int im : {0x7F, 0x71, 0xF1, 0xFF, 0x00, 0x5A, 0xC6}) {
            vo.push_back({1, 3, 0x40, "vdpps", 32, im, true, false});
            vo.push_back({1, 3, 0x41, "vdppd", 64, im, false, false});
        }
        for (int im : {0, 1, 2, 3, 4, 9}) {
            vo.push_back({1, 3, 0x08, "vroundps", 32, im, true, true});
            vo.push_back({1, 3, 0x09, "vroundpd", 64, im, true, true});
            vo.push_back({1, 3, 0x0A, "vroundss", 32, im, false, false});
            vo.push_back({1, 3, 0x0B, "vroundsd", 64, im, false, false});
        }
        for (int pp : {0, 1})
            for (bool l : {false, true})
                for (auto [g, m] : std::vector<std::pair<int, int>>{{1, 0}, {12, 14}, {0, 9}})
                    add(std::string("vmovmskp") + (pp ? "d " : "s ") + RegName(g, 32, false) + "," + xn(m, l), venc(pp, 1, 0x50, g, 15, m, l, false, -1), K::Keep, 128, m, g, false);
        for (int im : {0, 1, 2, 3, 7, 13}) {
            const std::string i = "," + std::to_string(im);
            for (auto [x, g] : std::vector<std::pair<int, int>>{{0, 1}, {9, 12}, {14, MEM}}) {
                const std::string gn = g == MEM ? "[m]" : kN64[g];
                const struct { uint8_t op; bool w; const char* n; } ex[] = {{0x14, false, "b"}, {0x15, false, "w"}, {0x16, false, "d"}, {0x16, true, "q"}, {0x17, false, "ps"}};
                for (const auto& o : ex)
                    add(std::string(o.op == 0x17 ? "vextract" : "vpextr") + o.n + " " + gn + "," + xn(x, false) + i, venc(1, 3, o.op, x, 15, g, false, o.w, im), K::Keep, 128, g, x, false);
                const struct { int map; uint8_t op; bool w; const char* n; } in[] = {{3, 0x20, false, "b"}, {1, 0xC4, false, "w"}, {3, 0x22, false, "d"}, {3, 0x22, true, "q"}};
                for (const auto& o : in)
                    add(std::string("vpinsr") + o.n + " " + xn(x, false) + ",xmm1," + gn + i, venc(1, o.map, o.op, x, 1, g, false, o.w, im), K::Keep, 128, g, x, false);
                if (g != MEM) add("vpextrw(c5) " + gn + "," + xn(x, false) + i, venc(1, 1, 0xC5, g, 15, x, false, false, im), K::Keep, 128, x, g, false);
            }
        }
        for (int x : {0, 9}) { // 128 bits only: 32 bytes need a 32-byte aligned [m]
            add("vmovntps [m]," + xn(x, false), venc(0, 1, 0x2B, x, 15, MEM, false, false, -1), K::Keep, 128, MEM, x, false);
            add("vmovntpd [m]," + xn(x, false), venc(1, 1, 0x2B, x, 15, MEM, false, false, -1), K::Keep, 128, MEM, x, false);
            add("vmovntdq [m]," + xn(x, false), venc(1, 1, 0xE7, x, 15, MEM, false, false, -1), K::Keep, 128, MEM, x, false);
            add("vbroadcastsd " + xn(x, true) + ",[m]", venc(1, 2, 0x19, x, 15, MEM, true, false, -1), K::Keep, 128, MEM, x, false);
            add("vbroadcastf128 " + xn(x, true) + ",[m]", venc(1, 2, 0x1A, x, 15, MEM, true, false, -1), K::Keep, 128, MEM, x, false);
        }
        for (bool l : {false, true})
            for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 1}, {9, 14}, {1, 1}, {9, MEM}})
                add("vptest " + xn(r, l) + "," + xn(m, l), venc(1, 2, 0x17, r, 15, m, l, false, -1), K::Ptest, 128, m, r, false);
        // The whole table of rcpps and rsqrtps (4,096 inputs each), 8 lanes per state.
        for (uint8_t op : {uint8_t(0x53), uint8_t(0x52)})
            for (int k = 0; k < 12; ++k)
                add(std::string(op == 0x52 ? "vrsqrtps" : "vrcpps") + " ymm0,ymm1 table " + std::to_string(k), venc(0, 1, op, 0, 15, 1, true, false, -1), K::Keep, 128, 1, 0, false)->sweep = true;
        for (int p = 0; p < 16; ++p) {
            vo.push_back({0, 1, 0xC2, "vcmpps", 32, p, true, false});
            vo.push_back({1, 1, 0xC2, "vcmppd", 64, p, true, false});
            vo.push_back({2, 1, 0xC2, "vcmpss", 32, p, false, false});
            vo.push_back({3, 1, 0xC2, "vcmpsd", 64, p, false, false});
        }
        for (int im : {0x00, 0x10, 0x1D, 0x62, 0xA8, 0xFF}) {
            vo.push_back({1, 3, 0x21, "vinsertps", 0, im, false, false});
            vo.push_back({1, 3, 0x04, "vpermilps", 0, im, true, true});
        }
        for (int k : {0x00, 0x10, 0x90, 0xE0}) { // mask register: xmm0, 1, 9, 14
            vo.push_back({1, 3, 0x4A, "vblendvps", 0, k, true, false});
            vo.push_back({1, 3, 0x4B, "vblendvpd", 0, k, true, false});
            vo.push_back({1, 3, 0x4C, "vpblendvb", 0, k, false, false});
        }
        for (const Vo& o : vo)
            for (bool l : {false, true}) {
                if (l && !o.l) continue;
                for (auto [r, v, m] : tri) {
                    if (o.op == 0x18 && m != MEM && l) continue; // AVX2 register form
                    add(std::string(o.n) + " " + xn(r, l) + "," + (o.two ? "" : xn(v, l) + ",") + xn(m, l) + (o.imm >= 0 ? "," + std::to_string(o.imm) : ""),
                        venc(o.pp, o.map, o.op, r, o.two ? 15 : v, m, l, false, o.imm), K::Keep, 128, m, r, false)->fp = o.fp;
                }
            }
        for (int im : {0, 1}) {
            for (auto [r, v, m] : tri)
                add("vinsertf128 " + xn(r, true) + "," + xn(v, true) + "," + xn(m, false) + "," + std::to_string(im), venc(1, 3, 0x18, r, v, m, true, false, im),
                    K::Keep, 128, m, r, false);
            for (auto [r, m] : std::vector<std::pair<int, int>>{{0, 1}, {9, 14}, {14, MEM}, {1, 1}})
                add("vextractf128 " + xn(m, false) + "," + xn(r, true) + "," + std::to_string(im), venc(1, 3, 0x19, r, 15, m, true, false, im), K::Keep, 128, m, r, false);
        }
        add("vzeroupper", {0xC5, 0xF8, 0x77}, K::Keep, 128, -1, -1, false);
        add("vzeroall", {0xC5, 0xFC, 0x77}, K::Keep, 128, -1, -1, false);
        // FMA3: 132 / 213 / 231, the ten operations, ps / pd / ss / sd.
        static const char* const kFma[10] = {"fmaddsub", "fmsubadd", "fmadd", "fmadd", "fmsub", "fmsub", "fnmadd", "fnmadd", "fnmsub", "fnmsub"};
        for (int form : {0x90, 0xA0, 0xB0})
            for (int o = 6; o < 16; ++o)
                for (bool w : {false, true})
                    for (bool l : {false, true}) {
                        const bool scalar = o >= 9 && (o & 1);
                        if (scalar && l) continue;
                        for (auto [r, v, m] : tri)
                            add(std::string("v") + kFma[o - 6] + (form == 0x90 ? "132" : form == 0xA0 ? "213" : "231") + (scalar ? "s" : "p") + (w ? "d " : "s ") + xn(r, l) + "," + xn(v, l) + "," + xn(m, l),
                                venc(1, 2, static_cast<uint8_t>(form | o), r, v, m, l, w, -1), K::Keep, 128, m, r, false)->fp = w ? 64 : 32;
                    }
        (void)ppn;
    }
    // Programs: what the module keeps from one instruction to the next (registers and flags in locals, one window check for
    // several accesses) shows only in sequences. Random forms of the above whose flags are defined, with other displacements
    // of [m], forward jumps over some, and pieces with pointers of any alignment, the stack and loops.
    {
        uint64_t seed = 0xA0761D6478BD642Full;
        auto rnd = [&](uint64_t n) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return (seed >> 11) % n; };
        std::vector<size_t> pool;
        for (size_t i = 0; i < f.size(); ++i) {
            const Form& x = f[i];
            if ((x.k != K::Arith && x.k != K::Logic && x.k != K::Keep) || x.cmpxchg || x.bt_mem_reg || x.sweep) continue;
            if (x.name.find("lahf") != std::string::npos || x.name.find("pushf") != std::string::npos) continue; // they show AF
            pool.push_back(i);
        }
        auto put = [](std::vector<uint8_t>& b, std::initializer_list<int> v) { for (int x : v) b.push_back(static_cast<uint8_t>(x)); };
        auto item = [&]() {
            std::vector<uint8_t> b;
            const int kind = static_cast<int>(rnd(10));
            if (kind < 6) {
                const Form& x = f[pool[rnd(pool.size())]];
                b = x.bytes;
                size_t at = 0;
                int hits = 0;
                for (size_t i = 0; i + 4 <= b.size(); ++i) if (b[i] == kMem && !b[i + 1] && !b[i + 2] && !b[i + 3]) at = i, ++hits;
                if (hits == 1 && x.w <= 64) b[at] = static_cast<uint8_t>(kMem + (rnd(2) ? 8 * rnd(4) : rnd(25)));
            } else if (kind < 8) { // a pointer in r14 or rbx, accesses through it, and the pointer gone at the end
                const bool r14 = rnd(2);
                const int off = static_cast<int>(rnd(2) ? 0 : rnd(9)), rm = r14 ? 6 : 3, B = r14 ? 1 : 0;
                put(b, {0x49 | (r14 ? 4 : 0), 0x8D, 0x80 | (rm << 3) | 7});
                Put32(b, kMem + static_cast<uint32_t>(off));
                for (uint64_t k = 2 + rnd(6); k; --k) {
                    const int way = static_cast<int>(rnd(5)), size = way == 4 ? 16 : 1 << way;
                    const int d = size * static_cast<int>(rnd(static_cast<uint64_t>((24 - off) / size + (24 - off < size ? 1 : 0))));
                    const bool store = rnd(2);
                    if (way == 4) { if (d + off <= 16) put(b, {0x44 | B, 0x0F, store ? 0x11 : 0x10, 0x48 | rm, d}); continue; } // xmm9
                    const int reg = std::vector<int>{0, 2, 9, 5}[rnd(4)];
                    if (way == 1) put(b, {0x66});
                    put(b, {0x40 | (way == 3 ? 8 : 0) | (reg > 7 ? 4 : 0) | B, (store ? 0x88 : 0x8A) + (way ? 1 : 0), 0x40 | ((reg & 7) << 3) | rm, d});
                    if (rnd(6) == 0) put(b, {0x66, 0x90});
                }
                if (r14) put(b, {0x4D, 0x31, 0xF6}); else put(b, {0x48, 0x31, 0xDB}); // xor: the address differs between the engines
            } else if (kind == 8) { // the stack
                put(b, {0x50, 0x52, 0x48, 0x8B, 0x4C, 0x24, 0x08});               // push rax, push rdx, mov rcx, [rsp + 8]
                put(b, {0x4C, 0x89, 0x0C, 0x24, 0x48, 0x83, 0xEC, 0x20});         // mov [rsp], r9; sub rsp, 32
                put(b, {0x0F, 0x11, 0x4C, 0x24, 0x10, 0x44, 0x89, 0x54, 0x24, 0x08}); // movups [rsp + 16], xmm1; mov [rsp + 8], r10d
                put(b, {0x44, 0x0F, 0x10, 0x74, 0x24, 0x10, 0x8B, 0x6C, 0x24, 0x08}); // movups xmm14, [rsp + 16]; mov ebp, [rsp + 8]
                put(b, {0x48, 0x83, 0xC4, 0x20, 0x41, 0x58, 0x5E, 0x48, 0x09, 0xC1}); // add rsp, 32; pop r8; pop rsi; or rcx, rax (flags that do not come from an address)
            } else { // a loop with a pointer that moves by 4
                put(b, {0x4D, 0x8D, 0xB7});
                Put32(b, kMem);
                put(b, {0xB9, 3, 0, 0, 0});
                put(b, {0x49, 0x8B, 0x16, 0x49, 0x31, 0x56, 0x08, 0x49, 0x83, 0xC6, 0x04, 0xFF, 0xC9, 0x75, 0xF1}); // mov rdx, [r14]; xor [r14 + 8], rdx; add r14, 4; dec ecx; jnz
                put(b, {0x4D, 0x31, 0xF6});
            }
            return b;
        };
        for (int n = 0; n < 600; ++n) {
            std::vector<uint8_t> b;
            for (uint64_t k = 3 + rnd(16); k; --k) {
                std::vector<uint8_t> one = item();
                if (rnd(4) == 0) {
                    for (uint64_t j = rnd(3); j; --j) { const std::vector<uint8_t> more = item(); one.insert(one.end(), more.begin(), more.end()); }
                    int cc = static_cast<int>(rnd(16));
                    if (one.size() < 128) { b.push_back(static_cast<uint8_t>(0x70 | cc)); b.push_back(static_cast<uint8_t>(one.size())); }
                }
                b.insert(b.end(), one.begin(), one.end());
            }
            put(b, {0x48, 0x01, 0xD0}); // add rax, rdx: every flag defined
            add("program " + std::to_string(n), b, K::Arith, 64, 0, 2, true);
        }
    }
    return f;
}

// ---- operands on a state ----
uint64_t Mask(int w) { return w == 64 ? ~0ull : (1ull << w) - 1; }
uint64_t GetOp(const St& s, int code, int w, bool rex) {
    if (code == MEM) return s.m[0] & Mask(w);
    if (w == 8 && !rex && code >= 4 && code < 8) return (s.r[RegIdx(code - 4)] >> 8) & 0xFF;
    return s.r[RegIdx(code)] & Mask(w);
}
void SetOp(St& s, int code, int w, bool rex, uint64_t v) {
    v &= Mask(w);
    if (code == MEM) { s.m[0] = (s.m[0] & ~Mask(w)) | v; return; }
    if (w == 8 && !rex && code >= 4 && code < 8) { uint64_t& r = s.r[RegIdx(code - 4)]; r = (r & ~0xFF00ull) | (v << 8); return; }
    uint64_t& r = s.r[RegIdx(code)];
    r = (r & ~Mask(w)) | v;
}
int64_t Sext(uint64_t v, int w) { return w == 64 ? static_cast<int64_t>(v) : static_cast<int64_t>(v << (64 - w)) >> (64 - w); }

St MakeState(const Form& f) {
    St s;
    for (auto& r : s.r) r = Interesting();
    for (auto& m : s.m) m = Interesting();
    for (auto& x : s.x) x = Interesting();
    if (f.fp) { // lanes of the vector registers and of [m]: special values half of the time
        static const uint32_t sf[] = {0, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFC00000u,
                                      0x7FA00001u, 0xFF812345u, 0x00000001u, 0x807FFFFFu, 0x7F7FFFFFu, 0x00800000u, 0x7FC12345u};
        static const uint64_t sd[] = {0, 0x8000000000000000ull, 0x3FF0000000000000ull, 0xBFF0000000000000ull, 0x7FF0000000000000ull,
                                      0xFFF0000000000000ull, 0x7FF8000000000000ull, 0xFFF8000000000000ull, 0x7FF4000000000001ull,
                                      0xFFF0000012345678ull, 0x0000000000000001ull, 0x800FFFFFFFFFFFFFull, 0x7FEFFFFFFFFFFFFFull,
                                      0x0010000000000000ull, 0x7FF8000012345678ull};
        auto fill = [&](uint64_t* q, int n) {
            for (int i = 0; i < n; ++i) {
                if (f.fp == 64) { if (Rand() & 1) q[i] = sd[Rand() % (sizeof sd / sizeof sd[0])]; continue; }
                for (int h = 0; h < 2; ++h) {
                    if (!(Rand() & 1)) continue;
                    const uint64_t v = sf[Rand() % (sizeof sf / sizeof sf[0])];
                    q[i] = (q[i] & ~(0xFFFFFFFFull << (32 * h))) | (v << (32 * h));
                }
            }
        };
        fill(s.x, 4 * kNX);
        fill(s.m, 4);
    }
    if (f.sweep) { // exponents 126 and 127, 2,048 steps of 12 bits each, any bits below a step
        static uint32_t at = 0;
        for (int i = 0; i < 4 * kNX; ++i) {
            auto lane = [&](uint32_t h) { return uint64_t{0x3F000000u + (((at + h) % 4096) << 12) + (static_cast<uint32_t>(Rand()) & 0xFFF)}; };
            const uint32_t h = static_cast<uint32_t>(i % 4) * 2;
            s.x[i] = lane(h) | lane(h + 1) << 32;
        }
        at += 8;
    }
    s.fl = Rand() & ALL;
    if (f.k == K::Div || f.k == K::IDiv) {
        const int w = f.w;
        uint64_t d = GetOp(s, f.rm, w, f.rex);
        const int hi = w == 8 ? 4 : 2; // ah (no REX) or rdx
        const bool hi_rex = false;
        if (f.k == K::Div) {
            if (!d) { d = 1 + (Rand() % 77); SetOp(s, f.rm, w, f.rex, d); }
            const uint64_t lo = w == 8 ? 0 : 0;
            (void)lo;
            if (w == 8) SetOp(s, 4, 8, false, GetOp(s, 4, 8, false) % d);
            else SetOp(s, hi, w, hi_rex, GetOp(s, hi, w, hi_rex) % d);
        } else {
            if (!d || Sext(d, w) == -1) { d = 3 + (Rand() % 50); SetOp(s, f.rm, w, f.rex, d); }
            const uint64_t lo = GetOp(s, 0, w, false);
            const uint64_t h = Sext(lo, w) < 0 ? Mask(w) : 0;
            if (w == 8) SetOp(s, 4, 8, false, h); else SetOp(s, 2, w, false, h);
        }
    }
    if ((f.k == K::Shift || f.k == K::Shd) && f.cnt < 0) s.r[RegIdx(1)] = (s.r[RegIdx(1)] & ~0xFFull) | (Rand() % 70);
    if (f.bt_mem_reg) SetOp(s, f.reg, f.w, f.rex, Rand() % 256);
    if (f.cmpxchg && (Rand() & 1)) SetOp(s, 0, f.w, false, GetOp(s, f.rm, f.w, f.rex));
    return s;
}

uint64_t FlagMask(const Form& f, const St& in) {
    switch (f.k) {
        case K::Arith:
            if (f.cmpxchg && GetOp(in, 0, f.w, false) != GetOp(in, f.rm, f.w, f.rex)) return ZF; // see x86_certify / docs/sintomas.md
            return ALL;
        case K::Keep: return ALL;
        case K::Logic: return ALL & ~AF;
        case K::Mul: return CF | OF;
        case K::Div: case K::IDiv: return 0;
        case K::Bt: return CF;
        case K::Bsf: return ZF;
        case K::Ptest: return ZF | CF; // the others are cleared (Intel SDM, PTEST); Rosetta leaves them as they were
        case K::Shift: case K::Shd: {
            const uint64_t raw = f.cnt >= 0 ? static_cast<uint64_t>(f.cnt) : (in.r[RegIdx(1)] & 0xFF);
            const uint64_t c = raw & (f.w == 64 ? 63u : 31u);
            if (c == 0) return ALL;
            if (f.k == K::Shd) return c > static_cast<uint64_t>(f.w) ? 0 : (CF | SF | ZF | PF | (c == 1 ? OF : 0));
            if (f.shop <= 1) return CF | SF | ZF | PF | AF | (c == 1 ? OF : 0);
            if (f.shop <= 3) {
                const uint64_t eff = f.w < 32 ? c % (f.w + 1) : c;
                if (eff == 0) return ALL & ~OF;
                return CF | SF | ZF | PF | AF | (c == 1 ? OF : 0);
            }
            if (c >= static_cast<uint64_t>(f.w)) return SF | ZF | PF;
            return CF | SF | ZF | PF | (c == 1 ? OF : 0);
        }
    }
    return ALL;
}

// ---- code generation ----
void ModrmR15(std::vector<uint8_t>& b, int code, uint32_t disp, bool sib_rbx) {
    if (sib_rbx) { b.push_back(static_cast<uint8_t>(0x84 | ((code & 7) << 3))); b.push_back(0x1F); }
    else b.push_back(static_cast<uint8_t>(0x80 | ((code & 7) << 3) | 7));
    Put32(b, disp);
}
// mov reg, [r15 (+ rbx) + disp] / mov [..], reg (64-bit).
void Mov(std::vector<uint8_t>& b, bool store, int code, uint32_t disp, bool slot) {
    b.push_back(static_cast<uint8_t>(0x49 | (code >= 8 ? 4 : 0)));
    b.push_back(store ? 0x89 : 0x8B);
    ModrmR15(b, code, disp, slot);
}

std::vector<uint8_t> FormFunction(const Form& f, uint32_t start, uint32_t end) {
    std::vector<uint8_t> b;
    b.insert(b.end(), {0x49, 0xC7, 0x87}); Put32(b, kCur); Put32(b, start);
    b.insert(b.end(), {0x49, 0xC7, 0x87}); Put32(b, kEnd); Put32(b, end);
    const size_t loop = b.size();
    Mov(b, false, 3, kCur, false);                                       // rbx = slot offset
    for (int k = 0; k < 4; ++k) { Mov(b, false, 0, kIn + kMemOff + 8 * k, true); Mov(b, true, 0, kMem + 8 * k, false); }
    b.insert(b.end(), {0x41, 0xFF, 0xB4, 0x1F}); Put32(b, kIn + kFlOff); // push [r15+rbx+fl]
    b.push_back(0x9D);                                                   // popfq
    for (int k = 0; k < kNX; ++k) {                                      // vmovdqu ymmN, [r15+rbx+in.x]
        b.push_back(0xC4); b.push_back(static_cast<uint8_t>((kXCodes[k] >= 8 ? 0 : 0x80) | 0x41)); b.push_back(0x7E); b.push_back(0x6F);
        ModrmR15(b, kXCodes[k], kIn + kXOff + 32 * k, true);
    }
    for (int i = 0; i < kNRegs; ++i) if (kRegCodes[i] != 3) Mov(b, false, kRegCodes[i], kIn + 8 * i, true);
    Mov(b, false, 3, kIn + 8 * RegIdx(3), true);                         // rbx last
    b.insert(b.end(), f.bytes.begin(), f.bytes.end());
    for (int i = 0; i < kNRegs; ++i) Mov(b, true, kRegCodes[i], kOutFix + 8 * i, false);
    b.push_back(0x9C); b.push_back(0x58); Mov(b, true, 0, kOutFix + kFlOff, false);
    for (int k = 0; k < kNX; ++k) {                                      // vmovdqu [r15+out.x], ymmN
        b.push_back(0xC4); b.push_back(static_cast<uint8_t>((kXCodes[k] >= 8 ? 0 : 0x80) | 0x41)); b.push_back(0x7E); b.push_back(0x7F);
        ModrmR15(b, kXCodes[k], kOutFix + kXOff + 32 * k, false);
    }
    for (int k = 0; k < 4; ++k) { Mov(b, false, 0, kMem + 8 * k, false); Mov(b, true, 0, kOutFix + kMemOff + 8 * k, false); }
    Mov(b, false, 3, kCur, false);
    for (uint32_t j = 0; j < kStSize / 8; ++j) { Mov(b, false, 0, kOutFix + 8 * j, false); Mov(b, true, 0, kOut + 8 * j, true); }
    b.insert(b.end(), {0x49, 0x81, 0x87}); Put32(b, kCur); Put32(b, kSlot); // add qword [cur], kSlot
    Mov(b, false, 0, kCur, false);
    b.insert(b.end(), {0x49, 0x3B, 0x87}); Put32(b, kEnd);                  // cmp rax, [end]
    b.push_back(0x0F); b.push_back(0x82);
    Put32(b, static_cast<uint32_t>(static_cast<int32_t>(loop) - static_cast<int32_t>(b.size() + 4)));
    b.push_back(0xC3);
    return b;
}

struct Program {
    std::vector<Form> forms;
    std::vector<St> states;
    std::vector<uint8_t> code; // [mov r15, imm64 (10 bytes)][calls][ret][functions]
    std::vector<uint32_t> call_off, fn_off, fn_end;
    std::vector<uint8_t> data;
    int n = 16;
};

Program Build(int n, uint64_t data_va) {
    Program p;
    p.n = n;
    p.forms = Forms();
    for (const Form& f : p.forms) for (int i = 0; i < n; ++i) p.states.push_back(MakeState(f));
    const size_t nf = p.forms.size();
    p.code = {0x49, 0xBF};
    PutImm(p.code, data_va, 8);
    const uint32_t driver_end = 10 + 5 * static_cast<uint32_t>(nf) + 1;
    std::vector<std::vector<uint8_t>> fns;
    uint32_t at = (driver_end + 15) & ~15u;
    for (size_t i = 0; i < nf; ++i) {
        const uint32_t start = kSlots + static_cast<uint32_t>(i * n) * kSlot;
        fns.push_back(FormFunction(p.forms[i], start, start + static_cast<uint32_t>(n) * kSlot));
        p.fn_off.push_back(at);
        at += static_cast<uint32_t>(fns.back().size());
        p.fn_end.push_back(at);
        at = (at + 15) & ~15u;
    }
    for (size_t i = 0; i < nf; ++i) {
        p.call_off.push_back(static_cast<uint32_t>(p.code.size()));
        p.code.push_back(0xE8);
        Put32(p.code, p.fn_off[i] - static_cast<uint32_t>(p.code.size() + 4));
    }
    p.code.push_back(0xC3);
    for (size_t i = 0; i < nf; ++i) {
        p.code.resize(p.fn_off[i], 0xCC);
        p.code.insert(p.code.end(), fns[i].begin(), fns[i].end());
    }
    p.data.assign(kSlots + p.states.size() * kSlot, 0);
    for (size_t i = 0; i < p.states.size(); ++i) std::memcpy(p.data.data() + kSlots + i * kSlot + kIn, &p.states[i], sizeof(St));
    return p;
}

constexpr uint64_t kImageBase = 0x140000000ull;
constexpr uint32_t kTextRva = 0x1000;

} // namespace

#ifdef CERTIFY_NATIVE
int main(int argc, char** argv) {
    if (argc < 3) { std::fprintf(stderr, "usage: %s output.bin states\n", argv[0]); return 2; }
    Program p = Build(std::atoi(argv[2]), 0);
    // wrapper: push rbx rbp r12 r13 r14 r15; mov r15, rdi; call body (code + 10); pop ...; ret
    std::vector<uint8_t> blob = p.code;
    const uint32_t wrap = static_cast<uint32_t>(blob.size());
    blob.insert(blob.end(), {0x53, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x49, 0x89, 0xFF, 0xE8});
    Put32(blob, 10u - static_cast<uint32_t>(blob.size() + 4));
    blob.insert(blob.end(), {0x41, 0x5F, 0x41, 0x5E, 0x41, 0x5D, 0x41, 0x5C, 0x5D, 0x5B, 0xC3});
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

void W16(std::vector<uint8_t>& b, size_t o, uint16_t v) { std::memcpy(b.data() + o, &v, 2); }
void W32(std::vector<uint8_t>& b, size_t o, uint32_t v) { std::memcpy(b.data() + o, &v, 4); }
void W64(std::vector<uint8_t>& b, size_t o, uint64_t v) { std::memcpy(b.data() + o, &v, 8); }

uint32_t DataRva(size_t code_size) { return kTextRva + ((static_cast<uint32_t>(code_size) + 0xFFF) & ~0xFFFu); }

std::vector<uint8_t> BuildPe(const std::vector<uint8_t>& code, uint32_t data_size) {
    const uint32_t text_raw = (static_cast<uint32_t>(code.size()) + 0x1FF) & ~0x1FFu;
    std::vector<uint8_t> pe(0x400 + text_raw, 0);
    W16(pe, 0, 0x5A4D); W32(pe, 0x3C, 0x80); W32(pe, 0x80, 0x4550);
    W16(pe, 0x84, 0x8664); W16(pe, 0x86, 2); W16(pe, 0x94, 0xF0); W16(pe, 0x96, 0x22);
    const size_t o = 0x98;
    W16(pe, o, 0x20B);
    W32(pe, o + 16, kTextRva);
    W64(pe, o + 24, kImageBase);
    W32(pe, o + 32, 0x1000); W32(pe, o + 36, 0x200);
    const uint32_t data_rva = DataRva(code.size());
    W32(pe, o + 56, data_rva + ((data_size + 0xFFF) & ~0xFFFu));
    W32(pe, o + 60, 0x400);
    W16(pe, o + 68, 3);
    W64(pe, o + 72, 0x100000); W64(pe, o + 80, 0x1000); W64(pe, o + 88, 0x100000); W64(pe, o + 96, 0x1000);
    W32(pe, o + 108, 16);
    auto sec = [&](int i, const char* n, uint32_t vsize, uint32_t va, uint32_t rsize, uint32_t roff, uint32_t ch) {
        const size_t so = o + 0xF0 + i * 40;
        std::memcpy(pe.data() + so, n, std::strlen(n));
        W32(pe, so + 8, vsize); W32(pe, so + 12, va); W32(pe, so + 16, rsize); W32(pe, so + 20, roff); W32(pe, so + 36, ch);
    };
    sec(0, ".text", static_cast<uint32_t>(code.size()), kTextRva, text_raw, 0x400, 0x60000020u);
    sec(1, ".data", data_size, data_rva, 0, 0, 0xC0000040u);
    std::memcpy(pe.data() + 0x400, code.data(), code.size());
    return pe;
}

struct Engine {
    std::string name;
    std::vector<uint8_t> out;
    std::map<size_t, std::string> skipped;
    macky::X64HybridExecutor::NativeStats stats{};
};

bool RunEngine(const Program& p, const std::set<size_t>& selected, Engine& e, std::vector<uint8_t> code, const std::string& dylib) {
    for (size_t i = 0; i < p.forms.size(); ++i)
        if (!selected.count(i)) std::memset(code.data() + p.call_off[i], 0x90, 5);
    const uint64_t data_va = kImageBase + DataRva(code.size());
    for (size_t attempt = 0; attempt <= p.forms.size(); ++attempt) {
        macky::Pe64Image pe;
        macky::X64HybridExecutor exec;
        if (!pe.LoadFromBytes(BuildPe(code, static_cast<uint32_t>(p.data.size()))) || !exec.LoadPe(pe)) {
            std::fprintf(stderr, "the PE32+ did not load: %s %s\n", pe.Error().c_str(), exec.Error().c_str());
            return false;
        }
        if (!dylib.empty()) {
            std::string err;
            // The module was built from the code with every call in place; NOPing calls changes the driver only,
            // which is not translated (the hash covers it, so build the module from the same bytes: see main).
            if (!exec.LoadNativeModule(dylib, err)) { std::fprintf(stderr, "LoadNativeModule: %s\n", err.c_str()); return false; }
        }
        exec.WriteMem(data_va, p.data.data(), p.data.size());
        const auto res = exec.RunFromEntry(0);
        if (res.reason == macky::X64StopReason::Returned) {
            e.out.resize(p.data.size());
            exec.ReadMem(data_va, e.out.data(), e.out.size());
            e.stats = exec.GetNativeStats();
            return true;
        }
        const uint64_t rip = res.rip - (kImageBase + kTextRva);
        size_t bad = p.forms.size();
        for (size_t i = 0; i < p.forms.size(); ++i) if (rip >= p.fn_off[i] && rip < p.fn_end[i]) bad = i;
        if (bad == p.forms.size()) {
            std::fprintf(stderr, "%s: the run failed outside a form (rip 0x%llx): %s\n", e.name.c_str(),
                         static_cast<unsigned long long>(res.rip), res.error.c_str());
            return false;
        }
        e.skipped[bad] = std::string(macky::X64StopReasonName(res.reason)) + ": " + res.error.substr(0, 80);
        if (!dylib.empty()) return false; // native: the module must match the code, so no retries (reported by the caller)
        std::memset(code.data() + p.call_off[bad], 0x90, 5);
    }
    return false;
}

std::string Hex(const St& s) {
    std::string out;
    char b[48];
    for (int i = 0; i < kNRegs; ++i) { std::snprintf(b, sizeof b, "%s=%llx ", kN64[kRegCodes[i]], static_cast<unsigned long long>(s.r[i])); out += b; }
    std::snprintf(b, sizeof b, "fl=%03llx m=%llx:%llx", static_cast<unsigned long long>(s.fl & ALL), static_cast<unsigned long long>(s.m[1]),
                  static_cast<unsigned long long>(s.m[0]));
    out += b;
    for (int k = 0; k < kNX; ++k) {
        std::snprintf(b, sizeof b, " ymm%d=%llx:%llx:%llx:%llx", kXCodes[k], static_cast<unsigned long long>(s.x[4 * k + 3]),
                      static_cast<unsigned long long>(s.x[4 * k + 2]), static_cast<unsigned long long>(s.x[4 * k + 1]),
                      static_cast<unsigned long long>(s.x[4 * k]));
        out += b;
    }
    return out;
}

std::string Compare(const Form& f, const St& in, const St& want, const St& got) {
    std::string d;
    const uint64_t mask = FlagMask(f, in);
    bool skip_dest = false;
    int dest = f.rm;
    if (f.k == K::Bsf) { dest = f.rm; if (GetOp(in, f.reg, f.w, f.rex) == 0) skip_dest = true; }
    if (f.k == K::Shd && mask == 0) skip_dest = true;
    for (int i = 0; i < kNRegs; ++i) {
        if (skip_dest && dest != MEM && RegIdx(dest) == i) continue;
        if (skip_dest && dest != MEM && f.w == 8 && !f.rex && dest >= 4 && dest < 8 && RegIdx(dest - 4) == i) continue;
        if (want.r[i] != got.r[i]) {
            char b[96]; std::snprintf(b, sizeof b, " %s %llx≠%llx", kN64[kRegCodes[i]], static_cast<unsigned long long>(got.r[i]),
                                      static_cast<unsigned long long>(want.r[i]));
            d += b;
        }
    }
    if ((want.fl & mask) != (got.fl & mask)) {
        char b[64]; std::snprintf(b, sizeof b, " flags %03llx≠%03llx (mask %03llx)", static_cast<unsigned long long>(got.fl & mask),
                                  static_cast<unsigned long long>(want.fl & mask), static_cast<unsigned long long>(mask));
        d += b;
    }
    for (int k = 0; k < kNX; ++k) {
        if (std::memcmp(want.x + 4 * k, got.x + 4 * k, 32) != 0) {
            char b[160];
            std::snprintf(b, sizeof b, " ymm%d %016llx%016llx:%016llx%016llx≠%016llx%016llx:%016llx%016llx", kXCodes[k],
                          static_cast<unsigned long long>(got.x[4 * k + 3]), static_cast<unsigned long long>(got.x[4 * k + 2]),
                          static_cast<unsigned long long>(got.x[4 * k + 1]), static_cast<unsigned long long>(got.x[4 * k]),
                          static_cast<unsigned long long>(want.x[4 * k + 3]), static_cast<unsigned long long>(want.x[4 * k + 2]),
                          static_cast<unsigned long long>(want.x[4 * k + 1]), static_cast<unsigned long long>(want.x[4 * k]));
            d += b;
        }
    }
    if (!(skip_dest && dest == MEM) && std::memcmp(want.m, got.m, sizeof want.m) != 0) {
        char b[64]; std::snprintf(b, sizeof b, " mem %llx≠%llx", static_cast<unsigned long long>(got.m[0]), static_cast<unsigned long long>(want.m[0]));
        d += b;
    }
    return d;
}

St OutOf(const std::vector<uint8_t>& data, size_t c) { St s; std::memcpy(&s, data.data() + kSlots + c * kSlot + kOut, sizeof s); return s; }

std::string Quote(const std::string& s) {
    std::string q = "'";
    for (char c : s) q += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return q + "'";
}

// Lifts the program (driver + every form function), compiles and links the module.
std::string BuildNative(const Program& p, const std::vector<uint8_t>& code, const fs::path& dir, std::string& why,
                        macky::X64LiftStats& stats) {
    macky::Pe64Image pe;
    pe.LoadFromBytes(BuildPe(code, static_cast<uint32_t>(p.data.size())));
    macky::X64LiftOptions opt;
    opt.use_pdata = false;
    for (uint32_t off : p.fn_off) opt.extra_roots.push_back(kImageBase + kTextRva + off);
    opt.functions_per_chunk = 64;
    const auto mod = macky::X64Lifter::LiftModule(pe, opt);
    if (!mod.success) { why = mod.error; return {}; }
    stats = mod.stats;
    fs::create_directories(dir);
    std::ofstream(dir / "module_common.hpp") << mod.common_header;
    for (size_t i = 0; i < mod.chunks.size(); ++i) std::ofstream(dir / ("chunk_" + std::to_string(i) + ".cpp")) << mod.chunks[i];
    std::ofstream(dir / "dispatch.cpp") << mod.dispatch_source;
    std::vector<fs::path> srcs;
    for (size_t i = 0; i < mod.chunks.size(); ++i) srcs.push_back(dir / ("chunk_" + std::to_string(i) + ".cpp"));
    srcs.push_back(dir / "dispatch.cpp");
    const fs::path out = dir / "certify_x64.dylib";
    const char* cxx = std::getenv("CXX");
    const std::string cc = std::string(cxx && *cxx ? cxx : "clang++") + " -std=c++17 -O2 -mno-outline -fPIC -fvisibility=hidden -arch arm64 -I" + Quote(dir.string());
    // One clang per unit, in parallel through xargs -P (std::system calls from several threads run one at a time
    // on macOS; a single serial clang took most of the certifier's time).
    {
        std::ofstream list(dir / "units.txt");
        for (const auto& u : srcs) {
            fs::remove(fs::path(u).replace_extension(".o"));
            list << fs::path(u).replace_extension("").string() << '\0';
        }
    }
    const unsigned nt = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));
    const std::string par = "xargs -0 -n 1 -P " + std::to_string(nt) + " sh -c " + Quote(cc + " -c \"$0.cpp\" -o \"$0.o\" > \"$0.log\" 2>&1") + " < " +
                            Quote((dir / "units.txt").string());
    std::system(par.c_str());
    std::vector<int> rc(srcs.size(), 0);
    for (size_t i = 0; i < srcs.size(); ++i) rc[i] = fs::exists(fs::path(srcs[i]).replace_extension(".o")) ? 0 : 1;
    std::string objs;
    for (size_t i = 0; i < srcs.size(); ++i) {
        if (rc[i] != 0) {
            std::ifstream log(fs::path(srcs[i]).replace_extension(".log"));
            std::string text((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
            why = "clang failed:\n" + text.substr(0, 3000);
            return {};
        }
        objs += " " + Quote(fs::path(srcs[i]).replace_extension(".o").string());
    }
    const std::string cmd = cc + " -shared" + objs + " -o " + Quote(out.string()) + " > " + Quote((dir / "build.log").string()) + " 2>&1";
    if (std::system(cmd.c_str()) != 0) {
        std::ifstream log(dir / "build.log");
        std::string text((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
        why = "link failed:\n" + text.substr(0, 3000);
        return {};
    }
    return out.string();
}

} // namespace

int main(int argc, char** argv) {
    int n = 16;
    std::string pattern, work = "x64_certify_work";
    bool interp_only = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        // The old Spanish flags (--estados, --formas, --trabajo, --solo-interp) still work.
        if ((a == "--states" || a == "--estados") && i + 1 < argc) n = std::atoi(argv[++i]);
        else if ((a == "--forms" || a == "--formas") && i + 1 < argc) pattern = argv[++i];
        else if ((a == "--work" || a == "--trabajo") && i + 1 < argc) work = argv[++i];
        else if (a == "--interp-only" || a == "--solo-interp") interp_only = true;
        else { std::fprintf(stderr, "usage: %s [--states N] [--forms REGEX] [--interp-only] [--work DIR]\n", argv[0]); return 2; }
    }
    const fs::path wd = fs::absolute(work);
    fs::create_directories(wd);
    // Expected results: the same program as x86-64 code, run by Rosetta.
    char self[4096];
    uint32_t sz = sizeof self;
    if (_NSGetExecutablePath(self, &sz) != 0) return 2;
    const fs::path native_bin = fs::path(self).parent_path() / "x64_certify_native";
    const fs::path want_path = wd / "rosetta.bin";
    const std::string cmd = "arch -x86_64 " + Quote(native_bin.string()) + " " + Quote(want_path.string()) + " " + std::to_string(n) +
                            " > " + Quote((wd / "rosetta.log").string()) + " 2>&1";
    if (std::system(cmd.c_str()) != 0) {
        std::printf("[x64_certify] Rosetta not available (or %s failed): test skipped\n", native_bin.c_str());
        return 77;
    }
    std::ifstream wf(want_path, std::ios::binary);
    std::vector<uint8_t> want((std::istreambuf_iterator<char>(wf)), std::istreambuf_iterator<char>());

    Program p = Build(n, 0);
    // The driver loads r15 with the guest data address; the Rosetta run takes it from the wrapper.
    const uint64_t data_va = kImageBase + DataRva(p.code.size());
    std::memcpy(p.code.data() + 2, &data_va, 8);
    if (want.size() != p.data.size()) { std::fprintf(stderr, "rosetta.bin: size %zu, expected %zu\n", want.size(), p.data.size()); return 1; }

    std::set<size_t> selected;
    const std::regex re(pattern.empty() ? ".*" : pattern);
    for (size_t i = 0; i < p.forms.size(); ++i) if (std::regex_search(p.forms[i].name, re)) selected.insert(i);

    // Self-test: a forced difference must be detected.
    {
        const size_t c = 0;
        St w = OutOf(want, c), g = w;
        g.r[0] ^= 1;
        St in; std::memcpy(&in, p.data.data() + kSlots + c * kSlot + kIn, sizeof in);
        if (Compare(p.forms[0], in, w, g).empty()) { std::fprintf(stderr, "[x64_certify] the self-test did not detect the forced failure\n"); return 1; }
    }

    std::vector<Engine> engines;
    engines.push_back({"interpreter", {}, {}, {}});
    if (!RunEngine(p, selected, engines[0], p.code, "")) return 1;
    std::string dylib;
    macky::X64LiftStats lstats;
    if (!interp_only) {
        // Forms the interpreter could not run are left out of the native build too (their call NOPed).
        std::vector<uint8_t> code = p.code;
        for (size_t i = 0; i < p.forms.size(); ++i)
            if (!selected.count(i) || engines[0].skipped.count(i)) std::memset(code.data() + p.call_off[i], 0x90, 5);
        std::string why;
        dylib = BuildNative(p, code, wd / "module", why, lstats);
        if (dylib.empty()) { std::fprintf(stderr, "[x64_certify] could not compile the module: %s\n", why.c_str()); return 1; }
        std::set<size_t> sel2;
        for (size_t i : selected) if (!engines[0].skipped.count(i)) sel2.insert(i);
        engines.push_back({"native", {}, {}, {}});
        if (!RunEngine(p, sel2, engines[1], code, dylib)) {
            for (const auto& [i, why2] : engines[1].skipped) std::fprintf(stderr, "[x64_certify] native stopped at %s: %s\n", p.forms[i].name.c_str(), why2.c_str());
            return 1;
        }
    }

    int failures = 0;
    for (auto& e : engines) {
        int fails = 0, shown = 0;
        size_t cases = 0;
        for (size_t i : selected) {
            if (engines[0].skipped.count(i)) continue;
            const Form& f = p.forms[i];
            for (int k = 0; k < n; ++k) {
                const size_t c = i * static_cast<size_t>(n) + static_cast<size_t>(k);
                St in; std::memcpy(&in, p.data.data() + kSlots + c * kSlot + kIn, sizeof in);
                const std::string d = Compare(f, in, OutOf(want, c), OutOf(e.out, c));
                ++cases;
                if (d.empty()) continue;
                ++fails;
                if (shown++ < 25) std::printf("  FAIL %s [%s] case %d:%s\n      input %s\n", e.name.c_str(), f.name.c_str(), k, d.c_str(), Hex(in).c_str());
            }
        }
        std::printf("[x64_certify] %s: %zu cases, %d failures\n", e.name.c_str(), cases, fails);
        failures += fails;
    }
    std::printf("[x64_certify] %zu forms selected, %zu unsupported by the interpreter", selected.size(), engines[0].skipped.size());
    for (const auto& [i, why] : engines[0].skipped) std::printf("\n    %s: %s", p.forms[i].name.c_str(), why.c_str());
    std::printf("\n");
    if (engines.size() > 1) {
        const auto& s = engines[1].stats;
        std::printf("[x64_certify] lifter: %u functions, native instructions %llu, by step %llu | run: %llu enters, %llu native steps, "
                    "%llu step hooks, %llu call hooks, %llu interpreted steps\n",
                    lstats.functions, static_cast<unsigned long long>(lstats.native), static_cast<unsigned long long>(lstats.stepped),
                    static_cast<unsigned long long>(s.enters), static_cast<unsigned long long>(s.native_steps),
                    static_cast<unsigned long long>(s.step_hooks), static_cast<unsigned long long>(s.call_hooks),
                    static_cast<unsigned long long>(s.interp_steps));
        if (s.native_steps == 0 || s.verified == 0) { std::printf("[x64_certify] the native module did not run\n"); return 1; }
    }
    return failures ? 1 : 0;
}
#endif
