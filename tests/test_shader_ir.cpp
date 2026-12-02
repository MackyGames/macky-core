// D3D9 SM1-3 -> shader IR -> MSL: golden corpus.
//
// Every shader below is translated with D3D9ShaderTranslator::TranslateBytecode and the result
// (MSL text + the interface the Metal backend binds) is hashed. The expected hashes were taken
// from the translator before it moved to macky::ir (kTranslatorVersion 6), so a mismatch means
// the generated MSL changed. When it changes on purpose: bump kTranslatorVersion and regenerate
// the table with MACKY_SHADER_GOLDEN_PRINT=1. MACKY_SHADER_DUMP_DIR=<dir> writes each MSL.
//
// The corpus is synthetic (built here token by token), never game bytecode.

#include "macky/d3d9_shader_translator.hpp"
#include "macky/shader_ir.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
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

struct Case {
    const char* name;
    std::vector<uint32_t> tokens;
};

// ---- Corpus ---------------------------------------------------------------------------------

std::vector<Case> Corpus() {
    std::vector<Case> c;
    const uint32_t kVs11 = 0xFFFE0101u, kVs20 = 0xFFFE0200u, kVs2x = 0xFFFE0201u, kVs30 = 0xFFFE0300u;
    const uint32_t kPs11 = 0xFFFF0101u, kPs12 = 0xFFFF0102u, kPs13 = 0xFFFF0103u, kPs14 = 0xFFFF0104u;
    const uint32_t kPs20 = 0xFFFF0200u, kPs2x = 0xFFFF0201u, kPs30 = 0xFFFF0300u;

    // vs_1_1: matrices, lighting helpers, a0 (floor) + relative constants, every legacy output.
    c.push_back({"vs11_full", B(kVs11)
        .Def(20, 0.25f, -0.25f, 0.0f, 1.0f)
        .Dcl(Usage(kU_Pos), D(kInput, 0)).Dcl(Usage(kU_Normal), D(kInput, 3)).Dcl(Usage(kU_Tex, 1), D(kInput, 7))
        .Comment({0x12345678u, 0x9abcdef0u})
        .I(20, {D(kRastOut, 0), S(kInput, 0), S(kConst, 0)})                          // m4x4 oPos, v0, c0
        .I(23, {D(kTemp, 0, 0x7), S(kInput, 3), S(kConst, 4)})                         // m3x3 r0.xyz, v3, c4
        .I(21, {D(kTemp, 1, 0x7), S(kInput, 0), S(kConst, 8)})                         // m4x3
        .I(22, {D(kTemp, 2), S(kInput, 3), S(kConst, 12)})                             // m3x4
        .I(24, {D(kTemp, 3, 0x3), S(kInput, 3), S(kConst, 16)})                        // m3x2
        .I(8, {D(kTemp, 4), S(kTemp, 0), S(kConst, 20, Sw(1, 1, 1, 1), 1)})            // dp3 r4, r0, -c20.y
        .I(11, {D(kTemp, 4), S(kTemp, 4), S(kConst, 20, Sw(2, 2, 2, 2))})              // max
        .I(10, {D(kTemp, 5), S(kTemp, 4), S(kConst, 20, Sw(3, 3, 3, 3))})              // min
        .I(16, {D(kTemp, 6), S(kTemp, 4)})                                             // lit
        .I(17, {D(kTemp, 7), S(kTemp, 4), S(kTemp, 6)})                                // dst
        .I(78, {D(kTemp, 8), S(kInput, 0, Sw(0, 0, 0, 0))})                            // expp (vs_1_1 partial)
        .I(14, {D(kTemp, 9), S(kInput, 0, Sw(1, 1, 1, 1))})                            // exp
        .I(15, {D(kTemp, 9, 0x2), S(kTemp, 9, Sw(0, 0, 0, 0))})                        // log
        .I(79, {D(kTemp, 9, 0x4), S(kTemp, 9, Sw(0, 0, 0, 0))})                        // logp
        .I(19, {D(kTemp, 10), S(kInput, 7)})                                           // frc
        .I(6, {D(kTemp, 11, 0x1), S(kTemp, 4, Sw(3, 3, 3, 3))})                        // rcp
        .I(7, {D(kTemp, 11, 0x2), S(kTemp, 4, Sw(2, 2, 2, 2))})                        // rsq
        .I(12, {D(kTemp, 12), S(kTemp, 0), S(kTemp, 1)})                               // slt
        .I(13, {D(kTemp, 13), S(kTemp, 0), S(kTemp, 1)})                               // sge
        .I(3, {D(kTemp, 14), S(kTemp, 12), S(kTemp, 13)})                              // sub
        .I(4, {D(kTemp, 14), S(kTemp, 14), S(kConst, 21), S(kInput, 7, kId, 1)})       // mad
        .I(1, {D(kAddr, 0, 0x1), S(kTemp, 14, Sw(0, 0, 0, 0))})                        // mov a0.x, r14.x
        .I(1, {D(kTemp, 15), SR(kConst, 30)})                                          // mov r15, c[a0.x + 30]
        .I(9, {D(kTemp, 15, 0x8), S(kTemp, 15), S(kAddr, 0)})                          // dp4 r15.w, r15, a0
        .I(5, {D(kAttrOut, 0), S(kTemp, 5), S(kTemp, 6)})                              // mul oD0
        .I(2, {D(kAttrOut, 1, 0x7), S(kTemp, 7), S(kTemp, 8)})                         // add oD1.xyz
        .I(1, {D(kOutput, 0, 0x3), S(kInput, 7)})                                      // mov oT0.xy
        .I(1, {D(kOutput, 7), S(kRastOut, 0)})                                         // mov oT7, oPos
        .I(1, {D(kOutput, 3), S(kAttrOut, 0, Sw(3, 2, 1, 0))})                         // mov oT3, oD0.wzyx
        .I(1, {D(kRastOut, 1, 0x1), S(kTemp, 15, Sw(3, 3, 3, 3))})                     // mov oFog, r15.w
        .I(1, {D(kRastOut, 2, 0x1), S(kConst, 20, Sw(3, 3, 3, 3))})                    // mov oPts, c20.w
        .End()});

    // vs_1_1 that writes only oPos (no point size, no fog: defaults).
    c.push_back({"vs11_min", B(kVs11).Dcl(Usage(kU_Pos), D(kInput, 0)).I(1, {D(kRastOut, 0), S(kInput, 0)}).End()});
    // vs_1_1 without any dcl input read: undeclared v# reads 0.
    c.push_back({"vs11_undeclared", B(kVs11).I(1, {D(kRastOut, 0), S(kInput, 2)}).I(1, {D(kAttrOut, 0), S(kConst, 95)}).End()});

    // vs_2_0: mova (round), relative with an explicit a0 component, rep / loop / if, defi / defb,
    // sgn / sincos / crs / pow / abs / nrm, subroutines.
    c.push_back({"vs20_flow", B(kVs20)
        .DefI(0, 3, 0, 0, 0).DefI(1, 4, 2, 1, 0).DefB(0, 1).Def(0, 1, 2, 3, 4)
        .Dcl(Usage(kU_Pos), D(kInput, 0)).Dcl(Usage(kU_BlendI), D(kInput, 1)).Dcl(Usage(kU_Color, 0), D(kInput, 2))
        .I(46, {D(kAddr, 0, 0x3), S(kInput, 1)})                                       // mova a0.xy, v1
        .I(1, {D(kTemp, 0), SR(kConst, 10), Rel(kAddr, 0, 1)})                         // mov r0, c[a0.y + 10]
        .I(4, {D(kTemp, 0), SR(kConst, 20, Sw(0, 1, 2, 2)), Rel(kAddr, 0, 0), S(kInput, 0), S(kTemp, 0)})
        .I(38, {S(kConstInt, 0)})                                                      // rep i0
        .I(2, {D(kTemp, 0), S(kTemp, 0), S(kConst, 1)})
        .I(39, {})                                                                     // endrep
        .I(27, {S(kLoop, 0), S(kConstInt, 1)})                                         // loop aL, i1
        .I(2, {D(kTemp, 1), S(kTemp, 1), SR(kConst, 40), Rel(kLoop, 0, 0)})            // add r1, r1, c[aL + 40]
        .I(2, {D(kTemp, 1), S(kTemp, 1), S(kLoop, 0)})                                 // add r1, r1, aL
        .I(45, {S(kTemp, 1, Sw(0, 0, 0, 0)), S(kConst, 2, Sw(0, 0, 0, 0))}, 1)          // breakc_gt
        .I(29, {})                                                                     // endloop
        .I(40, {S(kConstBool, 0)})                                                     // if b0
        .I(34, {D(kTemp, 2), S(kTemp, 1), S(kTemp, 3), S(kTemp, 4)})                   // sgn
        .I(42, {})                                                                     // else
        .I(37, {D(kTemp, 2, 0x3), S(kTemp, 1, Sw(0, 0, 0, 0)), S(kConst, 5), S(kConst, 6)}) // sincos
        .I(43, {})                                                                     // endif
        .I(40, {S(kConstBool, 3)})                                                     // if b3 (runtime)
        .I(33, {D(kTemp, 3, 0x7), S(kTemp, 1), S(kTemp, 2)})                           // crs
        .I(43, {})
        .I(41, {S(kTemp, 0, Sw(0, 0, 0, 0)), S(kTemp, 1, Sw(1, 1, 1, 1))}, 4)           // ifc_lt
        .I(32, {D(kTemp, 4), S(kTemp, 0, Sw(0, 0, 0, 0), 11), S(kConst, 3, Sw(1, 1, 1, 1))}) // pow r4, |r0.x|, c3.y
        .I(43, {})
        .I(35, {D(kTemp, 5), S(kTemp, 4, kId, 1)})                                     // abs
        .I(36, {D(kTemp, 6), S(kTemp, 5)})                                             // nrm
        .I(25, {S(kLabel, 0)})                                                         // call l0
        .I(26, {S(kLabel, 1), S(kConstBool, 0)})                                       // callnz l1, b0
        .I(78, {D(kTemp, 7), S(kTemp, 6, Sw(0, 0, 0, 0))})                             // expp (2.0: exp2)
        .I(1, {D(kRastOut, 0), S(kTemp, 6)})
        .I(1, {D(kAttrOut, 0), S(kInput, 2)})
        .I(1, {D(kOutput, 1), S(kConstInt, 1)})                                        // mov oT1, i1
        .I(1, {D(kOutput, 2), S(kConstBool, 0)})                                       // mov oT2, b0
        .I(1, {D(kOutput, 4), S(kConstInt, 7)})                                        // i7 (runtime)
        .I(28, {})                                                                     // ret
        .I(30, {S(kLabel, 0)})
        .I(2, {D(kTemp, 6), S(kTemp, 6), S(kConst, 7)})
        .I(28, {})
        .I(30, {S(kLabel, 1)})
        .I(5, {D(kTemp, 6), S(kTemp, 6), S(kConst, 8)})
        .I(25, {S(kLabel, 0)})                                                         // nested call
        .I(28, {})
        .I(30, {S(kLabel, 9)})                                                         // never called
        .I(69, {D(kTemp, 0), S(kTemp, 1)})                                             // (unsupported, dead)
        .I(28, {})
        .End()});

    // vs_2_x: predication (setp, predicated writes / a0 / break / call, if p0, breakp, callnz p0).
    c.push_back({"vs2x_pred", B(kVs2x)
        .DefI(0, 8, 0, 1, 0)
        .Dcl(Usage(kU_Pos), D(kInput, 0))
        .I(94, {D(kPred, 0), S(kInput, 0), S(kConst, 0)}, 1)                            // setp_gt p0, v0, c0
        .I(94, {D(kPred, 0, 0x3), S(kPred, 0), S(kInput, 0), S(kConst, 1)}, 2, true)                 // (p0) setp_eq p0.xy
        .Def(1, 0, 0, 0, 0)
        .I(94, {D(kPred, 0, 0x5), S(kPred, 0, Sw(1, 1, 1, 1), 13), S(kInput, 0), S(kConst, 1)}, 6, true) // (!p0.y) setp_le
        .I(1, {D(kTemp, 0), S(kPred, 0), S(kConst, 2)}, 0, true)                       // (p0) mov r0, c2
        .I(2, {D(kTemp, 0, 0x3), S(kPred, 0, Sw(3, 2, 1, 0), 13), S(kTemp, 0), S(kConst, 3)}, 0, true) // (!p0.wzyx) add r0.xy
        .I(46, {D(kAddr, 0, 0x1), S(kPred, 0), S(kTemp, 0)}, 0, true)                  // (p0) mova a0.x, r0
        .I(1, {D(kRastOut, 0), SR(kConst, 4), Rel(kAddr, 0, 0)})
        .I(40, {S(kPred, 0, Sw(2, 2, 2, 2))})                                          // if p0.z
        .I(38, {S(kConstInt, 0)})
        .I(96, {S(kPred, 0, Sw(1, 1, 1, 1), 13)})                                      // breakp !p0.y
        .I(44, {S(kPred, 0, Sw(0, 0, 0, 0))}, 0, true)                                 // (p0.x) break
        .I(45, {S(kPred, 0), S(kTemp, 0), S(kConst, 0)}, 3, true)                      // (p0) breakc_ge
        .I(44, {})                                                                     // break
        .I(39, {})
        .I(42, {})
        .I(25, {S(kPred, 0, Sw(3, 3, 3, 3), 13), S(kLabel, 2)}, 0, true)               // (!p0.w) call l2
        .I(43, {})
        .I(26, {S(kLabel, 2), S(kPred, 0, Sw(1, 1, 1, 1), 13)})                        // callnz l2, !p0.y
        .I(26, {S(kPred, 0), S(kLabel, 2), S(kConstBool, 2)}, 0, true)                 // (p0) callnz l2, b2
        .I(1, {D(kAttrOut, 0), S(kTemp, 0, kId, 6)})                                   // mov oD0, 1-r0
        .I(28, {})
        .I(30, {S(kLabel, 2)})
        .I(5, {D(kTemp, 0), S(kTemp, 0), S(kConst, 9)})
        .I(28, {})
        .End()});

    // vs_3_0: declared outputs (position, colors, texcoords, fog, generic semantics, psize),
    // inputs of every vertex usage, loop with relative constants, undeclared o#.
    c.push_back({"vs30_io", B(kVs30)
        .DefI(0, 2, 0, 1, 0)
        .Dcl(Usage(kU_Pos), D(kInput, 0)).Dcl(Usage(kU_BlendW), D(kInput, 1)).Dcl(Usage(kU_BlendI), D(kInput, 2))
        .Dcl(Usage(kU_Normal), D(kInput, 3)).Dcl(Usage(kU_Tex, 3), D(kInput, 4)).Dcl(Usage(kU_Tangent), D(kInput, 5))
        .Dcl(Usage(kU_Binormal), D(kInput, 6)).Dcl(Usage(kU_Color, 1), D(kInput, 7)).Dcl(Usage(kU_PosT), D(kInput, 15))
        .Dcl(Usage(kU_Pos), D(kOutput, 0)).Dcl(Usage(kU_Color, 0), D(kOutput, 1)).Dcl(Usage(kU_Color, 1), D(kOutput, 2, 0x7))
        .Dcl(Usage(kU_Tex, 0), D(kOutput, 3, 0x3)).Dcl(Usage(kU_Tex, 7), D(kOutput, 4)).Dcl(Usage(kU_Fog), D(kOutput, 5, 0x1))
        .Dcl(Usage(kU_Normal, 0), D(kOutput, 6)).Dcl(Usage(kU_Tangent, 1), D(kOutput, 7)).Dcl(Usage(kU_PSize), D(kOutput, 8, 0x1))
        .Dcl(Usage(kU_BlendW, 2), D(kOutput, 9)).Dcl(Usage(kU_TessF, 0), D(kOutput, 10)).Dcl(Usage(kU_Binormal, 15), D(kOutput, 11))
        .I(20, {D(kOutput, 0), S(kInput, 0), SR(kConst, 0), Rel(kAddr, 0, 0)})         // m4x4 o0, v0, c[a0.x]
        .I(27, {S(kLoop, 0), S(kConstInt, 0)})
        .I(4, {D(kTemp, 0), S(kInput, 1), SR(kConst, 8, Sw(0, 0, 0, 0)), Rel(kLoop, 0, 0), S(kTemp, 0)})
        .I(29, {})
        .I(1, {D(kOutput, 1), S(kInput, 7)})
        .I(1, {D(kOutput, 2, 0x7), S(kInput, 2)})
        .I(1, {D(kOutput, 3, 0x3), S(kInput, 4)})
        .I(1, {D(kOutput, 4), S(kInput, 15)})
        .I(1, {D(kOutput, 5, 0x1), S(kTemp, 0, Sw(0, 0, 0, 0))})
        .I(1, {D(kOutput, 6), S(kInput, 3)})
        .I(1, {D(kOutput, 7), S(kInput, 5)})
        .I(1, {D(kOutput, 8, 0x1), S(kConst, 3, Sw(3, 3, 3, 3))})
        .I(1, {D(kOutput, 9), S(kInput, 6)})
        .I(1, {D(kOutput, 10), S(kOutput, 9)})                                         // reads o9
        .I(1, {D(kOutput, 11), S(kInput, 12)})                                         // undeclared v12
        .End()});
    // vs_3_0 without inputs, an undeclared o# write and no FOG / PSIZE output.
    c.push_back({"vs30_noinput", B(kVs30)
        .Dcl(Usage(kU_Pos), D(kOutput, 2))
        .I(1, {D(kOutput, 2), S(kConst, 0)})
        .I(1, {D(kOutput, 5), S(kConst, 1)})
        .End()});

    // ps_1_1: tex / texcoord, every source modifier, result shifts, saturate, cnd, lrp, co-issue.
    c.push_back({"ps11_mods", B(kPs11)
        .Def(0, 0.5f, 0.5f, 0.5f, 1.0f)
        .I(66, {D(kTex, 0)}).I(66, {D(kTex, 1)}).I(64, {D(kTex, 2)}).I(64, {D(kTex, 3, 0x7)})
        .I(5, {D(kTemp, 0), S(kTex, 0), S(kInput, 0)})                                 // mul r0, t0, v0
        .I(4, {D(kTemp, 0, 0xF, 0, 1), S(kTex, 1, kId, 4), S(kTex, 2, kId, 2), S(kTemp, 0)}) // mad_x2 r0, t1_bx2, t2_bias, r0
        .I(2, {D(kTemp, 1, 0xF, 0, 2), S(kTex, 1, kId, 3), S(kTex, 2, kId, 5)})         // add_x4 r1, -t1_bias, -t2_bx2
        .I(3, {D(kTemp, 1, 0xF, 1, 15), S(kTemp, 1, kId, 6), S(kInput, 1)})            // sub_d2_sat r1, 1-r1, v1
        .I(8, {D(kTemp, 1, 0x7), S(kTex, 0, kId, 4), S(kTex, 3, kId, 4)})              // dp3 r1.rgb, t0_bx2, t3_bx2
        .I(9, {D(kTemp, 1, 0x8), S(kTemp, 1), S(kConst, 0)})                           // dp4 r1.a
        .I(18, {D(kTemp, 0), S(kTemp, 1, Sw(3, 3, 3, 3)), S(kTemp, 0), S(kInput, 1)})   // lrp
        .I(80, {D(kTemp, 0, 0x7), S(kTemp, 0, Sw(3, 3, 3, 3)), S(kTemp, 1), S(kTemp, 0)}) // cnd
        .I(0x40000000u | 1u, {D(kTemp, 0, 0x8), S(kTex, 0, Sw(3, 3, 3, 3))})           // +mov r0.a, t0.a
        .I(65, {D(kTex, 3)})                                                           // texkill t3
        .I(0, {})                                                                      // nop
        .End()});
    // ps_1_2 / ps_1_3: bump environment and matrix texture ops.
    c.push_back({"ps12_bem", B(kPs12)
        .I(66, {D(kTex, 0)})
        .I(67, {D(kTex, 1), S(kTex, 0)})                                               // texbem t1, t0
        .I(68, {D(kTex, 2), S(kTex, 0)})                                               // texbeml t2, t0
        .I(5, {D(kTemp, 0), S(kTex, 1), S(kTex, 2)})
        .End()});
    c.push_back({"ps13_m3x2", B(kPs13)
        .I(66, {D(kTex, 0)})
        .I(71, {D(kTex, 1), S(kTex, 0, kId, 4)})                                       // texm3x2pad t1, t0_bx2
        .I(72, {D(kTex, 2), S(kTex, 0, kId, 4)})                                       // texm3x2tex t2, t0_bx2
        .I(66, {D(kTex, 3)})
        .I(71, {D(kTex, 4), S(kTex, 3)})
        .I(84, {D(kTex, 5), S(kTex, 3)})                                               // texm3x2depth
        .I(1, {D(kTemp, 0), S(kTex, 2)})
        .End()});
    c.push_back({"ps13_m3x3", B(kPs13)
        .Def(0, 0, 0, 1, 0)
        .I(66, {D(kTex, 0)})
        .I(73, {D(kTex, 1), S(kTex, 0, kId, 4)}).I(73, {D(kTex, 2), S(kTex, 0, kId, 4)})
        .I(76, {D(kTex, 3), S(kTex, 0, kId, 4), S(kConst, 0)})                         // texm3x3spec t3, t0_bx2, c0
        .I(5, {D(kTemp, 0), S(kTex, 3), S(kInput, 0)})
        .End()});
    c.push_back({"ps13_m3x3_misc", B(kPs13)
        .I(66, {D(kTex, 0)})
        .I(73, {D(kTex, 1), S(kTex, 0)}).I(73, {D(kTex, 2), S(kTex, 0)})
        .I(77, {D(kTex, 3), S(kTex, 0)})                                               // texm3x3vspec
        .I(66, {D(kTex, 4)})
        .I(73, {D(kTex, 5), S(kTex, 4)}).I(73, {D(kTex, 6), S(kTex, 4)})
        .I(74, {D(kTex, 7), S(kTex, 4)})                                               // texm3x3tex
        .I(2, {D(kTemp, 0), S(kTex, 3), S(kTex, 7)})
        .End()});
    c.push_back({"ps13_m3x3_plain", B(kPs13)
        .I(66, {D(kTex, 0)})
        .I(73, {D(kTex, 1), S(kTex, 0)}).I(73, {D(kTex, 2), S(kTex, 0)})
        .I(86, {D(kTex, 3), S(kTex, 0)})                                               // texm3x3
        .I(1, {D(kTemp, 0), S(kTex, 3)})
        .End()});
    // ps_1_4: texld / texcrd, phase, bem, x2 / dz / dw modifiers, cmp.
    c.push_back({"ps14_phase", B(kPs14)
        .Def(0, 0.5f, 0.25f, 0.0f, 1.0f)
        .I(64, {D(kTemp, 0, 0x7), S(kTex, 0)})                                         // texcrd r0.rgb, t0
        .I(66, {D(kTemp, 1), S(kTex, 1, kId, 9)})                                      // texld r1, t1_dz
        .I(66, {D(kTemp, 2), S(kTex, 2, kId, 10)})                                     // texld r2, t2_dw
        .I(89, {D(kTemp, 3, 0x3), S(kTemp, 0), S(kTemp, 1, kId, 7)})                    // bem r3.rg, r0, r1_x2
        .I(0xFFFDu, {})                                                                // phase
        .I(66, {D(kTemp, 4), S(kTemp, 3)})                                             // texld r4, r3
        .I(88, {D(kTemp, 0), S(kTemp, 4, kId, 8), S(kTemp, 2), S(kConst, 0)})           // cmp r0, -r4_x2, r2, c0
        .I(4, {D(kTemp, 0, 0xF, 1, 0), S(kTemp, 0), S(kTemp, 4, kId, 12), S(kInput, 0)}) // mad_sat, -abs (not ps1.4 but parsed)
        .End()});

    // ps_2_0: samplers 2d / cube / volume, texld / texldp / texldb, math, MRT, depth, texkill.
    c.push_back({"ps20_full", B(kPs20)
        .Def(0, 1, 0, 0, 1).Def(5, 2, 0.5f, 0.25f, 0.125f)
        .Dcl(0x80000000u, D(kTex, 0)).Dcl(0x80000000u, D(kTex, 1, 0x3)).Dcl(0x80000000u, D(kInput, 0)).Dcl(0x80000000u, D(kInput, 1))
        .Dcl(SampT(2), D(kSampler, 0)).Dcl(SampT(3), D(kSampler, 1)).Dcl(SampT(4), D(kSampler, 2))
        .I(66, {D(kTemp, 0), S(kTex, 0), S(kSampler, 0)})
        .I(66, {D(kTemp, 1), S(kTex, 0), S(kSampler, 1)}, 1)                           // texldp
        .I(66, {D(kTemp, 2), S(kTex, 1), S(kSampler, 2)}, 2)                           // texldb
        .I(5, {D(kTemp, 0), S(kTemp, 0), S(kInput, 0)})
        .I(6, {D(kTemp, 3, 0x1), S(kTemp, 1, Sw(3, 3, 3, 3))})
        .I(7, {D(kTemp, 3, 0x2), S(kTemp, 1, Sw(2, 2, 2, 2))})
        .I(14, {D(kTemp, 3, 0x4), S(kTemp, 2, Sw(0, 0, 0, 0))})
        .I(15, {D(kTemp, 3, 0x8), S(kTemp, 2, Sw(1, 1, 1, 1))})
        .I(32, {D(kTemp, 4), S(kTemp, 3, Sw(0, 0, 0, 0)), S(kConst, 5, Sw(1, 1, 1, 1))})
        .I(36, {D(kTemp, 5, 0x7), S(kTemp, 2)})
        .I(90, {D(kTemp, 6), S(kTemp, 0), S(kTemp, 1), S(kConst, 5, Sw(3, 3, 3, 3))})   // dp2add
        .I(35, {D(kTemp, 6, 0x3), S(kTemp, 6)})
        .I(19, {D(kTemp, 7), S(kTemp, 6, kId, 1)})
        .I(88, {D(kTemp, 7), S(kTemp, 7), S(kTemp, 0), S(kTemp, 1)})
        .I(18, {D(kTemp, 7), S(kInput, 1, Sw(3, 3, 3, 3)), S(kTemp, 7), S(kTemp, 4)})
        .I(10, {D(kTemp, 8), S(kTemp, 7), S(kTemp, 5)})
        .I(11, {D(kTemp, 8), S(kTemp, 8), S(kConst, 0, Sw(1, 1, 1, 1))})
        .I(37, {D(kTemp, 9, 0x3), S(kTemp, 8, Sw(0, 0, 0, 0)), S(kConst, 1), S(kConst, 2)}) // sincos (2.0: 3 sources)
        .I(65, {D(kTemp, 9)})                                                          // texkill r9
        .I(1, {D(kColorOut, 0, 0xF, 1), S(kTemp, 8)})                                  // mov_sat oC0
        .I(1, {D(kColorOut, 1), S(kTemp, 9)})
        .I(1, {D(kColorOut, 3, 0x7), S(kColorOut, 1)})                                 // oC3.rgb = oC1
        .I(1, {D(kDepthOut, 0, 0x1), S(kTemp, 7, Sw(2, 2, 2, 2))})                      // mov oDepth, r7.z
        .End()});
    // ps_2_0 that never writes oC0.
    c.push_back({"ps20_empty", B(kPs20).Dcl(0x80000000u, D(kTex, 0)).I(1, {D(kTemp, 0), S(kTex, 0)}).End()});

    // ps_2_x: predication, dsx / dsy, texldd, flow control, subroutines.
    c.push_back({"ps2x_pred", B(kPs2x)
        .DefI(0, 4, 0, 0, 0).DefB(1, 0)
        .Dcl(0x80000000u, D(kTex, 0)).Dcl(SampT(2), D(kSampler, 3)).Dcl(SampT(3), D(kSampler, 4))
        .I(94, {D(kPred, 0), S(kTex, 0), S(kConst, 0)}, 4)                              // setp_lt
        .I(91, {D(kTemp, 0), S(kTex, 0)})                                              // dsx
        .I(92, {D(kTemp, 1), S(kTex, 0)})                                              // dsy
        .I(93, {D(kTemp, 2), S(kTex, 0), S(kSampler, 3), S(kTemp, 0), S(kTemp, 1)})    // texldd 2d
        .I(93, {D(kTemp, 3), S(kTex, 0), S(kSampler, 4), S(kTemp, 0), S(kTemp, 1)})    // texldd cube
        .I(1, {D(kTemp, 2), S(kPred, 0, Sw(1, 1, 1, 1)), S(kTemp, 3)}, 0, true)         // (p0.y) mov r2, r3
        .I(65, {D(kTemp, 2), S(kPred, 0, kId, 13)}, 0, true)                           // (!p0) texkill r2
        .I(40, {S(kConstBool, 1)})
        .I(38, {S(kConstInt, 0)})
        .I(2, {D(kTemp, 2), S(kTemp, 2), S(kConst, 1)})
        .I(39, {})
        .I(43, {})
        .I(41, {S(kTemp, 2, Sw(0, 0, 0, 0)), S(kConst, 1, Sw(0, 0, 0, 0))}, 5)           // ifc_ne
        .I(25, {S(kLabel, 4)})
        .I(43, {})
        .I(1, {D(kColorOut, 0), S(kPred, 0), S(kTemp, 2)}, 0, true)                                 // (p0) mov oC0
        .I(1, {D(kDepthOut, 0), S(kPred, 0, Sw(2, 2, 2, 2), 13), S(kTemp, 2, Sw(0, 0, 0, 0))}, 0, true) // (!p0.z) oDepth
        .I(28, {})
        .I(30, {S(kLabel, 4)})
        .I(5, {D(kTemp, 2), S(kTemp, 2), S(kConst, 2)})
        .I(28, {})
        .End()});

    // ps_3_0: vPos / vFace, declared inputs (color, texcoord, generic), loop + relative c[aL],
    // texldl, an undeclared v# read.
    c.push_back({"ps30_io", B(kPs30)
        .DefI(0, 3, 0, 1, 0).Def(10, 0.5f, 0.5f, 0.5f, 1.0f)
        .Dcl(Usage(kU_Color, 0), D(kInput, 0)).Dcl(Usage(kU_Color, 1), D(kInput, 1)).Dcl(Usage(kU_Tex, 0), D(kInput, 2, 0x3))
        .Dcl(Usage(kU_Tex, 5), D(kInput, 3)).Dcl(Usage(kU_Normal), D(kInput, 4)).Dcl(Usage(kU_Tangent, 2), D(kInput, 5))
        .Dcl(Usage(kU_Fog), D(kInput, 6))                                              // declared, never read
        .Dcl(0x80000000u, D(kMisc, 0)).Dcl(0x80000000u, D(kMisc, 1))
        .Dcl(SampT(2), D(kSampler, 0)).Dcl(SampT(4), D(kSampler, 7))
        .I(66, {D(kTemp, 0), S(kInput, 2), S(kSampler, 0)})
        .I(95, {D(kTemp, 1), S(kInput, 3), S(kSampler, 7)})                            // texldl volume
        .I(27, {S(kLoop, 0), S(kConstInt, 0)})
        .I(4, {D(kTemp, 0), S(kTemp, 0), SR(kConst, 20), Rel(kLoop, 0, 0), S(kInput, 4)})
        .I(29, {})
        .I(5, {D(kTemp, 0), S(kTemp, 0), S(kMisc, 0)})                                 // * vPos
        .I(5, {D(kTemp, 0), S(kTemp, 0), S(kMisc, 1, Sw(0, 0, 0, 0))})                  // * vFace
        .I(2, {D(kTemp, 0), S(kTemp, 0), S(kInput, 5)})
        .I(2, {D(kTemp, 0), S(kTemp, 0), S(kInput, 0)})
        .I(2, {D(kTemp, 0), S(kTemp, 0), S(kInput, 1)})
        .I(2, {D(kTemp, 0), S(kTemp, 0), S(kInput, 9)})                                // undeclared v9
        .I(1, {D(kColorOut, 0), S(kTemp, 0)})
        .I(1, {D(kColorOut, 2), S(kTemp, 1)})
        .End()});

    // Untranslatable shaders: the translator must fail (the device falls back).
    c.push_back({"fail_vs_tex", B(kVs30).Dcl(SampT(2), D(kSampler, 0)).I(95, {D(kTemp, 0), S(kConst, 0), S(kSampler, 0)}).End()});
    c.push_back({"fail_texreg2ar", B(kPs13).I(66, {D(kTex, 0)}).I(69, {D(kTex, 1), S(kTex, 0)}).End()});
    c.push_back({"fail_undef_label", B(kVs20).I(25, {S(kLabel, 3)}).End()});
    c.push_back({"fail_ret_in_if_sub", B(kVs20).DefB(0, 1).I(25, {S(kLabel, 0)}).I(28, {}).I(30, {S(kLabel, 0)})
        .I(40, {S(kConstBool, 0)}).I(28, {}).I(43, {}).I(28, {}).End()});
    c.push_back({"fail_recursion", B(kVs20).I(25, {S(kLabel, 0)}).I(28, {}).I(30, {S(kLabel, 0)}).I(25, {S(kLabel, 0)}).I(28, {}).End()});
    c.push_back({"fail_m3x3_nopad", B(kPs13).I(66, {D(kTex, 0)}).I(74, {D(kTex, 1), S(kTex, 0)}).End()});
    c.push_back({"fail_pad_alone", B(kPs13).I(66, {D(kTex, 0)}).I(71, {D(kTex, 1), S(kTex, 0)}).End()});
    c.push_back({"fail_pred_rep", B(kVs2x).DefI(0, 1, 0, 0, 0).I(38, {S(kPred, 0), S(kConstInt, 0)}, 0, true).I(39, {}).End()});
    c.push_back({"fail_pred_nop", B(kVs2x).I(0, {S(kPred, 0)}, 0, true).End()});
    c.push_back({"fail_break_outside", B(kVs20).I(44, {}).End()});
    c.push_back({"fail_rel_dst", B(kVs20).I(1, {D(kTemp, 0) | 0x2000u, Rel(kAddr, 0, 0), S(kConst, 0)}).End()});
    c.push_back({"fail_unterminated", B(kVs20).DefB(0, 1).I(40, {S(kConstBool, 0)}).End()});
    c.push_back({"fail_else_alone", B(kVs20).I(42, {}).End()});
    c.push_back({"fail_endloop_rep", B(kVs20).DefI(0, 1, 0, 0, 0).I(38, {S(kConstInt, 0)}).I(29, {}).End()});
    c.push_back({"fail_undeclared_sampler", B(kPs20).Dcl(0x80000000u, D(kTex, 0)).I(66, {D(kTemp, 0), S(kTex, 0), S(kSampler, 0)}).End()});
    c.push_back({"fail_vs10", B(0xFFFE0100u).I(1, {D(kRastOut, 0), S(kInput, 0)}).End()});
    c.push_back({"fail_ps40", B(0xFFFF0400u).End()});
    c.push_back({"fail_truncated", {0xFFFE0200u, 1u | (2u << 24), D(kTemp, 0)}});
    c.push_back({"fail_dup_label", B(kVs20).I(28, {}).I(30, {S(kLabel, 1)}).I(28, {}).I(30, {S(kLabel, 1)}).I(28, {}).End()});
    c.push_back({"fail_ps30_fog_input", B(kPs30).Dcl(Usage(kU_Fog), D(kInput, 0)).I(1, {D(kColorOut, 0), S(kInput, 0)}).End()});
    c.push_back({"fail_vs30_dup_generic", B(kVs30).Dcl(Usage(kU_Normal), D(kOutput, 0)).Dcl(Usage(kU_Normal), D(kOutput, 1)).End()});
    c.push_back({"fail_vs30_out_usage", B(kVs30).Dcl(Usage(kU_Depth), D(kOutput, 0)).End()});
    c.push_back({"fail_after_ret", B(kVs20).I(28, {}).I(1, {D(kRastOut, 0), S(kConst, 0)}).End()});
    c.push_back({"fail_ret_in_if", B(kVs20).DefB(0, 1).I(40, {S(kConstBool, 0)}).I(28, {}).I(43, {}).End()});
    c.push_back({"fail_dsx_vs", B(kVs30).I(91, {D(kTemp, 0), S(kConst, 0)}).End()});
    c.push_back({"fail_src_type", B(kPs20).I(1, {D(kColorOut, 0), S(kRastOut, 0)}).End()});
    c.push_back({"fail_dst_type", B(kPs20).I(1, {D(kInput, 0), S(kConst, 0)}).End()});
    c.push_back({"fail_temp_range", B(kVs20).I(1, {D(kTemp, 40), S(kConst, 0)}).End()});
    c.push_back({"fail_const_range", B(kPs20).I(1, {D(kColorOut, 0), S(kConst, 230)}).End()});
    c.push_back({"fail_rel_temp", B(kVs20).I(1, {D(kRastOut, 0), SR(kTemp, 0), Rel(kAddr, 0, 0)}).End()});
    c.push_back({"fail_texbem_ps14", B(kPs14).I(67, {D(kTemp, 1), S(kTemp, 0)}).End()});
    c.push_back({"fail_setp_dst", B(kVs2x).I(94, {D(kTemp, 0), S(kConst, 0), S(kConst, 1)}, 1).End()});
    c.push_back({"fail_pred_mod", B(kVs2x).I(1, {D(kTemp, 0), S(kPred, 0, kId, 1), S(kConst, 0)}, 0, true).End()});
    c.push_back({"fail_src_mod", B(kVs20).I(1, {D(kRastOut, 0), S(kConst, 0, kId, 14)}).End()});
    c.push_back({"fail_vs3_input_reg", B(kVs30).Dcl(Usage(kU_Pos), D(kInput, 16)).End()});
    c.push_back({"fail_texm3x2depth_ps12", B(kPs12).I(66, {D(kTex, 0)}).I(71, {D(kTex, 1), S(kTex, 0)}).I(84, {D(kTex, 2), S(kTex, 0)}).End()});
    // Dead code is never translated: an unsupported instruction in an uncalled subroutine passes.
    c.push_back({"dead_subroutine", B(kVs20).I(1, {D(kRastOut, 0), S(kConst, 0)}).I(28, {}).I(30, {S(kLabel, 5)})
        .I(1, {D(kInput, 0), S(kRastOut, 2)}).I(93, {D(kTemp, 0), S(kConst, 0)}).I(28, {}).End()});
    return c;
}

