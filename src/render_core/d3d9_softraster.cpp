// Reference software renderer for Direct3D 9 draw calls: a shader bytecode interpreter
// (vs_1_1..vs_3_0, ps_1_x..ps_3_0 arithmetic subset), fixed-function vertex and texture-stage
// pipelines, and a perspective-correct triangle rasterizer with depth, alpha test and blending.
//
// It shows what a game draws before the Metal path exists and is the oracle to compare that
// path against. It is slow by design: only frames selected for capture go through it.

#include "macky/d3d9_softraster.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace macky::softraster {

namespace {

struct Vec4 {
    float v[4]{0, 0, 0, 0};
    float& operator[](int i) { return v[i]; }
    float operator[](int i) const { return v[i]; }
};

Vec4 V(float x, float y, float z, float w) { Vec4 r; r[0] = x; r[1] = y; r[2] = z; r[3] = w; return r; }

float AsFloat(uint32_t bits) { float f; std::memcpy(&f, &bits, 4); return f; }

float Half(uint16_t h) {
    const uint32_t s = (h >> 15) & 1u, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    float r;
    if (e == 0) r = std::ldexp(static_cast<float>(m), -24);
    else if (e == 31) r = m ? NAN : INFINITY;
    else r = std::ldexp(static_cast<float>(m | 0x400u), static_cast<int>(e) - 25);
    return s ? -r : r;
}

Vec4 Unpack(uint32_t argb) {
    return V(((argb >> 16) & 0xFF) / 255.0f, ((argb >> 8) & 0xFF) / 255.0f, (argb & 0xFF) / 255.0f, (argb >> 24) / 255.0f);
}

uint32_t Pack(const Vec4& c) {
    auto b = [](float f) { return static_cast<uint32_t>(std::lround(std::clamp(f, 0.0f, 1.0f) * 255.0f)); };
    return (b(c[3]) << 24) | (b(c[0]) << 16) | (b(c[1]) << 8) | b(c[2]);
}

// ---------------------------------------------------------------------------------------------
// Texture decoding

constexpr uint32_t FourCC(char a, char b, char c, char d) {
    return static_cast<uint32_t>(a) | (static_cast<uint32_t>(b) << 8) | (static_cast<uint32_t>(c) << 16) | (static_cast<uint32_t>(d) << 24);
}

uint32_t Expand565(uint16_t c) {
    const uint32_t r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    return 0xFF000000u | (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
}

void DecodeDxtColor(const uint8_t* blk, uint32_t out[16], bool dxt1) {
    uint16_t c0, c1;
    std::memcpy(&c0, blk, 2);
    std::memcpy(&c1, blk + 2, 2);
    uint32_t pal[4];
    pal[0] = Expand565(c0);
    pal[1] = Expand565(c1);
    auto mix = [](uint32_t a, uint32_t b, int wa, int wb, int div) {
        uint32_t r = 0xFF000000u;
        for (int s = 0; s < 24; s += 8) r |= (((((a >> s) & 0xFF) * wa + ((b >> s) & 0xFF) * wb) / div) & 0xFF) << s;
        return r;
    };
    if (!dxt1 || c0 > c1) {
        pal[2] = mix(pal[0], pal[1], 2, 1, 3);
        pal[3] = mix(pal[0], pal[1], 1, 2, 3);
    } else {
        pal[2] = mix(pal[0], pal[1], 1, 1, 2);
        pal[3] = 0x00000000u; // transparent black
    }
    uint32_t bits;
    std::memcpy(&bits, blk + 4, 4);
    for (int i = 0; i < 16; ++i) out[i] = pal[(bits >> (2 * i)) & 3];
}

} // namespace

bool DecodeTexture(const Texture& t, std::vector<uint32_t>& out) {
    const uint32_t w = t.width, h = t.height;
    if (!t.data || !w || !h) return false;
    out.assign(static_cast<size_t>(w) * h, 0xFFFF00FFu);
    const uint8_t* d = t.data;
    auto need = [&](size_t bytes) { return t.size >= bytes; };
    auto px = [&](uint32_t bpp, auto fn) {
        if (!need(static_cast<size_t>(w) * h * bpp)) return false;
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) out[i] = fn(d + i * bpp);
        return true;
    };
    auto u16 = [](const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; };
    switch (t.format) {
        case 21: return px(4, [](const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; });               // A8R8G8B8
        case 22: return px(4, [](const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v | 0xFF000000u; }); // X8R8G8B8
        case 20: return px(3, [](const uint8_t* p) { return 0xFF000000u | (p[2] << 16) | (p[1] << 8) | p[0]; });     // R8G8B8
        case 23: return px(2, [&](const uint8_t* p) { return Expand565(u16(p)); });                                  // R5G6B5
        case 24: case 25: return px(2, [&, fmt = t.format](const uint8_t* p) {                                       // X1R5G5B5 / A1R5G5B5
            const uint16_t c = u16(p);
            const uint32_t r = (c >> 10) & 31, g = (c >> 5) & 31, b = c & 31;
            const uint32_t a = (fmt == 24 || (c & 0x8000)) ? 0xFFu : 0u;
            return (a << 24) | (((r << 3) | (r >> 2)) << 16) | (((g << 3) | (g >> 2)) << 8) | ((b << 3) | (b >> 2));
        });
        case 26: return px(2, [&](const uint8_t* p) { // A4R4G4B4
            const uint16_t c = u16(p);
            return ((c >> 12) * 17u << 24) | (((c >> 8) & 15) * 17u << 16) | (((c >> 4) & 15) * 17u << 8) | ((c & 15) * 17u);
        });
        case 28: return px(1, [](const uint8_t* p) { return static_cast<uint32_t>(p[0]) << 24; });                   // A8
        case 50: return px(1, [](const uint8_t* p) { return 0xFF000000u | (p[0] * 0x010101u); });                    // L8
        case 51: return px(2, [](const uint8_t* p) { return (static_cast<uint32_t>(p[1]) << 24) | (p[0] * 0x010101u); }); // A8L8
        // Bump maps (D3DTOP_BUMPENVMAP): signed U, V stored biased (+128) in R, G (the GPU stage
        // reads them back as D3D9 SNORM), unsigned luminance in B. V8U8: no L (B = 255).
        case 60: return px(2, [](const uint8_t* p) { // V8U8: U byte 0, V byte 1
            return 0xFF000000u | (((p[0] + 128u) & 0xFFu) << 16) | (((p[1] + 128u) & 0xFFu) << 8) | 0xFFu;
        });
        case 61: return px(2, [&](const uint8_t* p) { // L6V5U5: U bits 0-4, V 5-9 (signed), L 10-15
            const uint16_t c = u16(p);
            const int u = static_cast<int>(c & 31u) - ((c & 16u) ? 32 : 0), v = static_cast<int>((c >> 5) & 31u) - ((c & 0x200u) ? 32 : 0);
            const uint32_t l = (c >> 10) & 63u;
            const uint32_t u8 = static_cast<uint32_t>(std::clamp(u * 127 / 15, -128, 127) + 128);
            const uint32_t v8 = static_cast<uint32_t>(std::clamp(v * 127 / 15, -128, 127) + 128);
            return 0xFF000000u | (u8 << 16) | (v8 << 8) | ((l << 2) | (l >> 4));
        });
        case 62: return px(4, [](const uint8_t* p) { // X8L8V8U8: U byte 0, V byte 1, L byte 2
            return 0xFF000000u | (((p[0] + 128u) & 0xFFu) << 16) | (((p[1] + 128u) & 0xFFu) << 8) | p[2];
        });
        default: break;
    }
    const bool dxt1 = t.format == FourCC('D', 'X', 'T', '1');
    const bool dxt3 = t.format == FourCC('D', 'X', 'T', '3') || t.format == FourCC('D', 'X', 'T', '2');
    const bool dxt5 = t.format == FourCC('D', 'X', 'T', '5') || t.format == FourCC('D', 'X', 'T', '4');
    if (!dxt1 && !dxt3 && !dxt5) return false;
    const uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bbytes = dxt1 ? 8u : 16u;
    if (!need(static_cast<size_t>(bw) * bh * bbytes)) return false;
    for (uint32_t by = 0; by < bh; ++by) {
        for (uint32_t bx = 0; bx < bw; ++bx) {
            const uint8_t* blk = d + (static_cast<size_t>(by) * bw + bx) * bbytes;
            uint32_t px16[16];
            DecodeDxtColor(blk + (dxt1 ? 0 : 8), px16, dxt1);
            if (dxt3) {
                for (int i = 0; i < 16; ++i) {
                    const uint32_t a = (blk[i / 2] >> ((i & 1) * 4)) & 15u;
                    px16[i] = (px16[i] & 0x00FFFFFFu) | ((a * 17u) << 24);
                }
            } else if (dxt5) {
                const uint32_t a0 = blk[0], a1 = blk[1];
                uint32_t ap[8] = {a0, a1};
                if (a0 > a1) for (int i = 1; i < 7; ++i) ap[i + 1] = ((7 - i) * a0 + i * a1) / 7;
                else { for (int i = 1; i < 5; ++i) ap[i + 1] = ((5 - i) * a0 + i * a1) / 5; ap[6] = 0; ap[7] = 255; }
                uint64_t bits = 0;
                for (int i = 0; i < 6; ++i) bits |= static_cast<uint64_t>(blk[2 + i]) << (8 * i);
                for (int i = 0; i < 16; ++i) px16[i] = (px16[i] & 0x00FFFFFFu) | (ap[(bits >> (3 * i)) & 7] << 24);
            }
            for (int i = 0; i < 16; ++i) {
                const uint32_t x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x < w && y < h) out[static_cast<size_t>(y) * w + x] = px16[i];
            }
        }
    }
    return true;
}

