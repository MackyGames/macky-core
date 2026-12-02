// macky::ir -> Metal Shading Language.
//
// The register code is generic over the IR. The interface around it (MackyVsOut / MackyPsIn,
// MackyMisc, fixed-function fog, alpha test, sRGB writes, D3D9 half-pixel offset) is the D3D9
// one documented in d3d9_shader_translator.hpp; model_major picks its legacy (1..2) or
// declared-register (3) form. The text is the one the D3D9 bytecode translator emitted before it
// moved to the IR (tests/test_shader_ir.cpp keeps it byte-identical).

#include "macky/d3d9_shader_translator.hpp" // kMsl* buffer slots of the D3D9 interface
#include "macky/shader_ir.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace macky {
namespace ir {

// D3D9 scalar math in MSL. Both D3D9 translators (ASM and bytecode) emit this prelude.
//
// The D3D9 SDK reference pages ("rcp - vs", "rsq - vs", "log - vs", "lit - vs", "nrm - ps")
// define rcp(0) / rsq(0) = +INF and log(0) = -INF, and D3D9 hardware takes 0 * INF = 0, so
// the infinity stays harmless when it is multiplied by 0 later (lighting with a zero vector,
// a 1/w of 0 masked by a 0 weight). Metal compiles with fast math: 1/0 and rsqrt(0) give Inf,
// and Inf * 0 = NaN, which then spreads through every later instruction. The infinities are
// clamped to +/-FLT_MAX instead: same sign, still "very large", and 0 * FLT_MAX = 0. The same
// fix shows up in the Aspyr Mac port as ASLGLSLPreventDBZ / ASLGLSLPreventRSqrtDBZ /
// ASLGLSLZeroLengthVecFix (strings of `The Sims 2.app`, aspyr_deep_dive.md §2.1) and in DXVK's
// d3d9 float emulation (rcp / rsq min'ed to FLT_MAX, log max'ed to -FLT_MAX).
//   rcp: x == 1 -> exactly 1, x == 0 (either sign) -> +FLT_MAX ("PLUS_INFINITY"), else 1/x.
//   rsq: |x|; == 1 -> 1, == 0 -> +FLT_MAX, else 1/sqrt.
//   log / logp: |x|; == 0 -> -FLT_MAX ("MINUS_INFINITY"), else log2.
//   pow: pow(|x|, y) = exp2(y * log2|x|) with the D3D9 product 0 * anything = 0:
//        y == 0 -> 1 (also 0^0), |x| == 0 -> 0 (y > 0) or +FLT_MAX (y < 0).
//   nrm: x * rsq(dot3); a zero-length xyz gives 0 (as the reference rasterizer, never NaN).
//   lit: power clamped to +/-127.9961 (MAXPOWER of "lit - vs"); y = max(x, 0); z only when
//        x > 0 and y > 0.
// Every select is on the input, not on an Inf result, so fast math cannot fold it away.
// `inline` (not `static inline`): unused helpers cost nothing and raise no warning.
static const char kMslD3D9Math[] =
    "inline float macky_rcp(float x) { return x == 1.0f ? 1.0f : (x == 0.0f ? FLT_MAX : clamp(1.0f / x, -FLT_MAX, FLT_MAX)); }\n"
    "inline float macky_rsq(float x) { const float a = abs(x); return a == 1.0f ? 1.0f : (a == 0.0f ? FLT_MAX : min(rsqrt(a), FLT_MAX)); }\n"
    "inline float macky_log(float x) { const float a = abs(x); return a == 0.0f ? -FLT_MAX : log2(a); }\n"
    "inline float macky_pow(float x, float y) {\n"
    "    const float a = abs(x);\n"
    "    if (y == 0.0f) return 1.0f;\n"
    "    if (a == 0.0f) return y > 0.0f ? 0.0f : FLT_MAX;\n"
    "    return min(pow(a, y), FLT_MAX);\n}\n"
    "inline float4 macky_nrm(float4 x) { const float l = dot(x.xyz, x.xyz); return l > 0.0f ? x * rsqrt(l) : float4(0.0f); }\n"
    "inline float3 macky_nrm3(float3 x) { const float l = dot(x, x); return l > 0.0f ? x * rsqrt(l) : float3(0.0f); }\n"
    "inline float4 macky_lit(float4 a) {\n"
    "    const float p = clamp(a.w, -127.9961f, 127.9961f);\n"
    "    return float4(1.0f, max(a.x, 0.0f), (a.x > 0.0f && a.y > 0.0f) ? min(pow(a.y, p), FLT_MAX) : 0.0f, 1.0f);\n}\n";

const char* MslMathPrelude() { return kMslD3D9Math; }

std::string MslGenericVaryingName(IrSemantic semantic, uint32_t index) {
    const char* name = nullptr;
    switch (semantic) {
        case IrSemantic::BlendWeight: name = "blendweight"; break;
        case IrSemantic::BlendIndices: name = "blendindices"; break;
        case IrSemantic::Normal: name = "normal"; break;
        case IrSemantic::PointSize: name = "psize"; break;
        case IrSemantic::Tangent: name = "tangent"; break;
        case IrSemantic::Binormal: name = "binormal"; break;
        case IrSemantic::TessFactor: name = "tessfactor"; break;
        default: return std::string();
    }
    if (index >= 16) return std::string();
    return name + std::to_string(index);
}

namespace {

const char* CompareOp(IrCond c) {
    switch (c) {
        case IrCond::Gt: return ">"; case IrCond::Eq: return "=="; case IrCond::Ge: return ">=";
        case IrCond::Lt: return "<"; case IrCond::Ne: return "!="; case IrCond::Le: return "<=";
        default: return nullptr;
    }
}

bool IsCompare(IrCond c) { return CompareOp(c) != nullptr; }

std::string MaskStr(uint32_t mask) {
    static const char kC[] = "xyzw";
    std::string s;
    for (int c = 0; c < 4; ++c) if (mask & (1u << c)) s += kC[c];
    return s;
}

std::string SwizzleStr(const IrOperand& o) {
    if (o.swizzle[0] == 0 && o.swizzle[1] == 1 && o.swizzle[2] == 2 && o.swizzle[3] == 3) return std::string();
    static const char kC[] = "xyzw";
    std::string s = ".";
    for (size_t c = 0; c < 4; ++c) s += kC[o.swizzle[c] & 3u];
    return s;
}

struct Emitter {
    const IrProgram& prog;
    bool pixel = false;
    int major = 0, minor = 0;
    std::string error;
    std::ostringstream body;
    int indent = 1;

    std::set<uint32_t> temps, v_read, t_regs, outs;
    bool uses_proj = false; // macky_proj (ps_1_0..1_3 tex with D3DTTFF_PROJECTED)
    bool uses_a0 = false, uses_al = false, uses_vpos = false, uses_vface = false;
    bool color_used[2] = {false, false};
    uint32_t texcoord_mask = 0, sampler_mask = 0, sampler_2d = 0, sampler_cube = 0, sampler_volume = 0;
    bool writes_depth = false;
    uint32_t color_out = 0; // oC0..oC3 written (pixel shaders)
    uint32_t max_const = 0;
    bool any_const = false, rel_const = false, rel_input = false;
    std::map<uint32_t, std::array<int32_t, 4>> defi;
    std::map<uint32_t, uint32_t> defb;
    std::map<uint32_t, const IrIoDecl*> in_decl, out_decl;
    std::vector<int> flow; // 0 if, 1 rep, 2 loop
    int next_loop = 0;
    bool uses_p = false;       // predicate register p0 (bool4)
    bool writes_pts = false;   // legacy vertex oPts
    const IrOperand* pred = nullptr; // predicate of the instruction being emitted (Write honours it)
    // Model 1 texm3x2pad / texm3x3pad rows still waiting for their texm3x2* / texm3x3* (dot
    // variable, texture register of the row).
    std::vector<std::pair<std::string, uint32_t>> mpad;
    int next_pad = 0;
    // Subroutines: label l# -> [first, end) instruction range (end = its ret), inlined by call.
    struct Label { size_t begin = 0, end = 0; bool ok = true; };
    std::map<uint32_t, Label> labels;
    int call_depth = 0;
    std::vector<std::string> loop_saved;
    bool ended = false;

