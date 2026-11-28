// Differential test of the x86 interpreter against a real x86 CPU (Rosetta on Apple Silicon).
//
// One code blob is valid both as 32-bit code (run by X86HybridExecutor) and as 64-bit code
// (run natively): only instructions whose encoding means the same in both modes, registers
// eax/ecx/edx, and stores through [rdi/edi + disp32]. Every case sets the flags, loads the
// operands, runs one instruction and stores eax, ecx, edx and EFLAGS.
//
//   clang++ -std=c++17 -arch x86_64 -DDIFFTEST_NATIVE tools/x86_difftest.cpp -o x86_difftest_native
//   arch -x86_64 ./x86_difftest_native expected.bin
//   build/x86_difftest expected.bin            (arm64, links macky_core: runs the emulator and compares)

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

constexpr uint32_t CF = 0x1, PF = 0x4, ZF = 0x40, SF = 0x80, OF = 0x800;
constexpr uint32_t ARITH = CF | PF | ZF | SF | OF;

struct Op {
    const char* name;
    std::vector<uint8_t> bytes;
    uint32_t flag_mask;      // flags defined after the instruction
    int kind;                // operand generator (see Gen)
    bool cmp_eax = true, cmp_ecx = true, cmp_edx = true;
};

struct Case {
    uint32_t op, eax, ecx, edx, flags;
};

uint64_t rng = 0x9E3779B97F4A7C15ull;
uint32_t Rand() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return static_cast<uint32_t>(rng); }

uint32_t Interesting() {
    static const uint32_t v[] = {0, 1, 2, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0xFFFF, 0x10000,
                                 0x7FFFFFFF, 0x80000000u, 0x80000001u, 0xFFFFFFFFu, 0xFFFFFFFEu, 31, 32, 33};
    return (Rand() & 3) ? Rand() : v[Rand() % (sizeof(v) / sizeof(v[0]))];
}