namespace {

struct DecodedTexture {
    uint32_t w = 0, h = 0;
    std::vector<uint32_t> px;
    bool ok = false;
};

Vec4 SampleTexture(const DecodedTexture& t, const uint32_t* samp, float u, float v) {
    if (!t.ok) return V(1, 1, 1, 1);
    auto wrap = [](float c, uint32_t mode, uint32_t n) -> int32_t {
        int32_t i = static_cast<int32_t>(std::floor(c));
        const int32_t sn = static_cast<int32_t>(n);
        switch (mode) {
            case 2: { // MIRROR
                int32_t m = ((i % (2 * sn)) + 2 * sn) % (2 * sn);
                return m < sn ? m : 2 * sn - 1 - m;
            }
            case 3: case 4: case 5: return std::clamp(i, 0, sn - 1); // CLAMP / BORDER / MIRRORONCE
            default: return ((i % sn) + sn) % sn;                     // WRAP
        }
    };
    const uint32_t au = (samp && samp[1]) ? samp[1] : 1u, av = (samp && samp[2]) ? samp[2] : 1u;
    const bool linear = samp && (samp[5] >= 2u || samp[6] >= 2u); // MAG/MIN filter LINEAR or better
    const float x = u * t.w, y = v * t.h;
    auto fetch = [&](float fx, float fy) {
        return Unpack(t.px[static_cast<size_t>(wrap(fy, av, t.h)) * t.w + wrap(fx, au, t.w)]);
    };
    if (!linear) return fetch(x, y);
    const float x0 = std::floor(x - 0.5f), y0 = std::floor(y - 0.5f);
    const float fx = x - 0.5f - x0, fy = y - 0.5f - y0;
    Vec4 a = fetch(x0, y0), b = fetch(x0 + 1, y0), c = fetch(x0, y0 + 1), d = fetch(x0 + 1, y0 + 1);
    Vec4 r;
    for (int i = 0; i < 4; ++i) r[i] = (a[i] * (1 - fx) + b[i] * fx) * (1 - fy) + (c[i] * (1 - fx) + d[i] * fx) * fy;
    return r;
}

// ---------------------------------------------------------------------------------------------
// Shader bytecode interpreter

enum RegType : uint32_t {
    kTemp = 0, kInput = 1, kConst = 2, kAddr = 3 /* also ps texture */, kRastOut = 4, kAttrOut = 5, kTexCrdOut = 6 /* vs3 output */,
    kConstInt = 7, kColorOut = 8, kDepthOut = 9, kSampler = 10, kConstBool = 14, kLoop = 15, kMiscType = 17, kPredicate = 19
};

struct Param {
    uint32_t type = 0, num = 0;
    uint32_t mask = 0xF, swizzle = 0xE4, mod = 0, result_mod = 0;
    int shift = 0;
    bool relative = false;
    uint32_t rel_type = kAddr, rel_num = 0, rel_comp = 0;
};

struct Instr {
    uint32_t op = 0, control = 0;
    Param dst;
    Param src[4];
    int nsrc = 0;
    bool has_dst = false;
    float def[4]{};
    int32_t defi[4]{};
    uint32_t dcl_usage = 0, dcl_index = 0;
    int32_t jump = -1; // matching instruction for flow control
};

struct Program {
    uint32_t version = 0; // 0xFFFE0101 vs_1_1 / 0xFFFF0200 ps_2_0 ...
    bool pixel = false;
    std::vector<Instr> code;
    std::unordered_map<uint32_t, Vec4> def_f; // def c#
    std::unordered_map<uint32_t, std::array<int32_t, 4>> def_i;
    std::unordered_map<uint32_t, uint32_t> def_b;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> input_usage;  // v# -> (usage, index)
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> output_usage; // o# (vs_3_0) -> (usage, index)
    bool ok = false;
};

int Major(uint32_t version) { return (version >> 8) & 0xFF; }

// Parameter count of a shader 1.x instruction (no length field before 2.0).
int ParamCount1x(uint32_t op) {
    switch (op) {
        case 0: case 28: case 29: case 39: case 42: case 43: case 44: return 0;
        case 25: case 30: case 38: case 40: case 96: return 1;
        case 1: case 6: case 7: case 14: case 15: case 16: case 19: case 26: case 27: case 31: case 35: case 36: case 46: case 47: case 78: case 79:
            return 2;
        case 64: return 1;          // texcoord
        case 65: return 1;          // texkill
        case 66: return 1;          // tex (ps_1_x: dst only)
        case 2: case 3: case 5: case 8: case 9: case 10: case 11: case 12: case 13: case 17: case 20: case 21: case 22: case 23: case 24: case 32: case 33: case 41: case 45: case 94:
            return 3;
        case 4: case 18: case 34: case 80: case 88: return 4; // mad lrp sgn cnd cmp
        case 37: return 4;          // sincos (vs_2_0 form)
        case 48: case 81: return 5; // defi / def
        case 0xFFFD: return 0;      // phase
        default: return 2;
    }
}

Param ReadParam(uint32_t tok) {
    Param p;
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

Program Parse(const std::vector<uint32_t>& t) {
    Program prog;
    if (t.empty()) return prog;
    prog.version = t[0];
    prog.pixel = (t[0] >> 16) == 0xFFFFu;
    const int major = Major(t[0]);
    size_t i = 1;
    std::vector<size_t> flow; // indices of open if/rep/loop
    while (i < t.size()) {
        const uint32_t tok = t[i];
        const uint32_t op = tok & 0xFFFFu;
        if (op == 0xFFFFu) break; // END
        if (op == 0xFFFEu) { i += 1 + ((tok >> 16) & 0x7FFFu); continue; } // COMMENT
        size_t len = (major >= 2) ? ((tok >> 24) & 0xFu) : static_cast<size_t>(ParamCount1x(op));
        if (major < 2 && op == 66 && Major(prog.version) == 1 && (prog.version & 0xFF) >= 4) len = 2; // ps_1_4 texld dst, src
        if (i + 1 + len > t.size()) break;
        Instr in;
        in.op = op;
        in.control = (tok >> 16) & 0xFFu;
        const uint32_t* p = &t[i + 1];
        size_t k = 0;
        auto next_src = [&](Param& s) {
            s = ReadParam(p[k++]);
            if (s.relative && major >= 2 && k < len) {
                const Param r = ReadParam(p[k++]);
                s.rel_type = r.type; s.rel_num = r.num; s.rel_comp = r.swizzle & 3u;
            }
        };
        if (op == 31) { // DCL
            in.dcl_usage = p[0] & 0x1Fu;
            in.dcl_index = (p[0] >> 16) & 0xFu;
            in.dst = ReadParam(p[1]);
            if (in.dst.type == kInput) prog.input_usage[in.dst.num] = {in.dcl_usage, in.dcl_index};
            if (!prog.pixel && in.dst.type == kTexCrdOut && major >= 3) prog.output_usage[in.dst.num] = {in.dcl_usage, in.dcl_index};
            i += 1 + len;
            continue;
        }
        if (op == 81) { // DEF c#, f, f, f, f
            const Param d = ReadParam(p[0]);
            prog.def_f[d.num] = V(AsFloat(p[1]), AsFloat(p[2]), AsFloat(p[3]), AsFloat(p[4]));
            i += 1 + len;
            continue;
        }
        if (op == 48) { // DEFI
            const Param d = ReadParam(p[0]);
            prog.def_i[d.num] = {static_cast<int32_t>(p[1]), static_cast<int32_t>(p[2]), static_cast<int32_t>(p[3]), static_cast<int32_t>(p[4])};
            i += 1 + len;
            continue;
        }
        if (op == 47) { // DEFB
            prog.def_b[ReadParam(p[0]).num] = p[1];
            i += 1 + len;
            continue;
        }
        const bool no_dst = op == 0 || op == 25 || op == 26 || op == 27 || op == 28 || op == 29 || op == 30 || op == 38 || op == 39 ||
                            op == 40 || op == 41 || op == 42 || op == 43 || op == 44 || op == 45 || op == 96 || op == 0xFFFDu ||
                            (op == 65 && false);
        if (!no_dst && len > 0) { in.dst = ReadParam(p[k++]); in.has_dst = true; if (in.dst.relative && major >= 2 && k < len) ++k; }
        while (k < len && in.nsrc < 4) next_src(in.src[in.nsrc++]);
        // Flow-control matching.
        const size_t idx = prog.code.size();
        if (op == 40 || op == 41 || op == 38 || op == 27) flow.push_back(idx);
        if (op == 42 && !flow.empty()) { prog.code[flow.back()].jump = static_cast<int32_t>(idx); flow.back() = idx; }
        if ((op == 43 || op == 39 || op == 29) && !flow.empty()) {
            prog.code[flow.back()].jump = static_cast<int32_t>(idx);
            in.jump = static_cast<int32_t>(flow.back());
            flow.pop_back();
        }
        prog.code.push_back(in);
        i += 1 + len;
    }
    // ELSE points at ENDIF: fix up "if -> else" chains so `if` jumps past else and else jumps to endif.
    prog.ok = true;
    return prog;
}

struct ShaderState {
    Vec4 r[32], v[16], t[8], o[12];
    Vec4 oPos, oD[2], oT[8], oC[4];
    float oFog = 1, oPts = 1, oDepth = -1;
    int32_t a0[4]{0, 0, 0, 0};
    int32_t aL = 0;
    bool p[4]{};
    bool killed = false;
    const float* cf = nullptr;
    const int32_t* ci = nullptr;
    const uint32_t* cb = nullptr;
    const Program* prog = nullptr;
    const DecodedTexture* tex[16]{};
    const uint32_t (*samp)[14] = nullptr;
};

Vec4 ReadConst(const ShaderState& s, uint32_t n) {
    auto it = s.prog->def_f.find(n);
    if (it != s.prog->def_f.end()) return it->second;
    if (!s.cf || n >= 256) return Vec4{};
    return V(s.cf[n * 4], s.cf[n * 4 + 1], s.cf[n * 4 + 2], s.cf[n * 4 + 3]);
}

Vec4* RegPtr(ShaderState& s, uint32_t type, uint32_t num) {
    const bool vs = !s.prog->pixel;
    switch (type) {
        case kTemp: return num < 32 ? &s.r[num] : nullptr;
        case kInput: return num < 16 ? &s.v[num] : nullptr;
        case kAddr: return vs ? nullptr : (num < 8 ? &s.t[num] : nullptr); // ps texture register
        case kRastOut: return vs && num == 0 ? &s.oPos : nullptr;
        case kAttrOut: return num < 2 ? &s.oD[num] : nullptr;
        case kTexCrdOut: return Major(s.prog->version) >= 3 ? (num < 12 ? &s.o[num] : nullptr) : (num < 8 ? &s.oT[num] : nullptr);
        case kColorOut: return num < 4 ? &s.oC[num] : nullptr;
        default: return nullptr;
    }
}

int32_t RelOffset(const ShaderState& s, const Param& p) {
    if (!p.relative) return 0;
    if (p.rel_type == kLoop) return s.aL;
    return s.a0[p.rel_comp & 3];
}

Vec4 ReadSrc(ShaderState& s, const Param& p) {
    Vec4 x;
    const int32_t n = static_cast<int32_t>(p.num) + RelOffset(s, p);
    switch (p.type) {
        case kConst: x = ReadConst(s, static_cast<uint32_t>(std::max(0, n))); break;
        case kConstInt: {
            auto it = s.prog->def_i.find(p.num);
            if (it != s.prog->def_i.end()) x = V(static_cast<float>(it->second[0]), static_cast<float>(it->second[1]), static_cast<float>(it->second[2]), static_cast<float>(it->second[3]));
            else if (s.ci && p.num < 16) x = V(static_cast<float>(s.ci[p.num * 4]), static_cast<float>(s.ci[p.num * 4 + 1]), static_cast<float>(s.ci[p.num * 4 + 2]), static_cast<float>(s.ci[p.num * 4 + 3]));
            break;
        }
        case kConstBool: {
            auto it = s.prog->def_b.find(p.num);
            const uint32_t b = it != s.prog->def_b.end() ? it->second : (s.cb && p.num < 16 ? s.cb[p.num] : 0u);
            x = V(b ? 1.f : 0.f, 0, 0, 0);
            break;
        }
        case kAddr:
            if (!s.prog->pixel) { x = V(static_cast<float>(s.a0[0]), static_cast<float>(s.a0[1]), static_cast<float>(s.a0[2]), static_cast<float>(s.a0[3])); break; }
            [[fallthrough]];
        default: {
            Vec4* r = RegPtr(s, p.type, static_cast<uint32_t>(std::max(0, n)));
            if (r) x = *r;
            break;
        }
    }
    Vec4 y;
    for (int c = 0; c < 4; ++c) y[c] = x[(p.swizzle >> (2 * c)) & 3];
    switch (p.mod) {
        case 1: for (float& f : y.v) f = -f; break;
        case 2: for (float& f : y.v) f -= 0.5f; break;
        case 3: for (float& f : y.v) f = 0.5f - f; break;
        case 4: for (float& f : y.v) f = 2 * f - 1; break;
        case 5: for (float& f : y.v) f = 1 - 2 * f; break;
        case 6: for (float& f : y.v) f = 1 - f; break;
        case 7: for (float& f : y.v) f *= 2; break;
        case 8: for (float& f : y.v) f *= -2; break;
        case 9: { const float d = y[2]; if (d != 0) for (float& f : y.v) f /= d; break; }
        case 10: { const float d = y[3]; if (d != 0) for (float& f : y.v) f /= d; break; }
        case 11: for (float& f : y.v) f = std::fabs(f); break;
        case 12: for (float& f : y.v) f = -std::fabs(f); break;
        case 13: for (float& f : y.v) f = (f == 0) ? 1.f : 0.f; break;
        default: break;
    }
    return y;
}

void WriteDst(ShaderState& s, const Param& d, Vec4 val) {
    if (d.shift) {
        const float m = std::ldexp(1.0f, d.shift);
        for (float& f : val.v) f *= m;
    }
    if (d.result_mod & 1u) for (float& f : val.v) f = std::clamp(f, 0.0f, 1.0f);
    if (!s.prog->pixel && d.type == kAddr) {
        for (int c = 0; c < 4; ++c) if (d.mask & (1u << c)) s.a0[c] = static_cast<int32_t>(std::floor(val[c] + (Major(s.prog->version) >= 2 ? 0.5f : 0.0f)));
        return;
    }
    if (d.type == kRastOut) {
        if (d.num == 0) { for (int c = 0; c < 4; ++c) if (d.mask & (1u << c)) s.oPos[c] = val[c]; }
        else if (d.num == 1) s.oFog = val[0];
        else s.oPts = val[0];
        return;
    }
    if (d.type == kDepthOut) { s.oDepth = val[0]; return; }
    if (d.type == kPredicate) { for (int c = 0; c < 4; ++c) if (d.mask & (1u << c)) s.p[c] = val[c] != 0; return; }
    Vec4* r = RegPtr(s, d.type, d.num);
    if (!r) return;
    for (int c = 0; c < 4; ++c) if (d.mask & (1u << c)) (*r)[c] = val[c];
}

float Dot(const Vec4& a, const Vec4& b, int n) { float r = 0; for (int i = 0; i < n; ++i) r += a[i] * b[i]; return r; }

Vec4 Broadcast(float f) { return V(f, f, f, f); }

bool Compare(uint32_t cmp, float a, float b) {
    switch (cmp) {
        case 1: return a > b; case 2: return a == b; case 3: return a >= b;
        case 4: return a < b; case 5: return a != b; case 6: return a <= b; default: return false;
    }
}

Vec4 TexSample(ShaderState& s, uint32_t stage, const Vec4& coord) {
    if (stage >= 16 || !s.tex[stage]) return V(1, 1, 1, 1);
    return SampleTexture(*s.tex[stage], s.samp ? s.samp[stage] : nullptr, coord[0], coord[1]);
}

void Run(ShaderState& s) {
    const Program& pg = *s.prog;
    const int major = Major(pg.version);
    struct Loop { size_t start; int32_t remaining; int32_t step; int32_t saved_aL; };
    std::vector<Loop> loops;
    std::vector<size_t> calls;
    size_t pc = 0;
    int guard = 0;
    while (pc < pg.code.size() && ++guard < 65536) {
        const Instr& in = pg.code[pc];
        auto src = [&](int i) { return ReadSrc(s, in.src[i]); };
        Vec4 r;
        bool write = in.has_dst;
        switch (in.op) {
            case 0: write = false; break;
            case 1: r = src(0); break;                                  // mov
            case 46: r = src(0); break;                                 // mova
            case 2: { Vec4 a = src(0), b = src(1); for (int c = 0; c < 4; ++c) r[c] = a[c] + b[c]; break; }
            case 3: { Vec4 a = src(0), b = src(1); for (int c = 0; c < 4; ++c) r[c] = a[c] - b[c]; break; }
            case 4: { Vec4 a = src(0), b = src(1), d = src(2); for (int c = 0; c < 4; ++c) r[c] = a[c] * b[c] + d[c]; break; }
            case 5: { Vec4 a = src(0), b = src(1); for (int c = 0; c < 4; ++c) r[c] = a[c] * b[c]; break; }
            case 6: { const float x = src(0)[0]; r = Broadcast(x == 0 ? INFINITY : 1.0f / x); break; }           // rcp
            case 7: { const float x = std::fabs(src(0)[0]); r = Broadcast(x == 0 ? INFINITY : 1.0f / std::sqrt(x)); break; } // rsq
            case 8: r = Broadcast(Dot(src(0), src(1), 3)); break;
            case 9: r = Broadcast(Dot(src(0), src(1), 4)); break;
            case 10: { Vec4 a = src(0), b = src(1); for (int c = 0; c < 4; ++c) r[c] = std::min(a[c], b[c]); break; }
            case 11: { Vec4 a = src(0), b = src(1); for (int c = 0; c < 4; ++c) r[c] = std::max(a[c], b[c]); break; }
            case 12: { Vec4 a = src(0), b = src(1); for (int c = 0; c < 4; ++c) r[c] = a[c] < b[c] ? 1.f : 0.f; break; }
            case 13: { Vec4 a = src(0), b = src(1); for (int c = 0; c < 4; ++c) r[c] = a[c] >= b[c] ? 1.f : 0.f; break; }
            case 14: r = Broadcast(std::exp2(src(0)[0])); break;        // exp
            case 78: { const float x = src(0)[0]; r = V(std::exp2(std::floor(x)), x - std::floor(x), std::exp2(x), 1); break; } // expp
            case 15: case 79: { const float x = std::fabs(src(0)[0]); r = Broadcast(x == 0 ? -INFINITY : std::log2(x)); break; } // log / logp
            case 16: { // lit
                Vec4 a = src(0);
                const float p = std::clamp(a[3], -128.f, 128.f);
                r = V(1, std::max(a[0], 0.f), (a[0] > 0 && a[1] > 0) ? std::pow(a[1], p) : 0.f, 1);
                break;
            }
            case 17: { Vec4 a = src(0), b = src(1); r = V(1, a[1] * b[1], a[2], b[3]); break; } // dst
            case 18: { Vec4 a = src(0), b = src(1), c2 = src(2); for (int c = 0; c < 4; ++c) r[c] = a[c] * (b[c] - c2[c]) + c2[c]; break; } // lrp
            case 19: { Vec4 a = src(0); for (int c = 0; c < 4; ++c) r[c] = a[c] - std::floor(a[c]); break; } // frc
            case 20: case 21: case 22: case 23: case 24: { // m4x4 m4x3 m3x4 m3x3 m3x2
                const int cols = (in.op == 20 || in.op == 21) ? 4 : 3;
                const int rows = (in.op == 20 || in.op == 22) ? 4 : (in.op == 24 ? 2 : 3);
                Vec4 a = src(0);
                for (int k = 0; k < rows; ++k) {
                    Param row = in.src[1];
                    row.num += static_cast<uint32_t>(k);
                    r[k] = Dot(a, ReadSrc(s, row), cols);
                }
                break;
            }
            case 32: { const float a = std::fabs(src(0)[0]), b = src(1)[0]; r = Broadcast(std::pow(a, b)); break; } // pow
            case 33: { Vec4 a = src(0), b = src(1); r = V(a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0], 0); break; }
            case 34: { Vec4 a = src(0); for (int c = 0; c < 4; ++c) r[c] = a[c] > 0 ? 1.f : (a[c] < 0 ? -1.f : 0.f); break; }
            case 35: { Vec4 a = src(0); for (int c = 0; c < 4; ++c) r[c] = std::fabs(a[c]); break; }
            case 36: { Vec4 a = src(0); const float l = std::sqrt(Dot(a, a, 3)); const float k = l > 0 ? 1.f / l : 0.f; for (int c = 0; c < 4; ++c) r[c] = a[c] * k; break; }
            case 37: { const float x = src(0)[0]; r = V(std::cos(x), std::sin(x), 0, 0); break; } // sincos (replicate swizzle)
            case 80: { Vec4 a = src(0), b = src(1), c2 = src(2); for (int c = 0; c < 4; ++c) r[c] = a[c] > 0.5f ? b[c] : c2[c]; break; } // cnd
            case 88: { Vec4 a = src(0), b = src(1), c2 = src(2); for (int c = 0; c < 4; ++c) r[c] = a[c] >= 0 ? b[c] : c2[c]; break; } // cmp
            case 90: { Vec4 a = src(0), b = src(1), c2 = src(2); r = Broadcast(a[0] * b[0] + a[1] * b[1] + c2[0]); break; } // dp2add
            case 94: { Vec4 a = src(0), b = src(1); for (int c = 0; c < 4; ++c) r[c] = Compare(in.control, a[c], b[c]) ? 1.f : 0.f; break; } // setp
            case 91: case 92: r = Vec4{}; break;                         // dsx / dsy: flat
            case 65: { // texkill: kill when any of xyz < 0
                if (in.has_dst) {
                    const Vec4* reg = RegPtr(s, in.dst.type, in.dst.num);
                    if (reg) for (int c = 0; c < 3; ++c) if ((*reg)[c] < 0) s.killed = true;
                }
                write = false;
                break;
            }
            case 66: case 93: case 95: { // tex / texldl / texldd
                if (major >= 2) { r = TexSample(s, in.src[1].num, src(0)); }
                else if ((pg.version & 0xFF) >= 4) { r = TexSample(s, in.dst.num, src(0)); }      // ps_1_4: texld rN, tN
                else { r = TexSample(s, in.dst.num, s.t[in.dst.num]); }                          // ps_1_1-1_3: tex tN
                break;
            }
            case 64: { // texcoord (ps_1_x): tN = interpolated texcoord N (saturated)
                if (in.has_dst && in.dst.num < 8) { r = s.t[in.dst.num]; for (float& f : r.v) f = std::clamp(f, 0.f, 1.f); }
                break;
            }
            // Flow control
            case 40: { // if b#
                const bool cond = ReadSrc(s, in.src[0])[0] != 0;
                if (!cond && in.jump >= 0) { pc = static_cast<size_t>(in.jump) + 1; continue; }
                write = false;
                break;
            }
            case 41: { // ifc
                const bool cond = Compare(in.control, src(0)[0], src(1)[0]);
                if (!cond && in.jump >= 0) { pc = static_cast<size_t>(in.jump) + 1; continue; }
                write = false;
                break;
            }
            case 42: { // else: reached from the taken branch -> skip to endif
                if (in.jump >= 0) { pc = static_cast<size_t>(in.jump) + 1; continue; }
                write = false;
                break;
            }
            case 43: write = false; break; // endif
            case 38: case 27: { // rep i# / loop aL, i#
                const Vec4 ic = src(in.op == 27 ? 1 : 0);
                const int32_t count = std::max(0, static_cast<int32_t>(ic[0]));
                if (count == 0 && in.jump >= 0) { pc = static_cast<size_t>(in.jump) + 1; continue; }
                loops.push_back({pc, count, static_cast<int32_t>(ic[2]), s.aL});
                if (in.op == 27) s.aL = static_cast<int32_t>(ic[1]);
                write = false;
                break;
            }
            case 39: case 29: { // endrep / endloop
                if (!loops.empty()) {
                    Loop& l = loops.back();
                    if (--l.remaining > 0) { if (in.op == 29) s.aL += l.step; pc = l.start + 1; continue; }
                    if (in.op == 29) s.aL = l.saved_aL;
                    loops.pop_back();
                }
                write = false;
                break;
            }
            case 44: case 45: { // break / breakc
                const bool brk = in.op == 44 || Compare(in.control, src(0)[0], src(1)[0]);
                if (brk && !loops.empty()) {
                    const Instr& head = pg.code[loops.back().start];
                    if (head.op == 27) s.aL = loops.back().saved_aL;
                    loops.pop_back();
                    pc = static_cast<size_t>(head.jump) + 1;
                    continue;
                }
                write = false;
                break;
            }
            case 25: case 26: { // call l# / callnz l#, b#
                const bool go = in.op == 25 || ReadSrc(s, in.src[1])[0] != 0;
                if (go) {
                    for (size_t k = 0; k < pg.code.size(); ++k) {
                        if (pg.code[k].op == 30 && pg.code[k].nsrc && pg.code[k].src[0].num == in.src[0].num) {
                            calls.push_back(pc + 1);
                            pc = k + 1;
                            goto next_instr;
                        }
                    }
                }
                write = false;
                break;
            }
            case 28: // ret
                if (calls.empty()) return;
                pc = calls.back(); calls.pop_back();
                continue;
            case 30: return; // label reached by falling through: end of main
            default: write = false; break;
        }
        if (write) WriteDst(s, in.dst, r);
        ++pc;
    next_instr:;
    }
}

// ---------------------------------------------------------------------------------------------
// Vertex fetch

struct Element { uint32_t stream, offset, type, usage, index; };

std::vector<Element> ElementsFrom(const DrawCall& c) {
    std::vector<Element> out;
    if (!c.decl.empty()) {
        for (size_t i = 0; i + 8 <= c.decl.size(); i += 8) {
            const uint8_t* e = c.decl.data() + i;
            const uint32_t stream = e[0] | (e[1] << 8);
            if (stream == 0xFF || stream == 0xFFFF) break;
            out.push_back({stream, static_cast<uint32_t>(e[2] | (e[3] << 8)), e[4], e[6], e[7]});
        }
        return out;
    }
    // FVF -> elements on stream 0.
    const uint32_t f = c.fvf;
    uint32_t off = 0;
    const uint32_t pos = f & 0x400Eu;
    if (pos == 0x2u) { out.push_back({0, off, 2, 0, 0}); off += 12; }                // XYZ
    else if (pos == 0x4u) { out.push_back({0, off, 3, 9, 0}); off += 16; }           // XYZRHW -> POSITIONT
    else if (pos == 0x4002u) { out.push_back({0, off, 3, 0, 0}); off += 16; }        // XYZW
    else if (pos >= 0x6u && pos <= 0xEu) { out.push_back({0, off, 2, 0, 0}); off += 12 + ((pos - 4u) / 2u) * 4u; } // XYZBn
    if (f & 0x10u) { out.push_back({0, off, 2, 3, 0}); off += 12; } // NORMAL
    if (f & 0x20u) { out.push_back({0, off, 0, 4, 0}); off += 4; }  // PSIZE
    if (f & 0x40u) { out.push_back({0, off, 4, 10, 0}); off += 4; } // DIFFUSE
    if (f & 0x80u) { out.push_back({0, off, 4, 10, 1}); off += 4; } // SPECULAR
    const uint32_t ntex = (f >> 8) & 0xFu;
    for (uint32_t t = 0; t < ntex; ++t) {
        const uint32_t fmt = (f >> (16 + t * 2)) & 3u; // 0: 2 floats, 1: 3, 2: 4, 3: 1
        const uint32_t n = fmt == 0 ? 2u : fmt == 1 ? 3u : fmt == 2 ? 4u : 1u;
        out.push_back({0, off, n - 1u, 5, t});
        off += n * 4u;
    }
    return out;
}

Vec4 FetchElement(const DrawCall& c, const Element& el, uint32_t vertex) {
    const VertexStream& s = c.streams[el.stream & 15];
    const size_t at = static_cast<size_t>(s.offset) + static_cast<size_t>(vertex) * s.stride + el.offset;
    Vec4 r = V(0, 0, 0, 1);
    auto have = [&](size_t n) { return s.data && at + n <= s.size; };
    auto f32 = [&](int i) { float f; std::memcpy(&f, s.data + at + i * 4, 4); return f; };
    auto s16 = [&](int i) { int16_t v; std::memcpy(&v, s.data + at + i * 2, 2); return v; };
    auto u16 = [&](int i) { uint16_t v; std::memcpy(&v, s.data + at + i * 2, 2); return v; };
    switch (el.type) {
        case 0: case 1: case 2: case 3: { const int n = static_cast<int>(el.type) + 1; if (have(n * 4)) for (int i = 0; i < n; ++i) r[i] = f32(i); break; }
        case 4: if (have(4)) { uint32_t v; std::memcpy(&v, s.data + at, 4); r = Unpack(v); } break;   // D3DCOLOR -> (r, g, b, a)
        case 5: if (have(4)) for (int i = 0; i < 4; ++i) r[i] = s.data[at + i]; break;                  // UBYTE4
        case 8: if (have(4)) for (int i = 0; i < 4; ++i) r[i] = s.data[at + i] / 255.0f; break;         // UBYTE4N
        case 6: if (have(4)) { r[0] = s16(0); r[1] = s16(1); } break;
        case 7: if (have(8)) for (int i = 0; i < 4; ++i) r[i] = s16(i); break;
        case 9: if (have(4)) { r[0] = std::max(-1.f, s16(0) / 32767.f); r[1] = std::max(-1.f, s16(1) / 32767.f); } break;
        case 10: if (have(8)) for (int i = 0; i < 4; ++i) r[i] = std::max(-1.f, s16(i) / 32767.f); break;
        case 11: if (have(4)) { r[0] = u16(0) / 65535.f; r[1] = u16(1) / 65535.f; } break;
        case 12: if (have(8)) for (int i = 0; i < 4; ++i) r[i] = u16(i) / 65535.f; break;
        case 15: if (have(4)) { r[0] = Half(u16(0)); r[1] = Half(u16(1)); } break;
        case 16: if (have(8)) for (int i = 0; i < 4; ++i) r[i] = Half(u16(i)); break;
        default: break;
    }
    return r;
}

// ---------------------------------------------------------------------------------------------
// Raster

constexpr int kVaryings = 12; // diffuse, specular, t0..t7, fog, spare
struct ClipVertex {
    Vec4 pos;        // clip space (or screen space when pretransformed)
    Vec4 var[kVaryings];
};

struct RasterVertex {
    float x, y, z, inv_w;
    Vec4 var[kVaryings];
};

void MatMul(const float* a, const float* b, float* out) { // row-major 4x4: out = a * b
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a[r * 4 + k] * b[k * 4 + c];
            out[r * 4 + c] = s;
        }
}

