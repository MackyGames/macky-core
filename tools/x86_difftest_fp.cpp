// Differential test of the interpreter's x87 and SSE/SSE2 against a real x86 CPU (Rosetta).
// Same idea as x86_difftest.cpp: one blob valid in 32- and 64-bit mode, addressing only through
// [rdi/edi + disp32]. Each 64-byte slot holds inputs A (+0) and B (+16); the case loads them
// (x87: st1 = A, st0 = B; SSE: xmm0 = A, xmm1 = B; eax = low dword of A), runs one instruction
// and stores the result (+32), eax (+48) and EFLAGS (+52).
//
//   clang++ -std=c++17 -arch x86_64 -DDIFFTEST_NATIVE tools/x86_difftest_fp.cpp -o x86_difftest_fp_native
//   arch -x86_64 ./x86_difftest_fp_native expected_fp.bin
//   build/x86_difftest_fp expected_fp.bin

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef DIFFTEST_NATIVE
#include <sys/mman.h>
#else
#include "macky/pe_loader.hpp"
#include "macky/x86_hybrid.hpp"
#endif

namespace {

constexpr uint32_t kSlot = 64;
constexpr uint32_t CF = 0x1, PF = 0x4, ZF = 0x40, SF = 0x80, OF = 0x800;

enum Domain { kMmx, kX87Mem, kX87Bin, kX87Un, kX87Cmp, kX87Int, kX87Store32, kSseF32, kSseF64, kSseInt, kSseCmp, kSseToInt, kSseFromInt };
enum Range { kAny, kPositive, kUnit, kSmall, kAngle, kIntish };

struct Op {
    const char* name;
    std::vector<uint8_t> bytes;
    Domain dom;
    Range range = kAny;
    int out_bytes = 8;      // bytes of the result compared
    double tol = 0;         // relative tolerance (transcendentals)
    uint32_t flag_mask = 0;
    bool cmp_eax = false;
};

uint64_t rng = 0x243F6A8885A308D3ull;
uint32_t Rand() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return static_cast<uint32_t>(rng); }
double RandUnit() { return (Rand() & 0xFFFFFF) / static_cast<double>(0x1000000); }

double RandDouble(Range r) {
    static const double special[] = {0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 1.5, 2.5, -2.5, 3.5, 1e30, -1e-30, 1e-310, 3.14159265358979,
                                     65535.5, -2147483648.0, 2147483647.0, 1e10, INFINITY, -INFINITY, NAN};
    switch (r) {
        case kPositive: return (Rand() & 3) ? std::ldexp(1.0 + RandUnit(), static_cast<int>(Rand() % 60) - 30) : special[2 + (Rand() % 3) * 2 / 2];
        case kUnit: return RandUnit() * 2 - 1;
        case kSmall: return (RandUnit() * 2 - 1) * 1000;
        case kAngle: return (RandUnit() * 2 - 1) * 20;
        case kIntish: return std::floor((RandUnit() * 2 - 1) * 1e6) + ((Rand() & 1) ? 0.5 : 0.25 * (Rand() % 4));
        default:
            if ((Rand() % 5) == 0) return special[Rand() % (sizeof(special) / sizeof(special[0]))];
            return (Rand() & 1 ? 1 : -1) * std::ldexp(1.0 + RandUnit(), static_cast<int>(Rand() % 80) - 40);
    }
}

float RandFloat(Range r) {
    const double d = RandDouble(r == kAny && (Rand() % 7) == 0 ? kAny : r);
    return static_cast<float>(d);
}