    explicit Emitter(const IrProgram& p) : prog(p) {}

    bool Fail(const std::string& e) {
        if (error.empty()) error = e;
        return false;
    }

    void Line(const std::string& s) { body << std::string(static_cast<size_t>(indent) * 4u, ' ') << s << "\n"; }

    std::string IntConst(uint32_t n) {
        auto it = defi.find(n);
        if (it != defi.end()) {
            return "int4(" + std::to_string(it->second[0]) + ", " + std::to_string(it->second[1]) + ", " +
                   std::to_string(it->second[2]) + ", " + std::to_string(it->second[3]) + ")";
        }
        return "misc.i[" + std::to_string(n) + "]";
    }

    std::string BoolConst(uint32_t n) {
        auto it = defb.find(n);
        if (it != defb.end()) return it->second ? "true" : "false";
        return "(misc.b[" + std::to_string(n) + "] != 0u)";
    }

    // p0 with the operand's swizzle; Not negates every component.
    std::string PredExpr(const IrOperand& p) {
        if (p.file != IrRegFile::Predicate || p.index != 0) { Fail("predicate register"); return "bool4(false)"; }
        uses_p = true;
        const std::string x = "p0" + SwizzleStr(p);
        if (p.negate || p.abs || (p.mod != IrSrcMod::None && p.mod != IrSrcMod::Not)) Fail("predicate modifier");
        if (p.mod == IrSrcMod::Not) return "(!" + x + ")";
        return x;
    }

    // D3DTSS_BUMPENVMAT00/01/10/11 (row 0) and BUMPENVLSCALE / LOFFSET (row 1) of stage n.
    static std::string BumpEnv(uint32_t stage, int row) { return "misc.bump[" + std::to_string(stage * 2u + static_cast<uint32_t>(row)) + "]"; }

    std::string TexcoordIn(uint32_t n) {
        texcoord_mask |= 1u << n;
        return "in.tex" + std::to_string(n);
    }

    std::string RelIndex(const IrOperand& p) {
        if (p.rel_file == IrRegFile::Loop) { uses_al = true; return "aL"; }
        uses_a0 = true;
        return std::string("a0.") + "xyzw"[p.rel_component & 3u];
    }

    const IrIoDecl* OutDecl(uint32_t reg) const {
        auto it = out_decl.find(reg);
        return it == out_decl.end() ? nullptr : it->second;
    }

    // Name of an output register: declared registers o# in vertex model 3, else the legacy name
    // of its semantic (oPos, oFog, oPts, oD#, oT#; pixel oC#, oDepth).
    std::string OutName(uint32_t reg) {
        if (!pixel && major >= 3) return "o" + std::to_string(reg);
        const IrIoDecl* d = OutDecl(reg);
        if (!d) return std::string();
        const std::string i = std::to_string(d->semantic_index);
        switch (d->semantic) {
            case IrSemantic::Position: return pixel ? std::string() : "oPos";
            case IrSemantic::Fog: return pixel ? std::string() : "oFog";
            case IrSemantic::PointSize: return pixel ? std::string() : "oPts";
            case IrSemantic::Color: return (pixel ? "oC" : "oD") + i;
            case IrSemantic::TexCoord: return pixel ? std::string() : "oT" + i;
            case IrSemantic::Depth: return pixel ? "oDepth" : std::string();
            default: return std::string();
        }
    }

    // Register value before swizzle / modifier (a float4 expression).
    std::string Base(const IrOperand& p) {
        const std::string n = std::to_string(p.index);
        if (p.relative && p.file != IrRegFile::ConstFloat && !(p.file == IrRegFile::Input && !pixel && major >= 3)) {
            Fail("relative addressing of a register file " + std::to_string(static_cast<int>(p.file)) + " other than constants / vs_3_0 inputs");
            return "float4(0.0f)";
        }
        switch (p.file) {
            case IrRegFile::Temp:
                temps.insert(p.index);
                return "r" + n;
            case IrRegFile::Input:
                if (p.relative) {
                    // vs_3_0 v[a0.x + n] / v[aL + n]: the declared inputs as an array, an undeclared one reads 0.
                    rel_input = true;
                    return "macky_vin[clamp(int(" + n + ") + " + RelIndex(p) + ", 0, 15)]";
                }
                if (pixel && major < 3) {
                    if (p.index >= 2) break;
                    color_used[p.index] = true;
                    return "in.color" + n;
                }
                v_read.insert(p.index);
                return "v" + n;
            case IrRegFile::ConstFloat:
                if (p.relative) {
                    rel_const = true;
                    return "macky_c(c, " + n + " + " + RelIndex(p) + ")";
                }
                any_const = true;
                max_const = std::max(max_const, p.index);
                return "c[" + n + "]";
            case IrRegFile::Address:
                uses_a0 = true;
                return "float4(a0)";
            case IrRegFile::TexCoord:
                if (major >= 2) return TexcoordIn(p.index);
                t_regs.insert(p.index);
                return "t" + n;
            case IrRegFile::Output: {
                if (!pixel && major >= 3) outs.insert(p.index);
                const std::string name = OutName(p.index);
                if (!name.empty()) return name;
                break;
            }
            case IrRegFile::ConstInt: return "float4(" + IntConst(p.index) + ")";
            case IrRegFile::ConstBool: return "float4(" + BoolConst(p.index) + " ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f)";
            case IrRegFile::Loop:
                uses_al = true;
                return "float4(float(aL))";
            case IrRegFile::SysValue:
                if (!pixel) break;
                if (p.index == 0) { uses_vpos = true; return "float4(in.position.xy - 0.5f, 0.0f, 0.0f)"; } // vPos: D3D9 centres on integers
                // vFace: > 0 front, < 0 back. D3D9 front = clockwise on screen; the backend sets
                // MTLWindingClockwise and both APIs map NDC +y to the top of the target, so
                // [[front_facing]] already has the D3D9 sign (the Y flip ASLGLSLFacingFix
                // corrects only exists in GL).
                if (p.index == 1) { uses_vface = true; return "float4(macky_front ? 1.0f : -1.0f)"; }
                break;
            default:
                break;
        }
        Fail("source register file " + std::to_string(static_cast<int>(p.file)) + " #" + n);
        return "float4(0.0f)";
    }

    std::string Src(const IrOperand& p) {
        const std::string x = Base(p) + SwizzleStr(p);
        const bool ng = p.negate;
        if (p.abs) {
            if (p.mod != IrSrcMod::None) { Fail("abs with a source modifier"); return x; }
            return ng ? "(-abs(" + x + "))" : "abs(" + x + ")";
        }
        switch (p.mod) {
            case IrSrcMod::None: return ng ? "(-" + x + ")" : x;
            case IrSrcMod::Bias: return ng ? "(0.5f - " + x + ")" : "(" + x + " - 0.5f)";
            case IrSrcMod::Bx2: return ng ? "(1.0f - 2.0f * " + x + ")" : "(2.0f * " + x + " - 1.0f)";
            case IrSrcMod::X2: return ng ? "(-2.0f * " + x + ")" : "(2.0f * " + x + ")";
            default: break;
        }
        if (ng) { Fail("negated source modifier"); return x; }
        switch (p.mod) {
            case IrSrcMod::Comp: return "(1.0f - " + x + ")";
            case IrSrcMod::Dz: return "macky_dz(" + x + ")";
            case IrSrcMod::Dw: return "macky_dw(" + x + ")";
            case IrSrcMod::Not: return "select(float4(0.0f), float4(1.0f), " + x + " == 0.0f)";
            default: Fail("source modifier"); return x;
        }
    }