std::vector<Op> Ops() {
    std::vector<Op> o;
    // op eax, ecx (ModRM C8 = eax, ecx)
    o.push_back({"add eax,ecx", {0x01, 0xC8}, ARITH, 0});
    o.push_back({"or eax,ecx", {0x09, 0xC8}, CF | PF | ZF | SF | OF, 0});
    o.push_back({"adc eax,ecx", {0x11, 0xC8}, ARITH, 0});
    o.push_back({"sbb eax,ecx", {0x19, 0xC8}, ARITH, 0});
    o.push_back({"and eax,ecx", {0x21, 0xC8}, CF | PF | ZF | SF | OF, 0});
    o.push_back({"sub eax,ecx", {0x29, 0xC8}, ARITH, 0});
    o.push_back({"xor eax,ecx", {0x31, 0xC8}, CF | PF | ZF | SF | OF, 0});
    o.push_back({"cmp eax,ecx", {0x39, 0xC8}, ARITH, 0});
    o.push_back({"test eax,ecx", {0x85, 0xC8}, CF | PF | ZF | SF | OF, 0});
    o.push_back({"add al,cl", {0x00, 0xC8}, ARITH, 0});
    o.push_back({"sub al,cl", {0x28, 0xC8}, ARITH, 0});
    o.push_back({"adc al,cl", {0x10, 0xC8}, ARITH, 0});
    o.push_back({"sbb ah,cl", {0x18, 0xCC}, ARITH, 0});
    o.push_back({"cmp al,cl", {0x38, 0xC8}, ARITH, 0});
    o.push_back({"add ax,cx", {0x66, 0x01, 0xC8}, ARITH, 0});
    o.push_back({"sub ax,cx", {0x66, 0x29, 0xC8}, ARITH, 0});
    o.push_back({"adc ax,cx", {0x66, 0x11, 0xC8}, ARITH, 0});
    o.push_back({"sbb ax,cx", {0x66, 0x19, 0xC8}, ARITH, 0});
    o.push_back({"adc eax,0 (83/2)", {0x83, 0xD0, 0x00}, ARITH, 0});
    o.push_back({"sbb eax,0 (83/3)", {0x83, 0xD8, 0x00}, ARITH, 0});
    o.push_back({"adc edx,5 (83/2)", {0x83, 0xD2, 0x05}, ARITH, 0});
    o.push_back({"sbb edx,-1 (83/3)", {0x83, 0xDA, 0xFF}, ARITH, 0});
    o.push_back({"add ecx,0x7fffffff", {0x81, 0xC1, 0xFF, 0xFF, 0xFF, 0x7F}, ARITH, 0});
    o.push_back({"adc eax,0x12345", {0x81, 0xD0, 0x45, 0x23, 0x01, 0x00}, ARITH, 0});
    o.push_back({"sbb eax,0x80000000", {0x81, 0xD8, 0x00, 0x00, 0x00, 0x80}, ARITH, 0});
    o.push_back({"sub eax,-3 (83/5)", {0x83, 0xE8, 0xFD}, ARITH, 0});
    o.push_back({"cmp eax,7 (83/7)", {0x83, 0xF8, 0x07}, ARITH, 0});
    o.push_back({"and eax,0x7f (83/4)", {0x83, 0xE0, 0x7F}, ARITH, 0});
    o.push_back({"adc al,1 (80/2)", {0x80, 0xD0, 0x01}, ARITH, 0});
    o.push_back({"sbb al,1 (80/3)", {0x80, 0xD8, 0x01}, ARITH, 0});
    o.push_back({"adc eax,imm32 (15)", {0x15, 0x01, 0x00, 0x00, 0x80}, ARITH, 0});
    o.push_back({"sbb eax,imm32 (1d)", {0x1D, 0xFF, 0xFF, 0xFF, 0x7F}, ARITH, 0});
    o.push_back({"adc ecx,eax (13)", {0x13, 0xC8}, ARITH, 0});
    o.push_back({"sbb ecx,eax (1b)", {0x1B, 0xC8}, ARITH, 0});
    const uint8_t acc[] = {0x04, 0x0C, 0x14, 0x1C, 0x24, 0x2C, 0x34, 0x3C};
    for (uint8_t a8 : acc) {
        static char names[16][32];
        const int k = (a8 >> 3);
        std::snprintf(names[k], sizeof(names[k]), "acc8 op%02x al,0x9c", a8);
        o.push_back({names[k], {a8, 0x9C}, ARITH, 0});
        std::snprintf(names[8 + k], sizeof(names[8 + k]), "acc32 op%02x eax,imm", a8 + 1);
        o.push_back({names[8 + k], {static_cast<uint8_t>(a8 + 1), 0x01, 0xF0, 0xFF, 0x7F}, ARITH, 0});
    }
    o.push_back({"test al,0x81", {0xA8, 0x81}, CF | PF | ZF | SF | OF, 0});
    o.push_back({"test eax,imm", {0xA9, 0x00, 0x80, 0x00, 0x80}, CF | PF | ZF | SF | OF, 0});
    o.push_back({"or al,cl", {0x08, 0xC8}, CF | PF | ZF | SF | OF, 0});
    o.push_back({"and al,cl", {0x20, 0xC8}, CF | PF | ZF | SF | OF, 0});
    o.push_back({"xor al,cl", {0x30, 0xC8}, CF | PF | ZF | SF | OF, 0});
    o.push_back({"add ax,0x7fff", {0x66, 0x05, 0xFF, 0x7F}, ARITH, 0});
    o.push_back({"add ax,-1 (66 83)", {0x66, 0x83, 0xC0, 0xFF}, ARITH, 0});
    o.push_back({"sbb ax,1 (66 83)", {0x66, 0x83, 0xD8, 0x01}, ARITH, 0});
    o.push_back({"neg eax", {0xF7, 0xD8}, ARITH, 0});
    o.push_back({"not eax", {0xF7, 0xD0}, ARITH, 0});
    o.push_back({"inc eax", {0xFF, 0xC0}, ARITH, 0});
    o.push_back({"dec eax", {0xFF, 0xC8}, ARITH, 0});
    o.push_back({"inc al", {0xFE, 0xC0}, ARITH, 0});
    o.push_back({"neg al", {0xF6, 0xD8}, ARITH, 0});
    o.push_back({"mul ecx", {0xF7, 0xE1}, CF | OF, 0});
    o.push_back({"imul ecx", {0xF7, 0xE9}, CF | OF, 0});
    o.push_back({"mul cl", {0xF6, 0xE1}, CF | OF, 0});
    o.push_back({"imul cl", {0xF6, 0xE9}, CF | OF, 0});
    o.push_back({"imul eax,ecx", {0x0F, 0xAF, 0xC1}, CF | OF, 0});
    o.push_back({"imul eax,ecx,-3", {0x6B, 0xC1, 0xFD}, CF | OF, 0});
    o.push_back({"imul eax,ecx,0x12345", {0x69, 0xC1, 0x45, 0x23, 0x01, 0x00}, CF | OF, 0});
    o.push_back({"imul ax,cx", {0x66, 0x0F, 0xAF, 0xC1}, CF | OF, 0});
    o.push_back({"div ecx", {0xF7, 0xF1}, 0, 1});
    o.push_back({"idiv ecx", {0xF7, 0xF9}, 0, 2});
    o.push_back({"div cx", {0x66, 0xF7, 0xF1}, 0, 3});
    o.push_back({"div cl", {0xF6, 0xF1}, 0, 4});
    o.push_back({"idiv cl", {0xF6, 0xF9}, 0, 5});
    // Shifts by cl (count in ecx low bits): flags depend on the count, see Mask().
    o.push_back({"shl eax,cl", {0xD3, 0xE0}, 0, 6});
    o.push_back({"shr eax,cl", {0xD3, 0xE8}, 0, 6});
    o.push_back({"sar eax,cl", {0xD3, 0xF8}, 0, 6});
    o.push_back({"rol eax,cl", {0xD3, 0xC0}, 0, 6});
    o.push_back({"ror eax,cl", {0xD3, 0xC8}, 0, 6});
    o.push_back({"rcl eax,cl", {0xD3, 0xD0}, 0, 6});
    o.push_back({"rcr eax,cl", {0xD3, 0xD8}, 0, 6});
    o.push_back({"shl al,cl", {0xD2, 0xE0}, 0, 7});
    o.push_back({"sar al,cl", {0xD2, 0xF8}, 0, 7});
    o.push_back({"rol al,cl", {0xD2, 0xC0}, 0, 7});
    o.push_back({"rcr al,cl", {0xD2, 0xD8}, 0, 7});
    o.push_back({"shr ax,cl", {0x66, 0xD3, 0xE8}, 0, 8});
    o.push_back({"rcl ax,cl", {0x66, 0xD3, 0xD0}, 0, 8});
    o.push_back({"shld eax,edx,cl", {0x0F, 0xA5, 0xD0}, 0, 6});
    o.push_back({"shrd eax,edx,cl", {0x0F, 0xAD, 0xD0}, 0, 6});
    o.push_back({"shld eax,edx,7", {0x0F, 0xA4, 0xD0, 0x07}, CF | PF | ZF | SF, 0});
    o.push_back({"shrd eax,edx,13", {0x0F, 0xAC, 0xD0, 0x0D}, CF | PF | ZF | SF, 0});
    o.push_back({"shl eax,1", {0xD1, 0xE0}, ARITH, 0});
    o.push_back({"sar eax,1", {0xD1, 0xF8}, ARITH, 0});
    o.push_back({"shr eax,5", {0xC1, 0xE8, 0x05}, CF | PF | ZF | SF, 0});
    o.push_back({"sar eax,31", {0xC1, 0xF8, 0x1F}, CF | PF | ZF | SF, 0});
    o.push_back({"rcl eax,1", {0xD1, 0xD0}, CF | OF, 0});
    o.push_back({"bsf eax,ecx", {0x0F, 0xBC, 0xC1}, ZF, 9});
    o.push_back({"bsr eax,ecx", {0x0F, 0xBD, 0xC1}, ZF, 9});
    o.push_back({"bt eax,ecx", {0x0F, 0xA3, 0xC8}, CF, 0});
    o.push_back({"bts eax,ecx", {0x0F, 0xAB, 0xC8}, CF, 0});
    o.push_back({"btr eax,ecx", {0x0F, 0xB3, 0xC8}, CF, 0});
    o.push_back({"btc eax,ecx", {0x0F, 0xBB, 0xC8}, CF, 0});
    o.push_back({"bt eax,13", {0x0F, 0xBA, 0xE0, 0x0D}, CF, 0});
    o.push_back({"xadd eax,ecx", {0x0F, 0xC1, 0xC8}, ARITH, 0});
    o.push_back({"bswap eax", {0x0F, 0xC8}, ARITH, 0});
    o.push_back({"cdq", {0x99}, ARITH, 0});
    o.push_back({"cwde", {0x98}, ARITH, 0});
    o.push_back({"cwd", {0x66, 0x99}, ARITH, 0});
    o.push_back({"movsx eax,cl", {0x0F, 0xBE, 0xC1}, ARITH, 0});
    o.push_back({"movsx eax,cx", {0x0F, 0xBF, 0xC1}, ARITH, 0});
    o.push_back({"movzx eax,ch", {0x0F, 0xB6, 0xC5}, ARITH, 0});
    o.push_back({"xchg eax,edx", {0x92}, ARITH, 0});
    o.push_back({"lahf", {0x9F}, ARITH, 0});
    o.push_back({"sahf", {0x9E}, CF | PF | ZF | SF, 0});
    o.push_back({"cmc", {0xF5}, ARITH, 0});
    o.push_back({"lea eax,[ecx+edx*4+8]", {0x8D, 0x44, 0x91, 0x08}, ARITH, 0});
    // Forms the SecuROM VM uses (MACKY_OPSTAT over .securom). The pushfd ones compare the whole
    // low EFLAGS word in edx, AF (0x10) included: the VM saves and restores flags constantly.
    o.push_back({"add+pushfd (AF)", {0x01, 0xC8, 0x9C, 0x5A, 0x81, 0xE2, 0xFF, 0x0F, 0x00, 0x00}, 0, 0});
    o.push_back({"sub+pushfd (AF)", {0x29, 0xC8, 0x9C, 0x5A, 0x81, 0xE2, 0xFF, 0x0F, 0x00, 0x00}, 0, 0});
    o.push_back({"inc+pushfd (AF)", {0xFF, 0xC0, 0x9C, 0x5A, 0x81, 0xE2, 0xFF, 0x0F, 0x00, 0x00}, 0, 0});
    o.push_back({"popfd+pushfd", {0x81, 0xE1, 0xD5, 0x0C, 0x00, 0x00, 0x51, 0x9D, 0x9C, 0x5A, 0x81, 0xE2, 0xFF, 0x0F, 0x00, 0x00}, 0, 0});
    o.push_back({"rol eax,5 (c1/0)", {0xC1, 0xC0, 0x05}, CF, 0});
    o.push_back({"shl al,3 (c0/4)", {0xC0, 0xE0, 0x03}, CF | PF | ZF | SF, 0});
    o.push_back({"shr al,3 (c0/5)", {0xC0, 0xE8, 0x03}, CF | PF | ZF | SF, 0});
    o.push_back({"shl al,1 (d0/4)", {0xD0, 0xE0}, ARITH, 0});
    o.push_back({"shr al,1 (d0/5)", {0xD0, 0xE8}, ARITH, 0});
    o.push_back({"shr eax,1 (d1/5)", {0xD1, 0xE8}, ARITH, 0});
    o.push_back({"sar eax,1 (d1/7)", {0xD1, 0xF8}, ARITH, 0});
    o.push_back({"ror al,cl (d2/1)", {0xD2, 0xC8}, 0, 7});
    o.push_back({"sub al,5 (2c)", {0x2C, 0x05}, ARITH, 0});
    o.push_back({"xor al,0x5a (34)", {0x34, 0x5A}, ARITH, 0});
    o.push_back({"cmp al,0x80 (3c)", {0x3C, 0x80}, ARITH, 0});
    o.push_back({"and al,0x0f (24)", {0x24, 0x0F}, ARITH, 0});
    o.push_back({"sub eax,imm32 (2d)", {0x2D, 0x78, 0x56, 0x34, 0x92}, ARITH, 0});
    o.push_back({"xor eax,imm32 (35)", {0x35, 0x78, 0x56, 0x34, 0x92}, ARITH, 0});
    o.push_back({"test al,0x40 (a8)", {0xA8, 0x40}, ARITH, 0});
    o.push_back({"xchg al,cl (86)", {0x86, 0xC8}, ARITH, 0});
    o.push_back({"xchg ecx,eax (87)", {0x87, 0xC8}, ARITH, 0});
    o.push_back({"not al (f6/2)", {0xF6, 0xD0}, ARITH, 0});
    o.push_back({"test cl,0x81 (f6/0)", {0xF6, 0xC1, 0x81}, ARITH, 0});
    o.push_back({"mul edx (f7/4)", {0xF7, 0xE2}, CF | OF, 0});
    // pushad/popad do not exist in 64-bit mode, so the native harness cannot run them.
    o.push_back({"stc+adc", {0xF9, 0x11, 0xC8}, ARITH, 0});
    o.push_back({"clc+sbb", {0xF8, 0x19, 0xC8}, ARITH, 0});
    // cmp then setcc / cmovcc (all 16 conditions)
    for (uint8_t cc = 0; cc < 16; ++cc) {
        static char names[32][32];
        std::snprintf(names[cc], sizeof(names[cc]), "cmp+set%x al", cc);
        o.push_back({names[cc], {0x39, 0xC8, 0x0F, static_cast<uint8_t>(0x90 + cc), 0xC0}, ARITH, 0});
        std::snprintf(names[16 + cc], sizeof(names[16 + cc]), "cmp+cmov%x eax,edx", cc);
        o.push_back({names[16 + cc], {0x39, 0xC8, 0x0F, static_cast<uint8_t>(0x40 + cc), 0xC2}, ARITH, 0});
    }
    return o;
}

