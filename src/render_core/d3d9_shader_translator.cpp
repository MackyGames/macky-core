#include "macky/d3d9_shader_translator.hpp"
#include "macky/shader_ir.hpp"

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

const char* D3D9ShaderTranslator::MslMathPrelude() { return ir::MslMathPrelude(); }

namespace {
ir::IrSemantic UsageSemantic(uint32_t usage);
} // namespace

std::string MslGenericVarying(uint32_t usage, uint32_t usage_index) {
    // Only the generic D3DDECLUSAGE values have a name (D3DDECLUSAGE_COLOR, ... map to fixed members).
    if (usage > 8 || usage == 0 || usage == 5) return std::string();
    return ir::MslGenericVaryingName(UsageSemantic(usage), usage_index);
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
    msl << "#include <metal_stdlib>\nusing namespace metal;\n\n" << ir::MslMathPrelude() << "\n";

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

// Names for the shader-failure log (D3DSHADER_PARAM_REGISTER_TYPE and D3DSHADER_INSTRUCTION_OPCODE_TYPE).
const char* RegTypeName(uint32_t t) {
    switch (t) {
        case kBcTemp: return "r"; case kBcInput: return "v"; case kBcConst: return "c"; case kBcAddr: return "a0/t";
        case kBcRastOut: return "oPos/oFog/oPts"; case kBcAttrOut: return "oD"; case kBcOutput: return "o/oT";
        case kBcConstInt: return "i"; case kBcColorOut: return "oC"; case kBcDepthOut: return "oDepth";
        case kBcSampler: return "s"; case kBcConstBool: return "b"; case kBcLoop: return "aL";
        case kBcMisc: return "vPos/vFace"; case kBcLabel: return "l"; case kBcPredicate: return "p0";
        default: return "?";
    }
}

const char* OpcodeName(uint32_t op) {
    static const char* const kNames[] = {
        "nop", "mov", "add", "sub", "mad", "mul", "rcp", "rsq", "dp3", "dp4", "min", "max", "slt", "sge", "exp", "log",
        "lit", "dst", "lrp", "frc", "m4x4", "m4x3", "m3x4", "m3x3", "m3x2", "call", "callnz", "loop", "ret", "endloop",
        "label", "dcl", "pow", "crs", "sgn", "abs", "nrm", "sincos", "rep", "endrep", "if", "ifc", "else", "endif",
        "break", "breakc", "mova", "defb", "defi", "?49", "?50", "?51", "?52", "?53", "?54", "?55", "?56", "?57", "?58",
        "?59", "?60", "?61", "?62", "?63", "texcoord/texcrd", "texkill", "tex/texld", "texbem", "texbeml", "texreg2ar",
        "texreg2gb", "texm3x2pad", "texm3x2tex", "texm3x3pad", "texm3x3tex", "?75", "texm3x3spec", "texm3x3vspec",
        "expp", "logp", "cnd", "def", "texreg2rgb", "texdp3tex", "texm3x2depth", "texdp3", "texm3x3", "texdepth",
        "cmp", "bem", "dp2add", "dsx", "dsy", "texldd", "setp", "texldl", "breakp",
    };
    if (op < sizeof(kNames) / sizeof(kNames[0])) return kNames[op];
    return op == 0xFFFD ? "phase" : "?";
}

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

// D3DDECLUSAGE -> IR semantic.
ir::IrSemantic UsageSemantic(uint32_t usage) {
    switch (usage) {
        case 0: return ir::IrSemantic::Position;
        case 1: return ir::IrSemantic::BlendWeight;
        case 2: return ir::IrSemantic::BlendIndices;
        case 3: return ir::IrSemantic::Normal;
        case 4: return ir::IrSemantic::PointSize;
        case 5: return ir::IrSemantic::TexCoord;
        case 6: return ir::IrSemantic::Tangent;
        case 7: return ir::IrSemantic::Binormal;
        case 8: return ir::IrSemantic::TessFactor;
        case 9: return ir::IrSemantic::PositionT;
        case 10: return ir::IrSemantic::Color;
        case 11: return ir::IrSemantic::Fog;
        case 12: return ir::IrSemantic::Depth;
        case 13: return ir::IrSemantic::Sample;
        default: return ir::IrSemantic::Generic;
    }
}

// D3DSHADER_COMPARISON -> IR condition (Always when invalid).
ir::IrCond CompareCond(uint32_t control) {
    switch (control) {
        case 1: return ir::IrCond::Gt; case 2: return ir::IrCond::Eq; case 3: return ir::IrCond::Ge;
        case 4: return ir::IrCond::Lt; case 5: return ir::IrCond::Ne; case 6: return ir::IrCond::Le;
        default: return ir::IrCond::Always;
    }
}

// IR output registers of the interfaces without output dcl (vs_1_1..2_x, every pixel shader):
// the backend names them after the IrIoDecl semantic the frontend gives each one.
constexpr uint32_t kOutTex0 = 0, kOutColor0 = 8, kOutPos = 10, kOutFog = 11, kOutPts = 12; // vertex
constexpr uint32_t kOutPsColor0 = 0, kOutPsDepth = 4;                                     // pixel

ir::IrOperand Reg(ir::IrRegFile file, uint32_t index) {
    ir::IrOperand o;
    o.file = file;
    o.index = index;
    return o;
}

// D3D9 bytecode -> macky::ir. Validates what the MSL backend cannot express (register types and
// ranges per shader model, opcodes outside their model) with the same rules the translator
// applied while emitting, and only for instructions that are reached: main and the subroutines
// it calls, as before (an uncalled label is never translated).
struct Frontend {
    bool pixel = false;
    int major = 0, minor = 0;
    uint32_t const_limit = 0;
    std::string error;
    std::set<uint32_t> ps3_reads; // ps_3_0 v# read (checked against their dcl usage)
    uint32_t temp_count = 0;

    bool Fail(const std::string& e) {
        if (error.empty()) error = e;
        return false;
    }

    void Temp(uint32_t n) { temp_count = std::max(temp_count, n + 1); }

    // Register of a source, before swizzle and modifier.
    bool Base(const BcParam& p, ir::IrOperand* o) {
        const std::string n = std::to_string(p.num);
        // Relative addressing: constants (all models) and, in vs_3_0, the inputs v[a0.x + n] / v[aL + n]
        // (D3DSPR_INPUT with D3DSHADER_ADDRMODE_RELATIVE: "Relative addressing of input registers is
        // supported in vs_3_0", Direct3D 9 "Registers - vs_3_0"). Anything else stays unsupported.
        if (p.relative && p.type != kBcConst && !(p.type == kBcInput && !pixel && major >= 3))
            return Fail("relative addressing of register type " + std::to_string(p.type) + " (" + RegTypeName(p.type) + ")" +
                        (p.type == kBcInput ? " in a pixel shader or before vs_3_0" : ""));
        switch (p.type) {
            case kBcTemp:
                if (p.num >= 32) break;
                Temp(p.num);
                *o = Reg(ir::IrRegFile::Temp, p.num);
                return true;
            case kBcInput:
                if (p.num >= 16) break;
                if (pixel && major < 3 && p.num >= 2) break;
                if (pixel && major >= 3) ps3_reads.insert(p.num);
                *o = Reg(ir::IrRegFile::Input, p.num);
                if (p.relative) {
                    o->relative = true;
                    o->rel_file = p.rel_type == kBcLoop ? ir::IrRegFile::Loop : ir::IrRegFile::Address;
                    o->rel_component = static_cast<uint8_t>(p.rel_comp & 3u);
                }
                return true;
            case kBcConst:
                if (p.relative) {
                    *o = Reg(ir::IrRegFile::ConstFloat, p.num);
                    o->relative = true;
                    o->rel_file = p.rel_type == kBcLoop ? ir::IrRegFile::Loop : ir::IrRegFile::Address;
                    o->rel_component = static_cast<uint8_t>(p.rel_comp & 3u);
                    return true;
                }
                if (p.num >= const_limit) break;
                *o = Reg(ir::IrRegFile::ConstFloat, p.num);
                return true;
            case kBcAddr:
                if (!pixel) { *o = Reg(ir::IrRegFile::Address, 0); return true; }
                if (p.num >= 8) break;
                *o = Reg(ir::IrRegFile::TexCoord, p.num);
                return true;
            case kBcRastOut:
                if (!pixel && major < 3 && p.num == 0) { *o = Reg(ir::IrRegFile::Output, kOutPos); return true; }
                break;
            case kBcAttrOut:
                // vs_3_0 has no oD#: rejected here (the translator used to emit an undeclared
                // oD# and fail later, in the Metal compiler).
                if (!pixel && major < 3 && p.num < 2) { *o = Reg(ir::IrRegFile::Output, kOutColor0 + p.num); return true; }
                break;
            case kBcOutput:
                if (pixel) break;
                if (major >= 3) { if (p.num >= 12) break; *o = Reg(ir::IrRegFile::Output, p.num); return true; }
                if (p.num < 8) { *o = Reg(ir::IrRegFile::Output, kOutTex0 + p.num); return true; }
                break;
            case kBcColorOut:
                if (pixel && p.num < 4) { *o = Reg(ir::IrRegFile::Output, kOutPsColor0 + p.num); return true; }
                break;
            case kBcConstInt:
                if (p.num < 16) { *o = Reg(ir::IrRegFile::ConstInt, p.num); return true; }
                break;
            case kBcConstBool:
                if (p.num < 16) { *o = Reg(ir::IrRegFile::ConstBool, p.num); return true; }
                break;
            case kBcLoop:
                *o = Reg(ir::IrRegFile::Loop, 0);
                return true;
            case kBcMisc:
                if (pixel && p.num < 2) { *o = Reg(ir::IrRegFile::SysValue, p.num); return true; } // vPos / vFace
                break;
            default:
                break;
        }
        return Fail("source register " + std::string(RegTypeName(p.type)) + n + " (type " + std::to_string(p.type) + ") out of range or unsupported");
    }

    static void Swizzle(const BcParam& p, ir::IrOperand* o) {
        for (int c = 0; c < 4; ++c) o->swizzle[static_cast<size_t>(c)] = static_cast<uint8_t>((p.swizzle >> (2 * c)) & 3u);
    }

    // D3DSHADER_PARAM_SRCMOD_TYPE.
    bool Modifier(uint32_t mod, ir::IrOperand* o) {
        using M = ir::IrSrcMod;
        static const struct { M mod; bool neg, abs; } kMods[14] = {
            {M::None, false, false}, {M::None, true, false}, {M::Bias, false, false}, {M::Bias, true, false},
            {M::Bx2, false, false},  {M::Bx2, true, false},  {M::Comp, false, false}, {M::X2, false, false},
            {M::X2, true, false},    {M::Dz, false, false},  {M::Dw, false, false},   {M::None, false, true},
            {M::None, true, true},   {M::Not, false, false},
        };
        if (mod >= 14) return Fail("source modifier " + std::to_string(mod));
        o->mod = kMods[mod].mod;
        o->negate = kMods[mod].neg;
        o->abs = kMods[mod].abs;
        return true;
    }

    bool Src(const BcParam& p, ir::IrOperand* o) {
        if (!Base(p, o)) return false;
        Swizzle(p, o);
        return Modifier(p.mod, o);
    }

    // p0 with its swizzle; D3DSPSM_NOT (13) is the only modifier a predicate takes.
    bool Pred(const BcParam& p, ir::IrOperand* o) {
        if (p.type != kBcPredicate || p.num != 0) return Fail("predicate register type " + std::to_string(p.type));
        *o = Reg(ir::IrRegFile::Predicate, 0);
        Swizzle(p, o);
        if (p.mod == 13) o->mod = ir::IrSrcMod::Not;
        else if (p.mod != 0) return Fail("predicate modifier " + std::to_string(p.mod));
        return true;
    }

    bool Dst(const BcParam& d, ir::IrInstruction* out) {
        // vs_3_0 only: o[a0.x + n] / o[aL + n] ("Relative addressing of output registers is supported in
        // vs_3_0", Direct3D 9 "Registers - vs_3_0"). Every other relative destination stays unsupported.
        if (d.relative && (pixel || major < 3 || d.type != kBcOutput)) return Fail("relative destination");
        ir::IrOperand& o = out->dst;
        const std::string n = std::to_string(d.num);
        bool ok = false;
        switch (d.type) {
            case kBcTemp: if (d.num < 32) { Temp(d.num); o = Reg(ir::IrRegFile::Temp, d.num); ok = true; } break;
            case kBcAddr:
                if (!pixel) { o = Reg(ir::IrRegFile::Address, 0); ok = true; }
                else if (major < 2 && d.num < 8) { o = Reg(ir::IrRegFile::TexCoord, d.num); ok = true; }
                break;
            case kBcRastOut: // oPos, oFog, oPts (D3DSRO_*)
                if (!pixel && major < 3 && d.num < 3) {
                    o = Reg(ir::IrRegFile::Output, d.num == 0 ? kOutPos : (d.num == 1 ? kOutFog : kOutPts));
                    ok = true;
                }
                break;
            case kBcAttrOut: if (!pixel && major < 3 && d.num < 2) { o = Reg(ir::IrRegFile::Output, kOutColor0 + d.num); ok = true; } break;
            case kBcOutput:
                if (pixel) break;
                if (major >= 3 && d.num < 12) { o = Reg(ir::IrRegFile::Output, d.num); ok = true; }
                else if (major < 3 && d.num < 8) { o = Reg(ir::IrRegFile::Output, kOutTex0 + d.num); ok = true; }
                break;
            case kBcColorOut: if (pixel && d.num < 4) { o = Reg(ir::IrRegFile::Output, kOutPsColor0 + d.num); ok = true; } break;
            case kBcDepthOut: if (pixel) { o = Reg(ir::IrRegFile::Output, kOutPsDepth); ok = true; } break;
            default: break;
        }
        if (!ok) return Fail("destination register " + std::string(RegTypeName(d.type)) + n + " (type " + std::to_string(d.type) + ") out of range or unsupported");
        o.write_mask = static_cast<uint8_t>(d.mask ? d.mask : 0xFu);
        if (d.relative) {
            o.relative = true;
            o.rel_file = d.rel_type == kBcLoop ? ir::IrRegFile::Loop : ir::IrRegFile::Address;
            o.rel_component = static_cast<uint8_t>(d.rel_comp & 3u);
        }
        out->saturate = (d.result_mod & 1u) != 0;
        out->shift = static_cast<int8_t>(d.shift);
        return true;
    }

    // Sources 0..n-1 (the ones the instruction reads; extra operands are never looked at).
    bool Srcs(const BcInstr& in, int n, ir::IrInstruction* out) {
        for (int i = 0; i < n; ++i) {
            if (!Src(in.src[i], &out->src[static_cast<size_t>(i)])) return false;
        }
        out->src_count = static_cast<uint8_t>(std::max<int>(out->src_count, n));
        return true;
    }

    // dst = op(src0..n-1).
    bool Alu(const BcInstr& in, ir::IrOp op, int n, ir::IrInstruction* out) {
        out->op = op;
        return Srcs(in, n, out) && Dst(in.dst, out);
    }

    bool Ps1(const char* what, bool ps14) {
        if (!pixel || major != 1 || (ps14 ? minor < 4 : minor >= 4)) return Fail(std::string(what) + (ps14 ? " outside ps_1_4" : " outside ps_1_1..1_3"));
        return true;
    }

    // Texture register tN of a ps_1_1..1_3 matrix / bump op (its destination).
    bool TexDst(const BcInstr& in, const char* what, bool write, ir::IrInstruction* out) {
        if (in.dst.type != kBcAddr || in.dst.num >= 8) return Fail(std::string(what) + " register");
        if (write) return Dst(in.dst, out);
        out->dst = Reg(ir::IrRegFile::TexCoord, in.dst.num);
        return true;
    }

    // Lowers one reached instruction. `*emit` is false for no-ops (nop, phase).
    bool Convert(const BcInstr& in, ir::IrInstruction* out, bool* emit) {
        *emit = true;
        *out = ir::IrInstruction{};
        using Op = ir::IrOp;
        if (in.predicated) {
            switch (in.op) {
                case 44: case 45: case 25: case 26: break; // (p0.c) break / breakc / call / callnz
                case 27: case 29: case 38: case 39: case 40: case 41: case 42: case 43: case 28: case 30: case 96:
                    return Fail("predicated flow control opcode " + std::to_string(in.op));
                default:
                    if (!in.has_dst) return Fail("predicated opcode " + std::to_string(in.op));
                    break;
            }
            out->predicated = true;
            if (!Pred(in.pred, &out->predicate)) return false;
        }
        switch (in.op) {
            case 0: case 0xFFFD: *emit = false; return true; // nop / phase
            case 1: case 46: return Alu(in, Op::Mov, 1, out); // mov / mova
            case 2: return Alu(in, Op::Add, 2, out);
            case 3: return Alu(in, Op::Sub, 2, out);
            case 4: return Alu(in, Op::Mad, 3, out);
            case 5: return Alu(in, Op::Mul, 2, out);
            case 6: return Alu(in, Op::Rcp, 1, out);
            case 7: return Alu(in, Op::Rsq, 1, out);
            case 8: return Alu(in, Op::Dp3, 2, out);
            case 9: return Alu(in, Op::Dp4, 2, out);
            case 10: return Alu(in, Op::Min, 2, out);
            case 11: return Alu(in, Op::Max, 2, out);
            case 12: return Alu(in, Op::Slt, 2, out);
            case 13: return Alu(in, Op::Sge, 2, out);
            case 14: return Alu(in, Op::Exp, 1, out);
            case 78: return Alu(in, Op::ExpP, 1, out);
            case 15: case 79: return Alu(in, Op::Log, 1, out); // log / logp
            case 16: return Alu(in, Op::Lit, 1, out);
            case 17: return Alu(in, Op::Dst, 2, out);
            case 18: return Alu(in, Op::Lrp, 3, out);
            case 19: return Alu(in, Op::Frac, 1, out);
            case 20: case 21: case 22: case 23: case 24: { // m4x4 m4x3 m3x4 m3x3 m3x2: src1 = first row
                static const Op kOps[5] = {Op::M4x4, Op::M4x3, Op::M3x4, Op::M3x3, Op::M3x2};
                out->op = kOps[in.op - 20];
                const int rows = (in.op == 20 || in.op == 22) ? 4 : (in.op == 24 ? 2 : 3);
                if (!Srcs(in, 2, out)) return false;
                for (int k = 1; k < rows; ++k) { // every row must be a valid register
                    BcParam row = in.src[1];
                    row.num += static_cast<uint32_t>(k);
                    ir::IrOperand unused;
                    if (!Src(row, &unused)) return false;
                }
                return Dst(in.dst, out);
            }
            case 32: return Alu(in, Op::Pow, 2, out);
            case 33: return Alu(in, Op::Crs, 2, out);
            case 34: return Alu(in, Op::Sgn, 1, out);
            case 35: return Alu(in, Op::Abs, 1, out);
            case 36: return Alu(in, Op::Nrm, 1, out);
            case 37: return Alu(in, Op::SinCos, 1, out);
            case 80: return Alu(in, Op::Cnd, 3, out);
            case 88: return Alu(in, Op::Cmp, 3, out);
            case 90: return Alu(in, Op::Dp2Add, 3, out);
            case 91: case 92:
                if (!pixel) return Fail("dsx/dsy in a vertex shader");
                return Alu(in, in.op == 91 ? Op::Dsx : Op::Dsy, 1, out);
            case 65: // texkill: the register named by the destination token, as a source
                if (!pixel || !in.has_dst) return Fail("texkill");
                out->op = Op::Discard;
                out->src_count = 1;
                return Base(in.dst, &out->src[0]);
            case 64: // texcoord tN (ps_1_1-1_3, saturated) / texcrd rN, src (ps_1_4)
                if (!pixel || major != 1) return Fail("texcoord");
                if (minor >= 4) return Alu(in, Op::Mov, 1, out);
                if (in.dst.num >= 8) return Fail("texcoord register");
                out->op = Op::TexCoord;
                return Dst(in.dst, out);
            case 66: case 93: case 95: { // tex / texld(p/b) / texldd / texldl
                if (!pixel) return Fail("vertex texture fetch");
                if (major == 1) {
                    out->op = Op::TexSample;
                    out->sampler = in.dst.num;
                    if (minor >= 4) return Alu(in, Op::TexSample, 1, out); // texld rN, src
                    if (in.dst.num >= 8) return Fail("tex register");
                    out->src[0] = Reg(ir::IrRegFile::TexCoord, in.dst.num); // tex tN: samples with tN
                    out->src_count = 1;
                    return Dst(in.dst, out);
                }
                if (in.nsrc < 2 || in.src[1].type != kBcSampler) return Fail("texld sampler operand");
                out->sampler = in.src[1].num;
                if (in.op == 66 && in.control == 1) out->op = Op::TexSampleProj;      // texldp
                else if (in.op == 66 && in.control == 2) out->op = Op::TexSampleBias; // texldb
                else if (in.op == 95) out->op = Op::TexSampleLod;                     // texldl
                else if (in.op == 93) out->op = Op::TexSampleGrad;                    // texldd
                else out->op = Op::TexSample;
                if (!Src(in.src[0], &out->src[0])) return false;
                out->src[1] = Reg(ir::IrRegFile::Sampler, in.src[1].num);
                out->src_count = 2;
                if (out->op == Op::TexSampleGrad) {
                    if (in.nsrc < 4) return Fail("texldd operands");
                    if (!Src(in.src[2], &out->src[2]) || !Src(in.src[3], &out->src[3])) return false;
                    out->src_count = 4;
                }
                return Dst(in.dst, out);
            }
            // ---- Flow control
            case 40: // if b# / if [!]p0.c
                out->op = Op::If;
                out->cond = ir::IrCond::NonZero;
                out->src_count = 1;
                if (in.src[0].type == kBcPredicate) return Pred(in.src[0], &out->src[0]);
                if (in.src[0].type == kBcConstBool) { out->src[0] = Reg(ir::IrRegFile::ConstBool, in.src[0].num); return true; }
                return Fail("if operand type " + std::to_string(in.src[0].type));
            case 41: // ifc
                out->op = Op::If;
                out->cond = CompareCond(in.control);
                if (out->cond == ir::IrCond::Always) return Fail("ifc comparison");
                return Srcs(in, 2, out);
            case 42: out->op = Op::Else; return true;
            case 43: out->op = Op::EndIf; return true;
            case 38: // rep i#
                if (in.src[0].type != kBcConstInt) return Fail("rep operand");
                out->op = Op::Rep;
                out->src[0] = Reg(ir::IrRegFile::ConstInt, in.src[0].num);
                out->src_count = 1;
                return true;
            case 27: // loop aL, i#
                if (in.src[1].type != kBcConstInt) return Fail("loop operand");
                out->op = Op::Loop;
                out->src[0] = Reg(ir::IrRegFile::Loop, 0);
                out->src[1] = Reg(ir::IrRegFile::ConstInt, in.src[1].num);
                out->src_count = 2;
                return true;
            case 39: out->op = Op::EndRep; return true;
            case 29: out->op = Op::EndLoop; return true;
            case 44: out->op = Op::Break; return true;
            case 45: // breakc
                out->op = Op::Break;
                out->cond = CompareCond(in.control);
                if (out->cond == ir::IrCond::Always) return Fail("breakc comparison");
                return Srcs(in, 2, out);
            case 96: // breakp [!]p0.c
                out->op = Op::Break;
                out->cond = ir::IrCond::NonZero;
                out->src_count = 1;
                return Pred(in.src[0], &out->src[0]);
            case 28: out->op = Op::Ret; return true;
            case 25: // call l#
                if (in.src[0].type != kBcLabel) return Fail("call operand");
                out->op = Op::Call;
                out->src[0] = Reg(ir::IrRegFile::Label, in.src[0].num);
                out->src_count = 1;
                return true;
            case 26: // callnz l#, b# / callnz l#, [!]p0.c
                if (in.nsrc < 2 || in.src[0].type != kBcLabel) return Fail("callnz operands");
                out->op = Op::CallNZ;
                out->src[0] = Reg(ir::IrRegFile::Label, in.src[0].num);
                out->src_count = 2;
                if (in.src[1].type == kBcPredicate) return Pred(in.src[1], &out->src[1]);
                if (in.src[1].type == kBcConstBool) { out->src[1] = Reg(ir::IrRegFile::ConstBool, in.src[1].num); return true; }
                return Fail("callnz condition type " + std::to_string(in.src[1].type));
            case 94: // setp_<cmp> p0.mask, src0, src1
                out->op = Op::Setp;
                out->cond = CompareCond(in.control);
                if (out->cond == ir::IrCond::Always) return Fail("setp comparison");
                if (in.dst.type != kBcPredicate || in.dst.num != 0) return Fail("setp destination");
                out->dst = Reg(ir::IrRegFile::Predicate, 0);
                out->dst.write_mask = static_cast<uint8_t>(in.dst.mask ? in.dst.mask : 0xFu);
                return Srcs(in, 2, out);
            // ---- ps_1_x bump environment / matrix texture ops
            case 67: case 68: // texbem / texbeml tM, tN
                out->op = in.op == 67 ? Op::TexBem : Op::TexBemL;
                return Ps1("texbem", false) && TexDst(in, "texbem", true, out) && Srcs(in, 1, out);
            case 89: // bem rD.rg, src0, src1 (ps_1_4)
                if (!Ps1("bem", true)) return false;
                if (in.dst.num >= 8) return Fail("bem register");
                return Alu(in, Op::Bem, 2, out);
            case 71: case 73: // texm3x2pad / texm3x3pad tM, tN
                out->op = in.op == 71 ? Op::TexM3x2Pad : Op::TexM3x3Pad;
                return Ps1("texm3x*pad", false) && TexDst(in, "texm3x*pad", false, out) && Srcs(in, 1, out);
            case 72: case 84: // texm3x2tex / texm3x2depth tM, tN
                if (!Ps1("texm3x2", false)) return false;
                if (in.op == 84 && minor < 3) return Fail("texm3x2depth before ps_1_3");
                out->op = in.op == 72 ? Op::TexM3x2Tex : Op::TexM3x2Depth;
                return TexDst(in, "texm3x2", in.op == 72, out) && Srcs(in, 1, out);
            case 74: case 76: case 77: case 86: // texm3x3tex / texm3x3spec / texm3x3vspec / texm3x3
                if (!Ps1("texm3x3", false)) return false;
                out->op = in.op == 74 ? Op::TexM3x3Tex : in.op == 76 ? Op::TexM3x3Spec : in.op == 77 ? Op::TexM3x3VSpec : Op::TexM3x3;
                return TexDst(in, "texm3x3", true, out) && Srcs(in, in.op == 76 ? 2 : 1, out);
            default:
                return Fail("unsupported instruction opcode " + std::to_string(in.op));
        }
    }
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
    return TranslateBytecodeImpl(t, count, entry_name, nullptr, true);
}

bool D3D9ShaderTranslator::LowerBytecode(const uint32_t* tokens, size_t count, ir::IrProgram* program, TranslatedShader* info,
                                         uint32_t vs_float_consts) const {
    TranslatedShader res = TranslateBytecodeImpl(tokens, count, "shader_main", program, false,
                                                 std::clamp(vs_float_consts, kMslVsFloatConsts, kSwvpVsFloatConsts));
    if (info) *info = res;
    return res.success;
}

TranslatedShader D3D9ShaderTranslator::TranslateBytecodeImpl(const uint32_t* t, size_t count, const std::string& entry_name,
                                                             ir::IrProgram* ir_out, bool emit_msl, uint32_t vs_float_consts) const {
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
    ir::IrProgram prog;
    prog.stage = pixel ? ir::ShaderStage::Fragment : ir::ShaderStage::Vertex;
    prog.source_version = ver;
    prog.model_major = static_cast<uint8_t>(major);
    prog.model_minor = static_cast<uint8_t>(minor);
    prog.float_const_count = pixel ? kMslPsFloatConsts : vs_float_consts;
    std::vector<BcInstr> code;
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> in_dcl, out_dcl; // reg -> D3DDECLUSAGE, index
    std::map<uint32_t, ir::SamplerDim> samplers;
    uint32_t sampler_bits[3] = {0, 0, 0}; // dcl_2d / dcl_cube / dcl_volume
    Frontend fe;
    fe.pixel = pixel;
    fe.major = major;
    fe.minor = minor;
    fe.const_limit = prog.float_const_count;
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
                // D3DSAMPLER_TEXTURE_TYPE: 2 = 2D, 3 = CUBE, 4 = VOLUME (others: unsupported).
                if (d.num < 16 && tex_type >= 2u && tex_type <= 4u) sampler_bits[tex_type - 2u] |= 1u << d.num;
            } else if (d.type == kBcInput && (!pixel || major >= 3)) {
                in_dcl[d.num] = {usage, index};
            } else if (d.type == kBcOutput && !pixel && major >= 3) {
                out_dcl[d.num] = {usage, index};
            }
            i += 1 + len;
            continue;
        }
        if (op == 81 || op == 48 || op == 47) { // def / defi / defb
            if (len < (op == 47 ? 2u : 5u)) { res.error = "def"; return res; }
            const BcParam d = ReadBcParam(p[0]);
            ir::IrConstDef c;
            c.index = d.num;
            if (op == 81) {
                ShaderConstantDef def;
                def.reg_index = d.num;
                std::memcpy(def.value, p + 1, 16);
                res.default_constants.push_back(def);
                c.file = ir::IrRegFile::ConstFloat;
                for (int k = 0; k < 4; ++k) c.bits[static_cast<size_t>(k)] = p[1 + k];
            } else if (op == 48) {
                c.file = ir::IrRegFile::ConstInt;
                for (int k = 0; k < 4; ++k) c.bits[static_cast<size_t>(k)] = p[1 + k];
            } else {
                c.file = ir::IrRegFile::ConstBool;
                c.bits[0] = p[1];
            }
            prog.constants.push_back(c);
            i += 1 + len;
            continue;
        }
        size_t k = 0;
        if (!BcNoDst(op) && len > 0) {
            in.dst = ReadBcParam(p[k++]);
            in.has_dst = true;
            if (in.dst.relative && major >= 2 && k < len) {
                const BcParam r = ReadBcParam(p[k++]);
                in.dst.rel_type = r.type;
                in.dst.rel_comp = r.swizzle & 3u;
            }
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
    // (outside any if / rep / loop). Only main and the labels it reaches are translated.
    struct Label { size_t at = 0, begin = 0, end = 0; bool ok = true; };
    std::map<uint32_t, Label> labels;
    size_t main_end = code.size();
    for (size_t n = 0; n < code.size(); ++n) {
        if (code[n].op != 30) continue;
        main_end = std::min(main_end, n);
        if (code[n].src[0].type != kBcLabel) { res.error = "label operand"; return res; }
        Label l;
        l.at = n;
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
        if (!labels.emplace(code[n].src[0].num, l).second) { res.error = "duplicate label l" + std::to_string(code[n].src[0].num); return res; }
    }
    std::set<uint32_t> reached;
    std::vector<std::pair<size_t, size_t>> pending = {{0, main_end}};
    while (!pending.empty()) {
        const auto [b, e] = pending.back();
        pending.pop_back();
        for (size_t n = b; n < e; ++n) {
            if ((code[n].op != 25 && code[n].op != 26) || code[n].src[0].type != kBcLabel) continue;
            auto it = labels.find(code[n].src[0].num);
            if (it == labels.end() || !reached.insert(it->first).second) continue; // undefined: the backend fails the call
            pending.push_back({it->second.begin, it->second.end});
        }
    }
    auto lower = [&](size_t n) {
        ir::IrInstruction out;
        bool emit = false;
        if (!fe.Convert(code[n], &out, &emit)) {
            // Which instruction made the shader fail: the bridge's discard log groups by the text before " @".
            fe.error += " @" + std::string(OpcodeName(code[n].op)) + "#" + std::to_string(n);
            return false;
        }
        if (emit) prog.code.push_back(out);
        return true;
    };
    for (size_t n = 0; n < main_end; ++n) {
        if (!lower(n)) break;
    }
    for (const auto& [num, l] : labels) {
        (void)num;
        if (!fe.error.empty()) break;
        if (!reached.count(num)) continue;
        if (!l.ok) { fe.Fail("ret inside flow control in subroutine l" + std::to_string(num)); break; }
    }
    // Reached labels in bytecode order, each with its body and closing ret.
    for (size_t n = main_end; fe.error.empty() && n < code.size(); ++n) {
        if (code[n].op != 30) continue;
        const Label& l = labels[code[n].src[0].num];
        if (l.at != n || !reached.count(code[n].src[0].num)) continue;
        ir::IrInstruction lab;
        lab.op = ir::IrOp::Label;
        lab.src[0] = Reg(ir::IrRegFile::Label, code[n].src[0].num);
        lab.src_count = 1;
        prog.code.push_back(lab);
        for (size_t j = l.begin; j < l.end && fe.error.empty(); ++j) lower(j);
        if (l.end < code.size() && code[l.end].op == 28) lower(l.end);
    }

    // ---- Interface (inputs / outputs) checks
    if (fe.error.empty() && !pixel && major >= 3) {
        std::set<std::string> generic;
        for (const auto& [reg, u] : out_dcl) {
            if (reg >= 12) { fe.Fail("output register"); break; }
            const std::string g = MslGenericVarying(u.first, u.second);
            const bool ok = u.first == 0 || (u.first == 10 && u.second < 2) || (u.first == 5 && u.second < 8) || u.first == 11 || !g.empty();
            if (!ok) { fe.Fail("vs_3_0 output usage " + std::to_string(u.first) + "/" + std::to_string(u.second)); break; }
            if (!g.empty() && !generic.insert(g).second) { fe.Fail("vs_3_0 output semantic declared twice: " + g); break; }
        }
    }
    if (fe.error.empty() && pixel && major >= 3) {
        for (uint32_t reg : fe.ps3_reads) {
            auto it = in_dcl.find(reg);
            if (it == in_dcl.end()) continue; // undeclared: reads 0 like the reference rasterizer
            const auto u = it->second;
            const bool ok = (u.first == 10 && u.second < 2) || (u.first == 5 && u.second < 8) || !MslGenericVarying(u.first, u.second).empty();
            if (!ok) { fe.Fail("ps_3_0 input usage " + std::to_string(u.first) + "/" + std::to_string(u.second)); break; }
        }
    }
    if (fe.error.empty() && !pixel && !in_dcl.empty() && in_dcl.rbegin()->first >= 16) fe.Fail("input register");
    if (!fe.error.empty()) {
        res.error = fe.error;
        return res;
    }

    // ---- Declarations
    prog.temp_count = fe.temp_count;
    for (uint32_t s = 0; s < 16; ++s) {
        const uint32_t bit = 1u << s;
        if (sampler_bits[1] & bit) prog.samplers.push_back({s, ir::SamplerDim::TexCube}); // cube wins over volume over 2D
        else if (sampler_bits[2] & bit) prog.samplers.push_back({s, ir::SamplerDim::Tex3D});
        else if (sampler_bits[0] & bit) prog.samplers.push_back({s, ir::SamplerDim::Tex2D});
    }
    if (!pixel || major >= 3) {
        for (const auto& [reg, u] : in_dcl) prog.io.push_back({ir::IrRegFile::Input, reg, UsageSemantic(u.first), u.second, 0xF});
    }
    if (!pixel && major >= 3) {
        for (const auto& [reg, u] : out_dcl) prog.io.push_back({ir::IrRegFile::Output, reg, UsageSemantic(u.first), u.second, 0xF});
    } else if (!pixel) { // vs_1_1..2_x: the fixed D3D9 output registers
        for (uint32_t n = 0; n < 8; ++n) prog.io.push_back({ir::IrRegFile::Output, kOutTex0 + n, ir::IrSemantic::TexCoord, n, 0xF});
        for (uint32_t n = 0; n < 2; ++n) prog.io.push_back({ir::IrRegFile::Output, kOutColor0 + n, ir::IrSemantic::Color, n, 0xF});
        prog.io.push_back({ir::IrRegFile::Output, kOutPos, ir::IrSemantic::Position, 0, 0xF});
        prog.io.push_back({ir::IrRegFile::Output, kOutFog, ir::IrSemantic::Fog, 0, 0x1});
        prog.io.push_back({ir::IrRegFile::Output, kOutPts, ir::IrSemantic::PointSize, 0, 0x1});
    } else { // pixel: oC0..oC3, oDepth
        for (uint32_t n = 0; n < 4; ++n) prog.io.push_back({ir::IrRegFile::Output, kOutPsColor0 + n, ir::IrSemantic::Color, n, 0xF});
        prog.io.push_back({ir::IrRegFile::Output, kOutPsDepth, ir::IrSemantic::Depth, 0, 0x1});
    }
    if (!pixel) {
        for (const auto& [reg, u] : in_dcl) res.inputs.push_back({reg, u.first, u.second});
    }

    if (ir_out) *ir_out = prog;
    if (!emit_msl) {
        res.success = true;
        return res;
    }

    // ---- MSL (macky::ir backend)
    std::ostringstream banner;
    banner << "// " << res.profile << " (D3D9 bytecode hash " << std::hex << res.source_hash << std::dec << ")";
    const ir::MslResult m = ir::EmitMsl(prog, entry_name, banner.str());
    if (!m.success) {
        res.inputs.clear();
        res.error = m.error;
        return res;
    }
    res.float_const_count = m.float_const_count;
    res.sampler_mask = m.sampler_mask;
    res.sampler_cube_mask = m.sampler_cube_mask;
    res.sampler_volume_mask = m.sampler_volume_mask;
    res.texcoord_mask = m.texcoord_mask;
    res.writes_depth = m.writes_depth;
    res.color_out_mask = m.color_out_mask;
    res.msl_source = m.msl;
    res.success = true;
    return res;
}

} // namespace macky