    // Assigns `value` (a float4 expression) to the destination, with shift / saturate / mask.
    void Write(const IrInstruction& in, const std::string& value) {
        const IrOperand& d = in.dst;
        if (d.relative && (pixel || major < 3 || d.file != IrRegFile::Output)) { Fail("relative destination"); return; }
        std::string v = value;
        if (in.shift) {
            const float m = in.shift > 0 ? static_cast<float>(1u << in.shift) : 1.0f / static_cast<float>(1u << -in.shift);
            v = "(" + v + ") * " + std::to_string(m) + "f";
        }
        if (in.saturate) v = "saturate(" + v + ")";
        const uint32_t mask = d.write_mask ? d.write_mask : 0xFu;
        const std::string m = MaskStr(mask);
        const std::string n = std::to_string(d.index);
        if (d.relative) {
            // vs_3_0 o[a0.x + n]: the declared outputs behave as an array; a write that lands on an
            // undeclared one is dropped.
            std::string body = "{ const float4 _t = " + v + "; const int _i = int(" + n + ") + " + RelIndex(d) + ";";
            if (pred) body += " const bool4 _p = " + PredExpr(*pred) + ";";
            for (const auto& kv : out_decl) {
                const std::string on = "o" + std::to_string(kv.first);
                outs.insert(kv.first);
                body += " if (_i == " + std::to_string(kv.first) + ") " + on + "." + m + " = " +
                        (pred ? "select(" + on + "." + m + ", _t." + m + ", _p." + m + ")" : "_t." + m) + ";";
            }
            Line(body + " }");
            return;
        }
        std::string name;
        switch (d.file) {
            case IrRegFile::Temp: temps.insert(d.index); name = "r" + n; break;
            case IrRegFile::Address:
                if (!pixel) {
                    uses_a0 = true;
                    const char* rnd = major >= 2 ? " + 0.5f" : "";
                    if (pred) {
                        Line("{ const float4 _t = " + v + "; const int4 _a = int4(floor(_t" + rnd + ")); const bool4 _p = " + PredExpr(*pred) +
                             "; a0." + m + " = select(a0, _a, _p)." + m + "; }");
                    } else {
                        Line("{ const float4 _t = " + v + "; a0." + m + " = int4(floor(_t" + rnd + "))." + m + "; }");
                    }
                    return;
                }
                break;
            case IrRegFile::TexCoord:
                if (major < 2) { t_regs.insert(d.index); name = "t" + n; }
                break;
            case IrRegFile::Output: {
                const IrIoDecl* decl = OutDecl(d.index);
                if (pixel && decl && decl->semantic == IrSemantic::Depth) {
                    writes_depth = true;
                    if (pred) Line("if ((" + PredExpr(*pred) + ").x) oDepth = (" + v + ").x;");
                    else Line("oDepth = (" + v + ").x;");
                    return;
                }
                if (!pixel && major >= 3) outs.insert(d.index);
                name = OutName(d.index);
                if (!name.empty() && decl) {
                    if (pixel && decl->semantic == IrSemantic::Color) color_out |= 1u << decl->semantic_index;
                    if (!pixel && major < 3 && decl->semantic == IrSemantic::PointSize) writes_pts = true;
                }
                break;
            }
            default: break;
        }
        if (name.empty()) { Fail("destination register file " + std::to_string(static_cast<int>(d.file)) + " #" + n); return; }
        if (pred) {
            // Predicated write: component c of the destination is written only where the
            // predicate (after its swizzle) holds ("Predicate Register", D3D9 asm reference).
            Line("{ const float4 _t = " + v + "; const bool4 _p = " + PredExpr(*pred) + "; " + name + "." + m + " = select(" + name + "." + m +
                 ", _t." + m + ", _p." + m + "); }");
            return;
        }
        if (mask == 0xFu) Line(name + " = " + v + ";");
        else Line("{ const float4 _t = " + v + "; " + name + "." + m + " = _t." + m + "; }");
    }

    // `coord` is a float4 expression; 2D samplers read .xy, cube and volume samplers .xyz.
    // `grad` (TexSampleGrad) holds the ddx / ddy expressions, typed per sampler dimension.
    std::string Sample(uint32_t s, const std::string& coord, const std::string& extra, const std::string* grad = nullptr) {
        if (s >= 16) { Fail("sampler index"); return "float4(1.0f)"; }
        const uint32_t bit = 1u << s;
        if (major >= 2 && !((sampler_2d | sampler_cube | sampler_volume) & bit)) {
            Fail("unsupported sampler type s" + std::to_string(s));
            return "float4(1.0f)";
        }
        sampler_mask |= bit;
        const std::string n = std::to_string(s);
        const bool cube = sampler_cube & bit, vol = sampler_volume & bit;
        std::string ex = extra;
        if (grad) {
            ex = cube ? ", gradientcube(" + grad[0] + ".xyz, " + grad[1] + ".xyz)"
               : vol  ? ", gradient3d(" + grad[0] + ".xyz, " + grad[1] + ".xyz)"
                      : ", gradient2d(" + grad[0] + ".xy, " + grad[1] + ".xy)";
        }
        return "tex" + n + ".sample(smp" + n + ", (" + coord + ")" + ((cube || vol) ? ".xyz" : ".xy") + ex + ")";
    }

    // Inlines subroutine l# (Call / CallNZ). D3D9 caps: call nesting depth 4 (vs/ps 2_x, 3_0).
    bool Inline(uint32_t label) {
        auto it = labels.find(label);
        if (it == labels.end()) return Fail("call to undefined label l" + std::to_string(label));
        if (!it->second.ok) return Fail("ret inside flow control in subroutine l" + std::to_string(label));
        if (call_depth >= 4) return Fail("subroutine nesting deeper than 4");
        const size_t flow_before = flow.size();
        Line("{ // l" + std::to_string(label));
        ++indent;
        ++call_depth;
        for (size_t n = it->second.begin; n < it->second.end; ++n) {
            if (!Instr(prog.code[n])) return false;
        }
        --call_depth;
        --indent;
        Line("}");
        if (flow.size() != flow_before) return Fail("unbalanced flow control in subroutine l" + std::to_string(label));
        return true;
    }

    bool InLoop() const {
        for (int f : flow) if (f != 0) return true;
        return false;
    }

    bool Instr(const IrInstruction& in) {
        if (!in.predicated) return InstrBody(in);
        switch (in.op) {
            case IrOp::Break: case IrOp::Call: case IrOp::CallNZ: { // (p0.c) break / breakc / call / callnz
                Line("if ((" + PredExpr(in.predicate) + ").x) {");
                ++indent;
                const bool ok = InstrBody(in);
                --indent;
                Line("}");
                return ok;
            }
            case IrOp::If: case IrOp::Else: case IrOp::EndIf: case IrOp::Loop: case IrOp::EndLoop: case IrOp::Rep:
            case IrOp::EndRep: case IrOp::Ret: case IrOp::Label:
                return Fail("predicated flow control");
            default: {
                pred = &in.predicate;
                const bool ok = InstrBody(in);
                pred = nullptr;
                return ok;
            }
        }
    }