uint32_t RS(const DrawCall& c, uint32_t state) { return c.render_state ? c.render_state(state) : 0u; }

float BlendFactor(uint32_t f, const Vec4& src, const Vec4& dst, int ch, const Vec4& factor) {
    const bool alpha_ch = ch == 3;
    switch (f) {
        case 1: return 0;
        case 2: return 1;
        case 3: return src[ch];
        case 4: return 1 - src[ch];
        case 5: return src[3];
        case 6: return 1 - src[3];
        case 7: return dst[3];
        case 8: return 1 - dst[3];
        case 9: return dst[ch];
        case 10: return 1 - dst[ch];
        case 11: return alpha_ch ? 1.f : std::min(src[3], 1 - dst[3]);
        case 14: return factor[ch];
        case 15: return 1 - factor[ch];
        default: return 1;
    }
}

bool PassCompare(uint32_t func, float a, float ref) {
    switch (func) {
        case 1: return false; case 2: return a < ref; case 3: return a == ref; case 4: return a <= ref;
        case 5: return a > ref; case 6: return a != ref; case 7: return a >= ref; default: return true;
    }
}

struct PixelContext {
    const DrawCall* call = nullptr;
    Target* target = nullptr;
    const Program* ps = nullptr;
    const DecodedTexture* tex[16]{};
    bool depth_test = false, depth_write = false;
    uint32_t depth_func = 4;
    bool blend = false;
    uint32_t src_blend = 2, dst_blend = 1, blend_op = 1;
    bool alpha_test = false;
    uint32_t alpha_func = 8;
    float alpha_ref = 0;
    uint32_t write_mask = 0xF;
    Vec4 tfactor, blend_factor;
    int32_t clip[4]{}; // left, top, right, bottom (exclusive)
};

