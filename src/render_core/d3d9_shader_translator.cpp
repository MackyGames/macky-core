#include "macky/d3d9_shader_translator.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <sstream>

namespace macky {

namespace {

std::string Trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

std::string StripComments(const std::string& line) {
    const auto pos_semi = line.find(';');
    const auto pos_slash = line.find("//");
    const auto pos_hash = line.find('#');
    size_t cut = std::string::npos;
    for (size_t p : {pos_semi, pos_slash, pos_hash}) {
        if (p != std::string::npos) {
            cut = (cut == std::string::npos) ? p : std::min(cut, p);
        }
    }
    return Trim(cut == std::string::npos ? line : line.substr(0, cut));
}

std::vector<std::string> SplitOperands(const std::string& rest) {
    std::vector<std::string> out;
    std::stringstream ss(rest);
    std::string item;
    while (std::getline(ss, item, ',')) {
        std::string t = Trim(item);
        if (!t.empty()) {
            out.push_back(std::move(t));
        }
    }
    return out;
}

std::string MapRegister(
    const std::string& op,
    ShaderStage stage,
    std::set<uint32_t>& used_inputs,
    std::set<uint32_t>& used_texcoords,
    std::set<uint32_t>& used_samplers,
    bool& out_has_fog,
    bool& out_has_pts) {
    std::string token = Trim(op);
    bool negate = false;
    bool one_minus = false;
    bool bx2 = false;

    if (token.rfind("1-", 0) == 0) {
        one_minus = true;
        token = Trim(token.substr(2));
    } else if (!token.empty() && token[0] == '-') {
        negate = true;
        token = Trim(token.substr(1));
    }

    std::string swizzle;
    const auto dot = token.find('.');
    if (dot != std::string::npos) {
        swizzle = token.substr(dot);
        token = token.substr(0, dot);
    }

    const auto bx2_pos = token.find("_bx2");
    if (bx2_pos != std::string::npos) {
        bx2 = true;
        token = token.substr(0, bx2_pos);
    }

    std::string base;
    if (token == "oPos") {
        base = "out.position";
    } else if (token == "oFog") {
        out_has_fog = true;
        base = "out.fog";
    } else if (token == "oPts") {
        out_has_pts = true;
        base = "out.point_size";
    } else if (token == "oD0" || token == "oC0") {
        base = (stage == ShaderStage::Vertex) ? "out.color0" : "out_color";
    } else if (token == "oD1") {
        base = "out.color1";
    } else if (token.size() >= 3 && token.rfind("oT", 0) == 0 && std::isdigit(static_cast<unsigned char>(token[2]))) {
        const uint32_t idx = static_cast<uint32_t>(std::atoi(token.c_str() + 2));
        used_texcoords.insert(idx);
        base = "out.tex" + std::to_string(idx);
    } else if (token.size() >= 2 && token[0] == 'v' && std::isdigit(static_cast<unsigned char>(token[1]))) {
        const uint32_t idx = static_cast<uint32_t>(std::atoi(token.c_str() + 1));
        used_inputs.insert(idx);
        base = (stage == ShaderStage::Vertex) ? ("in.v" + std::to_string(idx)) : ("in.color" + std::to_string(idx));
    } else if (token.size() >= 2 && token[0] == 't' && std::isdigit(static_cast<unsigned char>(token[1]))) {
        const uint32_t idx = static_cast<uint32_t>(std::atoi(token.c_str() + 1));
        used_texcoords.insert(idx);
        base = "t" + std::to_string(idx);
    } else if (token.size() >= 2 && token[0] == 'c' && std::isdigit(static_cast<unsigned char>(token[1]))) {
        base = "c[" + token.substr(1) + "]";
    } else if (token.size() >= 2 && token[0] == 'r' && std::isdigit(static_cast<unsigned char>(token[1]))) {
        base = "r" + token.substr(1);
    } else if (token.size() >= 2 && token[0] == 's' && std::isdigit(static_cast<unsigned char>(token[1]))) {
        const uint32_t idx = static_cast<uint32_t>(std::atoi(token.c_str() + 1));
        used_samplers.insert(idx);
        base = std::to_string(idx);
    } else {
        base = token;
    }

    std::string expr = base + swizzle;
    if (bx2) {
        expr = "((" + expr + ") * 2.0f - 1.0f)";
    }
    if (one_minus) {
        expr = "(1.0f - (" + expr + "))";
    } else if (negate) {
        expr = "(-(" + expr + "))";
    }
    return expr;
}

std::string ExtractMask(const std::string& dst_op) {
    const auto dot = dst_op.find('.');
    if (dot == std::string::npos) {
        return "";
    }
    return dst_op.substr(dot + 1);
}

std::string MatchSwizzleToMask(const std::string& src_expr, const std::string& mask) {
    if (mask.empty() || mask.size() == 4) {
        return src_expr;
    }
    const auto last_dot = src_expr.rfind('.');
    if (last_dot != std::string::npos) {
        std::string tail = src_expr.substr(last_dot + 1);
        // Strip trailing ')' if wrapped in parentheses
        while (!tail.empty() && tail.back() == ')') {
            tail.pop_back();
        }
        const bool is_swizzle = !tail.empty() && tail.find_first_not_of("xyzwrgba") == std::string::npos;
        if (is_swizzle && (tail.size() == mask.size() || tail.size() == 1)) {
            return src_expr;
        }
    }
    return "(" + src_expr + ")." + mask;
}

std::string ApplyResultModifiers(const std::string& expr, bool sat, const std::string& scale) {
    std::string out = expr;
    if (!scale.empty()) {
        out = "((" + out + ") * " + scale + ")";
    }
    if (sat) {
        out = "saturate(" + out + ")";
    }
    return out;
}

} // namespace

// D3D9 scalar math in MSL. Both translators (ASM and bytecode) emit this prelude.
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

const char* D3D9ShaderTranslator::MslMathPrelude() { return kMslD3D9Math; }

std::string MslGenericVarying(uint32_t usage, uint32_t usage_index) {
    const char* name = nullptr;
    switch (usage) { // D3DDECLUSAGE
        case 1: name = "blendweight"; break;
        case 2: name = "blendindices"; break;
        case 3: name = "normal"; break;
        case 4: name = "psize"; break;
        case 6: name = "tangent"; break;
        case 7: name = "binormal"; break;
        case 8: name = "tessfactor"; break;
        default: return std::string();
    }
    if (usage_index >= 16) return std::string();
    return name + std::to_string(usage_index);
}

uint64_t D3D9ShaderTranslator::HashSource(const std::string& source) {
    uint64_t hash = 14695981039346656037ull;
    for (unsigned char c : source) {
        hash ^= c;
        hash *= 1099511628211ull;
    }
    return hash;
}

TranslatedShader D3D9ShaderTranslator::TranslateAsm(const std::string& d3d9_asm, const std::string& entry_name) const {
    TranslatedShader result;
    result.entry_name = entry_name;
    result.source_hash = HashSource(d3d9_asm);

    std::istringstream stream(d3d9_asm);
    std::string raw_line;

    std::set<uint32_t> used_inputs;
    std::set<uint32_t> used_texcoords;
    std::set<uint32_t> used_samplers;
    std::map<uint32_t, char> sampler_dims; // dcl_cube -> 'c', dcl_volume -> 'v' (default 2D)
    std::set<uint32_t> declared_temps;
    bool has_fog = false;
    bool has_pts = false;
    std::vector<std::string> body_lines;

    auto track_temp = [&](const std::string& op) {
        std::string t = Trim(op);
        const auto dot = t.find('.');
        if (dot != std::string::npos) t = t.substr(0, dot);
        if (t.size() >= 2 && t[0] == 'r' && std::isdigit(static_cast<unsigned char>(t[1]))) {
            declared_temps.insert(static_cast<uint32_t>(std::atoi(t.c_str() + 1)));
        }
    };

    while (std::getline(stream, raw_line)) {
        const std::string line = StripComments(raw_line);
        if (line.empty()) {
            continue;
        }

        std::istringstream ls(line);
        std::string raw_op;
        ls >> raw_op;
        std::string rest;
        std::getline(ls, rest);
        rest = Trim(rest);

        // Strip co-issue '+' prefix (ps_1_1)
        std::string op = raw_op;
        if (!op.empty() && op[0] == '+') {
            op = op.substr(1);
        }

        if (op.rfind("vs_", 0) == 0) {
            result.stage = ShaderStage::Vertex;
            result.profile = op;
            continue;
        }
        if (op.rfind("ps_", 0) == 0) {
            result.stage = ShaderStage::Pixel;
            result.profile = op;
            continue;
        }
        if (op == "def") {
            auto ops = SplitOperands(rest);
            if (ops.size() == 5 && ops[0].size() >= 2 && ops[0][0] == 'c') {
                ShaderConstantDef def;
                def.reg_index = static_cast<uint32_t>(std::atoi(ops[0].c_str() + 1));
                for (int i = 0; i < 4; ++i) {
                    def.value[i] = std::strtof(ops[i + 1].c_str(), nullptr);
                }
                result.default_constants.push_back(def);
            }
            continue;
        }
        if (op.rfind("dcl", 0) == 0) {
            auto ops = SplitOperands(rest);
            const char dim = (op == "dcl_cube") ? 'c' : (op == "dcl_volume") ? 'v' : '2';
            for (const auto& o : ops) {
                const std::string reg = MapRegister(o, result.stage, used_inputs, used_texcoords, used_samplers, has_fog, has_pts);
                const std::string t = Trim(o);
                if (dim != '2' && t.size() >= 2 && t[0] == 's') sampler_dims[static_cast<uint32_t>(std::atoi(reg.c_str()))] = dim;
            }
            continue;
        }

        if (result.stage == ShaderStage::Unknown) {
            result.error = "Missing vs_* or ps_* shader version directive";
            return result;
        }

        // Parse instruction modifiers: _sat, _x2, _x4, _d2
        bool sat = false;
        std::string scale;
        auto strip_mod = [&](const std::string& suffix, const std::string& s, bool is_sat) {
            const auto pos = op.find(suffix);
            if (pos != std::string::npos) {
                op.erase(pos, suffix.size());
                if (is_sat) sat = true;
                if (!s.empty()) scale = s;
            }
        };
        strip_mod("_sat", "", true);
        strip_mod("_x2", "2.0f", false);
        strip_mod("_x4", "4.0f", false);
        strip_mod("_d2", "0.5f", false);

        auto ops = SplitOperands(rest);
        if (ops.empty()) {
            continue;
        }

        auto map = [&](const std::string& reg) {
            return MapRegister(reg, result.stage, used_inputs, used_texcoords, used_samplers, has_fog, has_pts);
        };

        if (op == "tex" && ops.size() == 1) {
            // ps_1_1: tex tN -> sample texture N using texcoord N
            const std::string t = Trim(ops[0]);
            const uint32_t idx = (t.size() >= 2 && t[0] == 't') ? static_cast<uint32_t>(std::atoi(t.c_str() + 1)) : 0;
            used_texcoords.insert(idx);
            used_samplers.insert(idx);
            body_lines.push_back("    t" + std::to_string(idx) + " = tex" + std::to_string(idx) + ".sample(smp" + std::to_string(idx) + ", in.tex" + std::to_string(idx) + ".xy);");
            continue;
        }

        if (op == "texkill" && ops.size() == 1) {
            const std::string s0 = map(ops[0]);
            body_lines.push_back("    if (any((" + s0 + ").xyz < 0.0f)) { discard_fragment(); }");
            continue;
        }

        track_temp(ops[0]);
        const std::string mask = ExtractMask(ops[0]);
        const std::string dst = map(ops[0]);
        const bool scalar_dst = (ops[0] == "oFog" || ops[0] == "oPts");

        std::string rhs;
        if (op == "mov" && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = scalar_dst ? ("(" + s0 + ").x") : MatchSwizzleToMask(s0, mask);
        } else if ((op == "add" || op == "sub" || op == "mul") && ops.size() == 3) {
            const char* sym = (op == "add") ? " + " : (op == "sub" ? " - " : " * ");
            const std::string s0 = map(ops[1]);
            const std::string s1 = map(ops[2]);
            rhs = MatchSwizzleToMask(s0, mask) + sym + MatchSwizzleToMask(s1, mask);
        } else if (op == "mad" && ops.size() == 4) {
            const std::string s0 = map(ops[1]);
            const std::string s1 = map(ops[2]);
            const std::string s2 = map(ops[3]);
            rhs = "(" + MatchSwizzleToMask(s0, mask) + " * " + MatchSwizzleToMask(s1, mask) + ") + " + MatchSwizzleToMask(s2, mask);
        } else if ((op == "dp3" || op == "dp4") && ops.size() == 3) {
            const std::string s0 = map(ops[1]);
            const std::string s1 = map(ops[2]);
            const char* sw = (op == "dp3") ? ".xyz" : ".xyzw";
            const std::string dp = "dot((" + s0 + ")" + sw + ", (" + s1 + ")" + sw + ")";
            rhs = (mask.empty() || mask.size() == 4) ? ("float4(" + dp + ")") : ("float" + std::to_string(mask.size()) + "(" + dp + ")");
        } else if (op == "m4x4" && ops.size() == 3) {
            const std::string s0 = map(ops[1]);
            std::string cbase = Trim(ops[2]);
            const uint32_t cidx = (cbase.size() >= 2 && cbase[0] == 'c') ? static_cast<uint32_t>(std::atoi(cbase.c_str() + 1)) : 0;
            rhs = "float4(dot(" + s0 + ", c[" + std::to_string(cidx) + "]), dot(" + s0 + ", c[" + std::to_string(cidx + 1) + "]), dot(" + s0 + ", c[" + std::to_string(cidx + 2) + "]), dot(" + s0 + ", c[" + std::to_string(cidx + 3) + "]))";
        } else if (op == "m4x3" && ops.size() == 3) {
            const std::string s0 = map(ops[1]);
            std::string cbase = Trim(ops[2]);
            const uint32_t cidx = (cbase.size() >= 2 && cbase[0] == 'c') ? static_cast<uint32_t>(std::atoi(cbase.c_str() + 1)) : 0;
            rhs = "float3(dot(" + s0 + ", c[" + std::to_string(cidx) + "]), dot(" + s0 + ", c[" + std::to_string(cidx + 1) + "]), dot(" + s0 + ", c[" + std::to_string(cidx + 2) + "]))";
        } else if (op == "m3x3" && ops.size() == 3) {
            const std::string s0 = map(ops[1]);
            std::string cbase = Trim(ops[2]);
            const uint32_t cidx = (cbase.size() >= 2 && cbase[0] == 'c') ? static_cast<uint32_t>(std::atoi(cbase.c_str() + 1)) : 0;
            rhs = "float3(dot((" + s0 + ").xyz, c[" + std::to_string(cidx) + "].xyz), dot((" + s0 + ").xyz, c[" + std::to_string(cidx + 1) + "].xyz), dot((" + s0 + ").xyz, c[" + std::to_string(cidx + 2) + "].xyz))";
        } else if ((op == "min" || op == "max") && ops.size() == 3) {
            const std::string s0 = map(ops[1]);
            const std::string s1 = map(ops[2]);
            rhs = op + "(" + MatchSwizzleToMask(s0, mask) + ", " + MatchSwizzleToMask(s1, mask) + ")";
        } else if (op == "lrp" && ops.size() == 4) {
            const std::string s0 = map(ops[1]);
            const std::string s1 = map(ops[2]);
            const std::string s2 = map(ops[3]);
            rhs = "mix(" + MatchSwizzleToMask(s2, mask) + ", " + MatchSwizzleToMask(s1, mask) + ", " + MatchSwizzleToMask(s0, mask) + ")";
        } else if (op == "slt" && ops.size() == 3) {
            const std::string s0 = map(ops[1]);
            const std::string s1 = map(ops[2]);
            rhs = "select(float4(0.0f), float4(1.0f), " + MatchSwizzleToMask(s0, mask) + " < " + MatchSwizzleToMask(s1, mask) + ")";
        } else if (op == "sge" && ops.size() == 3) {
            const std::string s0 = map(ops[1]);
            const std::string s1 = map(ops[2]);
            rhs = "select(float4(0.0f), float4(1.0f), " + MatchSwizzleToMask(s0, mask) + " >= " + MatchSwizzleToMask(s1, mask) + ")";
        } else if (op == "cmp" && ops.size() == 4) {
            const std::string s0 = map(ops[1]);
            const std::string s1 = map(ops[2]);
            const std::string s2 = map(ops[3]);
            rhs = "select(" + MatchSwizzleToMask(s2, mask) + ", " + MatchSwizzleToMask(s1, mask) + ", " + MatchSwizzleToMask(s0, mask) + " >= 0.0f)";
        } else if (op == "nrm" && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = "macky_nrm3((" + s0 + ").xyz)";
        } else if (op == "frc" && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = "fract(" + MatchSwizzleToMask(s0, mask) + ")";
        } else if (op == "abs" && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = "abs(" + MatchSwizzleToMask(s0, mask) + ")";
        } else if (op == "rsq" && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = "float4(macky_rsq((" + s0 + ").x))";
        } else if (op == "rcp" && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = "float4(macky_rcp((" + s0 + ").x))";
        } else if ((op == "logp" || op == "log") && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = "float4(macky_log((" + s0 + ").x))";
        } else if ((op == "expp" || op == "exp") && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = "float4(exp2((" + s0 + ").x))";
        } else if (op == "pow" && ops.size() == 3) {
            const std::string s0 = map(ops[1]);
            const std::string s1 = map(ops[2]);
            rhs = "float4(macky_pow((" + s0 + ").x, (" + s1 + ").x))";
        } else if ((op == "texld" || op == "texldp" || op == "texldl") && ops.size() == 3) {
            const std::string coord = map(ops[1]);
            const std::string samp_idx = map(ops[2]);
            auto dim_it = sampler_dims.find(static_cast<uint32_t>(std::atoi(samp_idx.c_str())));
            const bool vol3 = dim_it != sampler_dims.end(); // cube and volume take a 3-component coordinate
            const std::string c = "(" + coord + ")";
            std::string uv = vol3 ? c + ".xyz" : c + ".xy";
            if (op == "texldp") uv = "(" + uv + " / " + c + ".w)";
            const std::string lod = (op == "texldl") ? ", level(" + c + ".w)" : "";
            rhs = "tex" + samp_idx + ".sample(smp" + samp_idx + ", " + uv + lod + ")";
        } else {
            result.error = "Unsupported D3D9 ASM instruction: " + line;
            return result;
        }

        body_lines.push_back("    " + dst + " = " + ApplyResultModifiers(rhs, sat, scale) + ";");
    }

    if (result.stage == ShaderStage::Unknown) {
        result.error = "Empty or invalid D3D9 shader assembly";
        return result;
    }

    std::ostringstream msl;
    msl << "#include <metal_stdlib>\nusing namespace metal;\n\n" << kMslD3D9Math << "\n";

    if (result.stage == ShaderStage::Vertex) {
        msl << "struct VertexIn {\n";
        if (used_inputs.empty()) {
            used_inputs.insert(0);
        }
        for (uint32_t idx : used_inputs) {
            msl << "    float4 v" << idx << " [[attribute(" << idx << ")]];\n";
        }
        msl << "};\n\n";

        msl << "struct VertexOut {\n"
            << "    float4 position [[position]];\n"
            << "    float4 color0;\n"
            << "    float4 color1;\n";
        if (has_fog) msl << "    float fog;\n";
        if (has_pts) msl << "    float point_size [[point_size]];\n";
        for (uint32_t idx : used_texcoords) {
            msl << "    float4 tex" << idx << ";\n";
        }
        msl << "};\n\n";

        msl << "vertex VertexOut " << entry_name << "(\n"
            << "    VertexIn in [[stage_in]],\n"
            << "    constant float4* c [[buffer(1)]]) {\n"
            << "    VertexOut out{};\n";
    } else {
        msl << "struct PixelIn {\n"
            << "    float4 position [[position]];\n"
            << "    float4 color0;\n"
            << "    float4 color1;\n";
        for (uint32_t idx : used_texcoords) {
            msl << "    float4 tex" << idx << ";\n";
        }
        msl << "};\n\n";

        msl << "fragment float4 " << entry_name << "(\n"
            << "    PixelIn in [[stage_in]],\n"
            << "    constant float4* c [[buffer(1)]]";
        for (uint32_t s : used_samplers) {
            auto dim_it = sampler_dims.find(s);
            const char* ttype = dim_it == sampler_dims.end() ? "texture2d" : (dim_it->second == 'c' ? "texturecube" : "texture3d");
            msl << ",\n    " << ttype << "<float> tex" << s << " [[texture(" << s << ")]],\n"
                << "    sampler smp" << s << " [[sampler(" << s << ")]]";
        }
        msl << ") {\n"
            << "    float4 out_color = float4(0.0f);\n";
        for (uint32_t t : used_texcoords) {
            msl << "    float4 t" << t << " = in.tex" << t << ";\n";
        }
    }

    for (uint32_t r : declared_temps) {
        msl << "    float4 r" << r << " = float4(0.0f);\n";
    }
    for (const auto& bl : body_lines) {
        msl << bl << "\n";
    }

    if (result.stage == ShaderStage::Vertex) {
        msl << "    return out;\n}\n";
    } else {
        msl << "    return out_color;\n}\n";
    }

    result.msl_source = msl.str();
    result.success = true;
    return result;
}

// ---- Bytecode -> MSL ------------------------------------------------------------------------
//
// The token format and the semantics follow the D3D9 shader bytecode the reference rasterizer
// interprets (d3d9_softraster.cpp: Parse / Run): same register defaults, same source
// modifiers, same scalar-op conventions, so both paths draw the same pixels.

namespace {

enum BcReg : uint32_t {
    kBcTemp = 0, kBcInput = 1, kBcConst = 2, kBcAddr = 3 /* ps: texture register */, kBcRastOut = 4, kBcAttrOut = 5,
    kBcOutput = 6 /* vs_3_0 o#, vs_1/2 oT# */, kBcConstInt = 7, kBcColorOut = 8, kBcDepthOut = 9, kBcSampler = 10,
    kBcConstBool = 14, kBcLoop = 15, kBcMisc = 17, kBcLabel = 18, kBcPredicate = 19,
};

struct BcParam {
    uint32_t type = 0, num = 0;
    uint32_t mask = 0xF, swizzle = 0xE4, mod = 0, result_mod = 0;
    int shift = 0;
    bool relative = false;
    uint32_t rel_type = kBcAddr, rel_comp = 0;
};

struct BcInstr {
    uint32_t op = 0, control = 0;
    bool predicated = false;
    bool has_dst = false;
    BcParam dst;
    BcParam src[4];
    BcParam pred; // predicated instructions: the p0 token (swizzle, D3DSPSM_NOT)
    int nsrc = 0;
    const uint32_t* raw = nullptr; // parameter tokens (dcl / def)
};

BcParam ReadBcParam(uint32_t tok) {
    BcParam p;
    p.num = tok & 0x7FFu;
    p.type = ((tok >> 28) & 7u) | ((tok >> 8) & 0x18u);
    p.mask = (tok >> 16) & 0xFu;
    p.result_mod = (tok >> 20) & 0xFu;
    p.shift = static_cast<int>((tok >> 24) & 0xFu);
    if (p.shift > 7) p.shift -= 16;
    p.swizzle = (tok >> 16) & 0xFFu;
    p.mod = (tok >> 24) & 0xFu;
    p.relative = (tok & 0x2000u) != 0;
    return p;
}

// Parameter count of a shader 1.x instruction (no length field before 2.0); same table as the
// reference rasterizer, plus ps_1_4 texld / texcrd (dst, src).
int BcParamCount1x(uint32_t op, bool ps14) {
    if (ps14 && (op == 64 || op == 66)) return 2;
    switch (op) {
        case 0: case 28: case 29: case 39: case 42: case 43: case 44: return 0;
        case 25: case 30: case 38: case 40: case 96: return 1;
        case 64: case 65: case 66: return 1;
        case 2: case 3: case 5: case 8: case 9: case 10: case 11: case 12: case 13: case 17: case 20: case 21: case 22: case 23:
        case 24: case 32: case 33: case 41: case 45: case 94:
            return 3;
        case 76: case 89: return 3; // texm3x3spec tD, tS, c# / bem rD, src0, src1
        case 87: return 1;          // texdepth rD
        case 4: case 18: case 34: case 80: case 88: case 37: return 4;
        case 48: case 81: return 5;
        case 0xFFFD: return 0;
        default: return 2;
    }
}

bool BcNoDst(uint32_t op) {
    switch (op) {
        case 0: case 25: case 26: case 27: case 28: case 29: case 30: case 38: case 39: case 40: case 41: case 42:
        case 43: case 44: case 45: case 96: case 0xFFFD:
            return true;
        default:
            return false;
    }
}

const char* BcCompare(uint32_t control) { // D3DSHADER_COMPARISON
    switch (control) {
        case 1: return ">"; case 2: return "=="; case 3: return ">="; case 4: return "<"; case 5: return "!="; case 6: return "<=";
        default: return nullptr;
    }
}

std::string MaskStr(uint32_t mask) {
    static const char kC[] = "xyzw";
    std::string s;
    for (int c = 0; c < 4; ++c) if (mask & (1u << c)) s += kC[c];
    return s;
}

struct BcEmitter {
    bool pixel = false;
    int major = 0, minor = 0;
    std::string error;
    std::ostringstream body;
    int indent = 1;

