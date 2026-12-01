#include "macky/pipeline_key.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace macky {

namespace {

inline uint64_t SplitMix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

uint32_t Fnv1a(std::string_view s) {
    uint32_t h = 2166136261u;
    for (unsigned char c : s) { h ^= c; h *= 16777619u; }
    return h;
}

void PutHex(std::string& out, uint64_t v) {
    char buf[20];
    const auto r = std::to_chars(buf, buf + sizeof(buf), v, 16);
    out.append(buf, r.ptr);
}

void PutList(std::string& out, const uint32_t* v, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (i) out += ',';
        PutHex(out, v[i]);
    }
    if (n == 0) out += '-';
}

bool GetHex(std::string_view s, uint64_t* v) {
    if (s.empty() || s.size() > 16) return false;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), *v, 16);
    return r.ec == std::errc() && r.ptr == s.data() + s.size();
}

bool GetList(std::string_view s, uint32_t* out, size_t n) {
    if (n == 0) return s == "-";
    for (size_t i = 0; i < n; ++i) {
        const size_t comma = s.find(',');
        const std::string_view tok = s.substr(0, comma);
        uint64_t v = 0;
        if (!GetHex(tok, &v) || v > 0xFFFFFFFFull) return false;
        out[i] = static_cast<uint32_t>(v);
        if (i + 1 < n) {
            if (comma == std::string_view::npos) return false;
            s.remove_prefix(comma + 1);
        } else if (comma != std::string_view::npos) {
            return false;
        }
    }
    return true;
}

} // namespace

size_t PipelineKeyHash::operator()(const PipelineKey& k) const {
    uint64_t words[sizeof(PipelineKey) / 8];
    std::memcpy(words, &k, sizeof(words));
    uint64_t h = 0xCBF29CE484222325ull; // FNV offset basis as the seed
    for (uint64_t w : words) h = SplitMix64(h ^ w);
    return static_cast<size_t>(h);
}

void NormalizePipelineKey(PipelineKey* k) {
    if (!k->blend) k->blend_rgb = k->blend_alpha = 0;
    if (k->pixel_shader) k->flat_shade = 0;          // only the fixed-function fragment has the flat variant
    else k->float_rt_mask = 0;                       // ... and only a pixel shader has float-target variants
    if (!k->vertex_shader) k->dec_masks = 0;         // 10-10-10-2 inputs are a vertex shader variant
    for (uint32_t i = 0; i < kGpuMaxRenderTargets; ++i) {
        if (!k->color_formats[i]) k->write_mask &= ~(0xFu << (i * 4u));
    }
    for (uint32_t s = 0; s < kGpuMaxStreams; ++s) {
        if (!(k->stream_mask & (1u << s))) { k->strides[s] = 0; k->step_rates[s] = 0; }
        else if (!k->strides[s]) k->step_rates[s] = 0;
    }
}

std::string FormatPipelineKey(const PipelineKey& k) {
    std::string s = "P" + std::to_string(kPsoKeyVersion);
    const auto field = [&s](uint64_t v) { s += '\t'; PutHex(s, v); };
    const auto list = [&s](const uint32_t* v, size_t n) { s += '\t'; PutList(s, v, n); };
    field(k.vertex_shader);
    field(k.pixel_shader);
    field(k.ff_bits);
    field(k.attr_count);
    list(k.attrs, k.attr_count);
    list(k.attr_offsets, k.attr_count);
    field(k.stream_mask);
    list(k.strides, kGpuMaxStreams);
    field(k.blend);
    field(k.blend_rgb);
    field(k.blend_alpha);
    field(k.write_mask);
    list(k.color_formats, kGpuMaxRenderTargets);
    field(k.depth_format);
    field(k.sample_count);
    field(k.float_rt_mask);
    field(k.flat_shade);
    field(k.dec_masks);
    list(k.step_rates, kGpuMaxStreams);
    const uint32_t check = Fnv1a(s);
    s += '\t';
    PutHex(s, check);
    return s;
}