Vec4 StageArg(uint32_t arg, const Vec4& diffuse, const Vec4& specular, const Vec4& current, const Vec4& tex, const Vec4& tfactor, const Vec4& temp, uint32_t stage_const = 0) {
    Vec4 v;
    switch (arg & 0xFu) {
        case 0: v = diffuse; break;
        case 1: v = current; break;
        case 2: v = tex; break;
        case 3: v = tfactor; break;
        case 4: v = specular; break;
        case 5: v = temp; break;
        case 6: v = V(((stage_const >> 16) & 0xFFu) / 255.0f, ((stage_const >> 8) & 0xFFu) / 255.0f, (stage_const & 0xFFu) / 255.0f,
                      (stage_const >> 24) / 255.0f); break; // D3DTA_CONSTANT = D3DTSS_CONSTANT (D3DCOLOR)
        default: v = V(1, 1, 1, 1); break;
    }
    if (arg & 0x10u) for (float& f : v.v) f = 1 - f;          // COMPLEMENT
    if (arg & 0x20u) v = Broadcast(v[3]);                      // ALPHAREPLICATE
    return v;
}

float StageOp(uint32_t op, float a1, float a2, float a0, const Vec4& diffuse, const Vec4& tex, const Vec4& tfactor, const Vec4& current, int ch,
              const Vec4& arg1v, const Vec4& arg2v) {
    switch (op) {
        case 2: return a1;
        case 3: return a2;
        case 4: return a1 * a2;
        case 5: return 2 * a1 * a2;
        case 6: return 4 * a1 * a2;
        case 7: return a1 + a2;
        case 8: return a1 + a2 - 0.5f;
        case 9: return 2 * (a1 + a2 - 0.5f);
        case 10: return a1 - a2;
        case 11: return a1 + a2 - a1 * a2;
        case 12: return a1 * diffuse[3] + a2 * (1 - diffuse[3]);
        case 13: return a1 * tex[3] + a2 * (1 - tex[3]);
        case 14: return a1 * tfactor[3] + a2 * (1 - tfactor[3]);
        case 15: return a1 + a2 * (1 - tex[3]);
        case 16: return a1 * current[3] + a2 * (1 - current[3]);
        // D3DTOP_PREMODULATE returns Arg1; the next stage multiplies Current by its texture
        // (FixedFunctionPixel). BUMPENVMAP(LUMINANCE) produce no colour: Current passes.
        // 18..21 are colour ops (D3DTOP docs): the alpha channel is Arg1's.
        case 17: return a1;
        case 18: return ch < 3 ? a1 + arg1v[3] * a2 : a1;                  // MODULATEALPHA_ADDCOLOR
        case 19: return ch < 3 ? a1 * a2 + arg1v[3] : a1;                  // MODULATECOLOR_ADDALPHA
        case 20: return ch < 3 ? (1 - arg1v[3]) * a2 + a1 : a1;            // MODULATEINVALPHA_ADDCOLOR
        case 21: return ch < 3 ? (1 - a1) * a2 + arg1v[3] : a1;            // MODULATEINVCOLOR_ADDALPHA
        case 22: case 23: return current[ch];                              // BUMPENVMAP / BUMPENVMAPLUMINANCE
        case 24: { // DOTPRODUCT3
            float d = 0;
            for (int i = 0; i < 3; ++i) d += (arg1v[i] - 0.5f) * (arg2v[i] - 0.5f);
            (void)ch;
            return std::clamp(4 * d, 0.f, 1.f);
        }
        case 25: return a1 * a2 + a0; // MULTIPLYADD
        case 26: return a0 * a1 + (1 - a0) * a2; // LERP
        default: return a1;
    }
}