    std::set<uint32_t> temps, v_read, t_regs, outs;
    bool uses_a0 = false, uses_al = false, uses_vpos = false, uses_vface = false;
    bool color_used[2] = {false, false};
    uint32_t texcoord_mask = 0, sampler_mask = 0, sampler_2d = 0, sampler_cube = 0, sampler_volume = 0, sampler_other = 0;
    bool writes_depth = false;
    uint32_t color_out = 0; // oC0..oC3 written (pixel shaders)
    uint32_t max_const = 0;
    bool any_const = false, rel_const = false;
    uint32_t const_limit = 0;
    std::map<uint32_t, std::array<int32_t, 4>> defi;
    std::map<uint32_t, uint32_t> defb;
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> in_dcl, out_dcl;
    std::vector<int> flow; // 0 if, 1 rep, 2 loop
    int next_loop = 0;
    bool uses_p = false;       // predicate register p0 (bool4)
    bool writes_pts = false;   // vs_1_1..2_x oPts
    const BcParam* pred = nullptr; // predicate of the instruction being emitted (Write honours it)
    // ps_1_x texm3x2pad / texm3x3pad rows still waiting for their texm3x2* / texm3x3* (dot
    // variable, texture register of the row).
    std::vector<std::pair<std::string, uint32_t>> mpad;
    int next_pad = 0;
    // Subroutines: label l# -> [first, end) instruction range (end = its ret), inlined by call.
    struct Label { size_t begin = 0, end = 0; bool ok = true; };
    const std::vector<BcInstr>* code = nullptr;
    std::map<uint32_t, Label> labels;
    int call_depth = 0;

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

