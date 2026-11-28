#include "macky/d3d9_shader_translator.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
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
            for (const auto& o : ops) {
                MapRegister(o, result.stage, used_inputs, used_texcoords, used_samplers, has_fog, has_pts);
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
            rhs = "normalize((" + s0 + ").xyz)";
        } else if (op == "frc" && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = "fract(" + MatchSwizzleToMask(s0, mask) + ")";
        } else if (op == "abs" && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = "abs(" + MatchSwizzleToMask(s0, mask) + ")";
        } else if (op == "rsq" && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = "float4(rsqrt(abs((" + s0 + ").x)))";
        } else if (op == "rcp" && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = "float4(1.0f / (" + s0 + ").x)";
        } else if ((op == "logp" || op == "log") && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = "float4(log2(abs((" + s0 + ").x)))";
        } else if ((op == "expp" || op == "exp") && ops.size() == 2) {
            const std::string s0 = map(ops[1]);
            rhs = "float4(exp2((" + s0 + ").x))";
        } else if (op == "pow" && ops.size() == 3) {
            const std::string s0 = map(ops[1]);
            const std::string s1 = map(ops[2]);
            rhs = "float4(pow(abs((" + s0 + ").x), (" + s1 + ").x))";
        } else if (op == "texld" && ops.size() == 3) {
            const std::string coord = map(ops[1]);
            const std::string samp_idx = map(ops[2]);
            rhs = "tex" + samp_idx + ".sample(smp" + samp_idx + ", (" + coord + ").xy)";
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
    msl << "#include <metal_stdlib>\nusing namespace metal;\n\n";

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
            msl << ",\n    texture2d<float> tex" << s << " [[texture(" << s << ")]],\n"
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

} // namespace macky