std::vector<Op> Ops() {
    std::vector<Op> o;
    auto x87 = [&](const char* n, std::vector<uint8_t> b, Domain d, Range r = kAny, double tol = 0) { o.push_back({n, std::move(b), d, r, 8, tol}); };
    x87("faddp", {0xDE, 0xC1}, kX87Bin);
    x87("fsubp", {0xDE, 0xE9}, kX87Bin);
    x87("fsubrp", {0xDE, 0xE1}, kX87Bin);
    x87("fmulp", {0xDE, 0xC9}, kX87Bin);
    x87("fdivp", {0xDE, 0xF9}, kX87Bin);
    x87("fdivrp", {0xDE, 0xF1}, kX87Bin);
    x87("fadd st,st1", {0xD8, 0xC1}, kX87Bin);
    x87("fdiv st,st1", {0xD8, 0xF1}, kX87Bin);
    x87("fdivr st,st1", {0xD8, 0xF9}, kX87Bin);
    x87("fsub st,st1", {0xD8, 0xE1}, kX87Bin);
    x87("fsubr st,st1", {0xD8, 0xE9}, kX87Bin);
    x87("fmul st1,st (DC)", {0xDC, 0xC9, 0xDD, 0xD8}, kX87Bin);
    x87("fdiv st1,st (DC)", {0xDC, 0xF9, 0xDD, 0xD8}, kX87Bin);
    x87("fsub st1,st (DC)", {0xDC, 0xE9, 0xDD, 0xD8}, kX87Bin);
    for (const char* n : {"fistp64+fild64", "fadd m32", "fmul m32", "fdiv m32", "fsubr m32", "fadd m64", "fild m32+faddp", "fst m32+fld m32", "fcomp m32+fnstsw"})
        o.push_back({n, {}, kX87Mem, kAny, std::string(n) == "fcomp m32+fnstsw" ? 0 : 8, 0, 0, std::string(n) == "fcomp m32+fnstsw"});
    x87("fsqrt", {0xD9, 0xFA}, kX87Un, kPositive);
    x87("fabs", {0xD9, 0xE1}, kX87Un);
    x87("fchs", {0xD9, 0xE0}, kX87Un);
    x87("frndint", {0xD9, 0xFC}, kX87Un, kIntish);
    x87("fsin", {0xD9, 0xFE}, kX87Un, kAngle, 1e-12);
    x87("fcos", {0xD9, 0xFF}, kX87Un, kAngle, 1e-12);
    x87("fptan+pop", {0xD9, 0xF2, 0xDD, 0xD8}, kX87Un, kUnit, 1e-12);
    x87("fpatan", {0xD9, 0xF3}, kX87Bin, kSmall, 1e-12);
    x87("fyl2x", {0xD9, 0xF1}, kX87Bin, kPositive, 1e-12);
    x87("f2xm1", {0xD9, 0xF0}, kX87Un, kUnit, 1e-12);
    x87("fscale", {0xD9, 0xFD}, kX87Bin, kSmall);
    x87("fprem", {0xD9, 0xF8}, kX87Bin, kSmall);
    x87("fprem1", {0xD9, 0xF5}, kX87Bin, kSmall);
    x87("fxch+fsubp", {0xD9, 0xC9, 0xDE, 0xE9}, kX87Bin);
    x87("fld1+faddp", {0xD9, 0xE8, 0xDE, 0xC1}, kX87Un);
    x87("fldpi+fmulp", {0xD9, 0xEB, 0xDE, 0xC9}, kX87Un);
    x87("fldl2e+fmulp", {0xD9, 0xEA, 0xDE, 0xC9}, kX87Un);
    x87("fldz+faddp", {0xD9, 0xEE, 0xDE, 0xC1}, kX87Un);
    o.push_back({"fcomip", {0xDF, 0xF1}, kX87Cmp, kAny, 0, 0, CF | PF | ZF});
    o.push_back({"fucomip", {0xDF, 0xE9}, kX87Cmp, kAny, 0, 0, CF | PF | ZF});
    o.push_back({"fcom+fnstsw", {0xD8, 0xD1, 0xDF, 0xE0, 0x25, 0x00, 0x45, 0x00, 0x00}, kX87Cmp, kAny, 0, 0, 0, true});
    o.push_back({"ftst+fnstsw", {0xD9, 0xE4, 0xDF, 0xE0, 0x25, 0x00, 0x45, 0x00, 0x00}, kX87Cmp, kAny, 0, 0, 0, true});
    o.push_back({"fxam+fnstsw", {0xD9, 0xE5, 0xDF, 0xE0, 0x25, 0x00, 0x47, 0x00, 0x00}, kX87Cmp, kAny, 0, 0, 0, true});
    o.push_back({"fistp m32 (st0)", {}, kX87Int, kIntish, 4});
    o.push_back({"fstp m32 (st0)", {}, kX87Store32, kAny, 4});
    o.push_back({"fldcw+fistp m32", {}, kX87Int, kIntish, 4, 0, 1});   // flag_mask reused: RC via [B+8]
    o.push_back({"fldcw+frndint", {0xD9, 0xFC}, kX87Un, kIntish, 8, 0, 2});
    o.push_back({"fistp m16", {}, kX87Int, kSmall, 2, 0, 3});
    o.push_back({"fistp m64", {}, kX87Int, kIntish, 8, 0, 4});

    auto f32 = [&](const char* n, std::vector<uint8_t> b, int out = 16, Range r = kAny) { o.push_back({n, std::move(b), kSseF32, r, out}); };
    f32("addps", {0x0F, 0x58, 0xC1}); f32("subps", {0x0F, 0x5C, 0xC1}); f32("mulps", {0x0F, 0x59, 0xC1}); f32("divps", {0x0F, 0x5E, 0xC1});
    f32("minps", {0x0F, 0x5D, 0xC1}); f32("maxps", {0x0F, 0x5F, 0xC1}); f32("sqrtps", {0x0F, 0x51, 0xC1}, 16, kPositive);
    f32("andps", {0x0F, 0x54, 0xC1}); f32("andnps", {0x0F, 0x55, 0xC1}); f32("orps", {0x0F, 0x56, 0xC1}); f32("xorps", {0x0F, 0x57, 0xC1});
    f32("addss", {0xF3, 0x0F, 0x58, 0xC1}); f32("subss", {0xF3, 0x0F, 0x5C, 0xC1}); f32("mulss", {0xF3, 0x0F, 0x59, 0xC1});
    f32("divss", {0xF3, 0x0F, 0x5E, 0xC1}); f32("minss", {0xF3, 0x0F, 0x5D, 0xC1}); f32("maxss", {0xF3, 0x0F, 0x5F, 0xC1});
    f32("sqrtss", {0xF3, 0x0F, 0x51, 0xC1}, 16, kPositive);
    for (uint8_t imm = 0; imm < 8; ++imm) {
        static char names[8][24];
        std::snprintf(names[imm], sizeof(names[imm]), "cmpps %u", imm);
        f32(names[imm], {0x0F, 0xC2, 0xC1, imm});
    }
    f32("cmpss 1", {0xF3, 0x0F, 0xC2, 0xC1, 0x01});
    f32("shufps 0x1B", {0x0F, 0xC6, 0xC1, 0x1B}); f32("shufps 0xE4", {0x0F, 0xC6, 0xC1, 0xE4});
    f32("unpcklps", {0x0F, 0x14, 0xC1}); f32("unpckhps", {0x0F, 0x15, 0xC1});
    f32("movhlps", {0x0F, 0x12, 0xC1}); f32("movlhps", {0x0F, 0x16, 0xC1});
    f32("movss xmm,xmm", {0xF3, 0x0F, 0x10, 0xC1});
    f32("cvtps2pd", {0x0F, 0x5A, 0xC1}); f32("cvtdq2ps", {0x0F, 0x5B, 0xC1}, 16, kAny);
    f32("cvtps2dq", {0x66, 0x0F, 0x5B, 0xC1}, 16, kSmall); f32("cvttps2dq", {0xF3, 0x0F, 0x5B, 0xC1}, 16, kSmall);
    f32("cvtss2sd", {0xF3, 0x0F, 0x5A, 0xC1});
    auto f64 = [&](const char* n, std::vector<uint8_t> b, Range r = kAny) { o.push_back({n, std::move(b), kSseF64, r, 16}); };
    f64("addsd", {0xF2, 0x0F, 0x58, 0xC1}); f64("subsd", {0xF2, 0x0F, 0x5C, 0xC1}); f64("mulsd", {0xF2, 0x0F, 0x59, 0xC1});
    f64("divsd", {0xF2, 0x0F, 0x5E, 0xC1}); f64("sqrtsd", {0xF2, 0x0F, 0x51, 0xC1}, kPositive); f64("minsd", {0xF2, 0x0F, 0x5D, 0xC1});
    f64("maxsd", {0xF2, 0x0F, 0x5F, 0xC1});
    f64("addpd", {0x66, 0x0F, 0x58, 0xC1}); f64("mulpd", {0x66, 0x0F, 0x59, 0xC1}); f64("subpd", {0x66, 0x0F, 0x5C, 0xC1});
    f64("divpd", {0x66, 0x0F, 0x5E, 0xC1});
    f64("cvtsd2ss", {0xF2, 0x0F, 0x5A, 0xC1}); f64("cvtpd2ps", {0x66, 0x0F, 0x5A, 0xC1});
    f64("movsd xmm,xmm", {0xF2, 0x0F, 0x10, 0xC1}); f64("unpcklpd", {0x66, 0x0F, 0x14, 0xC1}); f64("unpckhpd", {0x66, 0x0F, 0x15, 0xC1});
    f64("shufpd 1", {0x66, 0x0F, 0xC6, 0xC1, 0x01});
    o.push_back({"comiss", {0x0F, 0x2F, 0xC1}, kSseCmp, kAny, 0, 0, CF | PF | ZF | SF | OF});
    o.push_back({"ucomiss", {0x0F, 0x2E, 0xC1}, kSseCmp, kAny, 0, 0, CF | PF | ZF | SF | OF});
    o.push_back({"comisd", {0x66, 0x0F, 0x2F, 0xC1}, kSseCmp, kAny, 0, 0, CF | PF | ZF | SF | OF});
    o.push_back({"cvttss2si", {0xF3, 0x0F, 0x2C, 0xC1}, kSseToInt, kSmall, 0, 0, 0, true});
    o.push_back({"cvtss2si", {0xF3, 0x0F, 0x2D, 0xC1}, kSseToInt, kIntish, 0, 0, 0, true});
    o.push_back({"cvttsd2si", {0xF2, 0x0F, 0x2C, 0xC1}, kSseToInt, kSmall, 0, 0, 0, true});
    o.push_back({"cvtsd2si", {0xF2, 0x0F, 0x2D, 0xC1}, kSseToInt, kIntish, 0, 0, 0, true});
    o.push_back({"movmskps", {0x0F, 0x50, 0xC1}, kSseToInt, kAny, 0, 0, 0, true});
    o.push_back({"cvtsi2ss", {0xF3, 0x0F, 0x2A, 0xC0}, kSseFromInt, kAny, 16});
    o.push_back({"cvtsi2sd", {0xF2, 0x0F, 0x2A, 0xC0}, kSseFromInt, kAny, 16});

    auto si = [&](const char* n, std::vector<uint8_t> b) { o.push_back({n, std::move(b), kSseInt, kAny, 16}); };
    const struct { const char* n; uint8_t op; } p2[] = {
        {"paddb", 0xFC}, {"paddw", 0xFD}, {"paddd", 0xFE}, {"paddq", 0xD4}, {"psubb", 0xF8}, {"psubw", 0xF9}, {"psubd", 0xFA}, {"psubq", 0xFB},
        {"pmullw", 0xD5}, {"pmulhw", 0xE5}, {"pmulhuw", 0xE4}, {"pmuludq", 0xF4}, {"pmaddwd", 0xF5}, {"packsswb", 0x63}, {"packuswb", 0x67},
        {"packssdw", 0x6B}, {"punpcklbw", 0x60}, {"punpckhbw", 0x68}, {"punpcklwd", 0x61}, {"punpckhwd", 0x69}, {"punpckldq", 0x62},
        {"punpckhdq", 0x6A}, {"punpcklqdq", 0x6C}, {"punpckhqdq", 0x6D}, {"pand", 0xDB}, {"pandn", 0xDF}, {"por", 0xEB}, {"pxor", 0xEF},
        {"pcmpeqb", 0x74}, {"pcmpeqw", 0x75}, {"pcmpeqd", 0x76}, {"pcmpgtb", 0x64}, {"pcmpgtw", 0x65}, {"pcmpgtd", 0x66}, {"psadbw", 0xF6},
        {"pavgb", 0xE0}, {"pavgw", 0xE3}, {"pminub", 0xDA}, {"pmaxub", 0xDE}, {"pminsw", 0xEA}, {"pmaxsw", 0xEE}, {"paddusb", 0xDC},
        {"paddusw", 0xDD}, {"psubusb", 0xD8}, {"psubusw", 0xD9}, {"paddsb", 0xEC}, {"paddsw", 0xED}, {"psubsb", 0xE8}, {"psubsw", 0xE9},
        {"psllw xmm", 0xF1}, {"pslld xmm", 0xF2}, {"psllq xmm", 0xF3}, {"psrlw xmm", 0xD1}, {"psrld xmm", 0xD2}, {"psrlq xmm", 0xD3},
        {"psraw xmm", 0xE1}, {"psrad xmm", 0xE2},
    };
    for (const auto& p : p2) si(p.n, {0x66, 0x0F, p.op, 0xC1});
    si("psllw 3", {0x66, 0x0F, 0x71, 0xF0, 0x03}); si("psrlw 5", {0x66, 0x0F, 0x71, 0xD0, 0x05}); si("psraw 9", {0x66, 0x0F, 0x71, 0xE0, 0x09});
    si("pslld 7", {0x66, 0x0F, 0x72, 0xF0, 0x07}); si("psrld 31", {0x66, 0x0F, 0x72, 0xD0, 0x1F}); si("psrad 4", {0x66, 0x0F, 0x72, 0xE0, 0x04});
    si("psllq 33", {0x66, 0x0F, 0x73, 0xF0, 0x21}); si("psrlq 1", {0x66, 0x0F, 0x73, 0xD0, 0x01});
    si("pslldq 3", {0x66, 0x0F, 0x73, 0xF8, 0x03}); si("psrldq 5", {0x66, 0x0F, 0x73, 0xD8, 0x05});
    si("pshufd 0x1B", {0x66, 0x0F, 0x70, 0xC1, 0x1B}); si("pshuflw 0xB1", {0xF2, 0x0F, 0x70, 0xC1, 0xB1}); si("pshufhw 0x4E", {0xF3, 0x0F, 0x70, 0xC1, 0x4E});
    si("movq xmm,xmm", {0xF3, 0x0F, 0x7E, 0xC1}); si("pinsrw 5", {0x66, 0x0F, 0xC4, 0xC0, 0x05});
    o.push_back({"pmovmskb", {0x66, 0x0F, 0xD7, 0xC1}, kSseToInt, kAny, 0, 0, 0, true});
    // MMX: same opcodes without 0x66, on mm0 = A[0..7], mm1 = B[0..7]
    for (const auto& p : p2) {
        static std::vector<std::string> names;
        names.push_back(std::string("mmx ") + p.n);
        if (p.op == 0xD4 || p.op == 0xFB || p.op == 0x6C || p.op == 0x6D || p.op == 0xF4) { names.pop_back(); continue; }
        o.push_back({names.back().c_str(), {0x0F, p.op, 0xC1}, kMmx, kAny, 8});
    }
    o.push_back({"mmx psllw 3", {0x0F, 0x71, 0xF0, 0x03}, kMmx, kAny, 8});
    o.push_back({"mmx psraw 9", {0x0F, 0x71, 0xE0, 0x09}, kMmx, kAny, 8});
    o.push_back({"mmx psrld 7", {0x0F, 0x72, 0xD0, 0x07}, kMmx, kAny, 8});
    o.push_back({"mmx psrad 4", {0x0F, 0x72, 0xE0, 0x04}, kMmx, kAny, 8});
    o.push_back({"mmx psllq 33", {0x0F, 0x73, 0xF0, 0x21}, kMmx, kAny, 8});
    o.push_back({"mmx psrlq 1", {0x0F, 0x73, 0xD0, 0x01}, kMmx, kAny, 8});
    o.push_back({"mmx pshufw 0x1B", {0x0F, 0x70, 0xC1, 0x1B}, kMmx, kAny, 8});
    o.push_back({"mmx pmuludq", {0x0F, 0xF4, 0xC1}, kMmx, kAny, 8});
    o.push_back({"mmx paddq", {0x0F, 0xD4, 0xC1}, kMmx, kAny, 8});
    o.push_back({"mmx pinsrw 2", {0x0F, 0xC4, 0xC0, 0x02}, kMmx, kAny, 8});
    o.push_back({"pextrw 6", {0x66, 0x0F, 0xC5, 0xC1, 0x06}, kSseToInt, kAny, 0, 0, 0, true});
    o.push_back({"movd eax,xmm1", {0x66, 0x0F, 0x7E, 0xC8}, kSseToInt, kAny, 0, 0, 0, true});
    return o;
}