// Flags defined after a variable-count shift/rotate.
uint32_t ShiftMask(const char* name, uint32_t count, uint32_t width) {
    const bool rot = std::strncmp(name, "ro", 2) == 0, rc = std::strncmp(name, "rc", 2) == 0;
    const bool dbl = std::strncmp(name, "sh", 2) == 0 && (name[3] == 'd');
    const uint32_t c = count & 31u;
    if (c == 0) return ARITH; // nothing changes
    if (rc) { const uint32_t eff = c % (width + 1); if (eff == 0) return ARITH; return (eff == 1 ? CF | OF : CF) | PF | ZF | SF; }
    if (rot) return (c == 1 ? CF | OF : CF) | PF | ZF | SF;
    if (dbl && c > width) return 0;
    if (!rot && !dbl && c > width) return PF | ZF | SF; // CF undefined when count exceeds the operand
    return (c == 1 ? ARITH : CF | PF | ZF | SF);
}

Case Gen(uint32_t op_index, const Op& op) {
    Case c{op_index, Interesting(), Interesting(), Interesting(), Rand() & ARITH};
    switch (op.kind) {
        case 1: if (!c.ecx) c.ecx = 1; c.edx = c.edx % c.ecx; break;                         // div ecx
        case 2: if (!c.ecx) c.ecx = 3; if (c.ecx == 0xFFFFFFFFu) c.ecx = 7;                   // idiv ecx
                c.edx = (static_cast<int32_t>(c.eax) < 0) ? 0xFFFFFFFFu : 0u; break;
        case 3: if (!(c.ecx & 0xFFFF)) c.ecx |= 1; c.edx = (c.edx & 0xFFFF0000u) | ((c.edx & 0xFFFF) % (c.ecx & 0xFFFF)); break;
        case 4: if (!(c.ecx & 0xFF)) c.ecx |= 1; c.eax = (c.eax & 0xFFFF00FFu) | (((c.eax >> 8) & 0xFF) % (c.ecx & 0xFF)) << 8; break;
        case 5: { c.ecx = (c.ecx & ~0xFFu) | (3u + (Rand() % 100)); const int8_t lo = static_cast<int8_t>(c.eax); c.eax = (c.eax & 0xFFFF0000u) | (static_cast<uint16_t>(static_cast<int16_t>(lo))); break; }
        case 6: case 7: case 8: c.ecx = (c.ecx & ~0xFFu) | (Rand() % 40); break;
        case 9: break;
        default: break;
    }
    return c;
}