// ---- Result hash ----------------------------------------------------------------------------

struct Fnv {
    uint64_t h = 0xcbf29ce484222325ull;
    void Byte(uint8_t b) { h ^= b; h *= 0x100000001b3ull; }
    void U32(uint32_t v) { for (int i = 0; i < 4; ++i) Byte(static_cast<uint8_t>(v >> (8 * i))); }
    void U64(uint64_t v) { U32(static_cast<uint32_t>(v)); U32(static_cast<uint32_t>(v >> 32)); }
    void Str(const std::string& s) { U32(static_cast<uint32_t>(s.size())); for (char ch : s) Byte(static_cast<uint8_t>(ch)); }
};

// Everything the caller consumes on success; a failure only has to stay a failure.
uint64_t ResultHash(const macky::TranslatedShader& r) {
    Fnv f;
    if (!r.success) { f.Str("FAIL"); return f.h; }
    f.Str(r.msl_source);
    f.Str(r.profile);
    f.Str(r.entry_name);
    f.U32(static_cast<uint32_t>(r.stage));
    f.U64(r.source_hash);
    f.U32(r.version);
    f.U32(static_cast<uint32_t>(r.default_constants.size()));
    for (const auto& d : r.default_constants) {
        f.U32(d.reg_index);
        for (float v : d.value) { uint32_t u; std::memcpy(&u, &v, 4); f.U32(u); }
    }
    f.U32(static_cast<uint32_t>(r.inputs.size()));
    for (const auto& in : r.inputs) { f.U32(in.reg); f.U32(in.usage); f.U32(in.usage_index); }
    f.U32(r.sampler_mask);
    f.U32(r.sampler_cube_mask);
    f.U32(r.sampler_volume_mask);
    f.U32(r.texcoord_mask);
    f.U32(r.float_const_count);
    f.U32(r.writes_depth ? 1u : 0u);
    f.U32(r.color_out_mask);
    return f.h;
}

