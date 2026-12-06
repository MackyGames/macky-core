// CPU interpreter of macky::ir (vertex stage). Semantics follow the MSL backend
// (shader_ir_msl.cpp) instruction by instruction, so a shader gives the same numbers on the CPU
// (ProcessVertices) as on the GPU, up to float rounding.

#include "macky/shader_ir_interp.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>

#include <arm_neon.h>

namespace macky {
namespace ir {

namespace {

struct V4 {
    float v[4];
};

constexpr int kMaxCallDepth = 8;

bool IsCompare(IrCond c) { return c >= IrCond::Gt && c <= IrCond::Le; }

bool Compare(IrCond c, float a, float b) {
    switch (c) {
        case IrCond::Gt: return a > b;
        case IrCond::Eq: return a == b;
        case IrCond::Ge: return a >= b;
        case IrCond::Lt: return a < b;
        case IrCond::Ne: return a != b;
        case IrCond::Le: return a <= b;
        default: return false;
    }
}

// D3D9 scalar math (MslMathPrelude): infinities clamped to FLT_MAX so 0 * inf stays 0.
float Rcp(float x) { return x == 1.0f ? 1.0f : (x == 0.0f ? FLT_MAX : std::clamp(1.0f / x, -FLT_MAX, FLT_MAX)); }
float Rsq(float x) {
    const float a = std::fabs(x);
    return a == 1.0f ? 1.0f : (a == 0.0f ? FLT_MAX : std::min(1.0f / std::sqrt(a), FLT_MAX));
}
float Log2(float x) {
    const float a = std::fabs(x);
    return a == 0.0f ? -FLT_MAX : std::log2(a);
}
float Pow(float x, float y) {
    const float a = std::fabs(x);
    if (y == 0.0f) return 1.0f;
    if (a == 0.0f) return y > 0.0f ? 0.0f : FLT_MAX;
    return std::min(std::pow(a, y), FLT_MAX);
}
// Not inlined: the compiler joins both into one library call, whose sine can differ in the last
// bit from sinf's. Every caller must get the same one.
__attribute__((noinline)) void CosSin(float x, float* c, float* s) { *c = std::cos(x); *s = std::sin(x); }
float Sign(float x) { return x > 0.0f ? 1.0f : (x < 0.0f ? -1.0f : 0.0f); }
float Sat(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }

const char* UnsupportedOp(IrOp op) {
    switch (op) {
        case IrOp::Clamp: return "clamp";
        case IrOp::TexSample: case IrOp::TexSampleBias: case IrOp::TexSampleLod: case IrOp::TexSampleProj:
        case IrOp::TexSampleGrad: return "texture sample";
        case IrOp::Discard: return "discard";
        case IrOp::Dsx: case IrOp::Dsy: return "derivative";
        case IrOp::TexCoord: case IrOp::TexBem: case IrOp::TexBemL: case IrOp::Bem:
        case IrOp::TexM3x2Pad: case IrOp::TexM3x2Tex: case IrOp::TexM3x2Depth:
        case IrOp::TexM3x3Pad: case IrOp::TexM3x3Tex: case IrOp::TexM3x3Spec: case IrOp::TexM3x3VSpec:
        case IrOp::TexM3x3: return "pixel texture op";
        default: return nullptr;
    }
}

} // namespace

// ---- Analysis ---------------------------------------------------------------------------------

IrVertexRunner::IrVertexRunner(const IrProgram& program) : prog_(program) {
    const std::vector<IrInstruction>& code = prog_.code;
    if (prog_.stage != ShaderStage::Vertex) {
        unsupported_ = "not a vertex program";
        return;
    }
    jump_.assign(code.size(), -1);
    main_end_ = code.size();
    std::vector<size_t> stack;
    auto fail = [&](const std::string& e) { if (unsupported_.empty()) unsupported_ = e; };
    for (size_t n = 0; n < code.size(); ++n) {
        const IrInstruction& in = code[n];
        if (const char* u = UnsupportedOp(in.op)) fail(std::string("unsupported instruction: ") + u);
        switch (in.op) {
            case IrOp::If: case IrOp::Loop: case IrOp::Rep: stack.push_back(n); break;
            case IrOp::Else:
                if (stack.empty() || code[stack.back()].op != IrOp::If) { fail("else without if"); break; }
                jump_[stack.back()] = static_cast<int32_t>(n); // false branch starts after the Else
                stack.back() = n;                              // the Else now waits for the EndIf
                break;
            case IrOp::EndIf: case IrOp::EndLoop: case IrOp::EndRep: {
                const IrOp open = in.op == IrOp::EndIf ? IrOp::If : in.op == IrOp::EndLoop ? IrOp::Loop : IrOp::Rep;
                if (stack.empty() || (code[stack.back()].op != open && !(open == IrOp::If && code[stack.back()].op == IrOp::Else))) {
                    fail("unbalanced flow control");
                    break;
                }
                jump_[stack.back()] = static_cast<int32_t>(n);
                stack.pop_back();
                break;
            }
            case IrOp::Label:
                main_end_ = std::min(main_end_, n);
                if (in.src[0].file != IrRegFile::Label) { fail("label operand"); break; }
                label_ids_.push_back(in.src[0].index);
                label_begin_.push_back(static_cast<uint32_t>(n + 1));
                break;
            default: break;
        }
        // Register files an interpreted vertex shader can touch.
        for (size_t s = 0; s < in.src_count && s < in.src.size(); ++s) {
            const IrOperand& o = in.src[s];
            switch (o.file) {
                case IrRegFile::Sampler: case IrRegFile::TexCoord: case IrRegFile::SysValue:
                    fail("source register file " + std::to_string(static_cast<int>(o.file)));
                    break;
                default: break;
            }
            if (o.relative && o.file != IrRegFile::ConstFloat) fail("relative addressing of a non-constant register");
        }
        if (in.dst.relative) fail("relative destination");
        switch (in.op) {
            case IrOp::If: case IrOp::Else: case IrOp::EndIf: case IrOp::Loop: case IrOp::EndLoop: case IrOp::Rep:
            case IrOp::EndRep: case IrOp::Break: case IrOp::Ret: case IrOp::Call: case IrOp::CallNZ: case IrOp::Label:
            case IrOp::Setp:
                break;
            default:
                if (in.dst.file != IrRegFile::Temp && in.dst.file != IrRegFile::Output && in.dst.file != IrRegFile::Address)
                    fail("destination register file " + std::to_string(static_cast<int>(in.dst.file)));
        }
        if (in.op == IrOp::Call || in.op == IrOp::CallNZ) {
            bool found = false;
            for (const IrInstruction& l : code) found |= l.op == IrOp::Label && l.src[0].index == in.src[0].index;
            if (!found) fail("call to undefined label l" + std::to_string(in.src[0].index));
        }
    }
    if (!stack.empty()) fail("unterminated flow control");

    // Constants the shader defines itself (float defs always win over the application's).
    def_f_.assign(size_t{std::max<uint32_t>(prog_.float_const_count, 1)} * 4u, 0.0f);
    def_f_set_.assign(std::max<uint32_t>(prog_.float_const_count, 1), 0);
    for (const IrConstDef& c : prog_.constants) {
        if (c.file == IrRegFile::ConstFloat && c.index < def_f_set_.size()) {
            for (int k = 0; k < 4; ++k) std::memcpy(&def_f_[size_t{c.index} * 4u + static_cast<size_t>(k)], &c.bits[static_cast<size_t>(k)], 4);
            def_f_set_[c.index] = 1;
        } else if (c.file == IrRegFile::ConstInt && c.index < 16) {
            for (int k = 0; k < 4; ++k) def_i_[c.index][k] = static_cast<int32_t>(c.bits[static_cast<size_t>(k)]);
            def_i_set_ |= 1u << c.index;
        } else if (c.file == IrRegFile::ConstBool && c.index < 16) {
            def_b_[c.index] = c.bits[0];
            def_b_set_ |= 1u << c.index;
        }
    }
}

// ---- Execution --------------------------------------------------------------------------------

struct IrVertexRunner::Impl {
    const IrVertexRunner& r;
    IrInterpState& st;
    std::string error;
    std::vector<V4> temps;
    int32_t a0[4] = {0, 0, 0, 0};
    int32_t aL = 0;
    bool p0[4] = {false, false, false, false};
    int depth = 0;