Vec4 FixedFunctionPixel(const PixelContext& pc, const Vec4* var) {
    const DrawCall& c = *pc.call;
    const Vec4 diffuse = var[0], specular = var[1];
    Vec4 current = diffuse, temp;
    // Carried to the next stage: BUMPENVMAP(LUMINANCE) texcoord offset / luminance, PREMODULATE.
    float bump_off[2] = {0, 0}, bump_lum = 1;
    uint32_t prev_op = 1;
    auto fbits = [](uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; };
    for (int stage = 0; stage < 8; ++stage) {
        const uint32_t* t = c.tss[stage];
        const uint32_t cop = t[1];
        if (cop == 1 || cop == 0) break; // DISABLE
        const uint32_t tc = t[11] & 0xFFFFu;
        Vec4 tex = V(1, 1, 1, 1);
        if (pc.tex[stage]) {
            const Vec4 uv = var[2 + std::min<uint32_t>(tc, 7)];
            const bool bumped = prev_op == 22 || prev_op == 23;
            tex = SampleTexture(*pc.tex[stage], c.sampler[stage], uv[0] + (bumped ? bump_off[0] : 0.f), uv[1] + (bumped ? bump_off[1] : 0.f));
            if (prev_op == 23) for (int i = 0; i < 3; ++i) tex[i] *= bump_lum; // L modulates this texture
            if (prev_op == 17) for (int i = 0; i < 4; ++i) current[i] = std::clamp(current[i] * tex[i], 0.f, 1.f); // PREMODULATE
        }
        const Vec4 c1 = StageArg(t[2], diffuse, specular, current, tex, pc.tfactor, temp, t[32]);
        const Vec4 c2 = StageArg(t[3], diffuse, specular, current, tex, pc.tfactor, temp, t[32]);
        const Vec4 c0 = StageArg(t[26], diffuse, specular, current, tex, pc.tfactor, temp, t[32]);
        const Vec4 a1 = StageArg(t[5], diffuse, specular, current, tex, pc.tfactor, temp, t[32]);
        const Vec4 a2 = StageArg(t[6], diffuse, specular, current, tex, pc.tfactor, temp, t[32]);
        const Vec4 a0 = StageArg(t[27], diffuse, specular, current, tex, pc.tfactor, temp, t[32]);
        if (cop == 22 || cop == 23) {
            // Signed U, V (biased +128 in R, G by the decode above): D3D9 SNORM, -128 is -1.
            const float du = std::max((std::round(tex[0] * 255.f) - 128.f) / 127.f, -1.f);
            const float dv = std::max((std::round(tex[1] * 255.f) - 128.f) / 127.f, -1.f);
            // D3DTSS_BUMPENVMAT00 (7), 01 (8), 10 (9), 11 (10): u' = u + M00 du + M10 dv, v' = v + M01 du + M11 dv.
            bump_off[0] = fbits(t[7]) * du + fbits(t[9]) * dv;
            bump_off[1] = fbits(t[8]) * du + fbits(t[10]) * dv;
            bump_lum = std::clamp(tex[2] * fbits(t[22]) + fbits(t[23]), 0.f, 1.f); // L * LSCALE + LOFFSET
        }
        Vec4 out;
        for (int ch = 0; ch < 3; ++ch) out[ch] = StageOp(cop, c1[ch], c2[ch], c0[ch], diffuse, tex, pc.tfactor, current, ch, c1, c2);
        const uint32_t aop = t[4];
        out[3] = (aop == 1 || aop == 0) ? current[3] : StageOp(aop, a1[3], a2[3], a0[3], diffuse, tex, pc.tfactor, current, 3, a1, a2);
        if (cop == 24) out[3] = out[0];
        for (float& f : out.v) f = std::clamp(f, 0.f, 1.f);
        if (t[28] == 5u) temp = out; // RESULTARG = D3DTA_TEMP (default D3DTA_CURRENT)
        else current = out;
        prev_op = cop;
    }
    return current;
}

