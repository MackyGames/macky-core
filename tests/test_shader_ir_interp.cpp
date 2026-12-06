// CPU interpreter of macky::ir (shader_ir_interp): vertex shaders built token by token, lowered
// by D3D9ShaderTranslator::LowerBytecode and run with IrVertexRunner. Expected numbers are
// worked out by hand: skinning palette through a0, the math ops with the D3D9 conventions of
// the MSL prelude (rcp(0) = FLT_MAX, lit, ...), flow control, predication, `def` constants.

#include "macky/d3d9_shader_translator.hpp"
#include "macky/shader_ir.hpp"
#include "macky/shader_ir_interp.hpp"

#include <algorithm>
#include <cassert>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <string>
#include <vector>

namespace {

// ---- Token builders -------------------------------------------------------------------------

enum : uint32_t {
    kTemp = 0, kInput = 1, kConst = 2, kAddr = 3, kTex = 3, kRastOut = 4, kAttrOut = 5, kOutput = 6, kConstInt = 7,
    kColorOut = 8, kDepthOut = 9, kSampler = 10, kConstBool = 14, kLoop = 15, kMisc = 17, kLabel = 18, kPred = 19,
};

uint32_t Bits(uint32_t type) { return ((type & 7u) << 28) | ((type & 0x18u) << 8); }
uint32_t D(uint32_t type, uint32_t num, uint32_t mask = 0xF, uint32_t rmod = 0, int shift = 0) {
    return 0x80000000u | Bits(type) | (mask << 16) | (rmod << 20) | ((static_cast<uint32_t>(shift) & 0xFu) << 24) | num;
}
constexpr uint32_t kId = 0xE4u;
constexpr uint32_t Sw(uint32_t x, uint32_t y, uint32_t z, uint32_t w) { return x | (y << 2) | (z << 4) | (w << 6); }
uint32_t S(uint32_t type, uint32_t num, uint32_t swz = kId, uint32_t mod = 0) {
    return 0x80000000u | Bits(type) | (swz << 16) | (mod << 24) | num;
}
uint32_t SR(uint32_t type, uint32_t num, uint32_t swz = kId, uint32_t mod = 0) { return S(type, num, swz, mod) | 0x2000u; }
uint32_t Rel(uint32_t type, uint32_t num, uint32_t comp) { return 0x80000000u | Bits(type) | (Sw(comp, comp, comp, comp) << 16) | num; }
uint32_t F(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
uint32_t Usage(uint32_t u, uint32_t idx = 0) { return 0x80000000u | u | (idx << 16); }
uint32_t SampT(uint32_t t) { return 0x80000000u | (t << 27); }

enum : uint32_t { kU_Pos = 0, kU_BlendW = 1, kU_BlendI = 2, kU_Normal = 3, kU_PSize = 4, kU_Tex = 5, kU_Tangent = 6,
                  kU_Binormal = 7, kU_TessF = 8, kU_PosT = 9, kU_Color = 10, kU_Fog = 11, kU_Depth = 12, kU_Sample = 13 };

struct B {
    std::vector<uint32_t> t;
    bool sm1;
    explicit B(uint32_t ver) : sm1(((ver >> 8) & 0xFFu) < 2) { t.push_back(ver); }
    B& I(uint32_t op, std::initializer_list<uint32_t> p, uint32_t control = 0, bool pred = false) {
        const uint32_t len = sm1 ? 0u : static_cast<uint32_t>(p.size());
        t.push_back(op | (control << 16) | (len << 24) | (pred ? 0x10000000u : 0u));
        t.insert(t.end(), p.begin(), p.end());
        return *this;
    }
    B& Def(uint32_t reg, float x, float y, float z, float w) { return I(81, {D(kConst, reg), F(x), F(y), F(z), F(w)}); }
    B& DefI(uint32_t reg, int x, int y, int z, int w) {
        return I(48, {D(kConstInt, reg), static_cast<uint32_t>(x), static_cast<uint32_t>(y), static_cast<uint32_t>(z), static_cast<uint32_t>(w)});
    }
    B& DefB(uint32_t reg, uint32_t v) { return I(47, {D(kConstBool, reg), v}); }
    B& Dcl(uint32_t usage_tok, uint32_t dst) { return I(31, {usage_tok, dst}); }
    B& Comment(std::initializer_list<uint32_t> words) {
        t.push_back(0xFFFEu | (static_cast<uint32_t>(words.size()) << 16));
        t.insert(t.end(), words.begin(), words.end());
        return *this;
    }
    std::vector<uint32_t> End() { t.push_back(0x0000FFFFu); return t; }
};


// ---- Harness --------------------------------------------------------------------------------

struct Lowered {
    macky::ir::IrProgram prog;
    macky::TranslatedShader info;
};

Lowered Lower(const std::vector<uint32_t>& t) {
    Lowered l;
    const bool ok = macky::D3D9ShaderTranslator().LowerBytecode(t.data(), t.size(), &l.prog, &l.info);
    if (!ok) std::cerr << "lower failed: " << l.info.error << "\n";
    assert(ok);
    return l;
}

struct Consts {
    std::vector<float> f = std::vector<float>(256 * 4, 0.0f);
    int32_t i[16][4] = {};
    uint32_t b[16] = {};
    void F4(uint32_t reg, float x, float y, float z, float w) { f[reg * 4] = x; f[reg * 4 + 1] = y; f[reg * 4 + 2] = z; f[reg * 4 + 3] = w; }
};

macky::ir::IrInterpState Fresh(const Consts& c) {
    macky::ir::IrInterpState st;
    st.const_f = c.f.data();
    st.const_f_count = 256;
    st.const_i = c.i;
    st.const_b = c.b;
    return st;
}

bool Run(const Lowered& l, macky::ir::IrInterpState& st) {
    std::string err;
    macky::ir::IrVertexRunner r(l.prog);
    if (!r.Unsupported().empty()) std::cerr << "unsupported: " << r.Unsupported() << "\n";
    const bool ok = r.Run(st, &err);
    if (!ok) std::cerr << "run failed: " << err << "\n";
    return ok;
}

bool Near(float a, float b) { return std::fabs(a - b) <= 1e-5f * std::max(1.0f, std::fabs(b)); }

void Expect(const float* got, std::initializer_list<float> want, const char* what) {
    int k = 0;
    for (float w : want) {
        if (!Near(got[k], w)) {
            std::cerr << "[test_shader_ir_interp] " << what << ": lane " << k << " got " << got[k] << " want " << w << "\n";
            assert(false);
        }
        ++k;
    }
}

constexpr uint32_t kVs20 = 0xFFFE0200u, kVs2x = 0xFFFE0201u, kVs11 = 0xFFFE0101u, kVs30 = 0xFFFE0300u;

// (a) Skinning with a bone palette addressed through a0: each bone is 3 rows of c at
// c[10 + 3 * index]; the vertex's BLENDINDICES (v1.x, already * 3) feeds mova.
void TestSkinningPalette() {
    const auto tokens = B(kVs20)
        .Dcl(Usage(kU_Pos), D(kInput, 0)).Dcl(Usage(kU_BlendI), D(kInput, 1)).Dcl(Usage(kU_Color, 0), D(kInput, 2))
        .I(46, {D(kAddr, 0, 0x1), S(kInput, 1)})                                        // mova a0.x, v1
        .I(9, {D(kTemp, 0, 0x1), S(kInput, 0), SR(kConst, 10), Rel(kAddr, 0, 0)})       // dp4 r0.x, v0, c[a0.x + 10]
        .I(9, {D(kTemp, 0, 0x2), S(kInput, 0), SR(kConst, 11), Rel(kAddr, 0, 0)})       // dp4 r0.y, v0, c[a0.x + 11]
        .I(9, {D(kTemp, 0, 0x4), S(kInput, 0), SR(kConst, 12), Rel(kAddr, 0, 0)})       // dp4 r0.z, v0, c[a0.x + 12]
        .I(1, {D(kTemp, 0, 0x8), S(kConst, 0, Sw(3, 3, 3, 3))})                         // mov r0.w, c0.w (1)
        .I(1, {D(kRastOut, 0), S(kTemp, 0)})                                            // oPos
        .I(5, {D(kAttrOut, 0), S(kInput, 2), S(kConst, 1)})                             // oD0 = v2 * c1
        .End();
    const Lowered l = Lower(tokens);
    Consts c;
    c.F4(0, 0, 0, 0, 1);
    c.F4(1, 0.5f, 1.0f, 2.0f, 1.0f);
    // Bone 0: x + 1. Bone 1: scale 2, y + 5. Bone 2: rotate 90 degrees about z.
    c.F4(10, 1, 0, 0, 1); c.F4(11, 0, 1, 0, 0); c.F4(12, 0, 0, 1, 0);
    c.F4(13, 2, 0, 0, 0); c.F4(14, 0, 2, 0, 5); c.F4(15, 0, 0, 2, 0);
    c.F4(16, 0, -1, 0, 0); c.F4(17, 1, 0, 0, 0); c.F4(18, 0, 0, 1, 0);
    for (uint32_t bone = 0; bone < 3; ++bone) {
        macky::ir::IrInterpState st = Fresh(c);
        const float pos[4] = {1, 2, 3, 1};
        std::memcpy(st.in[0], pos, 16);
        st.in[1][0] = static_cast<float>(bone * 3);
        const float col[4] = {1, 0.5f, 0.25f, 1};
        std::memcpy(st.in[2], col, 16);
        assert(Run(l, st));
        if (bone == 0) Expect(st.out[10], {2, 2, 3, 1}, "bone 0 oPos");
        if (bone == 1) Expect(st.out[10], {2, 9, 6, 1}, "bone 1 oPos");
        if (bone == 2) Expect(st.out[10], {-2, 1, 3, 1}, "bone 2 oPos");
        Expect(st.out[8], {0.5f, 0.5f, 0.5f, 1}, "oD0 = v2 * c1");
    }
    // A palette index past the constant file reads zeros (macky_c), no crash.
    macky::ir::IrInterpState st = Fresh(c);
    st.in[1][0] = 300.0f;
    assert(Run(l, st));
    Expect(st.out[10], {0, 0, 0, 1}, "out of range palette index");
}

// Math ops with the D3D9 conventions of the MSL prelude.
void TestMath() {
    const auto tokens = B(kVs20)
        .Dcl(Usage(kU_Pos), D(kInput, 0))
        .I(6, {D(kOutput, 0), S(kInput, 0, Sw(0, 0, 0, 0))})                           // oT0 = rcp(v0.x)
        .I(7, {D(kOutput, 1), S(kInput, 0, Sw(1, 1, 1, 1))})                           // oT1 = rsq(v0.y)
        .I(16, {D(kOutput, 2), S(kConst, 0)})                                          // oT2 = lit(c0)
        .I(15, {D(kOutput, 3), S(kConst, 1)})                                          // oT3 = log(c1.x)
        .I(14, {D(kOutput, 4), S(kConst, 1, Sw(1, 1, 1, 1))})                          // oT4 = exp(c1.y)
        .I(19, {D(kOutput, 5), S(kConst, 2)})                                          // oT5 = frc(c2)
        .I(12, {D(kTemp, 0), S(kConst, 2), S(kConst, 3)})                              // slt
        .I(13, {D(kTemp, 1), S(kConst, 2), S(kConst, 3)})                              // sge
        .I(2, {D(kOutput, 6), S(kTemp, 0), S(kTemp, 1)})                               // oT6 = slt + sge
        .I(4, {D(kTemp, 2), S(kConst, 2), S(kConst, 3), S(kConst, 4)})                 // mad
        .I(10, {D(kTemp, 3), S(kTemp, 2), S(kConst, 4)})                               // min
        .I(11, {D(kTemp, 4), S(kTemp, 2), S(kConst, 4)})                               // max
        .I(8, {D(kTemp, 5), S(kTemp, 3), S(kTemp, 4)})                                 // dp3
        .I(2, {D(kOutput, 7), S(kTemp, 5), S(kTemp, 2)})                               // oT7 = dp3 + mad
        .I(1, {D(kRastOut, 0), S(kTemp, 3)})
        .End();
    const Lowered l = Lower(tokens);
    Consts c;
    c.F4(0, 0.5f, 2.0f, 0.0f, 3.0f);   // lit: n.l 0.5, n.h 2, power 3
    c.F4(1, 8.0f, 3.0f, 0, 0);
    c.F4(2, 1.25f, -0.5f, 2.0f, 0.0f);
    c.F4(3, 1.0f, 0.0f, 2.0f, 0.5f);
    c.F4(4, 0.5f, 1.0f, -1.0f, 2.0f);
    macky::ir::IrInterpState st = Fresh(c);
    st.in[0][0] = 4.0f;
    st.in[0][1] = 0.0f;
    assert(Run(l, st));
    Expect(st.out[0], {0.25f, 0.25f, 0.25f, 0.25f}, "rcp(4)");
    assert(st.out[1][0] == FLT_MAX); // rsq(0)
    Expect(st.out[2], {1.0f, 0.5f, 8.0f, 1.0f}, "lit");
    Expect(st.out[3], {3.0f, 3.0f, 3.0f, 3.0f}, "log2(8)");
    Expect(st.out[4], {8.0f, 8.0f, 8.0f, 8.0f}, "exp2(3)");
    Expect(st.out[5], {0.25f, 0.5f, 0.0f, 0.0f}, "frc");
    Expect(st.out[6], {1.0f, 1.0f, 1.0f, 1.0f}, "slt + sge (complementary)");
    // mad = c2 * c3 + c4 = (1.75, 1, 3, 2); min with c4 = (0.5, 1, -1, 2); max = (1.75, 1, 3, 2).
    Expect(st.out[10], {0.5f, 1.0f, -1.0f, 2.0f}, "min (oPos)");
    // dp3(min, max) = 0.875 + 1 - 3 = -1.125; + mad = (0.625, -0.125, 1.875, 0.875)
    Expect(st.out[7], {0.625f, -0.125f, 1.875f, 0.875f}, "dp3 + mad");
    // rcp(0) = FLT_MAX with the sign dropped: the product 0 * FLT_MAX stays 0.
    Consts z;
    macky::ir::IrInterpState sz = Fresh(z);
    assert(Run(l, sz));
    assert(sz.out[0][0] == FLT_MAX);
}

// vs_2_0 flow control: rep, loop with c[aL + n], breakc, if / else with defb and runtime bool,
// nested calls, defi, `def` winning over the application's constant.
void TestFlow() {
    const auto tokens = B(kVs20)
        .DefI(0, 3, 0, 0, 0).DefI(1, 4, 2, 1, 0).DefB(0, 1).Def(5, 10, 20, 30, 40)
        .Dcl(Usage(kU_Pos), D(kInput, 0))
        .I(1, {D(kTemp, 0), S(kConst, 100)})                                           // r0 = c100 (zero)
        .I(38, {S(kConstInt, 0)})                                                      // rep i0 (3x)
        .I(2, {D(kTemp, 0), S(kTemp, 0), S(kConst, 1)})                                // r0 += c1
        .I(39, {})
        .I(1, {D(kTemp, 1), S(kConst, 100)})
        .I(27, {S(kLoop, 0), S(kConstInt, 1)})                                         // loop aL, i1 (4 iterations: 2,3,4,5)
        .I(2, {D(kTemp, 1), S(kTemp, 1), SR(kConst, 40), Rel(kLoop, 0, 0)})            // r1 += c[aL + 40]
        .I(45, {S(kTemp, 1, Sw(0, 0, 0, 0)), S(kConst, 2, Sw(0, 0, 0, 0))}, 1)          // breakc_gt r1.x, c2.x
        .I(29, {})
        .I(40, {S(kConstBool, 0)})                                                     // if b0 (def true)
        .I(1, {D(kTemp, 2), S(kConst, 3)})
        .I(42, {})
        .I(1, {D(kTemp, 2), S(kConst, 4)})
        .I(43, {})
        .I(40, {S(kConstBool, 3)})                                                     // if b3 (application false)
        .I(1, {D(kTemp, 3), S(kConst, 3)})
        .I(42, {})
        .I(1, {D(kTemp, 3), S(kConst, 4)})
        .I(43, {})
        .I(25, {S(kLabel, 0)})                                                         // call l0 (calls l1)
        .I(1, {D(kOutput, 0), S(kTemp, 0)})
        .I(1, {D(kOutput, 1), S(kTemp, 1)})
        .I(1, {D(kOutput, 2), S(kTemp, 2)})
        .I(1, {D(kOutput, 3), S(kTemp, 3)})
        .I(1, {D(kOutput, 4), S(kTemp, 4)})
        .I(1, {D(kOutput, 5), S(kConst, 5)})                                           // def wins
        .I(1, {D(kRastOut, 0), S(kInput, 0)})
        .I(28, {})
        .I(30, {S(kLabel, 0)})
        .I(2, {D(kTemp, 4), S(kConst, 6), S(kConst, 7)})
        .I(25, {S(kLabel, 1)})
        .I(28, {})
        .I(30, {S(kLabel, 1)})
        .I(5, {D(kTemp, 4), S(kTemp, 4), S(kConst, 8)})
        .I(28, {})
        .End();
    const Lowered l = Lower(tokens);
    Consts c;
    c.F4(1, 1, 2, 3, 4);
    c.F4(2, 5.5f, 0, 0, 0);
    c.F4(3, 7, 7, 7, 7);
    c.F4(4, 9, 9, 9, 9);
    c.F4(5, -1, -1, -1, -1); // overridden by def c5
    c.F4(6, 1, 1, 1, 1); c.F4(7, 2, 2, 2, 2); c.F4(8, 3, 3, 3, 3);
    // c[40..] = 1, 2, 3, 4, 5, 6: loop adds c42, c43, c44, c45 = 3, 4, 5, 6 -> breakc after r1.x > 5.5 (3 + 4 = 7 > 5.5)
    for (uint32_t i = 0; i < 6; ++i) c.F4(40 + i, static_cast<float>(i + 1), 0, 0, 0);
    macky::ir::IrInterpState st = Fresh(c);
    assert(Run(l, st));
    Expect(st.out[0], {3, 6, 9, 12}, "rep 3x");
    Expect(st.out[1], {7, 0, 0, 0}, "loop aL / breakc");
    Expect(st.out[2], {7, 7, 7, 7}, "if b0 (def true)");
    Expect(st.out[3], {9, 9, 9, 9}, "else (runtime false)");
    Expect(st.out[4], {9, 9, 9, 9}, "nested call: (1 + 2) * 3");
    Expect(st.out[5], {10, 20, 30, 40}, "def beats the application's c5");
    st.const_b = nullptr;
    macky::ir::IrInterpState s2 = Fresh(c);
    c.b[3] = 1;
    s2 = Fresh(c);
    assert(Run(l, s2));
    Expect(s2.out[3], {7, 7, 7, 7}, "if b3 (runtime true)");
}

// vs_2_x predication: setp, predicated write and mova, per-lane masks.
void TestPredication() {
    const auto tokens = B(kVs2x)
        .Dcl(Usage(kU_Pos), D(kInput, 0))
        .I(94, {D(kPred, 0), S(kInput, 0), S(kConst, 0)}, 1)                            // setp_gt p0, v0, c0
        .I(1, {D(kTemp, 0), S(kConst, 1)})                                             // r0 = c1
        .I(1, {D(kTemp, 0), S(kPred, 0), S(kConst, 2)}, 0, true)                                    // (p0) mov r0, c2 (per lane)
        .I(46, {D(kAddr, 0, 0x1), S(kConst, 3)})                                       // mova a0.x, c3.x
        .I(46, {D(kAddr, 0, 0x1), S(kPred, 0), S(kConst, 4)}, 0, true)                              // (p0) mova a0.x, c4.x
        .I(1, {D(kOutput, 0), S(kTemp, 0)})
        .I(1, {D(kOutput, 1), SR(kConst, 10), Rel(kAddr, 0, 0)})                       // c[a0.x + 10]
        .I(1, {D(kRastOut, 0), S(kInput, 0)})
        .End();
    const Lowered l = Lower(tokens);
    Consts c;
    c.F4(0, 0, 0, 0, 0);
    c.F4(1, 1, 1, 1, 1);
    c.F4(2, 2, 2, 2, 2);
    c.F4(3, 1, 0, 0, 0);
    c.F4(4, 2, 0, 0, 0);
    c.F4(11, 11, 11, 11, 11); c.F4(12, 12, 12, 12, 12);
    macky::ir::IrInterpState st = Fresh(c);
    const float v[4] = {1, -1, 1, -1}; // p0 = (true, false, true, false)
    std::memcpy(st.in[0], v, 16);
    assert(Run(l, st));
    Expect(st.out[0], {2, 1, 2, 1}, "predicated mov per lane");
    Expect(st.out[1], {12, 12, 12, 12}, "predicated mova: p0.x set -> a0.x = 2");
    st = Fresh(c);
    const float v2[4] = {-1, -1, -1, -1};
    std::memcpy(st.in[0], v2, 16);
    assert(Run(l, st));
    Expect(st.out[0], {1, 1, 1, 1}, "p0 all false");
    Expect(st.out[1], {11, 11, 11, 11}, "predicated mova skipped: a0.x = 1");
}

// vs_3_0: declared outputs (reg -> semantic through prog.io), dcl'd inputs, mova rounds.
void TestVs30Outputs() {
    const auto tokens = B(kVs30)
        .Dcl(Usage(kU_Pos), D(kInput, 0)).Dcl(Usage(kU_Color, 0), D(kInput, 1))
        .Dcl(Usage(kU_Pos), D(kOutput, 3)).Dcl(Usage(kU_Color, 0), D(kOutput, 1)).Dcl(Usage(kU_Tex, 2), D(kOutput, 6))
        .I(46, {D(kAddr, 0, 0x1), S(kConst, 0)})                                       // mova a0.x, c0.x (1.5 -> 2 in model 2+)
        .I(1, {D(kOutput, 3), S(kInput, 0)})
        .I(1, {D(kOutput, 1), SR(kConst, 10), Rel(kAddr, 0, 0)})
        .I(1, {D(kOutput, 6), S(kInput, 1)})
        .End();
    const Lowered l = Lower(tokens);
    Consts c;
    c.F4(0, 1.5f, 0, 0, 0);
    c.F4(12, 0.25f, 0.5f, 0.75f, 1.0f);
    macky::ir::IrInterpState st = Fresh(c);
    const float p[4] = {3, 4, 5, 1}, col[4] = {0.1f, 0.2f, 0.3f, 0.4f};
    std::memcpy(st.in[0], p, 16);
    std::memcpy(st.in[1], col, 16);
    assert(Run(l, st));
    Expect(st.out[3], {3, 4, 5, 1}, "o3 (position)");
    Expect(st.out[1], {0.25f, 0.5f, 0.75f, 1.0f}, "o1 (colour) through c[a0.x + 10], a0.x = 2");
    Expect(st.out[6], {0.1f, 0.2f, 0.3f, 0.4f}, "o6 (texcoord 2)");
    bool pos = false, color = false, tex = false;
    for (const macky::ir::IrIoDecl& io : l.prog.io) {
        if (io.file != macky::ir::IrRegFile::Output) continue;
        pos |= io.reg == 3 && io.semantic == macky::ir::IrSemantic::Position;
        color |= io.reg == 1 && io.semantic == macky::ir::IrSemantic::Color && io.semantic_index == 0;
        tex |= io.reg == 6 && io.semantic == macky::ir::IrSemantic::TexCoord && io.semantic_index == 2;
    }
    assert(pos && color && tex);
    assert(macky::ir::IrWrittenOutputs(l.prog) == ((1u << 3) | (1u << 1) | (1u << 6)));
}

// vs_1_1: a0 floors (no +0.5), dp4 against a matrix by rows (m4x4), the legacy output registers.
void TestVs11() {
    const auto tokens = B(kVs11)
        .Dcl(Usage(kU_Pos), D(kInput, 0))
        .I(20, {D(kRastOut, 0), S(kInput, 0), S(kConst, 4)})                           // m4x4 oPos, v0, c4
        .I(1, {D(kAddr, 0, 0x1), S(kConst, 0)})                                        // mov a0.x, c0.x: floor(1.9) = 1
        .I(1, {D(kAttrOut, 0), SR(kConst, 20)})                                        // oD0 = c[a0.x + 20]
        .I(1, {D(kRastOut, 1, 0x1), S(kConst, 0, Sw(1, 1, 1, 1))})                     // oFog
        .End();
    const Lowered l = Lower(tokens);
    Consts c;
    c.F4(0, 1.9f, 0.7f, 0, 0);
    c.F4(4, 1, 0, 0, 0); c.F4(5, 0, 1, 0, 0); c.F4(6, 0, 0, 1, 0); c.F4(7, 5, 6, 7, 1);
    c.F4(21, 0.5f, 0.5f, 0.5f, 0.5f);
    macky::ir::IrInterpState st = Fresh(c);
    const float p[4] = {1, 2, 3, 1};
    std::memcpy(st.in[0], p, 16);
    assert(Run(l, st));
    // m4x4 treats c4..c7 as ROWS of the matrix: oPos.k = dot(v0, c[4 + k]).
    Expect(st.out[10], {1, 2, 3, 1 * 5 + 2 * 6 + 3 * 7 + 1}, "m4x4 rows");
    Expect(st.out[8], {0.5f, 0.5f, 0.5f, 0.5f}, "a0 floor in vs_1_1");
    Expect(st.out[11], {0.7f, 0, 0, 0}, "oFog");
}

// Programs the interpreter cannot run say so (no silent skipping).
void TestUnsupported() {
    macky::ir::IrProgram p;
    p.stage = macky::ir::ShaderStage::Vertex;
    p.model_major = 3;
    macky::ir::IrInstruction in;
    in.op = macky::ir::IrOp::TexSample;
    p.code.push_back(in);
    const std::string why = macky::ir::IrInterpSupported(p);
    assert(!why.empty() && why.find("texture") != std::string::npos);
    macky::ir::IrInterpState st;
    std::string err;
    assert(!macky::ir::RunIrVertex(p, st, &err) && !err.empty());
    // A pixel program is not a vertex program.
    macky::ir::IrProgram px;
    px.stage = macky::ir::ShaderStage::Fragment;
    assert(!macky::ir::IrInterpSupported(px).empty());
    // Hand-built IR, no D3D9 parser: oT0 = v0 * 2 + 1 with saturate and shift (_x2).
    macky::ir::IrProgram h;
    h.stage = macky::ir::ShaderStage::Vertex;
    h.model_major = 3;
    macky::ir::IrInstruction mad;
    mad.op = macky::ir::IrOp::Mad;
    mad.dst.file = macky::ir::IrRegFile::Output;
    mad.dst.index = 1;
    mad.src_count = 3;
    mad.src[0].file = macky::ir::IrRegFile::Input;
    mad.src[1].file = macky::ir::IrRegFile::Immediate;
    mad.src[2].file = macky::ir::IrRegFile::Immediate;
    const float two = 2.0f, one = 1.0f;
    for (int k = 0; k < 4; ++k) { std::memcpy(&mad.src[1].imm[static_cast<size_t>(k)], &two, 4); std::memcpy(&mad.src[2].imm[static_cast<size_t>(k)], &one, 4); }
    mad.saturate = true;
    h.code.push_back(mad);
    macky::ir::IrInterpState sh;
    const float v[4] = {-1.0f, 0.0f, 0.25f, 2.0f};
    std::memcpy(sh.in[0], v, 16);
    assert(macky::ir::RunIrVertex(h, sh, &err));
    Expect(sh.out[1], {0.0f, 1.0f, 1.0f, 1.0f}, "hand-built IR mad + saturate");
}

// ---- Differential: IrVertexBatch against IrVertexRunner::Run, byte by byte ----------------------

struct Rng {
    uint64_t s;
    uint32_t Next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return static_cast<uint32_t>(s >> 16); }
    uint32_t Below(uint32_t n) { return Next() % n; }
    bool One(uint32_t in) { return Below(in) == 0; }
};

// Ordinary values mixed with zeros, infinities, NaNs, denormals, huge numbers and raw bits.
float Wild(Rng& r) {
    static const uint32_t kSpecial[] = {0x00000000u, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x7F800000u, 0xFF800000u, 0xFFC12345u,
                                        0x00000001u, 0x807FFFFFu, 0x00800000u, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x3F000000u, 0x4F000000u,
                                        0xCF000000u, 0x4E800000u, 0x7F812345u};
    uint32_t bits;
    switch (r.Below(8)) {
        case 0: bits = kSpecial[r.Below(17)]; break;
        case 1: bits = r.Next(); break;
        case 2: return static_cast<float>(static_cast<int>(r.Below(600)) - 300); // palette indices, some out of range
        default: return (static_cast<float>(r.Below(20001)) - 10000.0f) / 1000.0f;
    }
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}

struct DiffCount { uint64_t programs = 0, vertices = 0, batched = 0, failed = 0; };

// Every lane count from 1 to kWidth, twice (the second run must not see the first one's state).
void Compare(const macky::ir::IrProgram& prog, Rng& r, DiffCount& n, const char* what, bool must_batch) {
    using macky::ir::IrVertexBatch;
    macky::ir::IrVertexRunner runner(prog);
    if (!runner.Unsupported().empty()) std::cerr << what << ": " << runner.Unsupported() << "\n";
    assert(runner.Unsupported().empty());
    IrVertexBatch batch(runner);
    ++n.programs;
    if (!batch.Supported()) {
        if (must_batch) std::cerr << what << " not batched: " << batch.Unsupported() << "\n";
        assert(!must_batch);
        return;
    }
    ++n.batched;
    Consts c;
    for (float& f : c.f) f = Wild(r);
    for (auto& i : c.i) { i[0] = static_cast<int32_t>(r.Below(5)); i[1] = static_cast<int32_t>(r.Below(300)) - 20; i[2] = static_cast<int32_t>(r.Below(5)) - 2; i[3] = 0; }
    for (uint32_t& b : c.b) b = r.Below(2);
    macky::ir::IrInterpState base = Fresh(c);
    if (r.One(4)) base.const_f_count = 40; // reads past the application's constants
    if (r.One(8)) base.const_f = nullptr;
    const uint32_t first = r.One(4) ? r.Below(IrVertexBatch::kWidth) + 1u : IrVertexBatch::kWidth;
    batch.Begin(base, first);
    for (uint32_t round = 0; round < 3; ++round) {
        const uint32_t lanes = round == 2 ? r.Below(first) + 1u : first;
        std::vector<macky::ir::IrInterpState> want(lanes, base);
        for (uint32_t v = 0; v < lanes; ++v)
            for (uint32_t reg = 0; reg < 16; ++reg)
                for (uint32_t k = 0; k < 4; ++k) want[v].in[reg][k] = batch.In(reg, k)[v] = Wild(r);
        std::string err_b;
        const bool ok_b = batch.Run(lanes, &err_b);
        for (uint32_t v = 0; v < lanes; ++v) {
            std::string err_s;
            const bool ok_s = runner.Run(want[v], &err_s);
            assert(ok_s == ok_b && err_s == err_b);
            if (!ok_s) { ++n.failed; continue; }
            ++n.vertices;
            for (uint32_t reg = 0; reg < 16; ++reg) {
                for (uint32_t k = 0; k < 4; ++k) {
                    uint32_t g, w;
                    std::memcpy(&g, batch.Out(reg, k) + v, 4);
                    std::memcpy(&w, &want[v].out[reg][k], 4);
                    if (g == w) continue;
                    std::cerr << "[test_shader_ir_interp] batch differs: " << what << " program " << n.programs << " lane " << v << "/" << lanes << " o" << reg
                              << "[" << k << "] got 0x" << std::hex << g << " want 0x" << w << std::dec << "\n";
                    for (const macky::ir::IrInstruction& in : prog.code)
                        std::cerr << "  op " << static_cast<int>(in.op) << " dst " << static_cast<int>(in.dst.file) << ":" << in.dst.index << " m"
                                  << static_cast<int>(in.dst.write_mask) << " src0 " << static_cast<int>(in.src[0].file) << ":" << in.src[0].index << "\n";
                    assert(false);
                }
            }
        }
    }
}

// Random program of every batched instruction: source files, swizzles, modifiers, relative
// constants, masks, saturate, shift, predicates, a0 writes and (uniform) flow control.
macky::ir::IrProgram RandomProgram(Rng& r, uint8_t major) {
    using namespace macky::ir;
    IrProgram p;
    p.stage = ShaderStage::Vertex;
    p.model_major = major;
    p.temp_count = 6;
    p.float_const_count = 256;
    auto operand = [&](IrRegFile f, uint32_t i) { IrOperand o; o.file = f; o.index = i; return o; };
    for (uint32_t k = r.Below(3); k > 0; --k) {
        IrConstDef d;
        d.file = IrRegFile::ConstFloat;
        d.index = r.Below(40);
        for (uint32_t& b : d.bits) { const float f = Wild(r); std::memcpy(&b, &f, 4); }
        p.constants.push_back(d);
    }
    auto source = [&] {
        IrOperand o;
        switch (r.Below(16)) {
            case 0: case 1: case 2: case 3: case 4: o = operand(IrRegFile::Temp, r.Below(6)); break;
            case 5: case 6: case 7: o = operand(IrRegFile::Input, r.Below(17)); break;
            case 8: case 9: o = operand(IrRegFile::ConstFloat, r.Below(r.One(10) ? 300 : 60)); break;
            case 10: case 11:
                o = operand(IrRegFile::ConstFloat, r.Below(60));
                o.relative = true;
                o.rel_file = r.One(3) ? IrRegFile::Loop : IrRegFile::Address;
                o.rel_component = static_cast<uint8_t>(r.Below(4));
                break;
            case 12: o = operand(IrRegFile::Output, r.Below(17)); break;
            case 13: o = operand(r.One(2) ? IrRegFile::ConstInt : IrRegFile::ConstBool, r.Below(17)); break;
            case 14: o = operand(r.One(2) ? IrRegFile::Address : IrRegFile::Loop, 0); break;
            default:
                o = operand(IrRegFile::Immediate, 0);
                for (uint32_t& b : o.imm) { const float f = Wild(r); std::memcpy(&b, &f, 4); }
                break;
        }
        if (!r.One(2)) for (uint8_t& s : o.swizzle) s = static_cast<uint8_t>(r.Below(4));
        o.negate = r.One(4);
        o.abs = r.One(8);
        if (r.One(6)) o.mod = static_cast<IrSrcMod>(r.Below(8));
        return o;
    };
    static const IrOp kOps[] = {IrOp::Mov, IrOp::Add, IrOp::Sub, IrOp::Mul, IrOp::Mad, IrOp::Dp3, IrOp::Dp4, IrOp::Rcp, IrOp::Rsq, IrOp::Min, IrOp::Max,
                                IrOp::Frac, IrOp::Exp, IrOp::Log, IrOp::Pow, IrOp::Slt, IrOp::Sge, IrOp::Cmp, IrOp::Lrp, IrOp::Nrm, IrOp::ExpP, IrOp::Lit,
                                IrOp::Dst, IrOp::Crs, IrOp::Sgn, IrOp::Abs, IrOp::SinCos, IrOp::Cnd, IrOp::Dp2Add, IrOp::M4x4, IrOp::M4x3, IrOp::M3x4,
                                IrOp::M3x3, IrOp::M3x2, IrOp::Mov, IrOp::Mad, IrOp::Dp4, IrOp::Setp};
    auto math = [&](bool to_output) {
        IrInstruction in;
        in.op = kOps[r.Below(sizeof(kOps) / sizeof(kOps[0]))];
        if (to_output && in.op == IrOp::Setp) in.op = IrOp::Add;
        in.src_count = 3;
        for (size_t s = 0; s < 3; ++s) in.src[s] = source();
        in.dst = to_output ? operand(IrRegFile::Output, r.Below(12))
                 : r.One(8) ? operand(IrRegFile::Address, 0)
                            : operand(IrRegFile::Temp, r.Below(6));
        if (in.op == IrOp::Setp) {
            in.dst = operand(IrRegFile::Predicate, 0);
            in.cond = static_cast<IrCond>(static_cast<int>(IrCond::Gt) + static_cast<int>(r.Below(6)));
        }
        in.dst.write_mask = static_cast<uint8_t>(r.One(2) ? 0xFu : r.Below(16));
        in.saturate = r.One(8);
        if (r.One(8)) in.shift = static_cast<int8_t>(static_cast<int>(r.Below(7)) - 3);
        if (r.One(5)) {
            in.predicated = true;
            in.predicate = operand(IrRegFile::Predicate, 0);
            for (uint8_t& s : in.predicate.swizzle) s = static_cast<uint8_t>(r.Below(4));
            if (r.One(3)) in.predicate.mod = IrSrcMod::Not;
        }
        p.code.push_back(in);
    };
    auto flow = [&](IrOp op, IrOperand a = {}, IrOperand b = {}) {
        IrInstruction in;
        in.op = op;
        in.src[0] = a;
        in.src[1] = b;
        in.src_count = 2;
        if (op == IrOp::If) in.cond = IrCond::NonZero;
        p.code.push_back(in);
    };
    // Palette indices for the relative reads.
    IrInstruction mova;
    mova.op = IrOp::Mov;
    mova.src_count = 1;
    mova.src[0] = operand(IrRegFile::Input, 0);
    mova.dst = operand(IrRegFile::Address, 0);
    p.code.push_back(mova);
    for (uint32_t block = 1 + r.Below(4); block > 0; --block) {
        for (uint32_t k = 2 + r.Below(5); k > 0; --k) math(r.One(4));
        const bool b = r.One(2);
        switch (r.Below(5)) {
            case 0:
                flow(IrOp::If, operand(IrRegFile::ConstBool, r.Below(16)));
                math(b); math(false);
                if (r.One(2)) { flow(IrOp::Else); math(b); }
                flow(IrOp::EndIf);
                break;
            case 1: flow(IrOp::Rep, operand(IrRegFile::ConstInt, r.Below(16))); math(b); math(false); flow(IrOp::EndRep); break;
            case 2:
                flow(IrOp::Loop, operand(IrRegFile::Loop, 0), operand(IrRegFile::ConstInt, r.Below(16)));
                math(b);
                if (r.One(3)) {
                    flow(IrOp::If, operand(IrRegFile::ConstBool, r.Below(16)));
                    flow(r.One(4) ? IrOp::Ret : IrOp::Break);
                    flow(IrOp::EndIf);
                }
                math(false);
                flow(IrOp::EndLoop);
                break;
            case 3: flow(b ? IrOp::Call : IrOp::CallNZ, operand(IrRegFile::Label, 1), operand(IrRegFile::ConstBool, r.Below(16))); break;
            default: break;
        }
    }
    for (int k = 0; k < 4; ++k) math(true);
    flow(IrOp::Ret);
    flow(IrOp::Label, operand(IrRegFile::Label, 1));
    math(false); math(true);
    if (r.One(50)) flow(IrOp::Call, operand(IrRegFile::Label, 1)); // recursion: too deep, the same error
    flow(IrOp::Ret);
    return p;
}

// Three bone skinning (9 instructions per bone) as the game's preprocess programs, per model.
std::vector<uint32_t> SkinProgram(uint32_t version) {
    const bool sm1 = version == kVs11, sm3 = version == kVs30;
    B b(version);
    b.Dcl(Usage(kU_Pos), D(kInput, 0)).Dcl(Usage(kU_BlendW), D(kInput, 1)).Dcl(Usage(kU_BlendI), D(kInput, 2)).Dcl(Usage(kU_Normal), D(kInput, 3)).Dcl(Usage(kU_Tex), D(kInput, 4));
    if (sm3) b.Dcl(Usage(kU_Pos), D(kOutput, 0)).Dcl(Usage(kU_Normal), D(kOutput, 1)).Dcl(Usage(kU_Tex), D(kOutput, 2));
    for (uint32_t bone = 0; bone < 3; ++bone) {
        const uint32_t sw = Sw(bone, bone, bone, bone);
        b.I(sm1 ? 1 : 46, {D(kAddr, 0, 0x1), S(kInput, 2, sw)});
        for (uint32_t part = 0; part < 2; ++part) {
            for (uint32_t row = 0; row < 3; ++row) {
                const uint32_t dst = D(kTemp, part ? 3 : 1, 1u << row), in = S(kInput, part ? 3 : 0), m = SR(kConst, 10 + row);
                if (sm1) b.I(part ? 8 : 9, {dst, in, m});
                else b.I(part ? 8 : 9, {dst, in, m, Rel(kAddr, 0, 0)});
            }
            const uint32_t acc = part ? 2 : 0, t = S(kTemp, part ? 3 : 1), w = S(kInput, 1, sw);
            if (bone == 0) b.I(5, {D(kTemp, acc, 0x7), t, w});
            else b.I(4, {D(kTemp, acc, 0x7), t, w, S(kTemp, acc)});
        }
    }
    b.I(1, {D(kTemp, 0, 0x8), S(kConst, 0, Sw(3, 3, 3, 3))});
    b.I(1, {sm3 ? D(kOutput, 0) : D(kRastOut, 0), S(kTemp, 0)});
    b.I(8, {D(kTemp, 4, 0x1), S(kTemp, 2), S(kTemp, 2)}).I(7, {D(kTemp, 4, 0x1), S(kTemp, 4, Sw(0, 0, 0, 0))});
    b.I(5, {sm3 ? D(kOutput, 1) : D(sm1 ? kTex : kOutput, 1), S(kTemp, 2, Sw(0, 1, 2, 2)), S(kTemp, 4, Sw(0, 0, 0, 0))});
    b.I(1, {sm3 ? D(kOutput, 2) : D(kOutput, 0), S(kInput, 4)});
    return b.End();
}

void TestBatchDifferential() {
    Rng r{0x9E3779B97F4A7C15ull};
    DiffCount skin, rnd;
    for (uint32_t version : {kVs11, kVs20, kVs30}) {
        const Lowered l = Lower(SkinProgram(version));
        for (int k = 0; k < 300; ++k) Compare(l.prog, r, skin, "three bone skinning", true);
    }
    for (int k = 0; k < 20000; ++k) Compare(RandomProgram(r, static_cast<uint8_t>(1 + k % 3)), r, rnd, "random", true);
    // A per-vertex branch is not batched (the caller keeps the scalar interpreter).
    const Lowered l = Lower(B(kVs2x).Dcl(Usage(kU_Pos), D(kInput, 0))
        .I(41, {S(kInput, 0, Sw(0, 0, 0, 0)), S(kConst, 0, Sw(0, 0, 0, 0))}, 1).I(1, {D(kTemp, 0), S(kConst, 1)}).I(43, {})
        .I(1, {D(kRastOut, 0), S(kTemp, 0)}).End());
    const macky::ir::IrVertexRunner runner(l.prog);
    assert(runner.Unsupported().empty() && !macky::ir::IrVertexBatch(runner).Supported());
    std::cout << "[test_shader_ir_interp] IrVertexBatch == IrVertexRunner byte by byte: skinning " << skin.vertices << " vertices; random " << rnd.batched
              << " programs, " << rnd.vertices << " vertices, " << rnd.failed << " equal failures OK.\n";
}

} // namespace

int main() {
    TestSkinningPalette();
    TestMath();
    TestFlow();
    TestPredication();
    TestVs30Outputs();
    TestVs11();
    TestUnsupported();
    TestBatchDifferential();
    std::cout << "[test_shader_ir_interp] interpreter OK: skinning palette via a0, math, flow, predication, vs_1_1 / vs_3_0, unsupported ops.\n";
    return 0;
}