struct Golden {
    const char* name;
    uint64_t hash;
};

// Generated with MACKY_SHADER_GOLDEN_PRINT=1 (kTranslatorVersion 8; the pre-IR translator's version 6 hashes
// were regenerated when the point size / sprite misc and the UDEC3 / DEC3N inputs changed the MSL, and the
// ps_1_1..1_3 ones when `tex tN` started honouring D3DTTFF_PROJECTED).
const Golden kGolden[] = {
    {"vs11_full", 0x14867b7363d2bacdull},
    {"vs11_min", 0xb85df2cf8624932aull},
    {"vs11_undeclared", 0xfbba04b73f7101e5ull},
    {"vs20_flow", 0x131c0ed68f0930f3ull},
    {"vs2x_pred", 0x6e9aefcb11e58c36ull},
    {"vs30_io", 0xfccfaef66c4d354full},
    {"vs30_noinput", 0xe22b481a88901df4ull},
    {"ps11_mods", 0x45f4e22c35024e81ull},
    {"ps12_bem", 0xbab88297e93bb18bull},
    {"ps13_m3x2", 0x5e71574f94bb78ddull},
    {"ps13_m3x3", 0x48d65da8d5c35e65ull},
    {"ps13_m3x3_misc", 0xd1cb9ab31b8467ccull},
    {"ps13_m3x3_plain", 0xa0e7d88e78ccc3c2ull},
    {"ps14_phase", 0x716e048d030ffc3cull},
    {"ps20_full", 0xb938ff8bc411fa5dull},
    {"ps20_empty", 0xb70be9881ce6f6e6ull},
    {"ps2x_pred", 0xaa1bddcae3e2b342ull},
    {"ps30_io", 0x2ebe10ebe8039d7aull},
    {"fail_vs_tex", 0x0dde9556c4ca5ff9ull},
    {"fail_texreg2ar", 0x0dde9556c4ca5ff9ull},
    {"fail_undef_label", 0x0dde9556c4ca5ff9ull},
    {"fail_ret_in_if_sub", 0x0dde9556c4ca5ff9ull},
    {"fail_recursion", 0x0dde9556c4ca5ff9ull},
    {"fail_m3x3_nopad", 0x0dde9556c4ca5ff9ull},
    {"fail_pad_alone", 0x0dde9556c4ca5ff9ull},
    {"fail_pred_rep", 0x0dde9556c4ca5ff9ull},
    {"fail_pred_nop", 0x0dde9556c4ca5ff9ull},
    {"fail_break_outside", 0x0dde9556c4ca5ff9ull},
    {"fail_rel_dst", 0x0dde9556c4ca5ff9ull},
    {"fail_unterminated", 0x0dde9556c4ca5ff9ull},
    {"fail_else_alone", 0x0dde9556c4ca5ff9ull},
    {"fail_endloop_rep", 0x0dde9556c4ca5ff9ull},
    {"fail_undeclared_sampler", 0x0dde9556c4ca5ff9ull},
    {"fail_vs10", 0x0dde9556c4ca5ff9ull},
    {"fail_ps40", 0x0dde9556c4ca5ff9ull},
    {"fail_truncated", 0x0dde9556c4ca5ff9ull},
    {"fail_dup_label", 0x0dde9556c4ca5ff9ull},
    {"fail_ps30_fog_input", 0x0dde9556c4ca5ff9ull},
    {"fail_vs30_dup_generic", 0x0dde9556c4ca5ff9ull},
    {"fail_vs30_out_usage", 0x0dde9556c4ca5ff9ull},
    {"fail_after_ret", 0x0dde9556c4ca5ff9ull},
    {"fail_ret_in_if", 0x0dde9556c4ca5ff9ull},
    {"fail_dsx_vs", 0x0dde9556c4ca5ff9ull},
    {"fail_src_type", 0x0dde9556c4ca5ff9ull},
    {"fail_dst_type", 0x0dde9556c4ca5ff9ull},
    {"fail_temp_range", 0x0dde9556c4ca5ff9ull},
    {"fail_const_range", 0x0dde9556c4ca5ff9ull},
    {"fail_rel_temp", 0x0dde9556c4ca5ff9ull},
    {"fail_texbem_ps14", 0x0dde9556c4ca5ff9ull},
    {"fail_setp_dst", 0x0dde9556c4ca5ff9ull},
    {"fail_pred_mod", 0x0dde9556c4ca5ff9ull},
    {"fail_src_mod", 0x0dde9556c4ca5ff9ull},
    {"fail_vs3_input_reg", 0x0dde9556c4ca5ff9ull},
    {"fail_texm3x2depth_ps12", 0x0dde9556c4ca5ff9ull},
    {"dead_subroutine", 0xa34d8781f6b5f6daull},
};