void ShadePixel(const PixelContext& pc, int x, int y, float z, const Vec4* var) {
    Target& tg = *pc.target;
    const size_t idx = static_cast<size_t>(y) * tg.width + x;
    if (pc.depth_test && !tg.depth.empty()) {
        if (!PassCompare(pc.depth_func, z, tg.depth[idx])) return;
    }
    Vec4 col;
    if (pc.ps) {
        ShaderState s;
        s.prog = pc.ps;
        s.cf = pc.call->ps_const;
        s.ci = pc.call->ps_int;
        s.cb = pc.call->ps_bool;
        s.samp = pc.call->sampler;
        for (int i = 0; i < 16; ++i) s.tex[i] = pc.tex[i];
        const int major = Major(pc.ps->version);
        if (major >= 3) {
            for (const auto& [reg, u] : pc.ps->input_usage) {
                if (reg >= 16) continue;
                if (u.first == 10) s.v[reg] = var[u.second ? 1 : 0];                // COLOR
                else if (u.first == 5) s.v[reg] = var[2 + std::min<uint32_t>(u.second, 7)]; // TEXCOORD
            }
        } else {
            s.v[0] = var[0];
            s.v[1] = var[1];
            for (int i = 0; i < 8; ++i) s.t[i] = var[2 + i];
        }
        Run(s);
        if (s.killed) return;
        col = (major >= 2) ? s.oC[0] : s.r[0];
        for (float& f : col.v) f = std::clamp(f, 0.f, 1.f);
    } else {
        col = FixedFunctionPixel(pc, var);
    }
    if (pc.alpha_test && !PassCompare(pc.alpha_func, std::round(col[3] * 255.f), pc.alpha_ref)) return;
    Vec4 dst = Unpack(tg.color[idx]);
    Vec4 out = col;
    if (pc.blend) {
        for (int ch = 0; ch < 4; ++ch) {
            const float s = col[ch] * BlendFactor(pc.src_blend, col, dst, ch, pc.blend_factor);
            const float d = dst[ch] * BlendFactor(pc.dst_blend, col, dst, ch, pc.blend_factor);
            switch (pc.blend_op) {
                case 2: out[ch] = s - d; break;
                case 3: out[ch] = d - s; break;
                case 4: out[ch] = std::min(col[ch], dst[ch]); break;
                case 5: out[ch] = std::max(col[ch], dst[ch]); break;
                default: out[ch] = s + d; break;
            }
        }
    }
    // COLORWRITEENABLE bits: R=1, G=2, B=4, A=8.
    const int map[4] = {0, 1, 2, 3};
    for (int ch = 0; ch < 4; ++ch) if (!(pc.write_mask & (1u << map[ch]))) out[ch] = dst[ch];
    tg.color[idx] = Pack(out);
    if (pc.depth_write && !tg.depth.empty()) tg.depth[idx] = z;
}

