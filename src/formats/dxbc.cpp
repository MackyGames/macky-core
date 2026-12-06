#include "macky/formats/dxbc.hpp"

#include <cstring>

namespace macky::formats {

namespace {

struct Sfi0Bit {
    uint64_t bit;
    const char* name;
};

// SFI0 bits (D3D_SHADER_REQUIRES_* / D3D12_SHADER_FEATURE_*). Same names as aomretold-mac/tools/prepare_shaders.py.
constexpr Sfi0Bit kSfi0Bits[] = {
    {0x1, "doubles"},          {0x2, "early_depth"},       {0x4, "uav_every_stage"},
    {0x8, "uav64"},            {0x10, "minprec"},          {0x20, "doubles_ext"},
    {0x40, "shader_ext_11_1"}, {0x80, "cmp_filter_9"},     {0x100, "tiled"},
    {0x200, "stencil_ref"},    {0x400, "inner_coverage"},  {0x800, "typed_uav"},
    {0x1000, "rov"},           {0x2000, "vp_rt_index"},    {0x4000, "waveops"},
    {0x8000, "int64"},         {0x10000, "viewid"},        {0x20000, "barycentrics"},
    {0x40000, "lowprec16"},    {0x80000, "shading_rate"},  {0x100000, "rayquery"},
    {0x200000, "sampler_feedback"}, {0x400000, "atomic64_typed"}, {0x800000, "atomic64_gs"},
    {0x1000000, "deriv_mesh"}, {0x2000000, "res_heap_index"}, {0x4000000, "smp_heap_index"},
    {0x8000000, "wave_mma"},   {0x10000000, "atomic64_heap"},
};

constexpr uint32_t kHlslcVersion = 7;

void SetError(std::string* error, const std::string& msg) {
    if (error) *error = msg;
}

// Bounds-checked little-endian cursor.
class Reader {
public:
    Reader(const uint8_t* data, size_t size, size_t pos = 0) : data_(data), size_(size), pos_(pos) {}
    bool ok() const { return ok_; }
    size_t pos() const { return pos_; }
    const uint8_t* Take(size_t n) {
        if (!ok_ || n > size_ || pos_ > size_ - n) {
            ok_ = false;
            return nullptr;
        }
        const uint8_t* p = data_ + pos_;
        pos_ += n;
        return p;
    }
    void Skip(size_t n) { Take(n); }
    uint32_t U32() {
        const uint8_t* p = Take(4);
        uint32_t v = 0;
        if (p) std::memcpy(&v, p, 4);
        return v;
    }
    uint8_t U8() {
        const uint8_t* p = Take(1);
        return p ? *p : 0;
    }
    // u32 char count + UTF-16LE, decoded to UTF-8.
    std::string WStr() {
        const uint32_t n = U32();
        if (n > size_) {
            ok_ = false;
            return {};
        }
        const uint8_t* p = Take(static_cast<size_t>(n) * 2);
        std::string out;
        if (!p) return out;
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t c = p[2 * i] | (p[2 * i + 1] << 8);
            if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) {
                const uint32_t lo = p[2 * i + 2] | (p[2 * i + 3] << 8);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                    ++i;
                }
            }
            if (c < 0x80) {
                out.push_back(static_cast<char>(c));
            } else if (c < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (c >> 6)));
                out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
            } else if (c < 0x10000) {
                out.push_back(static_cast<char>(0xE0 | (c >> 12)));
                out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xF0 | (c >> 18)));
                out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
            }
        }
        return out;
    }

private:
    const uint8_t* data_;
    size_t size_;
    size_t pos_;
    bool ok_ = true;
};

std::string Hex(const uint8_t* p, size_t n) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        s.push_back(digits[p[i] >> 4]);
        s.push_back(digits[p[i] & 0xF]);
    }
    return s;
}

} // namespace

const char* Sfi0FlagName(uint64_t bit) {
    for (const auto& b : kSfi0Bits) {
        if (b.bit == bit) return b.name;
    }
    return nullptr;
}

std::vector<std::string> DxilInfo::FlagNames() const {
    std::vector<std::string> names;
    for (const auto& b : kSfi0Bits) {
        if (feature_flags & b.bit) names.emplace_back(b.name);
    }
    return names;
}

std::string DxilInfo::FlagsString() const {
    std::string s;
    for (const auto& n : FlagNames()) {
        if (!s.empty()) s += ',';
        s += n;
    }
    return s.empty() ? "-" : s;
}

const DxbcChunk* DxilInfo::FindChunk(const char* fourcc) const {
    for (const auto& c : chunks) {
        if (c.fourcc == fourcc) return &c;
    }
    return nullptr;
}

std::string DxilStageName(uint32_t kind) {
    static const char* names[] = {"ps", "vs", "gs", "hs", "ds", "cs", "lib", "rgen", "isect",
                                  "ahit", "chit", "miss", "callable", "ms", "as"};
    if (kind < sizeof(names) / sizeof(names[0])) return names[kind];
    return "kind" + std::to_string(kind);
}