    bool InstrBody(const IrInstruction& in) {
        auto S = [&](int i) { return Src(in.src[static_cast<size_t>(i)]); };
        auto block = [&](int nsrc, const std::string& expr) {
            std::string pre = "{ ";
            for (int i = 0; i < nsrc; ++i) pre += "const float4 _s" + std::to_string(i) + " = " + S(i) + "; ";
            Line(pre);
            ++indent;
            Write(in, expr);
            --indent;
            Line("}");
            return true;
        };
        switch (in.op) {
            case IrOp::Mov: return block(1, "_s0");
            case IrOp::Add: return block(2, "_s0 + _s1");
            case IrOp::Sub: return block(2, "_s0 - _s1");
            case IrOp::Mad: return block(3, "_s0 * _s1 + _s2");
            case IrOp::Mul: return block(2, "_s0 * _s1");
            case IrOp::Rcp: return block(1, "float4(macky_rcp(_s0.x))");
            case IrOp::Rsq: return block(1, "float4(macky_rsq(_s0.x))");
            case IrOp::Dp3: return block(2, "float4(dot(_s0.xyz, _s1.xyz))");
            case IrOp::Dp4: return block(2, "float4(dot(_s0, _s1))");
            case IrOp::Min: return block(2, "min(_s0, _s1)");
            case IrOp::Max: return block(2, "max(_s0, _s1)");
            case IrOp::Slt: return block(2, "select(float4(0.0f), float4(1.0f), _s0 < _s1)");
            case IrOp::Sge: return block(2, "select(float4(0.0f), float4(1.0f), _s0 >= _s1)");
            case IrOp::Exp: return block(1, "float4(exp2(_s0.x))");
            case IrOp::ExpP: // model 1 returns the partial results, 2+ the (partial precision) power
                return block(1, major < 2 ? "float4(exp2(floor(_s0.x)), _s0.x - floor(_s0.x), exp2(_s0.x), 1.0f)" : "float4(exp2(_s0.x))");
            case IrOp::Log: return block(1, "float4(macky_log(_s0.x))");
            case IrOp::Lit: return block(1, "macky_lit(_s0)");
            case IrOp::Dst: return block(2, "float4(1.0f, _s0.y * _s1.y, _s0.z, _s1.w)");
            case IrOp::Lrp: return block(3, "_s0 * (_s1 - _s2) + _s2");
            case IrOp::Frac: return block(1, "_s0 - floor(_s0)");
            case IrOp::M4x4: case IrOp::M4x3: case IrOp::M3x4: case IrOp::M3x3: case IrOp::M3x2: {
                const bool four = in.op == IrOp::M4x4 || in.op == IrOp::M4x3;
                const int rows = (in.op == IrOp::M4x4 || in.op == IrOp::M3x4) ? 4 : (in.op == IrOp::M3x2 ? 2 : 3);
                std::string pre = "{ const float4 _s0 = " + S(0) + "; ";
                std::string expr = "float4(";
                for (int k = 0; k < 4; ++k) {
                    if (k < rows) {
                        IrOperand row = in.src[1];
                        row.index += static_cast<uint32_t>(k);
                        pre += "const float4 _m" + std::to_string(k) + " = " + Src(row) + "; ";
                        expr += four ? "dot(_s0, _m" + std::to_string(k) + ")" : "dot(_s0.xyz, _m" + std::to_string(k) + ".xyz)";
                    } else {
                        expr += "0.0f";
                    }
                    expr += k < 3 ? ", " : ")";
                }
                Line(pre);
                ++indent;
                Write(in, expr);
                --indent;
                Line("}");
                return true;
            }
            case IrOp::Pow: return block(2, "float4(macky_pow(_s0.x, _s1.x))");
            case IrOp::Crs: return block(2, "float4(cross(_s0.xyz, _s1.xyz), 0.0f)");
            case IrOp::Sgn: return block(1, "sign(_s0)");
            case IrOp::Abs: return block(1, "abs(_s0)");
            case IrOp::Nrm: return block(1, "macky_nrm(_s0)");
            case IrOp::SinCos: return block(1, "float4(cos(_s0.x), sin(_s0.x), 0.0f, 0.0f)");
            case IrOp::Cnd: return block(3, "select(_s2, _s1, _s0 > 0.5f)");
            case IrOp::Cmp: return block(3, "select(_s2, _s1, _s0 >= 0.0f)"); // per component, -0.0 >= 0 (src1), NaN not (src2)
            case IrOp::Dp2Add: return block(3, "float4(_s0.x * _s1.x + _s0.y * _s1.y + _s2.x)");
            case IrOp::Dsx: case IrOp::Dsy:
                if (!pixel) return Fail("derivative in a vertex shader");
                return block(1, in.op == IrOp::Dsx ? "dfdx(_s0)" : "dfdy(_s0)");
            case IrOp::Discard: { // any of xyz < 0
                if (!pixel || in.src_count < 1) return Fail("discard");
                const std::string reg = Base(in.src[0]);
                if (pred) Line("if (any(select(bool3(false), (" + reg + ").xyz < 0.0f, (" + PredExpr(*pred) + ").xyz))) discard_fragment();");
                else Line("if (any((" + reg + ").xyz < 0.0f)) discard_fragment();");
                return true;
            }
            case IrOp::TexCoord:
                if (!pixel || major != 1 || in.dst.index >= 8) return Fail("texcoord");
                Write(in, "saturate(" + TexcoordIn(in.dst.index) + ")");
                return true;
            case IrOp::TexSample: case IrOp::TexSampleProj: case IrOp::TexSampleBias: case IrOp::TexSampleLod: case IrOp::TexSampleGrad: {
                if (!pixel) return Fail("vertex texture fetch");
                if (major == 1) { // tex tN / texld rN, src: no bias in the IR of model 1
                    if (in.op != IrOp::TexSample) return Fail("model 1 texture sample variant");
                    if (in.dst.file == IrRegFile::TexCoord) TexcoordIn(in.dst.index);
                    // ps_1_0..1_3 `tex tN`: D3DTTFF_PROJECTED on stage N divides the coordinates by w
                    // (D3DTSS_TEXTURETRANSFORMFLAGS still applies to these models, with or without a
                    // vertex shader; Wine shader_glsl_tex "projected" / visual.c test_texture_transform_flags,
                    // checked against Windows). ps_1_4 projects with _dz / _dw instead. Cube maps are
                    // not projected (the direction stays the same). misc.clip_enable.y = the stage mask.
                    if (minor <= 3 && in.dst.file == IrRegFile::TexCoord && !(sampler_cube & (1u << in.sampler))) {
                        const std::string n = std::to_string(in.sampler);
                        uses_proj = true;
                        Line("{ const float4 _s0 = " + S(0) + "; const float4 _p = ((misc.clip_enable.y >> " + n +
                             "u) & 1u) != 0u ? macky_proj(_s0) : _s0;");
                        ++indent;
                        Write(in, Sample(in.sampler, "_p", ""));
                        --indent;
                        Line("}");
                        return true;
                    }
                    Write(in, Sample(in.sampler, S(0), ""));
                    return true;
                }
                std::string pre = "{ const float4 _s0 = " + S(0) + "; ";
                std::string expr;
                if (in.op == IrOp::TexSampleProj) expr = Sample(in.sampler, "_s0 / _s0.w", "");
                else if (in.op == IrOp::TexSampleBias) expr = Sample(in.sampler, "_s0", ", bias(_s0.w)");
                else if (in.op == IrOp::TexSampleLod) expr = Sample(in.sampler, "_s0", ", level(_s0.w)");
                else if (in.op == IrOp::TexSampleGrad) {
                    if (in.src_count < 4) return Fail("gradient sample operands");
                    pre += "const float4 _s2 = " + S(2) + "; const float4 _s3 = " + S(3) + "; ";
                    const std::string grad[2] = {"_s2", "_s3"};
                    expr = Sample(in.sampler, "_s0", "", grad);
                } else expr = Sample(in.sampler, "_s0", "");
                Line(pre);
                ++indent;
                Write(in, expr);
                --indent;
                Line("}");
                return true;
            }
            // ---- Flow control
            case IrOp::If:
                if (IsCompare(in.cond)) Line("if ((" + S(0) + ").x " + CompareOp(in.cond) + " (" + S(1) + ").x) {");
                else if (in.src[0].file == IrRegFile::Predicate) Line("if ((" + PredExpr(in.src[0]) + ").x) {");
                else if (in.src[0].file == IrRegFile::ConstBool) Line("if (" + BoolConst(in.src[0].index) + ") {");
                else return Fail("if operand");
                flow.push_back(0);
                ++indent;
                return true;
            case IrOp::Else:
                if (flow.empty() || flow.back() != 0) return Fail("else without if");
                --indent;
                Line("} else {");
                ++indent;
                return true;
            case IrOp::EndIf:
                if (flow.empty() || flow.back() != 0) return Fail("endif without if");
                flow.pop_back();
                --indent;
                Line("}");
                return true;
            case IrOp::Rep: { // count i#.x (D3D9 caps loop counts at 255)
                if (in.src[0].file != IrRegFile::ConstInt) return Fail("rep operand");
                const std::string k = "_k" + std::to_string(next_loop++);
                Line("for (int " + k + " = 0, " + k + "n = clamp(" + IntConst(in.src[0].index) + ".x, 0, 255); " + k + " < " + k + "n; ++" + k + ") {");
                flow.push_back(1);
                ++indent;
                return true;
            }
            case IrOp::Loop: { // aL, i#: count .x, start .y, step .z
                if (in.src[1].file != IrRegFile::ConstInt) return Fail("loop operand");
                uses_al = true;
                const std::string k = "_k" + std::to_string(next_loop++);
                Line("{ const int " + k + "s = aL; const int4 " + k + "i = " + IntConst(in.src[1].index) + "; aL = " + k + "i.y;");
                Line("for (int " + k + " = 0; " + k + " < clamp(" + k + "i.x, 0, 255); ++" + k + ", aL += " + k + "i.z) {");
                flow.push_back(2);
                ++indent;
                loop_saved.push_back(k + "s");
                return true;
            }
            case IrOp::EndRep:
                if (flow.empty() || flow.back() != 1) return Fail("endrep without rep");
                flow.pop_back();
                --indent;
                Line("}");
                return true;
            case IrOp::EndLoop:
                if (flow.empty() || flow.back() != 2 || loop_saved.empty()) return Fail("endloop without loop");
                flow.pop_back();
                --indent;
                Line("} aL = " + loop_saved.back() + "; }");
                loop_saved.pop_back();
                return true;
            case IrOp::Break:
                if (!InLoop()) return Fail("break outside a loop");
                if (IsCompare(in.cond)) { Line("if ((" + S(0) + ").x " + CompareOp(in.cond) + " (" + S(1) + ").x) break;"); return true; }
                if (in.cond == IrCond::NonZero) { Line("if ((" + PredExpr(in.src[0]) + ").x) break;"); return true; }
                Line("break;");
                return true;
            case IrOp::Ret: // end of main (subroutine bodies stop before their ret)
                if (!flow.empty()) return Fail("ret inside flow control");
                ended = true;
                return true;
            case IrOp::Call:
                if (in.src[0].file != IrRegFile::Label) return Fail("call operand");
                return Inline(in.src[0].index);
            case IrOp::CallNZ: {
                if (in.src_count < 2 || in.src[0].file != IrRegFile::Label) return Fail("callnz operands");
                if (in.src[1].file == IrRegFile::Predicate) Line("if ((" + PredExpr(in.src[1]) + ").x) {");
                else if (in.src[1].file == IrRegFile::ConstBool) Line("if (" + BoolConst(in.src[1].index) + ") {");
                else return Fail("callnz condition");
                ++indent;
                const bool ok = Inline(in.src[0].index);
                --indent;
                Line("}");
                return ok;
            }
            case IrOp::Setp: { // p0.mask = src0 <cmp> src1, per component
                const char* cmp = CompareOp(in.cond);
                if (!cmp) return Fail("setp comparison");
                if (in.dst.file != IrRegFile::Predicate || in.dst.index != 0) return Fail("setp destination");
                uses_p = true;
                const uint32_t mask = in.dst.write_mask ? in.dst.write_mask : 0xFu;
                std::string pre = "{ const float4 _s0 = " + S(0) + "; const float4 _s1 = " + S(1) + "; const bool4 _r = _s0 " + cmp + " _s1;";
                if (pred) pre += " const bool4 _p = " + PredExpr(*pred) + ";";
                Line(pre);
                if (pred) {
                    for (int c = 0; c < 4; ++c) {
                        if (!(mask & (1u << c))) continue;
                        const char comp = "xyzw"[c];
                        Line(std::string("    if (_p.") + comp + ") p0." + comp + " = _r." + comp + ";");
                    }
                } else {
                    const std::string m = MaskStr(mask);
                    Line("    p0." + m + " = _r." + m + ";");
                }
                Line("}");
                return true;
            }
            // ---- Model 1 bump environment / matrix texture ops ("texbem - ps", "texm3x3spec - ps", ...)
            case IrOp::TexBem: case IrOp::TexBemL: { // tM = sample(M, tcM.uv + BUMPENVMAT(M) * tN.rg)
                if (!pixel || major != 1 || in.dst.file != IrRegFile::TexCoord || in.dst.index >= 8) return Fail("texbem");
                const uint32_t m = in.dst.index;
                const std::string tc = TexcoordIn(m);
                t_regs.insert(m);
                // u' = u + M00 r + M10 g, v' = v + M01 r + M11 g (row 0 = M00, M01, M10, M11).
                Line("{ const float4 _s0 = " + S(0) + "; const float4 _be = " + BumpEnv(m, 0) + ";");
                ++indent;
                Line("const float4 _uv = float4(" + tc + ".x + _be.x * _s0.x + _be.z * _s0.y, " + tc + ".y + _be.y * _s0.x + _be.w * _s0.y, 0.0f, 0.0f);");
                std::string expr = Sample(m, "_uv", "");
                // texbeml: rgb *= tN.b * BUMPENVLSCALE(M) + BUMPENVLOFFSET(M).
                if (in.op == IrOp::TexBemL) expr = "(" + expr + ") * float4(float3(_s0.z * " + BumpEnv(m, 1) + ".x + " + BumpEnv(m, 1) + ".y), 1.0f)";
                Write(in, expr);
                --indent;
                Line("}");
                return true;
            }
            case IrOp::Bem: { // rD.rg = src0.rg + BUMPENVMAT(D) * src1.rg
                if (!pixel || major != 1 || in.dst.index >= 8) return Fail("bem");
                Line("{ const float4 _s0 = " + S(0) + "; const float4 _s1 = " + S(1) + "; const float4 _be = " + BumpEnv(in.dst.index, 0) + ";");
                ++indent;
                Write(in, "float4(_s0.x + _be.x * _s1.x + _be.z * _s1.y, _s0.y + _be.y * _s1.x + _be.w * _s1.y, 0.0f, 0.0f)");
                --indent;
                Line("}");
                return true;
            }
            case IrOp::TexM3x2Pad: case IrOp::TexM3x3Pad: { // row = tcM.xyz . tN.rgb
                if (!pixel || major != 1 || in.dst.file != IrRegFile::TexCoord || in.dst.index >= 8) return Fail("texm3x*pad");
                if (mpad.size() >= (in.op == IrOp::TexM3x2Pad ? 1u : 2u)) return Fail("too many texm3x*pad rows");
                const std::string v = "_mp" + std::to_string(next_pad++);
                Line("const float " + v + " = dot(" + TexcoordIn(in.dst.index) + ".xyz, (" + S(0) + ").xyz);");
                mpad.push_back({v, in.dst.index});
                return true;
            }
            case IrOp::TexM3x2Tex: case IrOp::TexM3x2Depth: { // after one texm3x2pad
                if (!pixel || major != 1 || in.dst.file != IrRegFile::TexCoord || in.dst.index >= 8) return Fail("texm3x2");
                if (mpad.size() != 1) return Fail("texm3x2 without its texm3x2pad");
                const uint32_t m = in.dst.index;
                const std::string row0 = mpad[0].first;
                mpad.clear();
                Line("{ const float _d1 = dot(" + TexcoordIn(m) + ".xyz, (" + S(0) + ").xyz);");
                ++indent;
                if (in.op == IrOp::TexM3x2Tex) {
                    t_regs.insert(m);
                    Write(in, Sample(m, "float4(" + row0 + ", _d1, 0.0f, 0.0f)", ""));
                } else {
                    // texm3x2depth (ps_1_3): depth = z / w, 1.0 when w == 0.
                    if (minor < 3) return Fail("texm3x2depth before ps_1_3");
                    writes_depth = true;
                    Line("oDepth = _d1 == 0.0f ? 1.0f : " + row0 + " / _d1;");
                }
                --indent;
                Line("}");
                return true;
            }
            case IrOp::TexM3x3Tex: case IrOp::TexM3x3Spec: case IrOp::TexM3x3VSpec: case IrOp::TexM3x3: { // after two pads
                if (!pixel || major != 1 || in.dst.file != IrRegFile::TexCoord || in.dst.index >= 8) return Fail("texm3x3");
                if (mpad.size() != 2) return Fail("texm3x3 without its two texm3x3pad");
                const uint32_t m = in.dst.index;
                const auto rows = mpad;
                mpad.clear();
                Line("{ const float3 _n = float3(" + rows[0].first + ", " + rows[1].first + ", dot(" + TexcoordIn(m) + ".xyz, (" + S(0) + ").xyz));");
                ++indent;
                t_regs.insert(m);
                if (in.op == IrOp::TexM3x3) {
                    Write(in, "float4(_n, 1.0f)");
                } else {
                    std::string coord = "float4(_n, 0.0f)";
                    if (in.op != IrOp::TexM3x3Tex) {
                        // Eye ray: c# (texm3x3spec) or the w of the three texture coordinates
                        // (texm3x3vspec). R = 2 N (N.E) / (N.N) - E, with the D3D9 rcp (a zero
                        // normal gives -E, never NaN).
                        if (in.op == IrOp::TexM3x3Spec) Line("const float3 _e = (" + S(1) + ").xyz;");
                        else Line("const float3 _e = float3(" + TexcoordIn(rows[0].second) + ".w, " + TexcoordIn(rows[1].second) + ".w, " + TexcoordIn(m) + ".w);");
                        Line("const float3 _r = 2.0f * _n * (dot(_n, _e) * macky_rcp(dot(_n, _n))) - _e;");
                        coord = "float4(_r, 0.0f)";
                    }
                    // Model 1 has no dcl: the 3D lookup is taken as a cube map (environment map).
                    // Open: a volume texture bound to that stage.
                    if (!(sampler_volume & (1u << m))) sampler_cube |= 1u << m;
                    Write(in, Sample(m, coord, ""));
                }
                --indent;
                Line("}");
                return true;
            }
            default:
                return Fail("unsupported IR opcode " + std::to_string(static_cast<int>(in.op)));
        }
    }