struct Case { uint32_t op; uint8_t a[16], b[16]; };

Case Gen(uint32_t oi, const Op& op) {
    Case c{oi, {}, {}};
    auto put_d = [](uint8_t* p, int i, double v) { std::memcpy(p + i * 8, &v, 8); };
    auto put_f = [](uint8_t* p, int i, float v) { std::memcpy(p + i * 4, &v, 4); };
    switch (op.dom) {
        case kSseF32: case kSseCmp:
            for (int i = 0; i < 4; ++i) { put_f(c.a, i, RandFloat(op.range)); put_f(c.b, i, RandFloat(op.range)); }
            if (std::strcmp(op.name, "comisd") == 0) { put_d(c.a, 0, RandDouble(op.range)); put_d(c.b, 0, RandDouble(op.range)); }
            if (std::strcmp(op.name, "cvtdq2ps") == 0) for (int i = 0; i < 16; ++i) c.b[i] = static_cast<uint8_t>(Rand());
            break;
        case kSseF64:
            for (int i = 0; i < 2; ++i) { put_d(c.a, i, RandDouble(op.range)); put_d(c.b, i, RandDouble(op.range)); }
            break;
        case kSseToInt:
            for (int i = 0; i < 4; ++i) put_f(c.b, i, RandFloat(op.range));
            if (op.name[3] == 's' && op.name[4] == 'd') put_d(c.b, 0, RandDouble(op.range));
            if (std::strncmp(op.name, "cvtt", 4) == 0 || std::strncmp(op.name, "cvts", 4) == 0) {
                if (std::strstr(op.name, "sd2si")) put_d(c.b, 0, RandDouble(op.range));
            }
            if (std::strncmp(op.name, "p", 1) == 0 || std::strncmp(op.name, "movd", 4) == 0) for (int i = 0; i < 16; ++i) c.b[i] = static_cast<uint8_t>(Rand());
            break;
        case kMmx: case kSseFromInt: case kSseInt:
            for (int i = 0; i < 16; ++i) { c.a[i] = static_cast<uint8_t>(Rand()); c.b[i] = static_cast<uint8_t>(Rand()); }
            if ((op.dom == kSseInt || op.dom == kMmx) && (Rand() & 3) == 0) { for (int i = 0; i < 16; ++i) c.b[i] = (i < 1) ? static_cast<uint8_t>(Rand() % 70) : 0; }
            break;
        case kX87Mem: {
            put_d(c.a, 0, RandDouble(kAny));
            put_d(c.b, 0, RandDouble(op.range));
            const float f = RandFloat(kAny);
            std::memcpy(c.a + 8, &f, 4);
            const int32_t iv = static_cast<int32_t>(Rand());
            std::memcpy(c.a + 12, &iv, 4);
            break;
        }
        default: // x87: doubles at A[0], B[0]; B[8..9] = control word for the fldcw cases
            put_d(c.a, 0, RandDouble(op.range));
            put_d(c.b, 0, RandDouble(op.range));
            if (op.flag_mask >= 1 && op.flag_mask <= 4 && op.dom != kX87Cmp) {
                const uint16_t cw = static_cast<uint16_t>(0x037F | ((Rand() & 3u) << 10));
                std::memcpy(c.b + 8, &cw, 2);
            }
            if (op.dom == kX87Bin && op.range == kPositive) { put_d(c.a, 0, RandDouble(kSmall)); }
            break;
    }
    return c;
}