bool ParsePipelineKey(std::string_view line, PipelineKey* out) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) line.remove_suffix(1);
    const size_t last_tab = line.rfind('\t');
    if (last_tab == std::string_view::npos) return false;
    uint64_t check = 0;
    if (!GetHex(line.substr(last_tab + 1), &check) || check != Fnv1a(line.substr(0, last_tab))) return false;
    std::vector<std::string_view> f;
    std::string_view rest = line.substr(0, last_tab);
    for (;;) {
        const size_t t = rest.find('\t');
        f.push_back(rest.substr(0, t));
        if (t == std::string_view::npos) break;
        rest.remove_prefix(t + 1);
    }
    if (f.size() != 20 || f[0] != "P" + std::to_string(kPsoKeyVersion)) return false;
    PipelineKey k;
    uint64_t v = 0;
    const auto num32 = [&](std::string_view s, uint32_t* dst) {
        if (!GetHex(s, &v) || v > 0xFFFFFFFFull) return false;
        *dst = static_cast<uint32_t>(v);
        return true;
    };
    if (!GetHex(f[1], &k.vertex_shader) || !GetHex(f[2], &k.pixel_shader)) return false;
    if (!num32(f[3], &k.ff_bits) || !num32(f[4], &k.attr_count) || k.attr_count > kPsoKeyMaxAttrs) return false;
    if (!GetList(f[5], k.attrs, k.attr_count) || !GetList(f[6], k.attr_offsets, k.attr_count)) return false;
    if (!num32(f[7], &k.stream_mask) || !GetList(f[8], k.strides, kGpuMaxStreams)) return false;
    if (!num32(f[9], &k.blend) || !num32(f[10], &k.blend_rgb) || !num32(f[11], &k.blend_alpha) || !num32(f[12], &k.write_mask)) return false;
    if (!GetList(f[13], k.color_formats, kGpuMaxRenderTargets)) return false;
    if (!num32(f[14], &k.depth_format) || !num32(f[15], &k.sample_count) || !num32(f[16], &k.float_rt_mask)) return false;
    if (!num32(f[17], &k.flat_shade) || !num32(f[18], &k.dec_masks) || k.flat_shade > 1) return false;
    if (!GetList(f[19], k.step_rates, kGpuMaxStreams)) return false;
    if (k.sample_count == 0 || k.sample_count > 8 || k.stream_mask >> kGpuMaxStreams) return false;
    // A key that formats back to another text carried junk the fixed layout would drop.
    *out = k;
    return true;
}

void PsoList::Open(const std::string& user_path, const std::string& seed_path) {
    std::lock_guard<std::mutex> lock(mu_);
    user_path_ = user_path;
    keys_.clear();
    set_.clear();
    stats_ = {};
    if (!seed_path.empty()) ReadLocked(seed_path);
    user_existed_ = !user_path.empty() && ReadLocked(user_path);
}

bool PsoList::ReadLocked(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#' || line == "\r") continue;
        ++stats_.lines;
        PipelineKey k;
        if (!ParsePipelineKey(line, &k)) {
            // An intact line of another format version (P<n>) is not damage: ignored on its own.
            const std::string prefix = "P" + std::to_string(kPsoKeyVersion) + "\t";
            const bool versioned = line.size() > 3 && line[0] == 'P' && line.find('\t') != std::string::npos &&
                                   line.find_first_not_of("0123456789", 1) == line.find('\t') && line.compare(0, prefix.size(), prefix) != 0;
            if (versioned) ++stats_.other_version; else ++stats_.corrupt;
            continue;
        }
        NormalizePipelineKey(&k);
        if (!set_.insert(k).second) { ++stats_.duplicates; continue; }
        keys_.push_back(k);
    }
    return true;
}

bool PsoList::LoadFile(const std::string& path) {
    std::lock_guard<std::mutex> lock(mu_);
    return ReadLocked(path);
}

std::string ExportPsoSeed(const std::vector<std::string>& paths, PsoListStats* stats) {
    PsoList list;
    list.Open("", "");
    for (const std::string& p : paths) list.LoadFile(p);
    if (stats) *stats = list.Stats();
    std::string out = "# macky pipeline seed list v1: shader-bytecode hashes and pipeline state only (no game bytes)\n";
    for (const PipelineKey& k : list.Keys()) out += FormatPipelineKey(k) + "\n";
    return out;
}

std::vector<PipelineKey> PsoList::Keys() const {
    std::lock_guard<std::mutex> lock(mu_);
    return keys_;
}

size_t PsoList::Size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return keys_.size();
}

bool PsoList::Contains(const PipelineKey& raw) const {
    PipelineKey key = raw;
    NormalizePipelineKey(&key);
    std::lock_guard<std::mutex> lock(mu_);
    return set_.count(key) != 0;
}

PsoListStats PsoList::Stats() const {
    std::lock_guard<std::mutex> lock(mu_);
    return stats_;
}

bool PsoList::Add(const PipelineKey& raw) {
    PipelineKey key = raw;
    NormalizePipelineKey(&key);
    std::lock_guard<std::mutex> lock(mu_);
    if (user_path_.empty() || set_.count(key)) return false;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(user_path_).parent_path(), ec);
    const int fd = ::open(user_path_.c_str(), O_RDWR | O_APPEND | O_CREAT, 0644);
    if (fd < 0) return false;
    std::string text;
    struct stat st {};
    if (::fstat(fd, &st) == 0) {
        if (st.st_size == 0) {
            text = "# macky pipeline list v1: one pipeline per line, append-only (never trimmed)\n";
        } else {
            char last = '\n';
            if (::pread(fd, &last, 1, st.st_size - 1) == 1 && last != '\n') text = "\n"; // torn last line
        }
    }
    text += FormatPipelineKey(key);
    text += '\n';
    const bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size()); // one write
    ::close(fd);
    if (!ok) return false;
    set_.insert(key);
    keys_.push_back(key);
    return true;
}

} // namespace macky