constexpr uint32_t kSlot = 16;

// Blob: per case `mov eax,flags; push eax; popf; mov eax,A; mov ecx,B; mov edx,C; <op>;
// mov [edi+d],eax; mov [edi+d+4],ecx; mov [edi+d+8],edx; pushf; pop eax; mov [edi+d+12],eax`.
std::vector<uint8_t> Blob(const std::vector<Op>& ops, const std::vector<Case>& cases) {
    std::vector<uint8_t> b;
    auto u32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); };
    for (size_t i = 0; i < cases.size(); ++i) {
        const Case& c = cases[i];
        const uint32_t d = static_cast<uint32_t>(i) * kSlot;
        b.push_back(0xB8); u32(c.flags | 0x2u); b.push_back(0x50); b.push_back(0x9D);
        b.push_back(0xB8); u32(c.eax);
        b.push_back(0xB9); u32(c.ecx);
        b.push_back(0xBA); u32(c.edx);
        b.insert(b.end(), ops[c.op].bytes.begin(), ops[c.op].bytes.end());
        b.push_back(0x89); b.push_back(0x87); u32(d);
        b.push_back(0x89); b.push_back(0x8F); u32(d + 4);
        b.push_back(0x89); b.push_back(0x97); u32(d + 8);
        b.push_back(0x9C); b.push_back(0x58);
        b.push_back(0x89); b.push_back(0x87); u32(d + 12);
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

} // namespace