    // p0 with the predicate token's swizzle; D3DSPSM_NOT (13) negates every component.
    std::string PredExpr(const BcParam& p) {
        if (p.type != kBcPredicate || p.num != 0) { Fail("predicate register type " + std::to_string(p.type)); return "bool4(false)"; }
        uses_p = true;
        std::string x = "p0";
        if (p.swizzle != 0xE4u) {
            static const char kC[] = "xyzw";
            x += '.';
            for (int c = 0; c < 4; ++c) x += kC[(p.swizzle >> (2 * c)) & 3u];
        }
        if (p.mod == 13) return "(!" + x + ")";
        if (p.mod != 0) Fail("predicate modifier " + std::to_string(p.mod));
        return x;
    }

    // D3DTSS_BUMPENVMAT00/01/10/11 (row 0) and BUMPENVLSCALE / LOFFSET (row 1) of stage n.
    static std::string BumpEnv(uint32_t stage, int row) { return "misc.bump[" + std::to_string(stage * 2u + static_cast<uint32_t>(row)) + "]"; }

    std::string TexcoordIn(uint32_t n) {
        texcoord_mask |= 1u << n;
        return "in.tex" + std::to_string(n);
    }

    std::string RelIndex(const BcParam& p) {
        if (p.rel_type == kBcLoop) { uses_al = true; return "aL"; }
        uses_a0 = true;
        return std::string("a0.") + "xyzw"[p.rel_comp & 3u];
    }

