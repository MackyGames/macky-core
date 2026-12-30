#include "state.hpp"

#include "macky/d3d12/d3d12_pso_key.hpp"
#include "macky/pipeline_key.hpp"
#include "macky/seed_update.hpp"

#if defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/sha.h>  // Linux: only the CI seed tools (tools/ci/build_seed_tools.sh)
#endif
#include <zlib.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string_view>
#include <sstream>

namespace macky::shared_cache::detail {

bool ReadFile(const fs::path& p, std::string* out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool WriteAtomic(const fs::path& p, const std::string& data) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = p.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!f) return false;
    }
    fs::rename(tmp, p, ec);
    return !ec;
}

uint64_t Fnv64(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    return h;
}

std::string Sha256Hex(const std::string& data) {
    unsigned char d[32];
#if defined(__APPLE__)
    CC_SHA256(data.data(), static_cast<CC_LONG>(data.size()), d);
#else
    SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), d);
#endif
    char hex[2 * 32 + 1];
    for (int i = 0; i < 32; ++i) std::snprintf(hex + 2 * i, 3, "%02x", d[i]);
    return hex;
}

std::string Base64(const std::string& in) {
    static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8) | uint8_t(in[i + 2]);
        out += k[v >> 18]; out += k[(v >> 12) & 63]; out += k[(v >> 6) & 63]; out += k[v & 63];
    }
    if (i + 1 == in.size()) {
        const uint32_t v = uint8_t(in[i]) << 16;
        out += k[v >> 18]; out += k[(v >> 12) & 63]; out += "==";
    } else if (i + 2 == in.size()) {
        const uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8);
        out += k[v >> 18]; out += k[(v >> 12) & 63]; out += k[(v >> 6) & 63]; out += '=';
    }
    return out;
}