void TestGoldenCorpus() {
    const std::vector<Case> corpus = Corpus();
    const bool print = std::getenv("MACKY_SHADER_GOLDEN_PRINT") != nullptr;
    const char* dump = std::getenv("MACKY_SHADER_DUMP_DIR");
    size_t ok = 0, bad = 0;
    for (const Case& k : corpus) {
        const macky::TranslatedShader r = macky::D3D9ShaderTranslator().TranslateBytecode(k.tokens.data(), k.tokens.size(), "macky_main");
        const uint64_t h = ResultHash(r);
        if (print) std::printf("    {\"%s\", 0x%016llxull}, // %s\n", k.name, static_cast<unsigned long long>(h), r.success ? "ok" : r.error.c_str());
        if (dump) {
            std::ofstream out(std::string(dump) + "/" + k.name + (r.success ? ".metal" : ".err"));
            out << (r.success ? r.msl_source : r.error) << "\n";
        }
        const bool expect_fail = std::strncmp(k.name, "fail_", 5) == 0;
        if (r.success == expect_fail) {
            std::cerr << "[shader_ir] " << k.name << ": success=" << r.success << " " << r.error << "\n";
            ++bad;
            continue;
        }
        const Golden* g = nullptr;
        for (const Golden& e : kGolden) if (std::strcmp(e.name, k.name) == 0) g = &e;
        if (print) continue;
        if (!g || g->hash != h) {
            std::cerr << "[shader_ir] " << k.name << ": MSL / interface changed (hash " << std::hex << h << std::dec << ")\n";
            ++bad;
        } else {
            ++ok;
        }
    }
    if (print) return;
    std::cout << "[shader_ir] golden corpus: " << ok << "/" << corpus.size() << " identical\n";
    assert(bad == 0);
}

