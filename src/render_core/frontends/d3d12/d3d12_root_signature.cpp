#include "macky/d3d12/d3d12_root_signature.hpp"

#include <cstring>

namespace macky::d3d12 {

namespace {

// ---- MD5 core (RFC 1321) --------------------------------------------------------------------
struct Md5 {
    uint32_t s[4] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u};

    static uint32_t Rotl(uint32_t x, int c) { return (x << c) | (x >> (32 - c)); }

    void Block(const uint8_t* p) {
        static const uint32_t K[64] = {
            0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
            0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
            0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
            0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
            0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
            0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
            0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
            0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
        static const int R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                  5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                  4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                  6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
        uint32_t m[16];
        for (int i = 0; i < 16; ++i)
            m[i] = static_cast<uint32_t>(p[4 * i]) | (static_cast<uint32_t>(p[4 * i + 1]) << 8) |
                   (static_cast<uint32_t>(p[4 * i + 2]) << 16) | (static_cast<uint32_t>(p[4 * i + 3]) << 24);
        uint32_t a = s[0], b = s[1], c = s[2], d = s[3];
        for (int i = 0; i < 64; ++i) {
            uint32_t f;
            int g;
            if (i < 16) { f = (b & c) | (~b & d); g = i; }
            else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
            else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
            else { f = c ^ (b | ~d); g = (7 * i) & 15; }
            const uint32_t t = d;
            d = c;
            c = b;
            b = b + Rotl(a + f + K[i] + m[g], R[i]);
            a = t;
        }
        s[0] += a; s[1] += b; s[2] += c; s[3] += d;
    }
};

void Put32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

uint32_t Get32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

float GetF32(const uint8_t* p) {
    const uint32_t u = Get32(p);
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

uint32_t F32Bits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

// Bounds-checked u32 reader over one RTS0 part.
struct Reader {
    const uint8_t* p;
    size_t n;
    bool ok = true;
    uint32_t U32(size_t off) {
        if (off > n || n - off < 4) { ok = false; return 0; }
        return Get32(p + off);
    }
    float F32(size_t off) {
        if (off > n || n - off < 4) { ok = false; return 0.0f; }
        return GetF32(p + off);
    }
};

bool ParseRts0(const uint8_t* p, size_t n, RootSignatureDesc& out, std::string& error) {
    Reader r{p, n};
    out = {};
    out.version = r.U32(0);
    const uint32_t num_params = r.U32(4), params_off = r.U32(8);
    const uint32_t num_samplers = r.U32(12), samplers_off = r.U32(16);
    out.flags = r.U32(20);
    if (!r.ok) { error = "RTS0 header truncated"; return false; }
    if (out.version != kRootSignatureVersion1_0 && out.version != kRootSignatureVersion1_1) {
        error = "RTS0 version " + std::to_string(out.version) + " unknown";
        return false;
    }
    const bool v11 = out.version == kRootSignatureVersion1_1;
    // Every element costs at least 12 bytes: refuse counts the part cannot hold before allocating.
    if (num_params > n / 12 || num_samplers > n / 52) { error = "RTS0 counts exceed the part size"; return false; }
    out.params.resize(num_params);
    for (uint32_t i = 0; i < num_params; ++i) {
        RootParameter& rp = out.params[i];
        const size_t h = static_cast<size_t>(params_off) + 12u * i;
        rp.type = r.U32(h);
        rp.visibility = r.U32(h + 4);
        const size_t pay = r.U32(h + 8);
        switch (rp.type) {
            case kRootParamDescriptorTable: {
                const uint32_t nr = r.U32(pay), ro = r.U32(pay + 4);
                const size_t stride = v11 ? 24 : 20;
                if (nr > n / stride) { error = "RTS0 range count exceeds the part size"; return false; }
                rp.ranges.resize(nr);
                for (uint32_t k = 0; k < nr; ++k) {
                    const size_t o = static_cast<size_t>(ro) + stride * k;
                    RootDescriptorRange& dr = rp.ranges[k];
                    dr.type = r.U32(o);
                    dr.num_descriptors = r.U32(o + 4);
                    dr.base_register = r.U32(o + 8);
                    dr.space = r.U32(o + 12);
                    if (v11) {
                        dr.flags = r.U32(o + 16);
                        dr.offset = r.U32(o + 20);
                    } else {
                        dr.offset = r.U32(o + 16);
                    }
                }
                break;
            }
            case kRootParam32BitConstants:
                rp.shader_register = r.U32(pay);
                rp.space = r.U32(pay + 4);
                rp.num_32bit_values = r.U32(pay + 8);
                break;
            case kRootParamCbv:
            case kRootParamSrv:
            case kRootParamUav:
                rp.shader_register = r.U32(pay);
                rp.space = r.U32(pay + 4);
                if (v11) rp.flags = r.U32(pay + 8);
                break;
            default:
                error = "RTS0 parameter " + std::to_string(i) + " has unknown type " + std::to_string(rp.type);
                return false;
        }
        if (!r.ok) { error = "RTS0 parameter " + std::to_string(i) + " out of bounds"; return false; }
    }
    out.samplers.resize(num_samplers);
    for (uint32_t i = 0; i < num_samplers; ++i) {
        const size_t o = static_cast<size_t>(samplers_off) + 52u * i;
        StaticSampler& s = out.samplers[i];
        s.filter = r.U32(o);
        s.address_u = r.U32(o + 4);
        s.address_v = r.U32(o + 8);
        s.address_w = r.U32(o + 12);
        s.mip_lod_bias = r.F32(o + 16);
        s.max_anisotropy = r.U32(o + 20);
        s.comparison_func = r.U32(o + 24);
        s.border_color = r.U32(o + 28);
        s.min_lod = r.F32(o + 32);
        s.max_lod = r.F32(o + 36);
        s.shader_register = r.U32(o + 40);
        s.space = r.U32(o + 44);
        s.visibility = r.U32(o + 48);
    }
    if (!r.ok) { error = "RTS0 static samplers out of bounds"; return false; }
    return true;
}

} // namespace

// ================================================================================================
// DXBC container
// ================================================================================================

void ComputeDxbcChecksum(const uint8_t* data, size_t size, uint32_t out[4]) {
    Md5 md5;
    const uint8_t* p = data + 20;
    const size_t len = size >= 20 ? size - 20 : 0;
    const size_t full = len & ~static_cast<size_t>(63);
    for (size_t i = 0; i < full; i += 64) md5.Block(p + i);
    const size_t left = len - full;
    const uint32_t bits = static_cast<uint32_t>(len * 8u);
    uint8_t block[64] = {};
    if (left >= 56) {
        std::memcpy(block, p + full, left);
        block[left] = 0x80;
        md5.Block(block);
        std::memset(block, 0, sizeof(block));
        Put32(block, bits);
    } else {
        Put32(block, bits);
        std::memcpy(block + 4, p + full, left);
        block[4 + left] = 0x80;
    }
    Put32(block + 60, (bits >> 2) | 1u);
    md5.Block(block);
    for (int i = 0; i < 4; ++i) out[i] = md5.s[i];
}

namespace {

// Header sanity: magic, declared size within the buffer, part table inside it.
bool DxbcHeader(const uint8_t* data, size_t size, uint32_t* total, uint32_t* parts) {
    if (!data || size < 32 || Get32(data) != FourCC('D', 'X', 'B', 'C')) return false;
    *total = Get32(data + 24);
    *parts = Get32(data + 28);
    if (*total < 32 || *total > size) return false;
    if (*parts > (*total - 32) / 4) return false;
    return true;
}

} // namespace

bool DxbcChecksumValid(const uint8_t* data, size_t size) {
    uint32_t total = 0, parts = 0;
    if (!DxbcHeader(data, size, &total, &parts)) return false;
    uint32_t sum[4];
    ComputeDxbcChecksum(data, total, sum);
    for (int i = 0; i < 4; ++i)
        if (Get32(data + 4 + 4 * i) != sum[i]) return false;
    return true;
}

bool FindDxbcPart(const uint8_t* data, size_t size, uint32_t fourcc, const uint8_t** part, size_t* part_size) {
    uint32_t total = 0, parts = 0;
    if (!DxbcHeader(data, size, &total, &parts)) return false;
    for (uint32_t i = 0; i < parts; ++i) {
        const uint32_t off = Get32(data + 32 + 4 * i);
        if (off > total || total - off < 8) return false;
        const uint32_t cc = Get32(data + off), len = Get32(data + off + 4);
        if (len > total - off - 8) return false;
        if (cc == fourcc) {
            *part = data + off + 8;
            *part_size = len;
            return true;
        }
    }
    return false;
}

// ================================================================================================
// Root signatures
// ================================================================================================

bool ValidateRootSignature(const RootSignatureDesc& desc, std::string& error) {
    const bool v11 = desc.version == kRootSignatureVersion1_1;
    if (!v11 && desc.version != kRootSignatureVersion1_0) {
        error = "unknown root signature version " + std::to_string(desc.version);
        return false;
    }
    for (size_t i = 0; i < desc.params.size(); ++i) {
        const RootParameter& p = desc.params[i];
        const std::string where = "root parameter " + std::to_string(i) + ": ";
        if (p.type > kRootParamUav) { error = where + "unknown ParameterType"; return false; }
        if (p.visibility > kShaderVisibilityMax) { error = where + "unknown ShaderVisibility"; return false; }
        if (!v11 && p.flags) { error = where + "root descriptor flags need version 1.1"; return false; }
        if (p.type != kRootParamDescriptorTable) continue;
        if (p.ranges.empty()) { error = where + "descriptor table without ranges"; return false; }
        bool sampler = false, other = false;
        for (const RootDescriptorRange& r : p.ranges) {
            if (r.type > kRangeSampler) { error = where + "unknown descriptor range type"; return false; }
            if (r.num_descriptors == 0) { error = where + "descriptor range with 0 descriptors"; return false; }
            if (!v11 && r.flags) { error = where + "descriptor range flags need version 1.1"; return false; }
            (r.type == kRangeSampler ? sampler : other) = true;
        }
        if (sampler && other) { error = where + "a table cannot mix sampler ranges with CBV/SRV/UAV ranges"; return false; }
    }
    for (size_t i = 0; i < desc.samplers.size(); ++i) {
        if (desc.samplers[i].visibility > kShaderVisibilityMax) {
            error = "static sampler " + std::to_string(i) + ": unknown ShaderVisibility";
            return false;
        }
    }
    return true;
}

bool SerializeRootSignature(const RootSignatureDesc& desc, std::vector<uint8_t>& out, std::string& error) {
    if (!ValidateRootSignature(desc, error)) return false;
    const bool v11 = desc.version == kRootSignatureVersion1_1;

    // RTS0 part: header, parameter headers, payloads in parameter order, static samplers.
    std::vector<uint8_t> rts;
    auto put = [&rts](uint32_t v) {
        const size_t o = rts.size();
        rts.resize(o + 4);
        Put32(rts.data() + o, v);
    };
    auto patch = [&rts](size_t off, uint32_t v) { Put32(rts.data() + off, v); };
    const auto np = static_cast<uint32_t>(desc.params.size());
    const auto ns = static_cast<uint32_t>(desc.samplers.size());
    put(desc.version); put(np); put(24); put(ns); put(0); put(desc.flags);
    for (const RootParameter& p : desc.params) { put(p.type); put(p.visibility); put(0); }
    for (uint32_t i = 0; i < np; ++i) {
        const RootParameter& p = desc.params[i];
        patch(24 + 12u * i + 8, static_cast<uint32_t>(rts.size()));
        switch (p.type) {
            case kRootParamDescriptorTable: {
                put(static_cast<uint32_t>(p.ranges.size()));
                put(static_cast<uint32_t>(rts.size() + 4));
                for (const RootDescriptorRange& r : p.ranges) {
                    put(r.type); put(r.num_descriptors); put(r.base_register); put(r.space);
                    if (v11) put(r.flags);
                    put(r.offset);
                }
                break;
            }
            case kRootParam32BitConstants:
                put(p.shader_register); put(p.space); put(p.num_32bit_values);
                break;
            default:
                put(p.shader_register); put(p.space);
                if (v11) put(p.flags);
                break;
        }
    }
    patch(16, ns ? static_cast<uint32_t>(rts.size()) : 0u);
    for (const StaticSampler& s : desc.samplers) {
        put(s.filter); put(s.address_u); put(s.address_v); put(s.address_w); put(F32Bits(s.mip_lod_bias));
        put(s.max_anisotropy); put(s.comparison_func); put(s.border_color); put(F32Bits(s.min_lod));
        put(F32Bits(s.max_lod)); put(s.shader_register); put(s.space); put(s.visibility);
    }

    // Container: header (32) + one part offset (4) + part header (8) + RTS0.
    const uint32_t part_off = 36;
    const auto total = static_cast<uint32_t>(part_off + 8 + rts.size());
    out.assign(total, 0);
    Put32(out.data(), FourCC('D', 'X', 'B', 'C'));
    Put32(out.data() + 20, 1);   // container version
    Put32(out.data() + 24, total);
    Put32(out.data() + 28, 1);   // part count
    Put32(out.data() + 32, part_off);
    Put32(out.data() + part_off, FourCC('R', 'T', 'S', '0'));
    Put32(out.data() + part_off + 4, static_cast<uint32_t>(rts.size()));
    std::memcpy(out.data() + part_off + 8, rts.data(), rts.size());
    uint32_t sum[4];
    ComputeDxbcChecksum(out.data(), out.size(), sum);
    for (int i = 0; i < 4; ++i) Put32(out.data() + 4 + 4 * i, sum[i]);
    return true;
}

bool ParseRootSignature(const uint8_t* data, size_t size, RootSignatureDesc& out, std::string& error) {
    if (!data || size < 24) { error = "root signature blob too small"; return false; }
    if (Get32(data) == FourCC('D', 'X', 'B', 'C')) {
        const uint8_t* part = nullptr;
        size_t part_size = 0;
        if (!FindDxbcPart(data, size, FourCC('R', 'T', 'S', '0'), &part, &part_size)) {
            error = "DXBC container without a root signature (RTS0) part";
            return false;
        }
        return ParseRts0(part, part_size, out, error);
    }
    return ParseRts0(data, size, out, error);
}

bool RootArgumentLayout::operator==(const RootArgumentLayout& o) const {
    if (size != o.size || static_samplers != o.static_samplers || params.size() != o.params.size()) return false;
    for (size_t i = 0; i < params.size(); ++i)
        if (params[i].type != o.params[i].type || params[i].offset != o.params[i].offset ||
            params[i].size != o.params[i].size)
            return false;
    return true;
}

RootArgumentLayout ComputeRootArgumentLayout(const RootSignatureDesc& desc) {
    RootArgumentLayout l;
    uint32_t at = 0;
    for (const RootParameter& p : desc.params) {
        RootArgumentLayout::Param x;
        x.type = p.type;
        if (p.type == kRootParam32BitConstants) {
            x.offset = (at + 3u) & ~3u;
            x.size = 4u * p.num_32bit_values;
        } else {   // table or root descriptor: one 64-bit GPU address
            x.offset = (at + 7u) & ~7u;
            x.size = 8;
        }
        at = x.offset + x.size;
        l.params.push_back(x);
    }
    if (!desc.samplers.empty()) {
        l.static_samplers = (at + 7u) & ~7u;
        at = l.static_samplers + 8;
    }
    l.size = (at + 7u) & ~7u;
    return l;
}

} // namespace macky::d3d12