void RasterTriangle(const PixelContext& pc, const RasterVertex& a, const RasterVertex& b, const RasterVertex& c, uint32_t cull) {
    const float area = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
    if (area == 0) return;
    if (cull == 2 && area > 0) return; // D3DCULL_CW (y down: area > 0 is clockwise)
    if (cull == 3 && area < 0) return; // D3DCULL_CCW
    const int minx = std::max(pc.clip[0], static_cast<int>(std::ceil(std::min({a.x, b.x, c.x}))));
    const int maxx = std::min(pc.clip[2] - 1, static_cast<int>(std::floor(std::max({a.x, b.x, c.x}))));
    const int miny = std::max(pc.clip[1], static_cast<int>(std::ceil(std::min({a.y, b.y, c.y}))));
    const int maxy = std::min(pc.clip[3] - 1, static_cast<int>(std::floor(std::max({a.y, b.y, c.y}))));
    if (minx > maxx || miny > maxy) return;
    const float inv_area = 1.0f / area;
    Vec4 var[kVaryings];
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            const float px = static_cast<float>(x), py = static_cast<float>(y); // D3D9: pixel centres on integers
            float w0 = ((b.x - px) * (c.y - py) - (c.x - px) * (b.y - py)) * inv_area;
            float w1 = ((c.x - px) * (a.y - py) - (a.x - px) * (c.y - py)) * inv_area;
            float w2 = 1.0f - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0) {
                // Top-left-ish rule: accept the shared edge exactly once by allowing tiny negatives on no side.
                if (w0 < -1e-6f || w1 < -1e-6f || w2 < -1e-6f) continue;
            }
            const float iw = w0 * a.inv_w + w1 * b.inv_w + w2 * c.inv_w;
            const float k = iw != 0 ? 1.0f / iw : 0.0f;
            const float z = w0 * a.z + w1 * b.z + w2 * c.z;
            for (int v = 0; v < kVaryings; ++v)
                for (int ch = 0; ch < 4; ++ch)
                    var[v][ch] = (w0 * a.var[v][ch] * a.inv_w + w1 * b.var[v][ch] * b.inv_w + w2 * c.var[v][ch] * c.inv_w) * k;
            ShadePixel(pc, x, y, z, var);
        }
    }
}

// Clips a triangle against w > epsilon (the near side), then projects and rasterizes it.
void DrawClipTriangle(const PixelContext& pc, const ClipVertex* tri, bool pretransformed, const float vp[6], uint32_t cull) {
    auto project = [&](const ClipVertex& v) {
        RasterVertex r;
        if (pretransformed) {
            r.x = v.pos[0]; r.y = v.pos[1]; r.z = v.pos[2];
            r.inv_w = (v.pos[3] != 0) ? v.pos[3] : 1.0f; // RHW
        } else {
            const float iw = 1.0f / v.pos[3];
            r.x = vp[0] + (v.pos[0] * iw + 1.0f) * 0.5f * vp[2];
            r.y = vp[1] + (1.0f - v.pos[1] * iw) * 0.5f * vp[3];
            r.z = vp[4] + v.pos[2] * iw * (vp[5] - vp[4]);
            r.inv_w = iw;
        }
        for (int i = 0; i < kVaryings; ++i) r.var[i] = v.var[i];
        return r;
    };
    if (pretransformed) {
        RasterTriangle(pc, project(tri[0]), project(tri[1]), project(tri[2]), cull);
        return;
    }
    constexpr float kEps = 1e-5f;
    std::vector<ClipVertex> poly(tri, tri + 3), out;
    for (size_t i = 0; i < poly.size(); ++i) {
        const ClipVertex& p = poly[i];
        const ClipVertex& q = poly[(i + 1) % poly.size()];
        const bool pin = p.pos[3] > kEps, qin = q.pos[3] > kEps;
        if (pin) out.push_back(p);
        if (pin != qin) {
            const float t = (kEps - p.pos[3]) / (q.pos[3] - p.pos[3]);
            ClipVertex m;
            for (int ch = 0; ch < 4; ++ch) m.pos[ch] = p.pos[ch] + (q.pos[ch] - p.pos[ch]) * t;
            for (int v = 0; v < kVaryings; ++v)
                for (int ch = 0; ch < 4; ++ch) m.var[v][ch] = p.var[v][ch] + (q.var[v][ch] - p.var[v][ch]) * t;
            out.push_back(m);
        }
    }
    if (out.size() < 3) return;
    std::vector<RasterVertex> rv;
    for (const ClipVertex& v : out) rv.push_back(project(v));
    for (size_t i = 1; i + 1 < rv.size(); ++i) RasterTriangle(pc, rv[0], rv[i], rv[i + 1], cull);
}

} // namespace

void Clear(Target& t, uint32_t flags, uint32_t color, float z, const std::vector<int32_t>& rects) {
    auto fill = [&](int32_t l, int32_t tp, int32_t r, int32_t b) {
        l = std::max(l, 0); tp = std::max(tp, 0);
        r = std::min<int32_t>(r, static_cast<int32_t>(t.width)); b = std::min<int32_t>(b, static_cast<int32_t>(t.height));
        for (int32_t y = tp; y < b; ++y)
            for (int32_t x = l; x < r; ++x) {
                const size_t i = static_cast<size_t>(y) * t.width + x;
                if (flags & 1u) t.color[i] = color;
                if ((flags & 2u) && !t.depth.empty()) t.depth[i] = z;
            }
    };
    if (rects.empty()) fill(0, 0, static_cast<int32_t>(t.width), static_cast<int32_t>(t.height));
    for (size_t i = 0; i + 4 <= rects.size(); i += 4) fill(rects[i], rects[i + 1], rects[i + 2], rects[i + 3]);
}