// The backend alone: an IR program built by hand (no D3D9 parser) emits MSL, the path the DX8 /
// DXBC frontends will take. Source modifiers, result shift and predication are IR features.
void TestBackendFromHandBuiltIr() {
    namespace ir = macky::ir;
    ir::IrProgram p;
    p.stage = ir::ShaderStage::Fragment;
    p.model_major = 2;
    p.float_const_count = macky::kMslPsFloatConsts;
    p.samplers.push_back({0, ir::SamplerDim::Tex2D});
    p.io.push_back({ir::IrRegFile::Output, 0, ir::IrSemantic::Color, 0, 0xF});

    ir::IrInstruction tex;
    tex.op = ir::IrOp::TexSample;
    tex.dst = {ir::IrRegFile::Temp, 0};
    tex.src[0] = {ir::IrRegFile::TexCoord, 0};
    tex.src[1] = {ir::IrRegFile::Sampler, 0};
    tex.src_count = 2;
    p.code.push_back(tex);

    ir::IrInstruction mul;
    mul.op = ir::IrOp::Mul;
    mul.dst = {ir::IrRegFile::Output, 0};
    mul.src[0] = {ir::IrRegFile::Temp, 0};
    mul.src[1] = {ir::IrRegFile::ConstFloat, 3};
    mul.src[1].mod = ir::IrSrcMod::Bx2;
    mul.src[1].negate = true;
    mul.src_count = 2;
    mul.shift = 1;
    mul.saturate = true;
    p.code.push_back(mul);

    const ir::MslResult r = ir::EmitMsl(p, "hand_ps", "// hand-built IR");
    if (!r.success) std::cerr << "[shader_ir] hand-built: " << r.error << "\n";
    assert(r.success);
    assert(r.sampler_mask == 1u && r.texcoord_mask == 1u && r.float_const_count == 4u && r.color_out_mask == 1u);
    assert(r.msl.find("tex0.sample(smp0, (_s0).xy)") != std::string::npos);
    assert(r.msl.find("(1.0f - 2.0f * c[3])") != std::string::npos);
    assert(r.msl.find("oC0 = saturate((_s0 * _s1) * 2.000000f);") != std::string::npos);
    assert(r.msl.find("fragment MackyPsOut hand_ps(") != std::string::npos);

    // A structural error is reported, not emitted.
    ir::IrProgram bad = p;
    ir::IrInstruction endif;
    endif.op = ir::IrOp::EndIf;
    bad.code.push_back(endif);
    assert(!ir::EmitMsl(bad, "bad", "//").success);
    std::cout << "[shader_ir] backend from hand-built IR ok\n";
}

} // namespace

int main() {
    TestGoldenCorpus();
    TestBackendFromHandBuiltIr();
    return 0;
}