    enum Flow { kNormal, kBreak, kReturn, kFail };

    Impl(const IrVertexRunner& runner, IrInterpState& state) : r(runner), st(state) {
        temps.assign(std::max<size_t>(r.prog_.temp_count, 1), V4{{0, 0, 0, 0}});
    }

    Flow Fail(const std::string& e) {
        if (error.empty()) error = e;
        return kFail;
    }

    V4& Temp(uint32_t n) {
        if (n >= temps.size()) temps.resize(n + 1, V4{{0, 0, 0, 0}});
        return temps[n];
    }

    V4 ConstF(int64_t n) const {
        V4 z{{0, 0, 0, 0}};
        if (n < 0 || n >= static_cast<int64_t>(r.def_f_set_.size())) return z;
        if (r.def_f_set_[static_cast<size_t>(n)]) {
            std::memcpy(z.v, &r.def_f_[static_cast<size_t>(n) * 4u], 16);
            return z;
        }
        if (st.const_f && n < static_cast<int64_t>(st.const_f_count)) std::memcpy(z.v, st.const_f + n * 4, 16);
        return z;
    }

    void IntConst(uint32_t n, int32_t out[4]) const {
        for (int k = 0; k < 4; ++k) out[k] = 0;
        if (n >= 16) return;
        if (r.def_i_set_ & (1u << n)) { std::memcpy(out, r.def_i_[n], 16); return; }
        if (st.const_i) std::memcpy(out, st.const_i[n], 16);
    }

    bool BoolConst(uint32_t n) const {
        if (n >= 16) return false;
        if (r.def_b_set_ & (1u << n)) return r.def_b_[n] != 0;
        return st.const_b && st.const_b[n] != 0;
    }

    V4 Base(const IrOperand& p) {
        V4 o{{0, 0, 0, 0}};
        switch (p.file) {
            case IrRegFile::Temp: return Temp(p.index);
            case IrRegFile::Input:
                if (p.index < 16) std::memcpy(o.v, st.in[p.index], 16);
                return o;
            case IrRegFile::ConstFloat: {
                int64_t n = p.index;
                if (p.relative) n += p.rel_file == IrRegFile::Loop ? aL : a0[p.rel_component & 3u];
                return ConstF(n);
            }
            case IrRegFile::Address:
                for (int k = 0; k < 4; ++k) o.v[k] = static_cast<float>(a0[k]);
                return o;
            case IrRegFile::ConstInt: {
                int32_t i[4];
                IntConst(p.index, i);
                for (int k = 0; k < 4; ++k) o.v[k] = static_cast<float>(i[k]);
                return o;
            }
            case IrRegFile::ConstBool: o.v[0] = BoolConst(p.index) ? 1.0f : 0.0f; return o;
            case IrRegFile::Loop: o.v[0] = o.v[1] = o.v[2] = o.v[3] = static_cast<float>(aL); return o;
            case IrRegFile::Output:
                if (p.index < 16) std::memcpy(o.v, st.out[p.index], 16);
                return o;
            case IrRegFile::Immediate:
                for (int k = 0; k < 4; ++k) std::memcpy(&o.v[k], &p.imm[static_cast<size_t>(k)], 4);
                return o;
            default: return o;
        }
    }

    // Source with swizzle and modifier (IrSrcMod, then negate / abs, as the MSL Src()).
    V4 Src(const IrOperand& p) {
        const V4 b = Base(p);
        V4 x;
        for (int k = 0; k < 4; ++k) x.v[k] = b.v[p.swizzle[static_cast<size_t>(k)] & 3u];
        if (p.abs) {
            for (float& f : x.v) { f = std::fabs(f); if (p.negate) f = -f; }
            return x;
        }
        switch (p.mod) {
            case IrSrcMod::Bias: for (float& f : x.v) f = p.negate ? 0.5f - f : f - 0.5f; return x;
            case IrSrcMod::Bx2: for (float& f : x.v) f = p.negate ? 1.0f - 2.0f * f : 2.0f * f - 1.0f; return x;
            case IrSrcMod::X2: for (float& f : x.v) f = p.negate ? -2.0f * f : 2.0f * f; return x;
            case IrSrcMod::Comp: for (float& f : x.v) f = 1.0f - f; return x;
            case IrSrcMod::Dz: if (x.v[2] != 0.0f) { const float z = x.v[2]; for (float& f : x.v) f /= z; } return x;
            case IrSrcMod::Dw: if (x.v[3] != 0.0f) { const float w = x.v[3]; for (float& f : x.v) f /= w; } return x;
            case IrSrcMod::Not: for (float& f : x.v) f = f == 0.0f ? 1.0f : 0.0f; return x;
            default: break;
        }
        if (p.negate) for (float& f : x.v) f = -f;
        return x;
    }

    // Predicate lane c as read through the operand's swizzle (Not inverts).
    bool PredLane(const IrOperand& p, int c) const {
        const bool v = p0[p.swizzle[static_cast<size_t>(c)] & 3u];
        return p.mod == IrSrcMod::Not ? !v : v;
    }

    void Write(const IrInstruction& in, V4 val) {
        const IrOperand& d = in.dst;
        if (in.shift) {
            const float m = in.shift > 0 ? static_cast<float>(1u << in.shift) : 1.0f / static_cast<float>(1u << -in.shift);
            for (float& f : val.v) f *= m;
        }
        if (in.saturate) for (float& f : val.v) f = Sat(f);
        const uint32_t mask = d.write_mask ? d.write_mask : 0xFu;
        auto lane_on = [&](int c) { return (mask & (1u << c)) && (!in.predicated || PredLane(in.predicate, c)); };
        switch (d.file) {
            case IrRegFile::Temp: {
                V4& t = Temp(d.index);
                for (int c = 0; c < 4; ++c) if (lane_on(c)) t.v[c] = val.v[c];
                break;
            }
            case IrRegFile::Output:
                if (d.index < 16) for (int c = 0; c < 4; ++c) if (lane_on(c)) st.out[d.index][c] = val.v[c];
                break;
            case IrRegFile::Address: {
                const float bias = r.prog_.model_major >= 2 ? 0.5f : 0.0f;
                for (int c = 0; c < 4; ++c) if (lane_on(c)) a0[c] = static_cast<int32_t>(std::floor(val.v[c] + bias));
                break;
            }
            default: break; // unsupported destinations were rejected up front for the common cases
        }
    }

    bool IfCond(const IrInstruction& in) {
        if (IsCompare(in.cond)) return Compare(in.cond, Src(in.src[0]).v[0], Src(in.src[1]).v[0]);
        const IrOperand& s = in.src[0];
        if (s.file == IrRegFile::Predicate) return PredLane(s, 0);
        if (s.file == IrRegFile::ConstBool) return BoolConst(s.index);
        return false;
    }

