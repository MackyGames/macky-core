// CPU interpreter of macky::ir (vertex stage). Semantics follow the MSL backend
// (shader_ir_msl.cpp) instruction by instruction, so a shader gives the same numbers on the CPU
// (ProcessVertices) as on the GPU, up to float rounding.

#include "macky/shader_ir_interp.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>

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
            case IrOp::SinCos: a = S(0); o.v[0] = std::cos(a.v[0]); o.v[1] = std::sin(a.v[0]); o.v[2] = o.v[3] = 0.0f; Write(in, o); return;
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