    // Register value before swizzle / modifier (a float4 expression).
    std::string Base(const BcParam& p) {
        const std::string n = std::to_string(p.num);
        if (p.relative && p.type != kBcConst) { Fail("relative addressing of register type " + std::to_string(p.type)); return "float4(0.0f)"; }
        switch (p.type) {
            case kBcTemp:
                if (p.num >= 32) break;
                temps.insert(p.num);
                return "r" + n;
            case kBcInput:
                if (p.num >= 16) break;
                if (pixel && major < 3) {
                    if (p.num >= 2) break;
                    color_used[p.num] = true;
                    return "in.color" + n;
                }
                v_read.insert(p.num);
                return "v" + n;
            case kBcConst:
                if (p.relative) {
                    rel_const = true;
                    return "macky_c(c, " + n + " + " + RelIndex(p) + ")";
                }
                if (p.num >= const_limit) break;
                any_const = true;
                max_const = std::max(max_const, p.num);
                return "c[" + n + "]";
            case kBcAddr:
                if (!pixel) { uses_a0 = true; return "float4(a0)"; }
                if (p.num >= 8) break;
                if (major >= 2) return TexcoordIn(p.num);
                t_regs.insert(p.num);
                return "t" + n;
            case kBcRastOut:
                if (!pixel && major < 3 && p.num == 0) return "oPos";
                break;
            case kBcAttrOut:
                if (!pixel && p.num < 2) return "oD" + n;
                break;
            case kBcOutput:
                if (pixel) break;
                if (major >= 3) { if (p.num >= 12) break; outs.insert(p.num); return "o" + n; }
                if (p.num < 8) return "oT" + n;
                break;
            case kBcColorOut:
                if (pixel && p.num < 4) return "oC" + n;
                break;
            case kBcConstInt:
                if (p.num < 16) return "float4(" + IntConst(p.num) + ")";
                break;
            case kBcConstBool:
                if (p.num < 16) return "float4(" + BoolConst(p.num) + " ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f)";
                break;
            case kBcLoop:
                uses_al = true;
                return "float4(float(aL))";
            case kBcMisc:
                if (!pixel) break;
                if (p.num == 0) { uses_vpos = true; return "float4(in.position.xy - 0.5f, 0.0f, 0.0f)"; } // vPos: D3D9 centres on integers
                // vFace: > 0 front, < 0 back. D3D9 front = clockwise on screen; the backend sets
                // MTLWindingClockwise and both APIs map NDC +y to the top of the target, so
                // [[front_facing]] already has the D3D9 sign (the Y flip ASLGLSLFacingFix
                // corrects only exists in GL).
                if (p.num == 1) { uses_vface = true; return "float4(macky_front ? 1.0f : -1.0f)"; }
                break;
            default:
                break;
        }
        Fail("source register type " + std::to_string(p.type) + " #" + n);
        return "float4(0.0f)";
    }

    std::string Src(const BcParam& p) {
        std::string x = Base(p);
        if (p.swizzle != 0xE4u) {
            static const char kC[] = "xyzw";
            x += '.';
            for (int c = 0; c < 4; ++c) x += kC[(p.swizzle >> (2 * c)) & 3u];
        }
        switch (p.mod) { // D3DSHADER_PARAM_SRCMOD_TYPE
            case 0: return x;
            case 1: return "(-" + x + ")";
            case 2: return "(" + x + " - 0.5f)";
            case 3: return "(0.5f - " + x + ")";
            case 4: return "(2.0f * " + x + " - 1.0f)";
            case 5: return "(1.0f - 2.0f * " + x + ")";
            case 6: return "(1.0f - " + x + ")";
            case 7: return "(2.0f * " + x + ")";
            case 8: return "(-2.0f * " + x + ")";
            case 9: return "macky_dz(" + x + ")";
            case 10: return "macky_dw(" + x + ")";
            case 11: return "abs(" + x + ")";
            case 12: return "(-abs(" + x + "))";
            case 13: return "select(float4(0.0f), float4(1.0f), " + x + " == 0.0f)";
            default: Fail("source modifier " + std::to_string(p.mod)); return x;
        }
    }