    Flow Run(size_t pc, size_t end) {
        const std::vector<IrInstruction>& code = r.prog_.code;
        while (pc < end) {
            const IrInstruction& in = code[pc];
            // Predicated flow: break / call / callnz test the predicate's x lane.
            auto pred_x = [&] { return !in.predicated || PredLane(in.predicate, 0); };
            switch (in.op) {
                case IrOp::If:
                    if (IfCond(in)) { ++pc; }
                    else { const int32_t j = r.jump_[pc]; pc = static_cast<size_t>(j) + (code[static_cast<size_t>(j)].op == IrOp::Else ? 1 : 0); }
                    continue;
                case IrOp::Else: pc = static_cast<size_t>(r.jump_[pc]); continue; // true branch done: to the EndIf
                case IrOp::EndIf: ++pc; continue;
                case IrOp::Rep: case IrOp::Loop: {
                    const size_t endpc = static_cast<size_t>(r.jump_[pc]);
                    int32_t count, start = 0, step = 0;
                    int32_t i[4];
                    const bool is_loop = in.op == IrOp::Loop;
                    IntConst(in.src[is_loop ? 1 : 0].index, i);
                    count = std::clamp(i[0], 0, 255);
                    const int32_t saved = aL;
                    if (is_loop) { start = i[1]; step = i[2]; aL = start; }
                    for (int32_t k = 0; k < count; ++k, aL += step) {
                        const Flow f = Run(pc + 1, endpc);
                        if (f == kBreak) break;
                        if (f == kReturn || f == kFail) { if (is_loop) aL = saved; return f; }
                    }
                    if (is_loop) aL = saved;
                    pc = endpc + 1;
                    continue;
                }
                case IrOp::EndLoop: case IrOp::EndRep: ++pc; continue;
                case IrOp::Break: {
                    bool take = true;
                    if (IsCompare(in.cond)) take = Compare(in.cond, Src(in.src[0]).v[0], Src(in.src[1]).v[0]);
                    else if (in.cond == IrCond::NonZero) take = PredLane(in.src[0], 0);
                    if (take && pred_x()) return kBreak;
                    ++pc;
                    continue;
                }
                case IrOp::Ret: return kReturn;
                case IrOp::Label: return kReturn; // fell off the end of a subroutine body
                case IrOp::Call: case IrOp::CallNZ: {
                    bool take = pred_x();
                    if (in.op == IrOp::CallNZ) {
                        const IrOperand& c = in.src[1];
                        take = take && (c.file == IrRegFile::Predicate ? PredLane(c, 0) : BoolConst(c.index));
                    }
                    if (take) {
                        size_t begin = 0;
                        bool found = false;
                        for (size_t k = 0; k < r.label_ids_.size(); ++k) {
                            if (r.label_ids_[k] == in.src[0].index) { begin = r.label_begin_[k]; found = true; break; }
                        }
                        if (!found) return Fail("call to undefined label");
                        if (++depth > kMaxCallDepth) return Fail("subroutine nesting too deep");
                        const Flow f = Run(begin, code.size());
                        --depth;
                        if (f == kFail) return f;
                    }
                    ++pc;
                    continue;
                }
                default: break;
            }
            Exec(in);
            if (!error.empty()) return kFail;
            ++pc;
        }
        return kNormal;
    }