bool LooksLikeDxbc(const uint8_t* data, size_t size) {
    return size >= 4 && std::memcmp(data, "DXBC", 4) == 0;
}

bool ParseDxbc(const uint8_t* data, size_t size, DxilInfo& out, std::string* error) {
    out = DxilInfo{};
    Reader r(data, size);
    const uint8_t* magic = r.Take(4);
    if (!magic || std::memcmp(magic, "DXBC", 4) != 0) {
        SetError(error, "container without DXBC magic");
        return false;
    }
    r.Skip(16); // container digest
    if (r.U32() != 1) {
        SetError(error, "DXBC container version is not 1");
        return false;
    }
    const uint32_t total = r.U32();
    if (!r.ok() || total != size) {
        SetError(error, "DXBC size field " + std::to_string(total) + " differs from blob size " + std::to_string(size));
        return false;
    }
    const uint32_t chunk_count = r.U32();
    if (!r.ok() || chunk_count > size / 4) {
        SetError(error, "DXBC chunk table out of range");
        return false;
    }
    std::vector<uint32_t> offsets(chunk_count);
    for (auto& o : offsets) o = r.U32();
    if (!r.ok()) {
        SetError(error, "DXBC chunk table truncated");
        return false;
    }
    for (uint32_t off : offsets) {
        Reader cr(data, size, off);
        const uint8_t* fcc = cr.Take(4);
        const uint32_t csize = cr.U32();
        if (!fcc || !cr.ok() || csize > size - cr.pos()) {
            SetError(error, "DXBC chunk out of range at offset " + std::to_string(off));
            return false;
        }
        DxbcChunk c;
        c.fourcc.assign(reinterpret_cast<const char*>(fcc), 4);
        c.offset = cr.pos();
        c.size = csize;
        out.chunks.push_back(std::move(c));
    }

    const DxbcChunk* dxil = out.FindChunk("DXIL");
    if (!dxil || dxil->size < 4) {
        SetError(error, "container without DXIL chunk (DXBC SM5?)");
        return false;
    }
    uint32_t program_version = 0;
    std::memcpy(&program_version, data + dxil->offset, 4);
    out.stage = DxilStageName(program_version >> 16);
    out.sm = std::to_string((program_version >> 4) & 0xF) + "." + std::to_string(program_version & 0xF);

    if (const DxbcChunk* sfi0 = out.FindChunk("SFI0"); sfi0 && sfi0->size >= 8) {
        std::memcpy(&out.feature_flags, data + sfi0->offset, 8);
    }
    if (const DxbcChunk* hash = out.FindChunk("HASH"); hash && hash->size >= 20) {
        out.module_hash = Hex(data + hash->offset + 4, 16); // skip the 4-byte flags word
    }
    return true;
}

const char* HlslcStageName(uint32_t header_stage) {
    static const char* names[] = {"vs", "ps", "gs", "hs", "ds", "cs"};
    return header_stage < 6 ? names[header_stage] : "";
}

bool ParseHlslc(const uint8_t* data, size_t size, Hlslc& out, std::string* error) {
    out = Hlslc{};
    Reader r(data, size);
    const uint32_t version = r.U32();
    if (!r.ok() || version != kHlslcVersion) {
        SetError(error, "hlslc version " + std::to_string(version) + " not supported (expected 7)");
        return false;
    }
    out.source = r.WStr();
    out.entry_point = r.WStr();
    out.header_stage = r.U32();
    r.U32();
    r.U8();
    const uint32_t n_defines = r.U32();
    if (!r.ok() || n_defines > size) {
        SetError(error, "hlslc defines table out of range");
        return false;
    }
    for (uint32_t i = 0; i < n_defines && r.ok(); ++i) {
        std::string name = r.WStr();
        std::string value = r.WStr();
        out.defines.emplace_back(std::move(name), std::move(value));
    }
    const uint32_t n_includes = r.U32();
    if (!r.ok() || n_includes > size) {
        SetError(error, "hlslc includes table out of range");
        return false;
    }
    for (uint32_t i = 0; i < n_includes && r.ok(); ++i) {
        out.includes.push_back(r.WStr());
        r.Skip(16); // SYSTEMTIME of the include's last write
    }
    for (auto& t : out.numthreads) t = r.U32();
    r.Skip(4 + 3);
    const uint32_t dxbc_size = r.U32();
    const uint8_t* dxbc = r.Take(dxbc_size);
    if (!r.ok() || !dxbc) {
        SetError(error, "hlslc truncated before the DXBC container");
        return false;
    }
    out.dxbc.assign(dxbc, dxbc + dxbc_size);
    if (!ParseDxbc(out.dxbc, out.info, error)) {
        return false;
    }
    const char* expected = HlslcStageName(out.header_stage);
    if (out.info.stage != expected) {
        SetError(error, std::string("header stage '") + expected + "' differs from DXIL stage '" + out.info.stage + "'");
        return false;
    }
    return true;
}

} // namespace macky::formats