#ifdef DIFFTEST_NATIVE
int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s expected.bin\n", argv[0]); return 2; }
    const auto ops = Ops();
    const auto cases = MakeCases(ops, 64);
    const auto blob = Blob(ops, cases);
    void* code = mmap(nullptr, blob.size(), PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (code == MAP_FAILED) { std::perror("mmap"); return 1; }
    std::memcpy(code, blob.data(), blob.size());
    std::vector<uint32_t> out(cases.size() * 4, 0);
    // rdi = output buffer; the blob touches rax, rcx, rdx only.
    reinterpret_cast<void (*)(uint32_t*)>(code)(out.data());
    FILE* f = std::fopen(argv[1], "wb");
    std::fwrite(out.data(), 4, out.size(), f);
    std::fclose(f);
    std::printf("%zu cases, %zu ops\n", cases.size(), ops.size());
    return 0;
}
#else
namespace {
void W16(std::vector<uint8_t>& b, size_t o, uint16_t v) { std::memcpy(b.data() + o, &v, 2); }
void W32(std::vector<uint8_t>& b, size_t o, uint32_t v) { std::memcpy(b.data() + o, &v, 4); }

// PE32: .text at 0x401000 (prologue + blob), .data at 0x600000 (results).
std::vector<uint8_t> BuildPe(const std::vector<uint8_t>& code, uint32_t data_size) {
    const uint32_t text_raw = (static_cast<uint32_t>(code.size()) + 0x1FF) & ~0x1FFu;
    std::vector<uint8_t> pe(0x400 + text_raw, 0);
    W16(pe, 0, 0x5A4D); W32(pe, 0x3C, 0x80); W32(pe, 0x80, 0x4550); W16(pe, 0x84, 0x14C); W16(pe, 0x86, 2); W16(pe, 0x94, 0xE0);
    W16(pe, 0x98, 0x10B);
    W32(pe, 0x98 + 16, 0x1000); W32(pe, 0x98 + 28, 0x400000);
    const uint32_t data_rva = 0x200000;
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
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s expected.bin\n", argv[0]); return 2; }
    const auto ops = Ops();
    const auto cases = MakeCases(ops, 64);
    std::vector<uint32_t> expected(cases.size() * 4, 0);
    FILE* f = std::fopen(argv[1], "rb");
    if (!f || std::fread(expected.data(), 4, expected.size(), f) != expected.size()) { std::fprintf(stderr, "cannot read %s\n", argv[1]); return 1; }
    std::fclose(f);
    // One PE per op, so a missing opcode only fails that op.
    std::vector<uint32_t> got_all(cases.size() * 4, 0);
    std::vector<std::string> unsupported(ops.size());
    for (uint32_t oi = 0; oi < ops.size(); ++oi) {
        std::vector<Case> sub;
        std::vector<size_t> idx;
        for (size_t i = 0; i < cases.size(); ++i) if (cases[i].op == oi) { sub.push_back(cases[i]); idx.push_back(i); }
        std::vector<uint8_t> code = {0xBF, 0x00, 0x00, 0x60, 0x00}; // mov edi, 0x600000 (32-bit only prologue)
        const auto blob = Blob(ops, sub);
        code.insert(code.end(), blob.begin(), blob.end());
        const auto pe_bytes = BuildPe(code, static_cast<uint32_t>(sub.size()) * kSlot);
        macky::PeImage pe;
        macky::X86HybridExecutor exec;
        if (!pe.LoadFromBytes(pe_bytes) || !exec.LoadPe(pe, 0x04000000u)) { std::fprintf(stderr, "load failed\n"); return 1; }
        const auto res = exec.RunFromEntry(static_cast<uint64_t>(sub.size()) * 64 + 1000);
        if (!res.halted_cleanly) { unsupported[oi] = res.error.substr(0, 60); continue; }
        for (size_t k = 0; k < sub.size(); ++k) exec.ReadGuestBytes(0x600000u + static_cast<uint32_t>(k) * kSlot, &got_all[idx[k] * 4], 16);
    }
    std::vector<int> fails(ops.size(), 0);
    int total = 0;
    for (size_t i = 0; i < cases.size(); ++i) {
        const Case& c = cases[i];
        const Op& op = ops[c.op];
        if (!unsupported[c.op].empty()) continue;
        const uint32_t* got = &got_all[i * 4];
        const uint32_t* exp = &expected[i * 4];
        uint32_t mask = op.flag_mask;
        if (op.kind >= 6 && op.kind <= 8) mask = ShiftMask(op.name, c.ecx, op.kind == 7 ? 8 : op.kind == 8 ? 16 : 32);
        bool regs_ok = (!op.cmp_eax || got[0] == exp[0]) && (!op.cmp_ecx || got[1] == exp[1]) && (!op.cmp_edx || got[2] == exp[2]);
        if (op.kind == 9 && c.ecx == 0) regs_ok = got[1] == exp[1] && got[2] == exp[2]; // bsf/bsr of 0: dest undefined
        const bool flags_ok = (got[3] & mask) == (exp[3] & mask);
        if (regs_ok && flags_ok) continue;
        ++total;
        if (fails[c.op]++ < 3) {
            std::printf("FAIL %-22s in eax=%08x ecx=%08x edx=%08x fl=%03x | got %08x %08x %08x fl=%03x | want %08x %08x %08x fl=%03x (mask %03x)\n",
                        op.name, c.eax, c.ecx, c.edx, c.flags, got[0], got[1], got[2], got[3] & 0xFD5, exp[0], exp[1], exp[2], exp[3] & 0xFD5, mask);
        }
    }
    for (size_t i = 0; i < ops.size(); ++i) if (!unsupported[i].empty()) { std::printf("UNSUPPORTED %-22s %s\n", ops[i].name, unsupported[i].c_str()); ++total; }
    std::printf("%d mismatches in %zu cases (%zu ops)\n", total, cases.size(), ops.size());
    for (size_t i = 0; i < ops.size(); ++i) if (fails[i]) std::printf("  %-24s %d\n", ops[i].name, fails[i]);
    return total ? 1 : 0;
}
#endif