    // Main runs up to the first Label; each Label runs up to its Ret (outside any If / Rep /
    // Loop) and is inlined where it is called.
    size_t ScanLabels() {
        const std::vector<IrInstruction>& code = prog.code;
        size_t main_end = code.size();
        for (size_t n = 0; n < code.size(); ++n) {
            if (code[n].op != IrOp::Label) continue;
            main_end = std::min(main_end, n);
            if (code[n].src[0].file != IrRegFile::Label) { Fail("label operand"); break; }
            Label l;
            l.begin = n + 1;
            l.end = code.size();
            int depth = 0;
            for (size_t j = n + 1; j < code.size(); ++j) {
                const IrOp o = code[j].op;
                if (o == IrOp::Label) { l.end = j; break; }
                if (o == IrOp::If || o == IrOp::Rep || o == IrOp::Loop) ++depth;
                else if (o == IrOp::EndIf || o == IrOp::EndRep || o == IrOp::EndLoop) --depth;
                else if (o == IrOp::Ret) {
                    if (depth == 0) { l.end = j; break; }
                    l.ok = false;
                }
            }
            if (!labels.emplace(code[n].src[0].index, l).second) { Fail("duplicate label l" + std::to_string(code[n].src[0].index)); break; }
        }
        return main_end;
    }
};

} // namespace

MslResult EmitMsl(const IrProgram& prog, const std::string& entry_name, const std::string& banner) {
    MslResult res;
    Emitter em(prog);
    const bool pixel = prog.stage == ShaderStage::Fragment;
    if (prog.stage == ShaderStage::Compute) {
        res.error = "compute stage";
        return res;
    }
    const int major = prog.model_major;
    em.pixel = pixel;
    em.major = major;
    em.minor = prog.model_minor;
    for (const IrSamplerDecl& s : prog.samplers) {
        if (s.index >= 16) continue;
        (s.dim == SamplerDim::TexCube ? em.sampler_cube : s.dim == SamplerDim::Tex3D ? em.sampler_volume : em.sampler_2d) |= 1u << s.index;
    }
    for (const IrConstDef& c : prog.constants) {
        if (c.file == IrRegFile::ConstInt) {
            em.defi[c.index] = {static_cast<int32_t>(c.bits[0]), static_cast<int32_t>(c.bits[1]), static_cast<int32_t>(c.bits[2]), static_cast<int32_t>(c.bits[3])};
        } else if (c.file == IrRegFile::ConstBool) {
            em.defb[c.index] = c.bits[0];
        }
        // ConstFloat defs reach c# through the constant buffer (the runtime uploads them).
    }
    for (const IrIoDecl& d : prog.io) (d.file == IrRegFile::Input ? em.in_decl : em.out_decl)[d.reg] = &d;

    // ---- Body
    const size_t main_end = em.ScanLabels();
    for (size_t n = 0; em.error.empty() && n < main_end; ++n) {
        if (em.ended) { em.Fail("instructions after ret"); break; }
        if (!em.Instr(prog.code[n])) break;
    }
    if (em.error.empty() && !em.mpad.empty()) em.Fail("texm3x*pad without its texm3x* instruction");
    if (em.error.empty() && !em.flow.empty()) em.Fail("unterminated flow control");

    // Pixel model 3: what each input read carries.
    if (pixel && major >= 3) {
        for (uint32_t reg : em.v_read) {
            auto it = em.in_decl.find(reg);
            if (it == em.in_decl.end()) continue; // undeclared: reads 0 like the reference rasterizer
            const IrIoDecl& u = *it->second;
            if (u.semantic == IrSemantic::Color && u.semantic_index < 2) em.color_used[u.semantic_index] = true;
            else if (u.semantic == IrSemantic::TexCoord && u.semantic_index < 8) em.texcoord_mask |= 1u << u.semantic_index;
            else if (!MslGenericVaryingName(u.semantic, u.semantic_index).empty()) continue;
            else { em.Fail("pixel input semantic " + std::to_string(static_cast<int>(u.semantic))); break; }
        }
    }
    if (!em.error.empty()) {
        res.error = em.error;
        return res;
    }

    // ---- Interface for the caller
    for (uint32_t r : em.t_regs) em.texcoord_mask |= 1u << r; // model 1 t# start as the interpolated texcoords
    const uint32_t const_limit = prog.float_const_count;
    const uint32_t const_count = em.rel_const ? const_limit : (em.any_const ? em.max_const + 1 : 0);
    res.float_const_count = const_count;
    res.sampler_mask = em.sampler_mask;
    res.sampler_cube_mask = em.sampler_mask & em.sampler_cube;
    res.sampler_volume_mask = em.sampler_mask & em.sampler_volume;
    res.texcoord_mask = em.texcoord_mask;
    res.writes_depth = em.writes_depth;
    // Model 1 writes r0; model 2+ always has oC0 (zero when the shader never writes it).
    res.color_out_mask = pixel ? (major >= 2 ? (em.color_out | 1u) : 1u) : 0u;

    // ---- MSL
    std::ostringstream msl;
    msl << banner << "\n"
        << "#include <metal_stdlib>\nusing namespace metal;\n\n"
        << "struct MackyMisc { float4 viewport; int4 i[16]; uint b[16]; uint4 alpha_test;\n"
        << "                   float4 fog_color; float4 fog_params; uint4 fog_mode; float4 clip[6]; uint4 clip_enable;\n"
        << "                   float4 bump[16]; float4 point; };\n";
    if (em.rel_const) {
        msl << "static inline float4 macky_c(constant float4* c, int n) { n = max(n, 0); return n < " << const_count
            << " ? c[n] : float4(0.0f); }\n";
    }
    msl << "static inline float4 macky_dz(float4 x) { return x.z != 0.0f ? x / x.z : x; }\n"
        << "static inline float4 macky_dw(float4 x) { return x.w != 0.0f ? x / x.w : x; }\n";
    if (em.uses_proj) msl << "static inline float4 macky_proj(float4 x) { return x.w != 0.0f ? x / x.w : float4(0.0f); }\n";
    msl << kMslD3D9Math;

    auto declare_common = [&](std::ostringstream& o) {
        for (uint32_t r : em.temps) o << "    float4 r" << r << " = float4(0.0f);\n";
        if (em.uses_a0) o << "    int4 a0 = int4(0);\n";
        if (em.uses_al || !em.loop_saved.empty()) o << "    int aL = 0;\n";
        if (em.uses_p) o << "    bool4 p0 = bool4(false);\n";
    };

    if (!pixel) {
        const bool has_in = !em.in_decl.empty();
        if (has_in) {
            msl << "\nstruct MackyVsIn {\n";
            for (const auto& [reg, u] : em.in_decl) {
                (void)u;
                const std::string r = std::to_string(reg);
                msl << "#if defined(MACKY_V" << r << "_UINT)\n    uint4 v" << r << " [[attribute(" << r << ")]];\n"
                    << "#elif defined(MACKY_V" << r << "_SINT)\n    int4 v" << r << " [[attribute(" << r << ")]];\n"
                    << "#else\n    float4 v" << r << " [[attribute(" << r << ")]];\n#endif\n";
            }
            msl << "};\n";
        }
        msl << "\nstruct MackyVsOut {\n    float4 position [[position]];\n    float4 color0;\n    float4 color1;\n";
        for (int n = 0; n < 8; ++n) msl << "    float4 tex" << n << ";\n";
        // fog: oFog.x (vertex fog factor); fog_w: clip w for table (pixel) fog with w-based depth.
        msl << "    float fog;\n    float fog_w;\n    float clip_distance [[clip_distance]] [6];\n";
        // Model 3 generic semantics (NORMAL, TANGENT, ...): one member per declared output.
        bool vs_psize = false;
        if (major >= 3) {
            for (const auto& [reg, u] : em.out_decl) {
                (void)reg;
                const std::string g = MslGenericVaryingName(u->semantic, u->semantic_index);
                if (!g.empty()) msl << "    float4 " << g << ";\n";
                if (u->semantic == IrSemantic::PointSize && u->semantic_index == 0) vs_psize = true;
            }
        }
        // Always present: a vertex shader that does not write the size takes D3DRS_POINTSIZE (SH-05).
        const bool point_size = major < 3 ? em.writes_pts : vs_psize;
        msl << "    float point_size [[point_size]];\n";
        msl << "};\n\nvertex MackyVsOut " << entry_name << "(";
        if (has_in) msl << "MackyVsIn in [[stage_in]], ";
        msl << "constant float4* c [[buffer(" << kMslVsConstBuffer << ")]], constant MackyMisc& misc [[buffer(" << kMslVsMiscBuffer
            << ")]]) {\n";
        if (em.rel_input) for (const auto& kv : em.in_decl) em.v_read.insert(kv.first); // v[a0.x + n] can reach any declared input
        for (uint32_t r : em.v_read) {
            if (em.in_decl.count(r)) {
                const std::string rs = std::to_string(r);
                // D3DDECLTYPE_UDEC3 / DEC3N: (x, y, z, 1); UDEC3 arrives normalized and is rescaled to 0..1023.
                msl << "#if defined(MACKY_V" << rs << "_UDEC3)\n    const float4 v" << rs << " = float4(round(float3(in.v" << rs << ".xyz) * 1023.0f), 1.0f);\n"
                    << "#elif defined(MACKY_V" << rs << "_DEC3N)\n    const float4 v" << rs << " = float4(float3(in.v" << rs << ".xyz), 1.0f);\n"
                    << "#else\n    const float4 v" << rs << " = float4(in.v" << rs << ");\n#endif\n";
            }
            else msl << "    const float4 v" << r << " = float4(0.0f);\n";
        }
        if (em.rel_input) {
            msl << "    const float4 macky_vin[16] = {";
            for (uint32_t r = 0; r < 16; ++r) msl << (r ? ", " : "") << (em.in_decl.count(r) ? "v" + std::to_string(r) : std::string("float4(0.0f)"));
            msl << "};\n";
        }
        declare_common(msl);
        if (major < 3) {
            msl << "    float4 oPos = float4(0.0f), oFog = float4(1.0f), oPts = float4(0.0f);\n"
                << "    float4 oD0 = float4(1.0f), oD1 = float4(0.0f);\n";
            for (int n = 0; n < 8; ++n) msl << "    float4 oT" << n << " = float4(0.0f);\n";
        } else {
            std::set<uint32_t> regs = em.outs;
            for (const auto& kv : em.out_decl) regs.insert(kv.first);
            for (uint32_t r : regs) msl << "    float4 o" << r << " = float4(0.0f);\n";
        }
        msl << em.body.str();
        msl << "    MackyVsOut out;\n";
        // An oFog the shader never writes reads 1: D3D9 fog factor 1 = no fog (Esteban's decision,
        // 2026-11-30; Sims 2 Pleasantview terrain went solid fog colour with the old 0). Still open:
        // a capture of what the original hardware gives an unwritten oFog with vertex fog on.
        if (major < 3) {
            msl << "    out.position = oPos;\n    out.color0 = oD0;\n    out.color1 = oD1;\n    out.fog = oFog.x;\n";
            for (int n = 0; n < 8; ++n) msl << "    out.tex" << n << " = oT" << n << ";\n";
        } else {
            msl << "    out.position = float4(0.0f);\n    out.color0 = float4(1.0f);\n    out.color1 = float4(0.0f, 0.0f, 0.0f, 1.0f);\n"
                << "    out.fog = 1.0f;\n"; // no FOG output declared: no fog (see above)
            for (int n = 0; n < 8; ++n) msl << "    out.tex" << n << " = float4(0.0f, 0.0f, 0.0f, 1.0f);\n";
            for (const auto& [reg, u] : em.out_decl) {
                if (u->semantic == IrSemantic::Position) msl << "    out.position = o" << reg << ";\n";
                else if (u->semantic == IrSemantic::Color) msl << "    out.color" << u->semantic_index << " = o" << reg << ";\n";
                else if (u->semantic == IrSemantic::TexCoord) msl << "    out.tex" << u->semantic_index << " = o" << reg << ";\n";
                else if (u->semantic == IrSemantic::Fog) msl << "    out.fog = o" << reg << ".x;\n";
                const std::string g = MslGenericVaryingName(u->semantic, u->semantic_index);
                if (!g.empty()) msl << "    out." << g << " = o" << reg << ";\n";
                if (u->semantic == IrSemantic::PointSize && u->semantic_index == 0) msl << "    out.point_size = clamp(o" << reg << ".x, misc.point.y, misc.point.z);\n";
            }
        }
        // oPts.x / dcl_psize: point size clamped to D3DRS_POINTSIZE_MIN / _MAX (misc.point.y / .z); a
        // shader that never writes it uses D3DRS_POINTSIZE (misc.point.x), clamped the same way.
        if (major < 3 && point_size) msl << "    out.point_size = clamp(oPts.x, misc.point.y, misc.point.z);\n";
        else if (!point_size) msl << "    out.point_size = clamp(misc.point.x, misc.point.y, misc.point.z);\n";
        // User clip planes: clip space, against the position the shader wrote (before the
        // half-pixel shift). SetClipPlane: "When the programmable pipeline is used the plane
        // equations are assumed to be in the clipping space". Disabled planes keep everything.
        msl << "    out.fog_w = out.position.w;\n"
            << "    for (uint p = 0; p < 6u; ++p) out.clip_distance[p] = ((misc.clip_enable.x >> p) & 1u) != 0u ? dot(misc.clip[p], out.position) : 1.0f;\n";
        // Half-pixel: D3D9 samples pixel centres at integer window coordinates (as ff_vertex).
        msl << "    out.position.x += out.position.w * misc.viewport.z;\n"
            << "    out.position.y -= out.position.w * misc.viewport.w;\n"
            << "    return out;\n}\n";
    } else {
        msl << "\nstruct MackyPsIn {\n    float4 position [[position]];\n";
        if (em.color_used[0]) msl << "    float4 color0;\n";
        if (em.color_used[1]) msl << "    float4 color1;\n";
        for (int n = 0; n < 8; ++n) if (em.texcoord_mask & (1u << n)) msl << "    float4 tex" << n << ";\n";
        if (em.texcoord_mask) msl << "    float2 point_coord [[point_coord]];\n"; // D3DRS_POINTSPRITEENABLE (SH-05)
        if (major >= 3) {
            std::set<std::string> generic;
            for (uint32_t r : em.v_read) {
                auto it = em.in_decl.find(r);
                if (it == em.in_decl.end()) continue;
                const std::string g = MslGenericVaryingName(it->second->semantic, it->second->semantic_index);
                if (!g.empty() && generic.insert(g).second) msl << "    float4 " << g << ";\n";
            }
        }
        const bool ff_fog = major < 3; // model 3 does its own fog; models 1..2 get the fixed-function one
        if (ff_fog) msl << "    float fog;\n    float fog_w;\n";
        // One [[color(n)]] per oCn written (MRT: D3DCAPS9.NumSimultaneousRTs 4).
        msl << "};\n\nstruct MackyPsOut {\n";
        for (uint32_t n = 0; n < 4; ++n)
            if (res.color_out_mask & (1u << n)) msl << "    float4 c" << n << " [[color(" << n << ")]];\n";
        if (em.writes_depth) msl << "    float depth [[depth(any)]];\n";
        msl << "};\n\n"
            << "static inline float3 macky_linear_to_srgb(float3 c) {\n"
            << "    c = saturate(c);\n"
            << "    return select(1.055f * powr(c, 1.0f / 2.4f) - 0.055f, 12.92f * c, c <= 0.0031308f);\n}\n\n"
            << "static inline bool macky_alpha_pass(uint func, float a, float ref) {\n"
            << "    switch (func) {\n"
            << "        case 1: return false; case 2: return a < ref; case 3: return a == ref; case 4: return a <= ref;\n"
            << "        case 5: return a > ref; case 6: return a != ref; case 7: return a >= ref; default: return true;\n"
            << "    }\n}\n\n";
        if (ff_fog) {
            // D3D9 fog factor (1 = no fog): LINEAR (end - d) / (end - start), EXP e^-(density d),
            // EXP2 e^-(density d)^2 ("Fog Formulas", Direct3D 9).
            msl << "static inline float macky_fog_factor(uint mode, float d, float4 p) {\n"
                << "    switch (mode) {\n"
                << "        case 1: return exp(-(p.z * d));\n"
                << "        case 2: return exp(-(p.z * d) * (p.z * d));\n"
                << "        case 3: return p.y != p.x ? (p.y - d) / (p.y - p.x) : 1.0f;\n"
                << "        default: return 1.0f;\n"
                << "    }\n}\n\n";
        }
        msl << "fragment MackyPsOut " << entry_name << "(MackyPsIn in [[stage_in]], ";
        if (em.uses_vface) msl << "bool macky_front [[front_facing]], ";
        msl << "constant float4* c [[buffer(" << kMslPsConstBuffer << ")]], constant MackyMisc& misc [[buffer(" << kMslPsMiscBuffer << ")]]";
        for (int s = 0; s < 16; ++s) {
            const char* ttype = (em.sampler_cube & (1u << s)) ? "texturecube" : (em.sampler_volume & (1u << s)) ? "texture3d" : "texture2d";
            if (em.sampler_mask & (1u << s)) msl << ",\n    " << ttype << "<float> tex" << s << " [[texture(" << s << ")]], sampler smp" << s << " [[sampler(" << s << ")]]";
        }
        msl << ") {\n";
        if (em.texcoord_mask) {
            // Point sprites: every texture coordinate set reads the sprite's (s, t, 0, 1) instead.
            msl << "    if (misc.point.w != 0.0f) {\n";
            for (int n = 0; n < 8; ++n) if (em.texcoord_mask & (1u << n)) msl << "        in.tex" << n << " = float4(in.point_coord, 0.0f, 1.0f);\n";
            msl << "    }\n";
        }
        if (major >= 3) {
            for (uint32_t r : em.v_read) {
                auto it = em.in_decl.find(r);
                if (it == em.in_decl.end()) msl << "    const float4 v" << r << " = float4(0.0f);\n";
                else if (it->second->semantic == IrSemantic::Color) msl << "    const float4 v" << r << " = in.color" << it->second->semantic_index << ";\n";
                else if (it->second->semantic != IrSemantic::TexCoord) msl << "    const float4 v" << r << " = in." << MslGenericVaryingName(it->second->semantic, it->second->semantic_index) << ";\n";
                else msl << "    const float4 v" << r << " = in.tex" << it->second->semantic_index << ";\n";
            }
        }
        for (uint32_t r : em.t_regs) msl << "    float4 t" << r << " = in.tex" << r << ";\n";
        if (major < 2) em.temps.insert(0);
        declare_common(msl);
        msl << "    float4 oC0 = float4(0.0f), oC1 = float4(0.0f), oC2 = float4(0.0f), oC3 = float4(0.0f);\n";
        if (em.writes_depth) msl << "    float oDepth = in.position.z;\n";
        msl << em.body.str();
        // Fixed-point targets clamp the output to 0..1; floating-point ones (MACKY_RT<n>_FLOAT,
        // set by the backend from the bound target's format) keep it. Model 1 registers are
        // fixed point: r0 is clamped whatever the target.
        if (major >= 2) {
            msl << "#if defined(MACKY_RT0_FLOAT)\n    float4 col = oC0;\n#else\n    float4 col = saturate(oC0);\n#endif\n";
        } else {
            msl << "    float4 col = saturate(r0);\n";
        }
        msl << "    if (misc.alpha_test.x != 0u && !macky_alpha_pass(misc.alpha_test.y, round(saturate(col.w) * 255.0f), float(misc.alpha_test.z))) {\n"
            << "        discard_fragment();\n    }\n";
        if (ff_fog) {
            // D3DRS_FOGENABLE with models 1..2: fog blended into oC0's rgb after the shader. Table
            // fog: from the pixel's depth (eye w, or the z buffer value); vertex fog: the
            // interpolated oFog / fixed-function vertex factor.
            msl << "    if (misc.fog_mode.x != 0u) {\n"
                << "        const float fd = misc.fog_mode.z != 0u ? in.fog_w : in.position.z;\n"
                << "        const float ff = misc.fog_mode.y != 0u ? macky_fog_factor(misc.fog_mode.y, fd, misc.fog_params) : in.fog;\n"
                << "        col.rgb = mix(misc.fog_color.rgb, col.rgb, saturate(ff));\n"
                << "    }\n";
        }
        // D3DRS_SRGBWRITEENABLE (misc.alpha_test.w): linear -> sRGB on the fixed-point outputs,
        // after alpha test and fog (D3D9 hardware converts before blending).
        msl << "#if !defined(MACKY_RT0_FLOAT)\n"
            << "    if (misc.alpha_test.w != 0u) col.rgb = macky_linear_to_srgb(col.rgb);\n#endif\n";
        msl << "    MackyPsOut out;\n    out.c0 = col;\n";
        for (uint32_t n = 1; n < 4; ++n) {
            if (!(res.color_out_mask & (1u << n))) continue;
            msl << "#if defined(MACKY_RT" << n << "_FLOAT)\n    out.c" << n << " = oC" << n << ";\n#else\n    out.c" << n
                << " = saturate(oC" << n << ");\n"
                << "    if (misc.alpha_test.w != 0u) out.c" << n << ".rgb = macky_linear_to_srgb(out.c" << n << ".rgb);\n#endif\n";
        }
        if (em.writes_depth) msl << "    out.depth = saturate(oDepth);\n";
        msl << "    return out;\n}\n";
    }
    res.msl = msl.str();
    res.success = true;
    return res;
}

} // namespace ir
} // namespace macky