std::vector<uint8_t> Blob(const std::vector<Op>& ops, const std::vector<Case>& cases) {
    std::vector<uint8_t> b;
    auto u32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); };
    auto mem = [&](std::initializer_list<uint8_t> opc, uint8_t modrm_reg, uint32_t disp) { // op [rdi+disp32]
        b.insert(b.end(), opc);
        b.push_back(static_cast<uint8_t>(0x87 | (modrm_reg << 3)));
        u32(disp);
    };
    for (size_t i = 0; i < cases.size(); ++i) {
        const Op& op = ops[cases[i].op];
        const uint32_t d = static_cast<uint32_t>(i) * kSlot;
        b.push_back(0xB8); u32(0x202); b.push_back(0x50); b.push_back(0x9D); // clear arithmetic flags
        b.insert(b.end(), {0xDB, 0xE3}); // fninit
        mem({0x8B}, 0, d);               // mov eax, [A]
        const bool x87 = op.dom >= kX87Bin && op.dom <= kX87Store32;
        const bool x87mem = op.dom == kX87Mem;
        if (x87mem) {
            mem({0xDD}, 0, d + 16); // fld qword [B]
            const std::string n = op.name;
            if (n == "fistp64+fild64") { mem({0xDF}, 7, d + 40); mem({0xDF}, 5, d + 40); }
            else if (n == "fadd m32") mem({0xD8}, 0, d + 8);
            else if (n == "fmul m32") mem({0xD8}, 1, d + 8);
            else if (n == "fdiv m32") mem({0xD8}, 6, d + 8);
            else if (n == "fsubr m32") mem({0xD8}, 5, d + 8);
            else if (n == "fadd m64") mem({0xDC}, 0, d);
            else if (n == "fild m32+faddp") { mem({0xDB}, 0, d + 12); b.insert(b.end(), {0xDE, 0xC1}); }
            else if (n == "fst m32+fld m32") { mem({0xD9}, 2, d + 40); b.insert(b.end(), {0xDD, 0xD8}); mem({0xD9}, 0, d + 40); }
            else if (n == "fcomp m32+fnstsw") { mem({0xD8}, 3, d + 8); b.insert(b.end(), {0xDF, 0xE0, 0x25, 0x00, 0x45, 0x00, 0x00}); }
            if (n != "fcomp m32+fnstsw") mem({0xDD}, 3, d + 32); // fstp qword [out]
        } else if (x87) {
            const bool cw_case = op.flag_mask >= 1 && op.flag_mask <= 4 && op.dom != kX87Cmp;
            if (cw_case) mem({0xD9}, 5, d + 24);                             // fldcw [B+8]
            if (op.dom == kX87Bin || op.dom == kX87Cmp) mem({0xDD}, 0, d);   // fld qword [A]
            mem({0xDD}, 0, d + 16);                                          // fld qword [B]
            if (op.dom == kX87Int && op.flag_mask == 3) { mem({0xDF}, 3, d + 32); }       // fistp word [out]
            else if (op.dom == kX87Int && op.flag_mask == 4) { mem({0xDF}, 7, d + 32); }  // fistp qword [out]
            else if (op.dom == kX87Int) { mem({0xDB}, 3, d + 32); }          // fistp dword [out]
            else if (op.dom == kX87Store32) { mem({0xD9}, 3, d + 32); }      // fstp dword [out]
            else {
                b.insert(b.end(), op.bytes.begin(), op.bytes.end());
                if (op.dom == kX87Cmp) {
                    if (std::strcmp(op.name, "fcomip") == 0 || std::strcmp(op.name, "fucomip") == 0) b.insert(b.end(), {0xDD, 0xD8}); // pop A
                } else {
                    mem({0xDD}, 3, d + 32);                                  // fstp qword [out]
                }
            }
        } else if (op.dom == kMmx) {
            mem({0x0F, 0x6F}, 0, d);       // movq mm0, [A]
            mem({0x0F, 0x6F}, 1, d + 16);  // movq mm1, [B]
            b.insert(b.end(), op.bytes.begin(), op.bytes.end());
            mem({0x0F, 0x7F}, 0, d + 32);  // movq [out], mm0
            b.insert(b.end(), {0x0F, 0x77}); // emms
        } else {
            mem({0x0F, 0x10}, 0, d);       // movups xmm0, [A]
            mem({0x0F, 0x10}, 1, d + 16);  // movups xmm1, [B]
            b.insert(b.end(), op.bytes.begin(), op.bytes.end());
            mem({0x0F, 0x11}, 0, d + 32);  // movups [out], xmm0
        }
        mem({0x89}, 0, d + 48);                       // mov [eax slot], eax
        b.push_back(0x9C); b.push_back(0x58); mem({0x89}, 0, d + 52); // flags
    }
    b.push_back(0xC3);
    return b;
}