    void Exec(const IrInstruction& in) {
        auto S = [&](int i) { return Src(in.src[static_cast<size_t>(i)]); };
        V4 a{}, b{}, c{}, o{};
        auto un = [&](auto f) { a = S(0); for (int k = 0; k < 4; ++k) o.v[k] = f(a.v[k]); Write(in, o); };
        auto bin = [&](auto f) { a = S(0); b = S(1); for (int k = 0; k < 4; ++k) o.v[k] = f(a.v[k], b.v[k]); Write(in, o); };
        auto splat = [&](float x) { o.v[0] = o.v[1] = o.v[2] = o.v[3] = x; Write(in, o); };
        auto dot3 = [](const V4& x, const V4& y) { return x.v[0] * y.v[0] + x.v[1] * y.v[1] + x.v[2] * y.v[2]; };
        auto dot4 = [&](const V4& x, const V4& y) { return dot3(x, y) + x.v[3] * y.v[3]; };
        switch (in.op) {
            case IrOp::Mov:
                un([](float x) { return x; });
                return;
            case IrOp::Add: bin([](float x, float y) { return x + y; }); return;
            case IrOp::Sub: bin([](float x, float y) { return x - y; }); return;
            case IrOp::Mul: bin([](float x, float y) { return x * y; }); return;
            case IrOp::Min: bin([](float x, float y) { return x < y ? x : y; }); return;
            case IrOp::Max: bin([](float x, float y) { return x > y ? x : y; }); return;
            case IrOp::Slt: bin([](float x, float y) { return x < y ? 1.0f : 0.0f; }); return;
            case IrOp::Sge: bin([](float x, float y) { return x >= y ? 1.0f : 0.0f; }); return;
            case IrOp::Mad: a = S(0); b = S(1); c = S(2); for (int k = 0; k < 4; ++k) o.v[k] = a.v[k] * b.v[k] + c.v[k]; Write(in, o); return;
            case IrOp::Lrp: a = S(0); b = S(1); c = S(2); for (int k = 0; k < 4; ++k) o.v[k] = a.v[k] * (b.v[k] - c.v[k]) + c.v[k]; Write(in, o); return;
            case IrOp::Cmp: a = S(0); b = S(1); c = S(2); for (int k = 0; k < 4; ++k) o.v[k] = a.v[k] >= 0.0f ? b.v[k] : c.v[k]; Write(in, o); return;
            case IrOp::Cnd: a = S(0); b = S(1); c = S(2); for (int k = 0; k < 4; ++k) o.v[k] = a.v[k] > 0.5f ? b.v[k] : c.v[k]; Write(in, o); return;
            case IrOp::Dp3: a = S(0); b = S(1); splat(dot3(a, b)); return;
            case IrOp::Dp4: a = S(0); b = S(1); splat(dot4(a, b)); return;
            case IrOp::Dp2Add: a = S(0); b = S(1); c = S(2); splat(a.v[0] * b.v[0] + a.v[1] * b.v[1] + c.v[0]); return;
            case IrOp::Rcp: a = S(0); splat(Rcp(a.v[0])); return;
            case IrOp::Rsq: a = S(0); splat(Rsq(a.v[0])); return;
            case IrOp::Exp: a = S(0); splat(std::exp2(a.v[0])); return;
            case IrOp::ExpP:
                a = S(0);
                if (r.prog_.model_major < 2) {
                    const float fl = std::floor(a.v[0]);
                    o.v[0] = std::exp2(fl); o.v[1] = a.v[0] - fl; o.v[2] = std::exp2(a.v[0]); o.v[3] = 1.0f;
                    Write(in, o);
                } else {
                    splat(std::exp2(a.v[0]));
                }
                return;
            case IrOp::Log: a = S(0); splat(Log2(a.v[0])); return;
            case IrOp::Pow: a = S(0); b = S(1); splat(Pow(a.v[0], b.v[0])); return;
            case IrOp::Frac: un([](float x) { return x - std::floor(x); }); return;
            case IrOp::Abs: un([](float x) { return std::fabs(x); }); return;
            case IrOp::Sgn: un(Sign); return;
            case IrOp::Lit: {
                a = S(0);
                const float p = std::clamp(a.v[3], -127.9961f, 127.9961f);
                o.v[0] = 1.0f;
                o.v[1] = std::max(a.v[0], 0.0f);
                o.v[2] = (a.v[0] > 0.0f && a.v[1] > 0.0f) ? std::min(std::pow(a.v[1], p), FLT_MAX) : 0.0f;
                o.v[3] = 1.0f;
                Write(in, o);
                return;
            }
            case IrOp::Dst: a = S(0); b = S(1); o.v[0] = 1.0f; o.v[1] = a.v[1] * b.v[1]; o.v[2] = a.v[2]; o.v[3] = b.v[3]; Write(in, o); return;
            case IrOp::Crs:
                a = S(0); b = S(1);
                o.v[0] = a.v[1] * b.v[2] - a.v[2] * b.v[1];
                o.v[1] = a.v[2] * b.v[0] - a.v[0] * b.v[2];
                o.v[2] = a.v[0] * b.v[1] - a.v[1] * b.v[0];
                o.v[3] = 0.0f;
                Write(in, o);
                return;
            case IrOp::Nrm: {
                a = S(0);
                const float l = dot3(a, a);
                const float s = l > 0.0f ? 1.0f / std::sqrt(l) : 0.0f;
                for (int k = 0; k < 4; ++k) o.v[k] = l > 0.0f ? a.v[k] * s : 0.0f;
                Write(in, o);
                return;
            }
            case IrOp::SinCos: a = S(0); CosSin(a.v[0], &o.v[0], &o.v[1]); o.v[2] = o.v[3] = 0.0f; Write(in, o); return;
            case IrOp::M4x4: case IrOp::M4x3: case IrOp::M3x4: case IrOp::M3x3: case IrOp::M3x2: {
                const bool four = in.op == IrOp::M4x4 || in.op == IrOp::M4x3;
                const int rows = (in.op == IrOp::M4x4 || in.op == IrOp::M3x4) ? 4 : (in.op == IrOp::M3x2 ? 2 : 3);
                a = S(0);
                for (int k = 0; k < 4; ++k) {
                    if (k >= rows) { o.v[k] = 0.0f; continue; }
                    IrOperand row = in.src[1];
                    row.index += static_cast<uint32_t>(k);
                    const V4 m = Src(row);
                    o.v[k] = four ? dot4(a, m) : dot3(a, m);
                }
                Write(in, o);
                return;
            }
            case IrOp::Setp: {
                a = S(0); b = S(1);
                const uint32_t mask = in.dst.write_mask ? in.dst.write_mask : 0xFu;
                for (int k = 0; k < 4; ++k) {
                    if (!(mask & (1u << k))) continue;
                    if (in.predicated && !PredLane(in.predicate, k)) continue;
                    p0[k] = Compare(in.cond, a.v[k], b.v[k]);
                }
                return;
            }
            default:
                Fail("unsupported instruction");
                return;
        }
    }
};

bool IrVertexRunner::Run(IrInterpState& state, std::string* error) const {
    if (!unsupported_.empty()) {
        if (error) *error = unsupported_;
        return false;
    }
    Impl impl(*this, state);
    const Impl::Flow f = impl.Run(0, main_end_);
    if (f == Impl::kFail || !impl.error.empty()) {
        if (error) *error = impl.error.empty() ? "interpreter failure" : impl.error;
        return false;
    }
    return true;
}

// ---- Batched execution ------------------------------------------------------------------------
//
// Arithmetic is written with the same expressions as Impl::Exec, on 4 lanes: the compiler
// contracts a * b + c the same way for a float32x4_t as for a float, so every bit matches.

namespace {

using F4 = float32x4_t;

F4 Ld(const float* p) { return vld1q_f32(p); }
F4 Sel(uint32x4_t m, F4 a, F4 b) { return vbslq_f32(m, a, b); }
F4 V1(float f) { return vdupq_n_f32(f); }
F4 RcpV(F4 x) {
    F4 v = V1(1.0f) / x; // std::clamp(1 / x, -FLT_MAX, FLT_MAX)
    v = Sel(vcltq_f32(v, V1(-FLT_MAX)), V1(-FLT_MAX), Sel(vcltq_f32(V1(FLT_MAX), v), V1(FLT_MAX), v));
    v = Sel(vceqq_f32(x, V1(0.0f)), V1(FLT_MAX), v);
    return Sel(vceqq_f32(x, V1(1.0f)), V1(1.0f), v);
}
F4 RsqV(F4 x) {
    const F4 a = vabsq_f32(x);
    F4 v = V1(1.0f) / vsqrtq_f32(a);
    v = Sel(vcltq_f32(V1(FLT_MAX), v), V1(FLT_MAX), v); // std::min(v, FLT_MAX)
    v = Sel(vceqq_f32(a, V1(0.0f)), V1(FLT_MAX), v);
    return Sel(vceqq_f32(a, V1(1.0f)), V1(1.0f), v);
}

int SourceCount(IrOp op) {
    switch (op) {
        case IrOp::Mad: case IrOp::Lrp: case IrOp::Cmp: case IrOp::Cnd: case IrOp::Dp2Add: return 3;
        case IrOp::Add: case IrOp::Sub: case IrOp::Mul: case IrOp::Min: case IrOp::Max: case IrOp::Slt: case IrOp::Sge:
        case IrOp::Dp3: case IrOp::Dp4: case IrOp::Pow: case IrOp::Dst: case IrOp::Crs: case IrOp::Setp: return 2;
        case IrOp::Mov: case IrOp::Rcp: case IrOp::Rsq: case IrOp::Exp: case IrOp::ExpP: case IrOp::Log: case IrOp::Frac:
        case IrOp::Abs: case IrOp::Sgn: case IrOp::Lit: case IrOp::Nrm: case IrOp::SinCos: return 1;
        case IrOp::M4x4: case IrOp::M3x4: return 5; // the vector and one source per row
        case IrOp::M4x3: case IrOp::M3x3: return 4;
        case IrOp::M3x2: return 3;
        default: return -1;
    }
}

bool IsMatrix(IrOp op) {
    return op == IrOp::M4x4 || op == IrOp::M4x3 || op == IrOp::M3x4 || op == IrOp::M3x3 || op == IrOp::M3x2;
}

// Components a source of `op` is read in (`s`: which source), for a destination mask.
uint8_t NeededComps(IrOp op, int s, uint8_t mask) {
    switch (op) {
        case IrOp::Dp3: case IrOp::Crs: return 0x7;
        case IrOp::Dp2Add: return s == 2 ? 0x1 : 0x3;
        case IrOp::Rcp: case IrOp::Rsq: case IrOp::Exp: case IrOp::ExpP: case IrOp::Log: case IrOp::Pow: case IrOp::SinCos: return 0x1;
        case IrOp::Dp4: case IrOp::Lit: case IrOp::Dst: case IrOp::Nrm: return 0xF;
        default: return IsMatrix(op) ? 0xF : mask;
    }
}

bool IsFlow(IrOp op) {
    switch (op) {
        case IrOp::If: case IrOp::Else: case IrOp::EndIf: case IrOp::Loop: case IrOp::EndLoop: case IrOp::Rep: case IrOp::EndRep:
        case IrOp::Break: case IrOp::Ret: case IrOp::Call: case IrOp::CallNZ: case IrOp::Label: return true;
        default: return false;
    }
}

// Componentwise result into d[k] for the components of the mask.
template <class Fn> void Map(uint32_t n, uint8_t mask, float* const d[4], const float* const a[4], Fn f) {
    for (int k = 0; k < 4; ++k) if (mask & (1u << k)) for (uint32_t i = 0; i < n; i += 4) vst1q_f32(d[k] + i, f(Ld(a[k] + i)));
}
template <class Fn> void Map(uint32_t n, uint8_t mask, float* const d[4], const float* const a[4], const float* const b[4], Fn f) {
    for (int k = 0; k < 4; ++k)
        if (mask & (1u << k)) for (uint32_t i = 0; i < n; i += 4) vst1q_f32(d[k] + i, f(Ld(a[k] + i), Ld(b[k] + i)));
}
template <class Fn>
void Map(uint32_t n, uint8_t mask, float* const d[4], const float* const a[4], const float* const b[4], const float* const c[4], Fn f) {
    for (int k = 0; k < 4; ++k)
        if (mask & (1u << k)) for (uint32_t i = 0; i < n; i += 4) vst1q_f32(d[k] + i, f(Ld(a[k] + i), Ld(b[k] + i), Ld(c[k] + i)));
}
// One result replicated to every component of the mask (each block reads all before it writes).
template <class Fn> void Splat(uint32_t n, uint8_t mask, float* const d[4], Fn f) {
    for (uint32_t i = 0; i < n; i += 4) {
        const F4 x = f(i);
        for (int k = 0; k < 4; ++k) if (mask & (1u << k)) vst1q_f32(d[k] + i, x);
    }
}
template <class Fn> void SplatScalar(uint32_t n, uint8_t mask, float* const d[4], Fn f) {
    for (uint32_t i = 0; i < n; ++i) {
        const float x = f(i);
        for (int k = 0; k < 4; ++k) if (mask & (1u << k)) d[k][i] = x;
    }
}

F4 Dot3V(F4 ax, F4 ay, F4 az, F4 bx, F4 by, F4 bz) { return ax * bx + ay * by + az * bz; }
F4 Dot3At(const float* const a[4], const float* const b[4], uint32_t i) {
    return Dot3V(Ld(a[0] + i), Ld(a[1] + i), Ld(a[2] + i), Ld(b[0] + i), Ld(b[1] + i), Ld(b[2] + i));
}
F4 Dot4At(const float* const a[4], const float* const b[4], uint32_t i) { return Dot3At(a, b, i) + Ld(a[3] + i) * Ld(b[3] + i); }

uint32x4_t CompareV(IrCond c, F4 a, F4 b) {
    switch (c) {
        case IrCond::Gt: return vcgtq_f32(a, b);
        case IrCond::Eq: return vceqq_f32(a, b);
        case IrCond::Ge: return vcgeq_f32(a, b);
        case IrCond::Lt: return vcltq_f32(a, b);
        case IrCond::Ne: return vmvnq_u32(vceqq_f32(a, b));
        case IrCond::Le: return vcleq_f32(a, b);
        default: return vdupq_n_u32(0);
    }
}

} // namespace

uint32_t IrVertexBatch::NewSlot() { return (slots_++) * kSlot; }

void IrVertexBatch::Decode(Src& s, const IrOperand& o, uint32_t index, uint8_t need) {
    s.op = &o;
    s.index = index;
    s.modified = o.abs || o.negate || o.mod != IrSrcMod::None;
    s.need = need;
    switch (o.file) {
        case IrRegFile::Temp: s.at = (kTempSlot + index) * kSlot; break;
        case IrRegFile::Input:
            if (index < 16) { s.at = (kInSlot + index) * kSlot; read_ |= 1u << index; }
            break;
        case IrRegFile::Output: s.at = index < 16 ? (kOutSlot + index) * kSlot : 0u; break;
        case IrRegFile::ConstFloat:
            if (o.relative) { s.kind = SrcKind::Gather; s.at = NewSlot(); break; }
            s.at = 0;
            for (const ConstSlot& c : consts_) if (c.reg == index) s.at = c.at;
            if (!s.at) { s.at = NewSlot(); consts_.push_back({index, s.at}); }
            break;
        case IrRegFile::Immediate: s.at = NewSlot(); imms_.push_back({&o, s.at}); break;
        case IrRegFile::Address: case IrRegFile::ConstInt: case IrRegFile::ConstBool: case IrRegFile::Loop:
            s.kind = SrcKind::Scalar;
            s.at = NewSlot();
            break;
        default: s.at = 0; break; // reads as zeros
    }
    if (s.modified) s.mod_at = NewSlot();
}

IrVertexBatch::IrVertexBatch(const IrVertexRunner& runner) : r_(runner) {
    const std::vector<IrInstruction>& code = r_.prog_.code;
    unsupported_ = r_.unsupported_;
    auto fail = [&](const char* e) { if (unsupported_.empty()) unsupported_ = e; };
    // Control flow must be the same for every vertex.
    for (const IrInstruction& in : code) {
        switch (in.op) {
            case IrOp::If:
                if (IsCompare(in.cond) || in.src[0].file == IrRegFile::Predicate) fail("if that depends on the vertex");
                break;
            case IrOp::Break:
                if (IsCompare(in.cond) || in.cond == IrCond::NonZero || in.predicated) fail("break that depends on the vertex");
                break;
            case IrOp::Call: case IrOp::CallNZ:
                if (in.predicated || (in.op == IrOp::CallNZ && in.src[1].file == IrRegFile::Predicate)) fail("call that depends on the vertex");
                break;
            default:
                if (!IsFlow(in.op) && SourceCount(in.op) < 0) fail("instruction without a batched form");
        }
    }
    uint32_t temps = std::max<uint32_t>(r_.prog_.temp_count, 1);
    for (const IrInstruction& in : code) {
        if (in.dst.file == IrRegFile::Temp) temps = std::max(temps, in.dst.index + 1u);
        for (const IrOperand& o : in.src) if (o.file == IrRegFile::Temp) temps = std::max(temps, o.index + (IsMatrix(in.op) ? 4u : 1u));
    }
    if (temps > 256u) fail("too many temporaries");
    if (!Supported()) return;
    temp_slots_ = temps;
    slots_ = kTempSlot + temps;
    tmp_at_ = NewSlot();
    written_ = IrWrittenOutputs(r_.prog_);
    for (uint8_t d : r_.def_f_set_) has_defs_ |= d != 0;

    std::vector<const Src*> rows; // gathers of this straight-line stretch, reusable while a0 / aL stay
    code_.resize(code.size());
    for (size_t pc = 0; pc < code.size(); ++pc) {
        const IrInstruction& in = code[pc];
        Inst& d = code_[pc];
        d.in = &in;
        d.flow = IsFlow(in.op);
        if (d.flow) { rows.clear(); continue; }
        d.mask = in.dst.write_mask ? in.dst.write_mask & 0xFu : 0xFu;
        d.nsrc = static_cast<uint8_t>(SourceCount(in.op));
        const bool matrix = IsMatrix(in.op);
        for (int s = 0; s < d.nsrc; ++s) {
            const bool row = matrix && s > 0;
            const IrOperand& o = row ? in.src[1] : in.src[static_cast<size_t>(s)];
            Src& src = d.src[s];
            Decode(src, o, o.index + (row ? static_cast<uint32_t>(s - 1) : 0u), NeededComps(in.op, s, d.mask));
            if (src.kind != SrcKind::Gather) continue;
            const bool loop = o.rel_file == IrRegFile::Loop;
            for (const Src* g : rows) {
                if (g->index != src.index || (g->op->rel_file == IrRegFile::Loop) != loop) continue;
                if (!loop && (g->op->rel_component & 3u) != (o.rel_component & 3u)) continue;
                src.gathered = true;
                src.at = g->at;
                break;
            }
            if (!src.gathered) rows.push_back(&src);
        }
        if (in.op == IrOp::Setp) continue;
        switch (in.dst.file) {
            case IrRegFile::Temp: d.dst = (kTempSlot + in.dst.index) * kSlot; break;
            case IrRegFile::Output:
                if (in.dst.index < 16) d.dst = (kOutSlot + in.dst.index) * kSlot;
                else d.drop = true;
                break;
            case IrRegFile::Address: rows.clear(); break;
            default: d.drop = true; break;
        }
        // Straight into the register unless the result needs a pass of its own, or writing one
        // component would change a source another component still has to read.
        d.direct = in.dst.file != IrRegFile::Address && !d.drop && !in.shift && !in.saturate && !in.predicated && !matrix;
        for (int s = 0; s < d.nsrc && d.direct; ++s) {
            const Src& src = d.src[s];
            if (src.kind != SrcKind::Lanes || src.modified || src.at != d.dst) continue;
            for (int k = 0; k < 4; ++k) {
                if (!(src.need & (1u << k))) continue;
                const uint32_t c = src.op->swizzle[static_cast<size_t>(k)] & 3u;
                if (static_cast<int>(c) != k && (d.mask & (1u << c))) d.direct = false;
            }
        }
    }
    // The register file never moves from here on: every operand keeps its lane pointers.
    file_.assign(size_t{slots_} * kSlot, 0.0f);
    for (Inst& d : code_) {
        for (uint32_t k = 0; k < 4; ++k) d.out[k] = &file_[(d.direct ? d.dst : tmp_at_) + k * kWidth];
        for (int n = 0; n < d.nsrc; ++n) {
            Src& src = d.src[n];
            src.work = src.modified || src.kind == SrcKind::Scalar || (src.kind == SrcKind::Gather && !src.gathered);
            for (uint32_t k = 0; k < 4; ++k)
                src.lanes.c[k] = src.modified ? &file_[src.mod_at + k * kWidth] : &file_[src.at + (src.op->swizzle[k] & 3u) * kWidth];
        }
    }
    for (const Immediate& m : imms_)
        for (uint32_t k = 0; k < 4; ++k)
            for (uint32_t i = 0; i < kWidth; ++i) std::memcpy(&file_[m.at + k * kWidth + i], &m.op->imm[k], 4);
}

const float* IrVertexBatch::ConstRow(int64_t n) const {
    static const float kZero[4] = {0, 0, 0, 0};
    if (n < 0 || n >= static_cast<int64_t>(r_.def_f_set_.size())) return kZero;
    if (has_defs_ && r_.def_f_set_[static_cast<size_t>(n)]) return &r_.def_f_[static_cast<size_t>(n) * 4u];
    return c_f_ && n < static_cast<int64_t>(c_f_count_) ? c_f_ + n * 4 : kZero;
}

void IrVertexBatch::IntConst(uint32_t n, int32_t out[4]) const {
    for (int k = 0; k < 4; ++k) out[k] = 0;
    if (n >= 16) return;
    if (r_.def_i_set_ & (1u << n)) { std::memcpy(out, r_.def_i_[n], 16); return; }
    if (c_i_) std::memcpy(out, c_i_[n], 16);
}

bool IrVertexBatch::BoolConst(uint32_t n) const {
    if (n >= 16) return false;
    if (r_.def_b_set_ & (1u << n)) return r_.def_b_[n] != 0;
    return c_b_ && c_b_[n] != 0;
}

void IrVertexBatch::Begin(const IrInterpState& c, uint32_t lanes) {
    if (!Supported()) return;
    c_f_ = c.const_f;
    c_f_count_ = c.const_f_count;
    c_i_ = c.const_i;
    c_b_ = c.const_b;
    const uint32_t n = (std::min(lanes, kWidth) + 3u) & ~3u;
    for (const ConstSlot& s : consts_) {
        const F4 row = Ld(ConstRow(s.reg));
        float* d = &file_[s.at];
        const F4 x = vdupq_laneq_f32(row, 0), y = vdupq_laneq_f32(row, 1), z = vdupq_laneq_f32(row, 2), w = vdupq_laneq_f32(row, 3);
        for (uint32_t i = 0; i < n; i += 4) {
            vst1q_f32(d + i, x);
            vst1q_f32(d + kWidth + i, y);
            vst1q_f32(d + 2 * kWidth + i, z);
            vst1q_f32(d + 3 * kWidth + i, w);
        }
    }
    for (uint32_t r = 0; r < 16; ++r) if (read_ & (1u << r)) Zero(kInSlot + r, n);
}

// The first `n` lanes of a register.
void IrVertexBatch::Zero(uint32_t slot, uint32_t n) {
    for (uint32_t k = 0; k < 4; ++k)
        for (uint32_t i = 0; i < n; i += 4) vst1q_f32(&file_[slot * kSlot + k * kWidth + i], vdupq_n_f32(0.0f));
}

// Rows c[index + a0 / aL] of every lane, transposed into s.at.
void IrVertexBatch::Gather(const Src& s) {
    float* d = &file_[s.at];
    const bool loop = s.op->rel_file == IrRegFile::Loop;
    const int32_t* a = a0_[s.op->rel_component & 3u];
    for (uint32_t i = 0; i < n_; i += 4) {
        F4 r[4];
        for (uint32_t k = 0; k < 4; ++k) r[k] = Ld(ConstRow(int64_t{s.index} + (loop ? aL_ : a[i + k])));
        const float32x4x2_t t0 = vtrnq_f32(r[0], r[1]), t1 = vtrnq_f32(r[2], r[3]);
        vst1q_f32(d + i, vcombine_f32(vget_low_f32(t0.val[0]), vget_low_f32(t1.val[0])));
        vst1q_f32(d + kWidth + i, vcombine_f32(vget_low_f32(t0.val[1]), vget_low_f32(t1.val[1])));
        vst1q_f32(d + 2 * kWidth + i, vcombine_f32(vget_high_f32(t0.val[0]), vget_high_f32(t1.val[0])));
        vst1q_f32(d + 3 * kWidth + i, vcombine_f32(vget_high_f32(t0.val[1]), vget_high_f32(t1.val[1])));
    }
}

// Fills what a source reads, when that takes more than its `lanes` pointers: palette rows, integer
// registers, modifiers (only the components in `need`).
void IrVertexBatch::Fetch(const Src& s) {
    const IrOperand& p = *s.op;
    if (s.kind == SrcKind::Gather) {
        if (!s.gathered) Gather(s);
    } else if (s.kind == SrcKind::Scalar) {
        float* d = &file_[s.at];
        int32_t v[4] = {0, 0, 0, 0};
        if (p.file == IrRegFile::ConstInt) IntConst(s.index, v);
        for (uint32_t k = 0; k < 4; ++k) {
            for (uint32_t i = 0; i < n_; ++i) {
                float x = 0.0f;
                if (p.file == IrRegFile::Address) x = static_cast<float>(a0_[k][i]);
                else if (p.file == IrRegFile::ConstInt) x = static_cast<float>(v[k]);
                else if (p.file == IrRegFile::ConstBool) x = k == 0 && BoolConst(s.index) ? 1.0f : 0.0f;
                else x = static_cast<float>(aL_);
                d[k * kWidth + i] = x;
            }
        }
    }
    Lanes4 l;
    for (size_t k = 0; k < 4; ++k) l.c[k] = &file_[s.at + (p.swizzle[k] & 3u) * kWidth];
    if (!s.modified) return;
    float* d[4];
    for (uint32_t k = 0; k < 4; ++k) d[k] = &file_[s.mod_at + k * kWidth];
    const uint32_t n = n_;
    const bool neg = p.negate;
    auto map = [&](auto f) { Map(n, s.need, d, l.c, f); };
    if (p.abs) {
        if (neg) map([](F4 x) { return vnegq_f32(vabsq_f32(x)); });
        else map([](F4 x) { return vabsq_f32(x); });
    } else {
        switch (p.mod) {
            case IrSrcMod::Bias:
                if (neg) map([](F4 f) { return V1(0.5f) - f; });
                else map([](F4 f) { return f - V1(0.5f); });
                break;
            case IrSrcMod::Bx2:
                if (neg) map([](F4 f) { return V1(1.0f) - V1(2.0f) * f; });
                else map([](F4 f) { return V1(2.0f) * f - V1(1.0f); });
                break;
            case IrSrcMod::X2:
                if (neg) map([](F4 f) { return V1(-2.0f) * f; });
                else map([](F4 f) { return V1(2.0f) * f; });
                break;
            case IrSrcMod::Comp: map([](F4 f) { return V1(1.0f) - f; }); break;
            case IrSrcMod::Dz: case IrSrcMod::Dw: {
                const float* div = l.c[p.mod == IrSrcMod::Dz ? 2 : 3];
                for (int k = 0; k < 4; ++k) {
                    if (!(s.need & (1u << k))) continue;
                    for (uint32_t i = 0; i < n; i += 4) {
                        const F4 x = Ld(l.c[k] + i), q = Ld(div + i);
                        vst1q_f32(d[k] + i, Sel(vceqq_f32(q, V1(0.0f)), x, x / q));
                    }
                }
                break;
            }
            case IrSrcMod::Not: map([](F4 f) { return Sel(vceqq_f32(f, V1(0.0f)), V1(1.0f), V1(0.0f)); }); break;
            default: map([](F4 f) { return vnegq_f32(f); }); break;
        }
    }
}

// A result that waited in the scratch register: shift, saturate, predicate, then the destination.
void IrVertexBatch::Commit(const Inst& d) {
    const IrInstruction& in = *d.in;
    const uint32_t n = n_;
    for (uint32_t k = 0; k < 4; ++k) {
        if (!(d.mask & (1u << k))) continue;
        float* v = &file_[tmp_at_ + k * kWidth];
        if (in.shift) {
            const float m = in.shift > 0 ? static_cast<float>(1u << in.shift) : 1.0f / static_cast<float>(1u << -in.shift);
            for (uint32_t i = 0; i < n; i += 4) vst1q_f32(v + i, Ld(v + i) * V1(m));
        }
        if (in.saturate) {
            for (uint32_t i = 0; i < n; i += 4) {
                const F4 x = Ld(v + i);
                vst1q_f32(v + i, Sel(vcltq_f32(x, V1(0.0f)), V1(0.0f), Sel(vcgtq_f32(x, V1(1.0f)), V1(1.0f), x)));
            }
        }
        const uint32_t* pred = in.predicated ? p0_[in.predicate.swizzle[k] & 3u] : nullptr;
        const uint32x4_t inv = vdupq_n_u32(in.predicate.mod == IrSrcMod::Not ? ~0u : 0u), all = vdupq_n_u32(~0u);
        if (in.dst.file == IrRegFile::Address) {
            const F4 bias = V1(r_.prog_.model_major >= 2 ? 0.5f : 0.0f);
            int32_t* a = a0_[k];
            for (uint32_t i = 0; i < n; i += 4) {
                const uint32x4_t on = pred ? veorq_u32(vld1q_u32(pred + i), inv) : all;
                vst1q_s32(a + i, vbslq_s32(on, vcvtmq_s32_f32(Ld(v + i) + bias), vld1q_s32(a + i)));
            }
        } else {
            float* o = &file_[d.dst + k * kWidth];
            for (uint32_t i = 0; i < n; i += 4)
                vst1q_f32(o + i, pred ? Sel(veorq_u32(vld1q_u32(pred + i), inv), Ld(v + i), Ld(o + i)) : Ld(v + i));
        }
    }
}

void IrVertexBatch::Exec(const Inst& d) {
    const IrInstruction& in = *d.in;
    const uint32_t n = n_;
    const uint8_t mask = d.mask;
    for (int k = 0; k < d.nsrc; ++k) if (d.src[k].work) Fetch(d.src[k]);
    if (d.drop) return;
    const float* const* a = d.src[0].lanes.c;
    const float* const* b = d.src[1].lanes.c;
    const float* const* c = d.src[2].lanes.c;
    float* const* o = d.out;
    const F4 one = V1(1.0f), zero = V1(0.0f);
    auto set = [&](int k, float x) { if (mask & (1u << k)) for (uint32_t i = 0; i < n; i += 4) vst1q_f32(o[k] + i, V1(x)); };
    switch (in.op) {
        case IrOp::Mov: Map(n, mask, o, a, [](F4 x) { return x; }); break;
        case IrOp::Add: Map(n, mask, o, a, b, [](F4 x, F4 y) { return x + y; }); break;
        case IrOp::Sub: Map(n, mask, o, a, b, [](F4 x, F4 y) { return x - y; }); break;
        case IrOp::Mul: Map(n, mask, o, a, b, [](F4 x, F4 y) { return x * y; }); break;
        case IrOp::Min: Map(n, mask, o, a, b, [](F4 x, F4 y) { return Sel(vcltq_f32(x, y), x, y); }); break;
        case IrOp::Max: Map(n, mask, o, a, b, [](F4 x, F4 y) { return Sel(vcgtq_f32(x, y), x, y); }); break;
        case IrOp::Slt: Map(n, mask, o, a, b, [&](F4 x, F4 y) { return Sel(vcltq_f32(x, y), one, zero); }); break;
        case IrOp::Sge: Map(n, mask, o, a, b, [&](F4 x, F4 y) { return Sel(vcgeq_f32(x, y), one, zero); }); break;
        case IrOp::Mad: Map(n, mask, o, a, b, c, [](F4 x, F4 y, F4 z) { return x * y + z; }); break;
        case IrOp::Lrp: Map(n, mask, o, a, b, c, [](F4 x, F4 y, F4 z) { return x * (y - z) + z; }); break;
        case IrOp::Cmp: Map(n, mask, o, a, b, c, [&](F4 x, F4 y, F4 z) { return Sel(vcgeq_f32(x, zero), y, z); }); break;
        case IrOp::Cnd: Map(n, mask, o, a, b, c, [](F4 x, F4 y, F4 z) { return Sel(vcgtq_f32(x, V1(0.5f)), y, z); }); break;
        case IrOp::Dp3: Splat(n, mask, o, [&](uint32_t i) { return Dot3At(a, b, i); }); break;
        case IrOp::Dp4: Splat(n, mask, o, [&](uint32_t i) { return Dot4At(a, b, i); }); break;
        case IrOp::Dp2Add:
            Splat(n, mask, o, [&](uint32_t i) { return Ld(a[0] + i) * Ld(b[0] + i) + Ld(a[1] + i) * Ld(b[1] + i) + Ld(c[0] + i); });
            break;
        case IrOp::Rcp: Splat(n, mask, o, [&](uint32_t i) { return RcpV(Ld(a[0] + i)); }); break;
        case IrOp::Rsq: Splat(n, mask, o, [&](uint32_t i) { return RsqV(Ld(a[0] + i)); }); break;
        case IrOp::Exp: SplatScalar(n, mask, o, [&](uint32_t i) { return std::exp2(a[0][i]); }); break;
        case IrOp::ExpP:
            if (r_.prog_.model_major < 2) {
                for (uint32_t i = 0; i < n; ++i) {
                    const float x = a[0][i], fl = std::floor(x);
                    if (mask & 1u) o[0][i] = std::exp2(fl);
                    if (mask & 2u) o[1][i] = x - fl;
                    if (mask & 4u) o[2][i] = std::exp2(x);
                    if (mask & 8u) o[3][i] = 1.0f;
                }
            } else {
                SplatScalar(n, mask, o, [&](uint32_t i) { return std::exp2(a[0][i]); });
            }
            break;
        case IrOp::Log: SplatScalar(n, mask, o, [&](uint32_t i) { return Log2(a[0][i]); }); break;
        case IrOp::Pow: SplatScalar(n, mask, o, [&](uint32_t i) { return Pow(a[0][i], b[0][i]); }); break;
        case IrOp::Frac: Map(n, mask, o, a, [](F4 x) { return x - vrndmq_f32(x); }); break;
        case IrOp::Abs: Map(n, mask, o, a, [](F4 x) { return vabsq_f32(x); }); break;
        case IrOp::Sgn:
            Map(n, mask, o, a, [&](F4 x) { return Sel(vcgtq_f32(x, zero), one, Sel(vcltq_f32(x, zero), V1(-1.0f), zero)); });
            break;
        case IrOp::Lit:
            for (uint32_t i = 0; i < n; ++i) {
                const float x = a[0][i], y = a[1][i], w = a[3][i];
                const float p = std::clamp(w, -127.9961f, 127.9961f);
                const float l = std::max(x, 0.0f);
                const float sp = (mask & 4u) && x > 0.0f && y > 0.0f ? std::min(std::pow(y, p), FLT_MAX) : 0.0f;
                if (mask & 1u) o[0][i] = 1.0f;
                if (mask & 2u) o[1][i] = l;
                if (mask & 4u) o[2][i] = sp;
                if (mask & 8u) o[3][i] = 1.0f;
            }
            break;
        case IrOp::Dst:
            for (uint32_t i = 0; i < n; i += 4) {
                const F4 y = Ld(a[1] + i) * Ld(b[1] + i), z = Ld(a[2] + i), w = Ld(b[3] + i);
                if (mask & 2u) vst1q_f32(o[1] + i, y);
                if (mask & 4u) vst1q_f32(o[2] + i, z);
                if (mask & 8u) vst1q_f32(o[3] + i, w);
            }
            set(0, 1.0f);
            break;
        case IrOp::Crs:
            for (uint32_t i = 0; i < n; i += 4) {
                const F4 ax = Ld(a[0] + i), ay = Ld(a[1] + i), az = Ld(a[2] + i), bx = Ld(b[0] + i), by = Ld(b[1] + i), bz = Ld(b[2] + i);
                if (mask & 1u) vst1q_f32(o[0] + i, ay * bz - az * by);
                if (mask & 2u) vst1q_f32(o[1] + i, az * bx - ax * bz);
                if (mask & 4u) vst1q_f32(o[2] + i, ax * by - ay * bx);
            }
            set(3, 0.0f);
            break;
        case IrOp::Nrm:
            for (uint32_t i = 0; i < n; i += 4) {
                const F4 v[4] = {Ld(a[0] + i), Ld(a[1] + i), Ld(a[2] + i), Ld(a[3] + i)};
                const F4 l = Dot3V(v[0], v[1], v[2], v[0], v[1], v[2]);
                const uint32x4_t on = vcgtq_f32(l, zero);
                const F4 r = one / vsqrtq_f32(l);
                for (int k = 0; k < 4; ++k) if (mask & (1u << k)) vst1q_f32(o[k] + i, Sel(on, v[k] * r, zero));
            }
            break;
        case IrOp::SinCos:
            for (uint32_t i = 0; i < n; ++i) {
                const float x = a[0][i];
                float cx, sx;
                CosSin(x, &cx, &sx);
                if (mask & 1u) o[0][i] = cx;
                if (mask & 2u) o[1][i] = sx;
            }
            set(2, 0.0f);
            set(3, 0.0f);
            break;
        case IrOp::M4x4: case IrOp::M4x3: case IrOp::M3x4: case IrOp::M3x3: case IrOp::M3x2: {
            const bool four = in.op == IrOp::M4x4 || in.op == IrOp::M4x3;
            const int rows = d.nsrc - 1;
            for (int k = 0; k < 4; ++k) {
                if (!(mask & (1u << k))) continue;
                if (k >= rows) { set(k, 0.0f); continue; }
                const float* const* m = d.src[k + 1].lanes.c;
                for (uint32_t i = 0; i < n; i += 4) vst1q_f32(o[k] + i, four ? Dot4At(a, m, i) : Dot3At(a, m, i));
            }
            break;
        }
        case IrOp::Setp: {
            uint32x4_t r[4][kWidth / 4];
            for (uint32_t k = 0; k < 4; ++k)
                if (mask & (1u << k)) for (uint32_t i = 0; i < n; i += 4) r[k][i / 4] = CompareV(in.cond, Ld(a[k] + i), Ld(b[k] + i));
            // In component order, as the scalar code: a later component sees the earlier ones' new predicate.
            for (uint32_t k = 0; k < 4; ++k) {
                if (!(mask & (1u << k))) continue;
                const uint32_t* pred = in.predicated ? p0_[in.predicate.swizzle[k] & 3u] : nullptr;
                const uint32x4_t inv = vdupq_n_u32(in.predicate.mod == IrSrcMod::Not ? ~0u : 0u), all = vdupq_n_u32(~0u);
                for (uint32_t i = 0; i < n; i += 4) {
                    const uint32x4_t on = pred ? veorq_u32(vld1q_u32(pred + i), inv) : all;
                    vst1q_u32(p0_[k] + i, vbslq_u32(on, r[k][i / 4], vld1q_u32(p0_[k] + i)));
                }
            }
            return;
        }
        default: return;
    }
    if (!d.direct) Commit(d);
}

// Impl::Run for control flow that is the same in every lane. Returns an Impl::Flow.
int IrVertexBatch::RunRange(size_t pc, size_t end) {
    using Im = IrVertexRunner::Impl;
    while (pc < end) {
        const Inst& d = code_[pc];
        if (!d.flow) { Exec(d); ++pc; continue; }
        const IrInstruction& in = *d.in;
        switch (in.op) {
            case IrOp::If:
                if (in.src[0].file == IrRegFile::ConstBool && BoolConst(in.src[0].index)) {
                    ++pc;
                } else {
                    const size_t j = static_cast<size_t>(r_.jump_[pc]);
                    pc = j + (code_[j].in->op == IrOp::Else ? 1u : 0u);
                }
                continue;
            case IrOp::Else: pc = static_cast<size_t>(r_.jump_[pc]); continue;
            case IrOp::Rep: case IrOp::Loop: {
                const size_t endpc = static_cast<size_t>(r_.jump_[pc]);
                const bool is_loop = in.op == IrOp::Loop;
                int32_t i[4];
                IntConst(in.src[is_loop ? 1 : 0].index, i);
                const int32_t count = std::clamp(i[0], 0, 255), saved = aL_, step = is_loop ? i[2] : 0;
                if (is_loop) aL_ = i[1];
                for (int32_t k = 0; k < count; ++k, aL_ += step) {
                    const int f = RunRange(pc + 1, endpc);
                    if (f == Im::kBreak) break;
                    if (f == Im::kReturn || f == Im::kFail) { if (is_loop) aL_ = saved; return f; }
                }
                if (is_loop) aL_ = saved;
                pc = endpc + 1;
                continue;
            }
            case IrOp::Break: return Im::kBreak;
            case IrOp::Ret: case IrOp::Label: return Im::kReturn;
            case IrOp::Call: case IrOp::CallNZ:
                if (in.op == IrOp::Call || BoolConst(in.src[1].index)) {
                    size_t begin = 0;
                    bool found = false;
                    for (size_t k = 0; k < r_.label_ids_.size() && !found; ++k) {
                        if (r_.label_ids_[k] == in.src[0].index) { begin = r_.label_begin_[k]; found = true; }
                    }
                    if (!found) { error_ = "call to undefined label"; return Im::kFail; }
                    if (++depth_ > kMaxCallDepth) { error_ = "subroutine nesting too deep"; return Im::kFail; }
                    const int f = RunRange(begin, code_.size());
                    --depth_;
                    if (f == Im::kFail) return f;
                }
                ++pc;
                continue;
            default: ++pc; continue; // EndIf, EndLoop, EndRep
        }
    }
    return Im::kNormal;
}

bool IrVertexBatch::Run(uint32_t n, std::string* error) {
    if (!Supported()) {
        if (error) *error = unsupported_;
        return false;
    }
    n_ = (std::min(n, kWidth) + 3u) & ~3u;
    for (uint32_t t = 0; t < temp_slots_; ++t) Zero(kTempSlot + t, n_);
    for (uint32_t r = 0; r < 16; ++r) if (written_ & (1u << r)) Zero(kOutSlot + r, n_);
    std::memset(a0_, 0, sizeof(a0_));
    std::memset(p0_, 0, sizeof(p0_));
    aL_ = 0;
    depth_ = 0;
    error_.clear();
    if (RunRange(0, r_.main_end_) == IrVertexRunner::Impl::kFail) {
        if (error) *error = error_;
        return false;
    }
    return RunNanLanes(std::min(n, kWidth), error);
}

// Which of two NaN operands an instruction returns depends on the operand order the compiler
// picked, and it picks them differently for floats and for vectors. Every other result is the
// same, and a NaN's sign or payload never changes a result that is not a NaN, so only the lanes
// that end with a NaN in an output run again in the scalar interpreter.
bool IrVertexBatch::RunNanLanes(uint32_t n, std::string* error) {
    uint32x4_t bad[kWidth / 4];
    for (uint32x4_t& b : bad) b = vdupq_n_u32(0);
    for (uint32_t r = 0; r < 16; ++r) {
        if (!(written_ & (1u << r))) continue;
        const float* o = &file_[(kOutSlot + r) * kSlot];
        for (uint32_t k = 0; k < 4; ++k) {
            for (uint32_t i = 0; i < n_; i += 4) {
                const F4 x = Ld(o + k * kWidth + i);
                bad[i / 4] = vornq_u32(bad[i / 4], vceqq_f32(x, x));
            }
        }
    }
    for (uint32_t i = 0; i < n_; i += 4) {
        if (vmaxvq_u32(bad[i / 4]) == 0) continue;
        uint32_t lanes[4];
        vst1q_u32(lanes, bad[i / 4]);
        for (uint32_t v = i; v < std::min(n, i + 4u); ++v) {
            if (!lanes[v - i]) continue;
            IrInterpState st;
            st.const_f = c_f_;
            st.const_f_count = c_f_count_;
            st.const_i = c_i_;
            st.const_b = c_b_;
            for (uint32_t r = 0; r < 16; ++r) for (uint32_t k = 0; k < 4; ++k) st.in[r][k] = In(r, k)[v];
            if (!r_.Run(st, error)) return false;
            for (uint32_t r = 0; r < 16; ++r) {
                if (!(written_ & (1u << r))) continue;
                for (uint32_t k = 0; k < 4; ++k) file_[(kOutSlot + r) * kSlot + k * kWidth + v] = st.out[r][k];
            }
        }
    }
    return true;
}

std::string IrInterpSupported(const IrProgram& program) { return IrVertexRunner(program).Unsupported(); }

bool RunIrVertex(const IrProgram& program, IrInterpState& state, std::string* error) {
    return IrVertexRunner(program).Run(state, error);
}

uint32_t IrWrittenOutputs(const IrProgram& program) {
    uint32_t mask = 0;
    for (const IrInstruction& in : program.code) {
        if (in.dst.file == IrRegFile::Output && in.dst.index < 32 && in.op != IrOp::If && in.op != IrOp::Else) mask |= 1u << in.dst.index;
    }
    return mask;
}

} // namespace ir
} // namespace macky