void Draw(const DrawCall& c, Target& target) {
    if (target.color.empty() || !c.prim_count) return;
    const std::vector<Element> elems = ElementsFrom(c);
    Program vs, ps;
    if (!c.vs_tokens.empty()) vs = Parse(c.vs_tokens);
    if (!c.ps_tokens.empty()) ps = Parse(c.ps_tokens);

    // Texture decode cache for this draw.
    DecodedTexture decoded[16];
    PixelContext pc;
    pc.call = &c;
    pc.target = &target;
    pc.ps = ps.ok ? &ps : nullptr;
    for (int i = 0; i < 16; ++i) {
        if (!c.textures[i].data) continue;
        decoded[i].w = c.textures[i].width;
        decoded[i].h = c.textures[i].height;
        decoded[i].ok = DecodeTexture(c.textures[i], decoded[i].px);
        pc.tex[i] = &decoded[i];
    }
    pc.depth_test = RS(c, 7) != 0 && !target.depth.empty();
    pc.depth_write = RS(c, 14) != 0;
    pc.depth_func = RS(c, 23);
    pc.blend = RS(c, 27) != 0;
    pc.src_blend = RS(c, 19);
    pc.dst_blend = RS(c, 20);
    pc.blend_op = RS(c, 171);
    pc.alpha_test = RS(c, 15) != 0;
    pc.alpha_func = RS(c, 25);
    pc.alpha_ref = static_cast<float>(RS(c, 24) & 0xFFu);
    pc.write_mask = RS(c, 168);
    pc.tfactor = Unpack(RS(c, 60));
    pc.blend_factor = Unpack(RS(c, 193));
    pc.clip[0] = 0; pc.clip[1] = 0; pc.clip[2] = static_cast<int32_t>(target.width); pc.clip[3] = static_cast<int32_t>(target.height);
    if (RS(c, 174)) {
        pc.clip[0] = std::max<int32_t>(pc.clip[0], static_cast<int32_t>(c.scissor[0]));
        pc.clip[1] = std::max<int32_t>(pc.clip[1], static_cast<int32_t>(c.scissor[1]));
        pc.clip[2] = std::min<int32_t>(pc.clip[2], static_cast<int32_t>(c.scissor[2]));
        pc.clip[3] = std::min<int32_t>(pc.clip[3], static_cast<int32_t>(c.scissor[3]));
    }
    float vp[6] = {static_cast<float>(c.viewport[0]), static_cast<float>(c.viewport[1]), static_cast<float>(c.viewport[2]),
                   static_cast<float>(c.viewport[3]), AsFloat(c.viewport[4]), AsFloat(c.viewport[5])};
    if (vp[2] == 0 || vp[3] == 0) { vp[2] = static_cast<float>(target.width); vp[3] = static_cast<float>(target.height); vp[5] = 1; }
    const uint32_t cull = RS(c, 22);

    bool pretransformed = false;
    for (const Element& e : elems) if (e.usage == 9) pretransformed = true;
    float wvp[16];
    {
        float wv[16];
        MatMul(c.world, c.view, wv);
        MatMul(wv, c.proj, wvp);
    }

    // Vertex processing with a small cache (indexed draws reuse vertices).
    std::unordered_map<uint32_t, ClipVertex> cache;
    auto process = [&](uint32_t vertex) -> const ClipVertex& {
        auto it = cache.find(vertex);
        if (it != cache.end()) return it->second;
        ClipVertex out;
        for (int i = 0; i < kVaryings; ++i) out.var[i] = V(0, 0, 0, 1);
        out.var[0] = V(1, 1, 1, 1);
        if (vs.ok && !pretransformed) {
            ShaderState s;
            s.prog = &vs;
            s.cf = c.vs_const;
            s.ci = c.vs_int;
            s.cb = c.vs_bool;
            for (const Element& e : elems) {
                for (const auto& [reg, u] : vs.input_usage) {
                    if (u.first == e.usage && u.second == e.index && reg < 16) s.v[reg] = FetchElement(c, e, vertex);
                }
            }
            s.oD[0] = V(1, 1, 1, 1);
            Run(s);
            if (Major(vs.version) >= 3) {
                for (const auto& [reg, u] : vs.output_usage) {
                    if (reg >= 12) continue;
                    if (u.first == 0) out.pos = s.o[reg];
                    else if (u.first == 10) out.var[u.second ? 1 : 0] = s.o[reg];
                    else if (u.first == 5 && u.second < 8) out.var[2 + u.second] = s.o[reg];
                }
            } else {
                out.pos = s.oPos;
                out.var[0] = s.oD[0];
                out.var[1] = s.oD[1];
                for (int t = 0; t < 8; ++t) out.var[2 + t] = s.oT[t];
            }
        } else {
            Vec4 pos = V(0, 0, 0, 1);
            for (const Element& e : elems) {
                const Vec4 v = FetchElement(c, e, vertex);
                if (e.usage == 0 || e.usage == 9) { if (e.index == 0) pos = v; }
                else if (e.usage == 10) out.var[e.index ? 1 : 0] = v;
                else if (e.usage == 5 && e.index < 8) out.var[2 + e.index] = v;
            }
            if (pretransformed) {
                out.pos = pos;
            } else {
                for (int k = 0; k < 4; ++k)
                    out.pos[k] = pos[0] * wvp[0 * 4 + k] + pos[1] * wvp[1 * 4 + k] + pos[2] * wvp[2 * 4 + k] + 1.0f * wvp[3 * 4 + k];
                bool has_diffuse = false;
                for (const Element& e : elems) if (e.usage == 10 && e.index == 0) has_diffuse = true;
                if (!has_diffuse) out.var[0] = Unpack(c.material_diffuse);
            }
            // Texture stage TEXCOORDINDEX: stage n reads the set it names.
        }
        return cache.emplace(vertex, out).first->second;
    };

    auto index_at = [&](uint32_t i) -> uint32_t {
        if (!c.indexed) return c.start + i;
        const uint32_t at = c.start + i;
        uint32_t v = 0;
        if (c.index32) { if ((at + 1) * 4u <= c.index_size) std::memcpy(&v, c.indices + at * 4u, 4); }
        else { uint16_t s = 0; if ((at + 1) * 2u <= c.index_size) std::memcpy(&s, c.indices + at * 2u, 2); v = s; }
        return static_cast<uint32_t>(static_cast<int64_t>(v) + c.base_vertex);
    };

    for (uint32_t p = 0; p < c.prim_count; ++p) {
        uint32_t i0, i1, i2;
        switch (c.prim_type) {
            case 4: i0 = index_at(p * 3); i1 = index_at(p * 3 + 1); i2 = index_at(p * 3 + 2); break; // list
            case 5: // strip: alternate winding
                if (p & 1) { i0 = index_at(p + 1); i1 = index_at(p); i2 = index_at(p + 2); }
                else { i0 = index_at(p); i1 = index_at(p + 1); i2 = index_at(p + 2); }
                break;
            case 6: i0 = index_at(0); i1 = index_at(p + 1); i2 = index_at(p + 2); break; // fan
            default: return; // points / lines: not drawn yet
        }
        ClipVertex tri[3] = {process(i0), process(i1), process(i2)};
        DrawClipTriangle(pc, tri, pretransformed, vp, cull);
    }
}

// ---------------------------------------------------------------------------------------------
// PNG (stored deflate blocks: no compression library needed)

namespace {
uint32_t Crc32(const uint8_t* d, size_t n, uint32_t crc = 0) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ d[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
void PutU32(std::vector<uint8_t>& v, uint32_t x) { for (int s = 24; s >= 0; s -= 8) v.push_back(static_cast<uint8_t>(x >> s)); }
void Chunk(std::vector<uint8_t>& png, const char* type, const std::vector<uint8_t>& data) {
    PutU32(png, static_cast<uint32_t>(data.size()));
    std::vector<uint8_t> td(type, type + 4);
    td.insert(td.end(), data.begin(), data.end());
    png.insert(png.end(), td.begin(), td.end());
    PutU32(png, Crc32(td.data(), td.size()));
}
} // namespace

bool WritePng(const std::string& path, uint32_t w, uint32_t h, const uint32_t* argb) {
    std::vector<uint8_t> raw;
    raw.reserve(static_cast<size_t>(h) * (w * 3 + 1));
    for (uint32_t y = 0; y < h; ++y) {
        raw.push_back(0);
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t p = argb[static_cast<size_t>(y) * w + x];
            raw.push_back(static_cast<uint8_t>(p >> 16));
            raw.push_back(static_cast<uint8_t>(p >> 8));
            raw.push_back(static_cast<uint8_t>(p));
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (uint8_t byte : raw) { a = (a + byte) % 65521u; b = (b + a) % 65521u; }
    for (size_t off = 0; off < raw.size() || off == 0; off += 65535) {
        const size_t n = std::min<size_t>(65535, raw.size() - off);
        z.push_back(off + n >= raw.size() ? 1 : 0);
        z.push_back(static_cast<uint8_t>(n)); z.push_back(static_cast<uint8_t>(n >> 8));
        z.push_back(static_cast<uint8_t>(~n)); z.push_back(static_cast<uint8_t>((~n) >> 8));
        z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(off), raw.begin() + static_cast<std::ptrdiff_t>(off + n));
        if (raw.empty()) break;
    }
    PutU32(z, (b << 16) | a);
    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    std::vector<uint8_t> ihdr;
    PutU32(ihdr, w); PutU32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0}); // 8-bit RGB
    Chunk(png, "IHDR", ihdr);
    Chunk(png, "IDAT", z);
    Chunk(png, "IEND", {});
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(png.data(), 1, png.size(), f) == png.size();
    std::fclose(f);
    return ok;
}

} // namespace macky::softraster