    // Assigns `value` (a float4 expression) to the destination, with shift / saturate / mask.
    void Write(const BcParam& d, const std::string& value) {
        if (d.relative) { Fail("relative destination"); return; }
        std::string v = value;
        if (d.shift) {
            const float m = d.shift > 0 ? static_cast<float>(1u << d.shift) : 1.0f / static_cast<float>(1u << -d.shift);
            v = "(" + v + ") * " + std::to_string(m) + "f";
        }
        if (d.result_mod & 1u) v = "saturate(" + v + ")";
        const uint32_t mask = d.mask ? d.mask : 0xFu;
        const std::string m = MaskStr(mask);
        const std::string n = std::to_string(d.num);
        std::string name;
        switch (d.type) {
            case kBcTemp: if (d.num < 32) { temps.insert(d.num); name = "r" + n; } break;
            case kBcAddr:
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
                if (major < 2 && d.num < 8) { t_regs.insert(d.num); name = "t" + n; }
                break;
            case kBcRastOut:
                if (!pixel && major < 3) name = d.num == 0 ? "oPos" : (d.num == 1 ? "oFog" : "oPts");
                if (!pixel && major < 3 && d.num == 2) writes_pts = true;
                break;
            case kBcAttrOut: if (!pixel && d.num < 2) name = "oD" + n; break;
            case kBcOutput:
                if (pixel) break;
                if (major >= 3 && d.num < 12) { outs.insert(d.num); name = "o" + n; }
                else if (major < 3 && d.num < 8) name = "oT" + n;
                break;
            case kBcColorOut: if (pixel && d.num < 4) { name = "oC" + n; color_out |= 1u << d.num; } break;
            case kBcDepthOut:
                if (pixel) {
                    writes_depth = true;
                    if (pred) Line("if ((" + PredExpr(*pred) + ").x) oDepth = (" + v + ").x;");
                    else Line("oDepth = (" + v + ").x;");
                    return;
                }
                break;
            default: break;
        }
        if (name.empty()) { Fail("destination register type " + std::to_string(d.type) + " #" + n); return; }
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

    bool SamplerIs3(uint32_t s) const { return s < 16 && ((sampler_cube | sampler_volume) & (1u << s)); }

    // `coord` is a float4 expression; 2D samplers read .xy, cube and volume samplers .xyz.
    // `grad` (texldd) holds the ddx / ddy expressions, typed per sampler dimension.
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

    // Inlines subroutine l# (call / callnz). D3D9 caps: call nesting depth 4 (vs/ps 2_x, 3_0).
    bool Inline(uint32_t label) {
        auto it = labels.find(label);
        if (it == labels.end() || !code) return Fail("call to undefined label l" + std::to_string(label));
        if (!it->second.ok) return Fail("ret inside flow control in subroutine l" + std::to_string(label));
        if (call_depth >= 4) return Fail("subroutine nesting deeper than 4");
        const size_t flow_before = flow.size();
        Line("{ // l" + std::to_string(label));
        ++indent;
        ++call_depth;
        for (size_t n = it->second.begin; n < it->second.end; ++n) {
            if (!Instr((*code)[n])) return false;
        }
        --call_depth;
        --indent;
        Line("}");
        if (flow.size() != flow_before) return Fail("unbalanced flow control in subroutine l" + std::to_string(label));
        return true;
    }

    bool Instr(const BcInstr& in) {
        if (!in.predicated) return InstrBody(in);
        switch (in.op) {
            case 44: case 45: case 25: case 26: { // (p0.c) break / breakc / call / callnz
                Line("if ((" + PredExpr(in.pred) + ").x) {");
                ++indent;
                const bool ok = InstrBody(in);
                --indent;
                Line("}");
                return ok;
            }
            case 27: case 29: case 38: case 39: case 40: case 41: case 42: case 43: case 28: case 30: case 96:
                return Fail("predicated flow control opcode " + std::to_string(in.op));
            default: {
                if (!in.has_dst) return Fail("predicated opcode " + std::to_string(in.op));
                pred = &in.pred;
                const bool ok = InstrBody(in);
                pred = nullptr;
                return ok;
            }
        }
    }

    bool InstrBody(const BcInstr& in) {
        auto S = [&](int i) { return Src(in.src[i]); };
        auto block = [&](int nsrc, const std::string& expr) {
            std::string pre = "{ ";
            for (int i = 0; i < nsrc; ++i) pre += "const float4 _s" + std::to_string(i) + " = " + S(i) + "; ";
            Line(pre);
            ++indent;
            Write(in.dst, expr);
            --indent;
            Line("}");
        };
        switch (in.op) {
            case 0: case 0xFFFD: return true; // nop / phase
            case 1: case 46: block(1, "_s0"); return true;                     // mov / mova
            case 2: block(2, "_s0 + _s1"); return true;
            case 3: block(2, "_s0 - _s1"); return true;
            case 4: block(3, "_s0 * _s1 + _s2"); return true;
            case 5: block(2, "_s0 * _s1"); return true;
            case 6: block(1, "float4(macky_rcp(_s0.x))"); return true;             // rcp
            case 7: block(1, "float4(macky_rsq(_s0.x))"); return true;             // rsq
            case 8: block(2, "float4(dot(_s0.xyz, _s1.xyz))"); return true;
            case 9: block(2, "float4(dot(_s0, _s1))"); return true;
            case 10: block(2, "min(_s0, _s1)"); return true;
            case 11: block(2, "max(_s0, _s1)"); return true;
            case 12: block(2, "select(float4(0.0f), float4(1.0f), _s0 < _s1)"); return true;  // slt
            case 13: block(2, "select(float4(0.0f), float4(1.0f), _s0 >= _s1)"); return true; // sge
            case 14: block(1, "float4(exp2(_s0.x))"); return true;
            case 78: // expp: vs_1_1 returns the partial results, 2.0+ the (partial precision) power
                block(1, major < 2 ? "float4(exp2(floor(_s0.x)), _s0.x - floor(_s0.x), exp2(_s0.x), 1.0f)" : "float4(exp2(_s0.x))");
                return true;
            case 15: case 79: block(1, "float4(macky_log(_s0.x))"); return true;  // log / logp
            case 16: block(1, "macky_lit(_s0)"); return true;
            case 17: block(2, "float4(1.0f, _s0.y * _s1.y, _s0.z, _s1.w)"); return true; // dst
            case 18: block(3, "_s0 * (_s1 - _s2) + _s2"); return true;          // lrp
            case 19: block(1, "_s0 - floor(_s0)"); return true;                 // frc
            case 20: case 21: case 22: case 23: case 24: { // m4x4 m4x3 m3x4 m3x3 m3x2
                const bool four = in.op == 20 || in.op == 21;
                const int rows = (in.op == 20 || in.op == 22) ? 4 : (in.op == 24 ? 2 : 3);
                std::string pre = "{ const float4 _s0 = " + S(0) + "; ";
                std::string expr = "float4(";
                for (int k = 0; k < 4; ++k) {
                    if (k < rows) {
                        BcParam row = in.src[1];
                        row.num += static_cast<uint32_t>(k);
                        pre += "const float4 _m" + std::to_string(k) + " = " + Src(row) + "; ";
                        expr += four ? "dot(_s0, _m" + std::to_string(k) + ")" : "dot(_s0.xyz, _m" + std::to_string(k) + ".xyz)";
                    } else {
                        expr += "0.0f";
                    }
                    expr += k < 3 ? ", " : ")";
                }
                Line(pre);
                ++indent;
                Write(in.dst, expr);
                --indent;
                Line("}");
                return true;
            }
            case 32: block(2, "float4(macky_pow(_s0.x, _s1.x))"); return true;
            case 33: block(2, "float4(cross(_s0.xyz, _s1.xyz), 0.0f)"); return true;
            case 34: block(1, "sign(_s0)"); return true;
            case 35: block(1, "abs(_s0)"); return true;
            case 36: block(1, "macky_nrm(_s0)"); return true;
            case 37: block(1, "float4(cos(_s0.x), sin(_s0.x), 0.0f, 0.0f)"); return true; // sincos
            case 80: block(3, "select(_s2, _s1, _s0 > 0.5f)"); return true;    // cnd
            case 88: block(3, "select(_s2, _s1, _s0 >= 0.0f)"); return true;   // cmp: per component, -0.0 >= 0 (src1), NaN not (src2)
            case 90: block(3, "float4(_s0.x * _s1.x + _s0.y * _s1.y + _s2.x)"); return true; // dp2add
            case 91: case 92:
                if (!pixel) return Fail("dsx/dsy in a vertex shader");
                block(1, in.op == 91 ? "dfdx(_s0)" : "dfdy(_s0)");
                return true;
            case 65: { // texkill: discard when any of xyz < 0
                if (!pixel || !in.has_dst) return Fail("texkill");
                BcParam reg = in.dst;
                reg.swizzle = 0xE4u;
                reg.mod = 0;
                if (pred) Line("if (any(select(bool3(false), (" + Base(reg) + ").xyz < 0.0f, (" + PredExpr(*pred) + ").xyz))) discard_fragment();");
                else Line("if (any((" + Base(reg) + ").xyz < 0.0f)) discard_fragment();");
                return true;
            }
            case 64: { // texcoord tN (ps_1_1-1_3, saturated) / texcrd rN, src (ps_1_4)
                if (!pixel || major != 1) return Fail("texcoord");
                if (minor >= 4) { block(1, "_s0"); return true; }
                if (in.dst.num >= 8) return Fail("texcoord register");
                Write(in.dst, "saturate(" + TexcoordIn(in.dst.num) + ")");
                return true;
            }
            case 66: case 93: case 95: { // tex / texld(p/b) / texldd / texldl
                if (!pixel) return Fail("vertex texture fetch");
                if (major == 1) {
                    if (minor >= 4) { Write(in.dst, Sample(in.dst.num, S(0), "")); return true; } // texld rN, src
                    if (in.dst.num >= 8) return Fail("tex register");
                    TexcoordIn(in.dst.num);
                    t_regs.insert(in.dst.num);
                    Write(in.dst, Sample(in.dst.num, "t" + std::to_string(in.dst.num), ""));
                    return true;
                }
                if (in.nsrc < 2 || in.src[1].type != kBcSampler) return Fail("texld sampler operand");
                const uint32_t s = in.src[1].num;
                std::string pre = "{ const float4 _s0 = " + S(0) + "; ";
                std::string expr;
                if (in.op == 66 && in.control == 1) expr = Sample(s, "_s0 / _s0.w", "");             // texldp
                else if (in.op == 66 && in.control == 2) expr = Sample(s, "_s0", ", bias(_s0.w)");  // texldb
                else if (in.op == 95) expr = Sample(s, "_s0", ", level(_s0.w)");                    // texldl
                else if (in.op == 93) {                                                             // texldd
                    if (in.nsrc < 4) return Fail("texldd operands");
                    pre += "const float4 _s2 = " + S(2) + "; const float4 _s3 = " + S(3) + "; ";
                    const std::string grad[2] = {"_s2", "_s3"};
                    expr = Sample(s, "_s0", "", grad);
                } else expr = Sample(s, "_s0", "");
                Line(pre);
                ++indent;
                Write(in.dst, expr);
                --indent;
                Line("}");
                return true;
            }
            // ---- Flow control
            case 40: // if b# / if [!]p0.c
                if (in.src[0].type == kBcPredicate) Line("if ((" + PredExpr(in.src[0]) + ").x) {");
                else if (in.src[0].type == kBcConstBool) Line("if (" + BoolConst(in.src[0].num) + ") {");
                else return Fail("if operand type " + std::to_string(in.src[0].type));
                flow.push_back(0);
                ++indent;
                return true;
            case 41: { // ifc
                const char* cmp = BcCompare(in.control);
                if (!cmp) return Fail("ifc comparison");
                Line("if ((" + S(0) + ").x " + cmp + " (" + S(1) + ").x) {");
                flow.push_back(0);
                ++indent;
                return true;
            }
            case 42: // else
                if (flow.empty() || flow.back() != 0) return Fail("else without if");
                --indent;
                Line("} else {");
                ++indent;
                return true;
            case 43: // endif
                if (flow.empty() || flow.back() != 0) return Fail("endif without if");
                flow.pop_back();
                --indent;
                Line("}");
                return true;
            case 38: { // rep i#: count i#.x (D3D9 caps loop counts at 255)
                if (in.src[0].type != kBcConstInt) return Fail("rep operand");
                const std::string k = "_k" + std::to_string(next_loop++);
                Line("for (int " + k + " = 0, " + k + "n = clamp(" + IntConst(in.src[0].num) + ".x, 0, 255); " + k + " < " + k + "n; ++" + k + ") {");
                flow.push_back(1);
                ++indent;
                return true;
            }
            case 27: { // loop aL, i#: count .x, start .y, step .z
                if (in.src[1].type != kBcConstInt) return Fail("loop operand");
                uses_al = true;
                const std::string k = "_k" + std::to_string(next_loop++);
                Line("{ const int " + k + "s = aL; const int4 " + k + "i = " + IntConst(in.src[1].num) + "; aL = " + k + "i.y;");
                Line("for (int " + k + " = 0; " + k + " < clamp(" + k + "i.x, 0, 255); ++" + k + ", aL += " + k + "i.z) {");
                flow.push_back(2);
                ++indent;
                loop_saved.push_back(k + "s");
                return true;
            }
            case 39: // endrep
                if (flow.empty() || flow.back() != 1) return Fail("endrep without rep");
                flow.pop_back();
                --indent;
                Line("}");
                return true;
            case 29: // endloop
                if (flow.empty() || flow.back() != 2 || loop_saved.empty()) return Fail("endloop without loop");
                flow.pop_back();
                --indent;
                Line("} aL = " + loop_saved.back() + "; }");
                loop_saved.pop_back();
                return true;
            case 44: case 45: { // break / breakc
                bool in_loop = false;
                for (int f : flow) in_loop |= f != 0;
                if (!in_loop) return Fail("break outside a loop");
                if (in.op == 44) { Line("break;"); return true; }
                const char* cmp = BcCompare(in.control);
                if (!cmp) return Fail("breakc comparison");
                Line("if ((" + S(0) + ").x " + cmp + " (" + S(1) + ").x) break;");
                return true;
            }
            case 96: { // breakp [!]p0.c
                bool in_loop = false;
                for (int f : flow) in_loop |= f != 0;
                if (!in_loop) return Fail("breakp outside a loop");
                Line("if ((" + PredExpr(in.src[0]) + ").x) break;");
                return true;
            }
            case 28: // ret: end of main (subroutine bodies stop before their ret)
                if (!flow.empty()) return Fail("ret inside flow control");
                ended = true;
                return true;
            case 25: // call l#
                if (in.src[0].type != kBcLabel) return Fail("call operand");
                return Inline(in.src[0].num);
            case 26: { // callnz l#, b# / callnz l#, [!]p0.c
                if (in.nsrc < 2 || in.src[0].type != kBcLabel) return Fail("callnz operands");
                if (in.src[1].type == kBcPredicate) Line("if ((" + PredExpr(in.src[1]) + ").x) {");
                else if (in.src[1].type == kBcConstBool) Line("if (" + BoolConst(in.src[1].num) + ") {");
                else return Fail("callnz condition type " + std::to_string(in.src[1].type));
                ++indent;
                const bool ok = Inline(in.src[0].num);
                --indent;
                Line("}");
                return ok;
            }
            case 94: { // setp_<cmp> p0.mask, src0, src1: per component
                const char* cmp = BcCompare(in.control);
                if (!cmp) return Fail("setp comparison");
                if (in.dst.type != kBcPredicate || in.dst.num != 0) return Fail("setp destination");
                uses_p = true;
                const uint32_t mask = in.dst.mask ? in.dst.mask : 0xFu;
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
            // ---- ps_1_x bump environment / matrix texture ops ("texbem - ps", "texm3x3spec - ps", ...)
            case 67: case 68: { // texbem / texbeml tM, tN: tM = sample(M, tcM.uv + BUMPENVMAT(M) * tN.rg)
                if (!pixel || major != 1 || minor >= 4) return Fail("texbem outside ps_1_1..1_3");
                if (in.dst.type != kBcAddr || in.dst.num >= 8) return Fail("texbem register");
                const uint32_t m = in.dst.num;
                const std::string tc = TexcoordIn(m);
                t_regs.insert(m);
                // u' = u + M00 r + M10 g, v' = v + M01 r + M11 g (row 0 = M00, M01, M10, M11).
                Line("{ const float4 _s0 = " + S(0) + "; const float4 _be = " + BumpEnv(m, 0) + ";");
                ++indent;
                Line("const float4 _uv = float4(" + tc + ".x + _be.x * _s0.x + _be.z * _s0.y, " + tc + ".y + _be.y * _s0.x + _be.w * _s0.y, 0.0f, 0.0f);");
                std::string expr = Sample(m, "_uv", "");
                // texbeml: rgb *= tN.b * BUMPENVLSCALE(M) + BUMPENVLOFFSET(M).
                if (in.op == 68) expr = "(" + expr + ") * float4(float3(_s0.z * " + BumpEnv(m, 1) + ".x + " + BumpEnv(m, 1) + ".y), 1.0f)";
                Write(in.dst, expr);
                --indent;
                Line("}");
                return true;
            }
            case 89: { // bem rD.rg, src0, src1 (ps_1_4): rD = src0.rg + BUMPENVMAT(D) * src1.rg
                if (!pixel || major != 1 || minor < 4) return Fail("bem outside ps_1_4");
                if (in.dst.num >= 8) return Fail("bem register");
                Line("{ const float4 _s0 = " + S(0) + "; const float4 _s1 = " + S(1) + "; const float4 _be = " + BumpEnv(in.dst.num, 0) + ";");
                ++indent;
                Write(in.dst, "float4(_s0.x + _be.x * _s1.x + _be.z * _s1.y, _s0.y + _be.y * _s1.x + _be.w * _s1.y, 0.0f, 0.0f)");
                --indent;
                Line("}");
                return true;
            }
            case 71: case 73: { // texm3x2pad / texm3x3pad tM, tN: row = tcM.xyz . tN.rgb
                if (!pixel || major != 1 || minor >= 4) return Fail("texm3x*pad outside ps_1_1..1_3");
                if (in.dst.type != kBcAddr || in.dst.num >= 8) return Fail("texm3x*pad register");
                if (mpad.size() >= (in.op == 71 ? 1u : 2u)) return Fail("too many texm3x*pad rows");
                const std::string v = "_mp" + std::to_string(next_pad++);
                Line("const float " + v + " = dot(" + TexcoordIn(in.dst.num) + ".xyz, (" + S(0) + ").xyz);");
                mpad.push_back({v, in.dst.num});
                return true;
            }
            case 72: case 84: { // texm3x2tex / texm3x2depth tM, tN (after one texm3x2pad)
                if (!pixel || major != 1 || minor >= 4) return Fail("texm3x2 outside ps_1_1..1_3");
                if (in.dst.type != kBcAddr || in.dst.num >= 8) return Fail("texm3x2 register");
                if (mpad.size() != 1) return Fail("texm3x2 without its texm3x2pad");
                const uint32_t m = in.dst.num;
                const std::string row0 = mpad[0].first;
                mpad.clear();
                Line("{ const float _d1 = dot(" + TexcoordIn(m) + ".xyz, (" + S(0) + ").xyz);");
                ++indent;
                if (in.op == 72) {
                    t_regs.insert(m);
                    Write(in.dst, Sample(m, "float4(" + row0 + ", _d1, 0.0f, 0.0f)", ""));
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
            case 74: case 76: case 77: case 86: { // texm3x3tex / texm3x3spec / texm3x3vspec / texm3x3 (after two pads)
                if (!pixel || major != 1 || minor >= 4) return Fail("texm3x3 outside ps_1_1..1_3");
                if (in.dst.type != kBcAddr || in.dst.num >= 8) return Fail("texm3x3 register");
                if (mpad.size() != 2) return Fail("texm3x3 without its two texm3x3pad");
                const uint32_t m = in.dst.num;
                const auto rows = mpad;
                mpad.clear();
                Line("{ const float3 _n = float3(" + rows[0].first + ", " + rows[1].first + ", dot(" + TexcoordIn(m) + ".xyz, (" + S(0) + ").xyz));");
                ++indent;
                t_regs.insert(m);
                if (in.op == 86) {
                    Write(in.dst, "float4(_n, 1.0f)");
                } else {
                    std::string coord = "float4(_n, 0.0f)";
                    if (in.op != 74) {
                        // Eye ray: c# (texm3x3spec) or the w of the three texture coordinates
                        // (texm3x3vspec). R = 2 N (N.E) / (N.N) - E, with the D3D9 rcp (a zero
                        // normal gives -E, never NaN).
                        if (in.op == 76) Line("const float3 _e = (" + S(1) + ").xyz;");
                        else Line("const float3 _e = float3(" + TexcoordIn(rows[0].second) + ".w, " + TexcoordIn(rows[1].second) + ".w, " + TexcoordIn(m) + ".w);");
                        Line("const float3 _r = 2.0f * _n * (dot(_n, _e) * macky_rcp(dot(_n, _n))) - _e;");
                        coord = "float4(_r, 0.0f)";
                    }
                    // ps_1_x has no dcl: the 3D lookup is taken as a cube map (environment map).
                    // Open: a volume texture bound to that stage.
                    if (!(sampler_volume & (1u << m))) sampler_cube |= 1u << m;
                    Write(in.dst, Sample(m, coord, ""));
                }
                --indent;
                Line("}");
                return true;
            }
            default:
                return Fail("unsupported instruction opcode " + std::to_string(in.op));
        }
    }

    std::vector<std::string> loop_saved;
    bool ended = false;
};

} // namespace

uint64_t D3D9ShaderTranslator::HashBytecode(const uint32_t* tokens, size_t count) {
    uint64_t hash = 14695981039346656037ull;
    for (size_t i = 0; tokens && i < count; ++i) {
        uint32_t tok = tokens[i];
        for (int b = 0; b < 4; ++b) {
            hash ^= tok & 0xFFu;
            hash *= 1099511628211ull;
            tok >>= 8;
        }
        if (i > 0 && tokens[i] == 0x0000FFFFu) break; // D3DSIO_END
    }
    return hash;
}

TranslatedShader D3D9ShaderTranslator::TranslateBytecode(const uint32_t* t, size_t count, const std::string& entry_name) const {
    TranslatedShader res;
    res.entry_name = entry_name;
    if (!t || count < 2) {
        res.error = "empty shader bytecode";
        return res;
    }
    res.source_hash = HashBytecode(t, count);
    const uint32_t ver = t[0];
    res.version = ver;
    const bool pixel = (ver >> 16) == 0xFFFFu;
    if (!pixel && (ver >> 16) != 0xFFFEu) {
        res.error = "not a shader version token";
        return res;
    }
    const int major = static_cast<int>((ver >> 8) & 0xFFu), minor = static_cast<int>(ver & 0xFFu);
    const bool known = pixel ? ((major == 1 && minor >= 1 && minor <= 4) || (major == 2 && minor <= 1) || (major == 3 && minor == 0))
                             : ((major == 1 && minor == 1) || (major == 2 && minor <= 1) || (major == 3 && minor == 0));
    res.stage = pixel ? ShaderStage::Pixel : ShaderStage::Vertex;
    res.profile = std::string(pixel ? "ps_" : "vs_") + std::to_string(major) + "_" + (major == 2 && minor == 1 ? "x" : std::to_string(minor));
    if (!known) {
        res.error = "unsupported shader model " + res.profile;
        return res;
    }

    // ---- Parse (same walk as the reference rasterizer)
    std::vector<BcInstr> code;
    BcEmitter em;
    em.pixel = pixel;
    em.major = major;
    em.minor = minor;
    em.const_limit = pixel ? kMslPsFloatConsts : kMslVsFloatConsts;
    size_t i = 1;
    for (; i < count; ) {
        const uint32_t tok = t[i];
        const uint32_t op = tok & 0xFFFFu;
        if (op == 0xFFFFu) break;
        if (op == 0xFFFEu) { i += 1 + ((tok >> 16) & 0x7FFFu); continue; }
        const size_t len = major >= 2 ? ((tok >> 24) & 0xFu) : static_cast<size_t>(BcParamCount1x(op, pixel && minor >= 4));
        if (i + 1 + len > count) {
            res.error = "truncated shader bytecode";
            return res;
        }
        const uint32_t* p = &t[i + 1];
        BcInstr in;
        in.op = op;
        in.control = (tok >> 16) & 0xFFu;
        in.predicated = major >= 2 && (tok & 0x10000000u) != 0;
        in.raw = p;
        if (op == 31) { // dcl
            if (len < 2) { res.error = "dcl"; return res; }
            const uint32_t usage = p[0] & 0x1Fu, index = (p[0] >> 16) & 0xFu;
            const BcParam d = ReadBcParam(p[1]);
            if (d.type == kBcSampler) {
                const uint32_t tex_type = (p[0] >> 27) & 0xFu;
                // D3DSAMPLER_TEXTURE_TYPE: 2 = 2D, 3 = CUBE, 4 = VOLUME.
                if (d.num < 16) {
                    uint32_t& set = tex_type == 2u ? em.sampler_2d : tex_type == 3u ? em.sampler_cube
                                  : tex_type == 4u ? em.sampler_volume : em.sampler_other;
                    set |= 1u << d.num;
                }
            } else if (d.type == kBcInput && (!pixel || major >= 3)) {
                em.in_dcl[d.num] = {usage, index};
            } else if (d.type == kBcOutput && !pixel && major >= 3) {
                em.out_dcl[d.num] = {usage, index};
            }
            i += 1 + len;
            continue;
        }
        if (op == 81 || op == 48 || op == 47) { // def / defi / defb
            if (len < (op == 47 ? 2u : 5u)) { res.error = "def"; return res; }
            const BcParam d = ReadBcParam(p[0]);
            if (op == 81) {
                ShaderConstantDef def;
                def.reg_index = d.num;
                std::memcpy(def.value, p + 1, 16);
                res.default_constants.push_back(def);
            } else if (op == 48) {
                em.defi[d.num] = {static_cast<int32_t>(p[1]), static_cast<int32_t>(p[2]), static_cast<int32_t>(p[3]), static_cast<int32_t>(p[4])};
            } else {
                em.defb[d.num] = p[1];
            }
            i += 1 + len;
            continue;
        }
        size_t k = 0;
        if (!BcNoDst(op) && len > 0) {
            in.dst = ReadBcParam(p[k++]);
            in.has_dst = true;
            if (in.dst.relative && major >= 2 && k < len) { in.dst.relative = true; ++k; }
        }
        // Predicated instruction: the predicate token follows the destination (before the
        // sources), as the D3D9 runtime / wined3d sm1 reader lay it out.
        if (in.predicated && k < len) in.pred = ReadBcParam(p[k++]);
        while (k < len && in.nsrc < 4) {
            BcParam& s = in.src[in.nsrc++];
            s = ReadBcParam(p[k++]);
            if (s.relative && major >= 2 && k < len) {
                const BcParam r = ReadBcParam(p[k++]);
                s.rel_type = r.type;
                s.rel_comp = r.swizzle & 3u;
            }
        }
        code.push_back(in);
        i += 1 + len;
    }
    // ---- Subroutines: main runs up to the first label; each label l# runs up to its ret
    // (outside any if / rep / loop), and is inlined where it is called.
    size_t main_end = code.size();
    em.code = &code;
    for (size_t n = 0; n < code.size(); ++n) {
        if (code[n].op != 30) continue;
        main_end = std::min(main_end, n);
        if (code[n].src[0].type != kBcLabel) { em.Fail("label operand"); break; }
        BcEmitter::Label l;
        l.begin = n + 1;
        l.end = code.size();
        int depth = 0;
        for (size_t j = n + 1; j < code.size(); ++j) {
            const uint32_t o = code[j].op;
            if (o == 30) { l.end = j; break; }
            if (o == 40 || o == 41 || o == 38 || o == 27) ++depth;
            else if (o == 43 || o == 39 || o == 29) --depth;
            else if (o == 28) {
                if (depth == 0) { l.end = j; break; }
                l.ok = false;
            }
        }
        if (!em.labels.emplace(code[n].src[0].num, l).second) { em.Fail("duplicate label l" + std::to_string(code[n].src[0].num)); break; }
    }

    // ---- Body
    for (size_t n = 0; em.error.empty() && n < main_end; ++n) {
        if (em.ended) { em.Fail("instructions after ret"); break; }
        if (!em.Instr(code[n])) break;
    }
    if (em.error.empty() && !em.mpad.empty()) em.Fail("texm3x*pad without its texm3x* instruction");
    if (em.error.empty() && !em.flow.empty()) em.Fail("unterminated flow control");

    // ---- Interface (inputs / outputs) checks
    if (!pixel && major >= 3) {
        std::set<std::string> generic;
        for (const auto& [reg, u] : em.out_dcl) {
            if (reg >= 12) { em.Fail("output register"); break; }
            const std::string g = MslGenericVarying(u.first, u.second);
            const bool ok = u.first == 0 || (u.first == 10 && u.second < 2) || (u.first == 5 && u.second < 8) || u.first == 11 || !g.empty();
            if (!ok) { em.Fail("vs_3_0 output usage " + std::to_string(u.first) + "/" + std::to_string(u.second)); break; }
            if (!g.empty() && !generic.insert(g).second) { em.Fail("vs_3_0 output semantic declared twice: " + g); break; }
        }
    }
    if (pixel && major >= 3) {
        for (uint32_t reg : em.v_read) {
            auto it = em.in_dcl.find(reg);
            if (it == em.in_dcl.end()) continue; // undeclared: reads 0 like the reference rasterizer
            const auto u = it->second;
            if (u.first == 10 && u.second < 2) em.color_used[u.second] = true;
            else if (u.first == 5 && u.second < 8) em.texcoord_mask |= 1u << u.second;
            else if (!MslGenericVarying(u.first, u.second).empty()) continue;
            else { em.Fail("ps_3_0 input usage " + std::to_string(u.first) + "/" + std::to_string(u.second)); break; }
        }
    }
    if (!pixel && !em.in_dcl.empty() && em.in_dcl.rbegin()->first >= 16) em.Fail("input register");
    if (!em.error.empty()) {
        res.error = em.error;
        return res;
    }

    // ---- Interface for the backend
    for (uint32_t r : em.t_regs) em.texcoord_mask |= 1u << r; // ps_1_x t# start as the interpolated texcoords
    const uint32_t const_count = em.rel_const ? em.const_limit : (em.any_const ? em.max_const + 1 : 0);
    res.float_const_count = const_count;
    res.sampler_mask = em.sampler_mask;
    res.sampler_cube_mask = em.sampler_mask & em.sampler_cube;
    res.sampler_volume_mask = em.sampler_mask & em.sampler_volume;
    res.texcoord_mask = em.texcoord_mask;
    res.writes_depth = em.writes_depth;
    // ps_1_x writes r0; ps_2_0+ always has oC0 (zero when the shader never writes it).
    res.color_out_mask = pixel ? (major >= 2 ? (em.color_out | 1u) : 1u) : 0u;
    if (!pixel) {
        for (const auto& [reg, u] : em.in_dcl) res.inputs.push_back({reg, u.first, u.second});
    }

    // ---- MSL
    std::ostringstream msl;
    msl << "// " << res.profile << " (D3D9 bytecode hash " << std::hex << res.source_hash << std::dec << ")\n"
        << "#include <metal_stdlib>\nusing namespace metal;\n\n"
        << "struct MackyMisc { float4 viewport; int4 i[16]; uint b[16]; uint4 alpha_test;\n"
        << "                   float4 fog_color; float4 fog_params; uint4 fog_mode; float4 clip[6]; uint4 clip_enable;\n"
        << "                   float4 bump[16]; };\n";
    if (em.rel_const) {
        msl << "static inline float4 macky_c(constant float4* c, int n) { n = max(n, 0); return n < " << const_count
            << " ? c[n] : float4(0.0f); }\n";
    }
    msl << "static inline float4 macky_dz(float4 x) { return x.z != 0.0f ? x / x.z : x; }\n"
        << "static inline float4 macky_dw(float4 x) { return x.w != 0.0f ? x / x.w : x; }\n"
        << kMslD3D9Math;

    auto declare_common = [&](std::ostringstream& o) {
        for (uint32_t r : em.temps) o << "    float4 r" << r << " = float4(0.0f);\n";
        if (em.uses_a0) o << "    int4 a0 = int4(0);\n";
        if (em.uses_al || !em.loop_saved.empty()) o << "    int aL = 0;\n";
        if (em.uses_p) o << "    bool4 p0 = bool4(false);\n";
    };

    if (!pixel) {
        const bool has_in = !em.in_dcl.empty();
        if (has_in) {
            msl << "\nstruct MackyVsIn {\n";
            for (const auto& [reg, u] : em.in_dcl) {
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
        // vs_3_0 generic semantics (NORMAL, TANGENT, ...): one member per declared output.
        bool vs_psize = false;
        if (major >= 3) {
            for (const auto& [reg, u] : em.out_dcl) {
                const std::string g = MslGenericVarying(u.first, u.second);
                if (!g.empty()) msl << "    float4 " << g << ";\n";
                if (u.first == 4 && u.second == 0) vs_psize = true;
            }
        }
        const bool point_size = major < 3 ? em.writes_pts : vs_psize;
        if (point_size) msl << "    float point_size [[point_size]];\n";
        msl << "};\n\nvertex MackyVsOut " << entry_name << "(";
        if (has_in) msl << "MackyVsIn in [[stage_in]], ";
        msl << "constant float4* c [[buffer(" << kMslVsConstBuffer << ")]], constant MackyMisc& misc [[buffer(" << kMslVsMiscBuffer
            << ")]]) {\n";
        for (uint32_t r : em.v_read) {
            if (em.in_dcl.count(r)) msl << "    const float4 v" << r << " = float4(in.v" << r << ");\n";
            else msl << "    const float4 v" << r << " = float4(0.0f);\n";
        }
        declare_common(msl);
        if (major < 3) {
            msl << "    float4 oPos = float4(0.0f), oFog = float4(1.0f), oPts = float4(0.0f);\n"
                << "    float4 oD0 = float4(1.0f), oD1 = float4(0.0f);\n";
            for (int n = 0; n < 8; ++n) msl << "    float4 oT" << n << " = float4(0.0f);\n";
        } else {
            std::set<uint32_t> regs = em.outs;
            for (const auto& kv : em.out_dcl) regs.insert(kv.first);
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
            for (const auto& [reg, u] : em.out_dcl) {
                if (u.first == 0) msl << "    out.position = o" << reg << ";\n";
                else if (u.first == 10) msl << "    out.color" << u.second << " = o" << reg << ";\n";
                else if (u.first == 5) msl << "    out.tex" << u.second << " = o" << reg << ";\n";
                else if (u.first == 11) msl << "    out.fog = o" << reg << ".x;\n"; // D3DDECLUSAGE_FOG
                const std::string g = MslGenericVarying(u.first, u.second);
                if (!g.empty()) msl << "    out." << g << " = o" << reg << ";\n";
                if (u.first == 4 && u.second == 0) msl << "    out.point_size = clamp(o" << reg << ".x, 1.0f, 64.0f);\n";
            }
        }
        // oPts.x: point size, clamped to the D3DRS_POINTSIZE_MIN default (1.0) and
        // D3DCAPS9.MaxPointSize (64, x86_shims_dx.cpp). Open: non-default POINTSIZE_MIN / _MAX.
        if (major < 3 && point_size) msl << "    out.point_size = clamp(oPts.x, 1.0f, 64.0f);\n";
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
        if (major >= 3) {
            std::set<std::string> generic;
            for (uint32_t r : em.v_read) {
                auto it = em.in_dcl.find(r);
                if (it == em.in_dcl.end()) continue;
                const std::string g = MslGenericVarying(it->second.first, it->second.second);
                if (!g.empty() && generic.insert(g).second) msl << "    float4 " << g << ";\n";
            }
        }
        const bool ff_fog = major < 3; // ps_3_0 does its own fog; ps_1_x..2_x get the fixed-function one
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
        if (major >= 3) {
            for (uint32_t r : em.v_read) {
                auto it = em.in_dcl.find(r);
                if (it == em.in_dcl.end()) msl << "    const float4 v" << r << " = float4(0.0f);\n";
                else if (it->second.first == 10) msl << "    const float4 v" << r << " = in.color" << it->second.second << ";\n";
                else if (it->second.first != 5) msl << "    const float4 v" << r << " = in." << MslGenericVarying(it->second.first, it->second.second) << ";\n";
                else msl << "    const float4 v" << r << " = in.tex" << it->second.second << ";\n";
            }
        }
        for (uint32_t r : em.t_regs) msl << "    float4 t" << r << " = in.tex" << r << ";\n";
        if (major < 2) em.temps.insert(0);
        declare_common(msl);
        msl << "    float4 oC0 = float4(0.0f), oC1 = float4(0.0f), oC2 = float4(0.0f), oC3 = float4(0.0f);\n";
        if (em.writes_depth) msl << "    float oDepth = in.position.z;\n";
        msl << em.body.str();
        // Fixed-point targets clamp the output to 0..1; floating-point ones (MACKY_RT<n>_FLOAT,
        // set by the backend from the bound target's format) keep it. ps_1_x registers are
        // fixed point: r0 is clamped whatever the target.
        if (major >= 2) {
            msl << "#if defined(MACKY_RT0_FLOAT)\n    float4 col = oC0;\n#else\n    float4 col = saturate(oC0);\n#endif\n";
        } else {
            msl << "    float4 col = saturate(r0);\n";
        }
        msl << "    if (misc.alpha_test.x != 0u && !macky_alpha_pass(misc.alpha_test.y, round(saturate(col.w) * 255.0f), float(misc.alpha_test.z))) {\n"
            << "        discard_fragment();\n    }\n";
        if (ff_fog) {
            // D3DRS_FOGENABLE with ps_1_x..2_x: fog blended into oC0's rgb after the shader. Table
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
    res.msl_source = msl.str();
    res.success = true;
    return res;
}

} // namespace macky