std::vector<Case> MakeCases(const std::vector<Op>& ops, int per_op) {
    std::vector<Case> cases;
    for (uint32_t i = 0; i < ops.size(); ++i)
        for (int k = 0; k < per_op; ++k) cases.push_back(Gen(i, ops[i]));
    return cases;
}

void FillInputs(const std::vector<Case>& cases, uint8_t* buf) {
    for (size_t i = 0; i < cases.size(); ++i) {
        std::memcpy(buf + i * kSlot, cases[i].a, 16);
        std::memcpy(buf + i * kSlot + 16, cases[i].b, 16);
    }
}

} // namespace

#ifdef DIFFTEST_NATIVE
int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const auto ops = Ops();
    const auto cases = MakeCases(ops, 48);
    const auto blob = Blob(ops, cases);
    void* code = mmap(nullptr, blob.size(), PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (code == MAP_FAILED) return 1;
    std::memcpy(code, blob.data(), blob.size());
    std::vector<uint8_t> buf(cases.size() * kSlot, 0);
    FillInputs(cases, buf.data());
    reinterpret_cast<void (*)(uint8_t*)>(code)(buf.data());
    FILE* f = std::fopen(argv[1], "wb");
    std::fwrite(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    std::printf("%zu cases, %zu ops\n", cases.size(), ops.size());
    return 0;
}
#else
namespace {
void W16(std::vector<uint8_t>& b, size_t o, uint16_t v) { std::memcpy(b.data() + o, &v, 2); }
void W32(std::vector<uint8_t>& b, size_t o, uint32_t v) { std::memcpy(b.data() + o, &v, 4); }
std::vector<uint8_t> BuildPe(const std::vector<uint8_t>& code, uint32_t data_size) {
    const uint32_t text_raw = (static_cast<uint32_t>(code.size()) + 0x1FF) & ~0x1FFu;
    std::vector<uint8_t> pe(0x400 + text_raw, 0);
    W16(pe, 0, 0x5A4D); W32(pe, 0x3C, 0x80); W32(pe, 0x80, 0x4550); W16(pe, 0x84, 0x14C); W16(pe, 0x86, 2); W16(pe, 0x94, 0xE0);
    W16(pe, 0x98, 0x10B); W32(pe, 0x98 + 16, 0x1000); W32(pe, 0x98 + 28, 0x400000);
    W32(pe, 0x98 + 56, 0x200000 + ((data_size + 0xFFF) & ~0xFFFu)); W32(pe, 0x98 + 92, 16);
    auto sec = [&](int i, const char* n, uint32_t vsize, uint32_t va, uint32_t rsize, uint32_t roff, uint32_t ch) {
        const size_t o = 0x178 + i * 40;
        std::memcpy(pe.data() + o, n, std::strlen(n));
        W32(pe, o + 8, vsize); W32(pe, o + 12, va); W32(pe, o + 16, rsize); W32(pe, o + 20, roff); W32(pe, o + 36, ch);
    };
    sec(0, ".text", text_raw, 0x1000, text_raw, 0x400, 0x60000020u);
    sec(1, ".data", data_size, 0x200000, 0, 0, 0xC0000080u);
    std::memcpy(pe.data() + 0x400, code.data(), code.size());
    return pe;
}
bool Close(const uint8_t* got, const uint8_t* want, const Op& op) {
    if (std::memcmp(got, want, static_cast<size_t>(op.out_bytes)) == 0) return true;
    if (op.tol > 0 && op.out_bytes == 8) {
        double g, w;
        std::memcpy(&g, got, 8); std::memcpy(&w, want, 8);
        if (std::isnan(g) && std::isnan(w)) return true;
        return std::fabs(g - w) <= op.tol * std::max(1.0, std::fabs(w));
    }
    return false;
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const auto ops = Ops();
    const auto cases = MakeCases(ops, 48);
    std::vector<uint8_t> expected(cases.size() * kSlot, 0);
    FILE* f = std::fopen(argv[1], "rb");
    if (!f || std::fread(expected.data(), 1, expected.size(), f) != expected.size()) { std::fprintf(stderr, "cannot read %s\n", argv[1]); return 1; }
    std::fclose(f);
    int total = 0;
    std::vector<int> fails(ops.size(), 0);
    std::vector<std::string> unsupported(ops.size());
    for (uint32_t oi = 0; oi < ops.size(); ++oi) {
        std::vector<Case> sub;
        std::vector<size_t> idx;
        for (size_t i = 0; i < cases.size(); ++i) if (cases[i].op == oi) { sub.push_back(cases[i]); idx.push_back(i); }
        std::vector<uint8_t> code = {0xBF, 0x00, 0x00, 0x60, 0x00}; // mov edi, 0x600000
        const auto blob = Blob(ops, sub);
        code.insert(code.end(), blob.begin(), blob.end());
        const auto pe_bytes = BuildPe(code, static_cast<uint32_t>(sub.size()) * kSlot);
        macky::PeImage pe;
        macky::X86HybridExecutor exec;
        if (!pe.LoadFromBytes(pe_bytes) || !exec.LoadPe(pe, 0x04000000u)) return 1;
        std::vector<uint8_t> in(sub.size() * kSlot, 0);
        FillInputs(sub, in.data());
        exec.WriteGuestBytes(0x600000u, in.data(), in.size());
        const auto res = exec.RunFromEntry(static_cast<uint64_t>(sub.size()) * 64 + 1000);
        if (!res.halted_cleanly) { unsupported[oi] = res.error.substr(0, 70); ++total; continue; }
        const Op& op = ops[oi];
        for (size_t k = 0; k < sub.size(); ++k) {
            uint8_t got[kSlot];
            exec.ReadGuestBytes(0x600000u + static_cast<uint32_t>(k) * kSlot, got, kSlot);
            const uint8_t* want = &expected[idx[k] * kSlot];
            bool ok = op.out_bytes == 0 || Close(got + 32, want + 32, op);
            uint32_t ge = 0, we = 0, gf = 0, wf = 0;
            std::memcpy(&ge, got + 48, 4); std::memcpy(&we, want + 48, 4);
            std::memcpy(&gf, got + 52, 4); std::memcpy(&wf, want + 52, 4);
            if (op.cmp_eax && ge != we) ok = false;
            const uint32_t fm = (op.dom == kX87Cmp || op.dom == kSseCmp) ? op.flag_mask : 0u;
            if ((gf & fm) != (wf & fm)) ok = false;
            if (ok) continue;
            ++total;
            if (fails[oi]++ < 3) {
                std::printf("FAIL %-16s A=", op.name);
                for (int i = 15; i >= 0; --i) std::printf("%02x", sub[k].a[i]);
                std::printf(" B=");
                for (int i = 15; i >= 0; --i) std::printf("%02x", sub[k].b[i]);
                std::printf("\n     got  ");
                for (int i = 15; i >= 0; --i) std::printf("%02x", got[32 + i]);
                std::printf(" eax=%08x fl=%03x\n     want ", ge, gf & 0x8D5);
                for (int i = 15; i >= 0; --i) std::printf("%02x", want[32 + i]);
                std::printf(" eax=%08x fl=%03x\n", we, wf & 0x8D5);
            }
        }
    }
    for (size_t i = 0; i < ops.size(); ++i) if (!unsupported[i].empty()) std::printf("UNSUPPORTED %-16s %s\n", ops[i].name, unsupported[i].c_str());
    std::printf("%d mismatches in %zu cases (%zu ops)\n", total, cases.size(), ops.size());
    for (size_t i = 0; i < ops.size(); ++i) if (fails[i]) std::printf("  %-18s %d\n", ops[i].name, fails[i]);
    return total ? 1 : 0;
}
#endif