bool Gzip(const std::string& in, std::string* out) {
    out->clear();
    if (in.empty()) return true;
    z_stream z{};
    if (deflateInit2(&z, Z_BEST_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
    out->resize(deflateBound(&z, static_cast<uLong>(in.size())) + 32);
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    z.avail_in = static_cast<uInt>(in.size());
    z.next_out = reinterpret_cast<Bytef*>(out->data());
    z.avail_out = static_cast<uInt>(out->size());
    const int r = deflate(&z, Z_FINISH);
    const size_t n = z.total_out;
    deflateEnd(&z);
    if (r != Z_STREAM_END) return false;
    out->resize(n);
    return true;
}

bool Gunzip(const std::string& in, size_t limit, std::string* out) {
    out->clear();
    z_stream z{};
    if (inflateInit2(&z, 15 + 16) != Z_OK) return false;
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    z.avail_in = static_cast<uInt>(in.size());
    char buf[1 << 16];
    int r = Z_OK;
    while (r == Z_OK) {
        z.next_out = reinterpret_cast<Bytef*>(buf);
        z.avail_out = sizeof(buf);
        r = inflate(&z, Z_NO_FLUSH);
        out->append(buf, sizeof(buf) - z.avail_out);
        if (out->size() > limit) { inflateEnd(&z); return false; }
    }
    inflateEnd(&z);
    return r == Z_STREAM_END;
}

// By hand, not std::regex: this also runs from the atexit hook, and a function-local static made after
// the hook was registered (a seed applied at start) is already destroyed by then.
bool IsEdgeLine(const std::string& line) {
    const size_t a = line.find(' ');
    if (a == std::string::npos) return false;
    const size_t b = line.find(' ', a + 1);
    if (b == std::string::npos) return false;
    const std::string_view l(line), kind = l.substr(0, a);
    if (kind != "br" && kind != "call" && kind != "icall" && kind != "ijmp" && kind != "ret") return false;
    const auto hex = [](std::string_view h) {
        return !h.empty() && h.size() <= 8 && h.find_first_not_of("0123456789abcdef") == std::string_view::npos;
    };
    return hex(l.substr(a + 1, b - a - 1)) && hex(l.substr(b + 1));
}

fs::path CacheDir(const std::string& state_dir) { return fs::path(state_dir) / "cache_compartida"; }
fs::path QueueDir(const std::string& state_dir) { return CacheDir(state_dir) / "cola"; }

std::unordered_set<uint64_t> LoadSentPso(const std::string& state_dir) {
    std::unordered_set<uint64_t> s;
    std::string text;
    if (!ReadFile(CacheDir(state_dir) / "pso_enviado.txt", &text)) return s;
    std::istringstream is(text);
    for (std::string l; std::getline(is, l);) if (!l.empty()) s.insert(std::strtoull(l.c_str(), nullptr, 16));
    return s;
}

void AppendSentPso(const std::string& state_dir, const std::vector<uint64_t>& hashes) {
    if (hashes.empty()) return;
    std::error_code ec;
    fs::create_directories(CacheDir(state_dir), ec);
    std::ofstream f(CacheDir(state_dir) / "pso_enviado.txt", std::ios::app);
    for (uint64_t h : hashes) { char b[24]; std::snprintf(b, sizeof(b), "%016llx\n", static_cast<unsigned long long>(h)); f << b; }
}

CovBaseline LoadBaseline(const std::string& state_dir, const std::string& sha256, size_t bitmap_size) {
    CovBaseline b;
    b.bits.assign(bitmap_size, '\0');
    std::string sha;
    ReadFile(CacheDir(state_dir) / "cov_enviado.sha", &sha);
    if (sha != sha256) return b; // another exe (or first time): nothing sent for it
    std::string bits;
    if (ReadFile(CacheDir(state_dir) / "cov_enviado.bin", &bits) && bits.size() == bitmap_size) b.bits = std::move(bits);
    std::string edges;
    if (ReadFile(CacheDir(state_dir) / "cov_aristas.txt", &edges)) {
        std::istringstream is(edges);
        for (std::string l; std::getline(is, l);) if (IsEdgeLine(l)) b.edges.insert(l);
    }
    return b;
}

void SaveBaseline(const std::string& state_dir, const std::string& sha256, const CovBaseline& b, const std::vector<std::string>& new_edges) {
    std::string old_sha;
    ReadFile(CacheDir(state_dir) / "cov_enviado.sha", &old_sha);
    std::error_code ec;
    if (old_sha != sha256) fs::remove(CacheDir(state_dir) / "cov_aristas.txt", ec);
    WriteAtomic(CacheDir(state_dir) / "cov_enviado.bin", b.bits);
    if (!new_edges.empty()) {
        std::ofstream f(CacheDir(state_dir) / "cov_aristas.txt", std::ios::app);
        for (const std::string& e : new_edges) f << e << '\n';
    }
    WriteAtomic(CacheDir(state_dir) / "cov_enviado.sha", sha256);
}

const std::array<PsoFormat, 2>& PsoFormats() {
    static const std::array<PsoFormat, 2> formats = {{
        {"pso_user.tsv", seed::kPsoFile, "# macky pipeline list v1: one pipeline per line, append-only (never trimmed)\n",
         "# macky pipeline list v1: seed\n",
         [](const std::string& line, std::string* out) {
             PipelineKey k;
             if (!ParsePipelineKey(line, &k)) return false;
             NormalizePipelineKey(&k);
             *out = FormatPipelineKey(k);
             return true;
         }},
        {"pso_user_d3d12.tsv", seed::kPsoD3D12File,
         "# macky D3D12 pipeline list v1: DXIL content hashes + normalized state, append-only (no shader bytes)\n",
         "# macky D3D12 pipeline list v1: DXIL content hashes + normalized state, append-only (no shader bytes)\n",
         [](const std::string& line, std::string* out) {
             // As the game wrote it or not at all: NormalizePsoState on a line whose targets blend differently would make another pipeline.
             d3d12::D3D12PsoKey k;
             if (!d3d12::ParseShareablePsoLine(line, &k)) return false;
             *out = line;
             return true;
         }},
    }};
    return formats;
}

std::vector<std::string> NormalizedPsoLines(const PsoFormat& format, const std::string& text) {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    std::istringstream is(text);
    for (std::string l; std::getline(is, l);) {
        if (l.empty() || l[0] == '#') continue;
        std::string n;
        if (!format.normalize(l, &n)) continue;
        if (seen.insert(n).second) out.push_back(std::move(n));
    }
    return out;
}

}  // namespace macky::shared_cache::detail
