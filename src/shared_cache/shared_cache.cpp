#include "macky/shared_cache.hpp"

#include "state.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>


namespace macky::shared_cache {

using namespace detail;

namespace {

std::map<std::string, std::string> ReadCfg(const std::string& state_dir) {
    std::map<std::string, std::string> m;
    std::string text;
    if (!ReadFile(fs::path(state_dir) / "cache_compartida.cfg", &text)) return m;
    std::istringstream is(text);
    for (std::string l; std::getline(is, l);) {
        const size_t eq = l.find('=');
        if (eq == std::string::npos || l[0] == '#') continue;
        m[l.substr(0, eq)] = l.substr(eq + 1);
    }
    return m;
}

bool WriteCfg(const std::string& state_dir, const std::map<std::string, std::string>& m) {
    std::string text = "# shared cache (opt-in): consent=yes|no. Change it in Help > Share compilation cache.\n";
    for (const auto& [k, v] : m) text += k + "=" + v + "\n";
    return WriteAtomic(fs::path(state_dir) / "cache_compartida.cfg", text);
}

bool IsInstallId(const std::string& s) {
    return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

std::string JsonEscape(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += char(c); }
        else if (c == '\t') o += "\\t";
        else if (c < 0x20 || c > 0x7e) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
        else o += char(c);
    }
    return o;
}

std::string SafeVersion(const std::string& v) {
    std::string o;
    for (char c : v) if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '+' || c == '-') o += c;
    if (o.empty()) o = "0";
    if (o.size() > 32) o.resize(32);
    return o;
}

void PutVarint(std::string& out, uint64_t v) {
    do { uint8_t b = v & 0x7f; v >>= 7; if (v) b |= 0x80; out += char(b); } while (v);
}

std::string BuildBody(const Options& o, const std::string& sha, const std::string& install,
                      const std::vector<std::string>& pso, size_t np, const std::vector<uint64_t>& addrs, size_t na,
                      const std::vector<std::string>& edges, size_t ne, size_t image_size) {
    std::string b = "{\"v\":" + std::to_string(kFormatVersion) + ",\"game_id\":\"" + JsonEscape(o.game_id) + "\",\"exe_sha256\":\"" + sha +
                    "\",\"app_version\":\"" + JsonEscape(SafeVersion(o.app_version)) + "\",\"install_id\":\"" + install + "\"";
    if (np) {
        b += ",\"pso\":[";
        for (size_t i = 0; i < np; ++i) { if (i) b += ','; b += '"' + JsonEscape(pso[i]) + '"'; }
        b += ']';
    }
    if (na || ne) {
        std::string raw_a, gz_a, raw_e, gz_e;
        uint64_t prev = 0;
        for (size_t i = 0; i < na; ++i) { PutVarint(raw_a, addrs[i] - prev); prev = addrs[i]; }
        for (size_t i = 0; i < ne; ++i) { raw_e += edges[i]; raw_e += '\n'; }
        Gzip(raw_a, &gz_a);
        Gzip(raw_e, &gz_e);
        b += ",\"cov\":{\"image_size\":" + std::to_string(image_size) + ",\"addrs\":\"" + Base64(gz_a) + "\",\"edges\":\"" + Base64(gz_e) + "\"}";
    }
    return b + "}";
}

std::string QueueName() {
    static std::atomic<uint32_t> n{0};
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    char b[48];
    std::snprintf(b, sizeof(b), "%020lld-%04u.json", static_cast<long long>(us), n++ % 10000);
    return b;
}

}  // namespace

Consent ReadConsent(const std::string& state_dir) {
    const auto m = ReadCfg(state_dir);
    const auto it = m.find("consent");
    if (it == m.end()) return Consent::Unknown;
    return it->second == "yes" ? Consent::Yes : it->second == "no" ? Consent::No : Consent::Unknown;
}

bool WriteConsent(const std::string& state_dir, bool yes) {
    auto m = ReadCfg(state_dir);
    m["consent"] = yes ? "yes" : "no";
    return WriteCfg(state_dir, m);
}

std::string InstallId(const std::string& state_dir) {
    auto m = ReadCfg(state_dir);
    const auto it = m.find("install_id");
    if (it != m.end() && IsInstallId(it->second)) return it->second;
    unsigned char r[16];
    arc4random_buf(r, sizeof(r)); // CSPRNG (macOS)
    char hex[33];
    for (int i = 0; i < 16; ++i) std::snprintf(hex + 2 * i, 3, "%02x", r[i]);
    m["install_id"] = hex;
    return WriteCfg(state_dir, m) ? std::string(hex) : std::string();
}

std::vector<std::string> QueuedFiles(const std::string& state_dir) {
    std::vector<std::string> v;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(QueueDir(state_dir), ec))
        if (e.path().extension() == ".json") v.push_back(e.path().string());
    std::sort(v.begin(), v.end());
    return v;
}

void ResetSentState(const std::string& state_dir) {
    std::error_code ec;
    for (const char* f : {"pso_enviado.txt", "cov_enviado.bin", "cov_enviado.sha", "cov_aristas.txt"}) fs::remove(CacheDir(state_dir) / f, ec);
}

bool BuildChunk(const Options& o, const std::string& sha, RunStats* stats) {
    const std::string install = InstallId(o.state_dir);
    if (install.empty() || sha.size() != 64) return false;

    // Pipelines: normalized lines of the lists that were never sent and that the app does not carry already.
    std::vector<std::string> pso;
    std::vector<uint64_t> pso_hash;
    {
        auto known = LoadSentPso(o.state_dir);
        std::string text, carried;
        if (!o.known_pso_list.empty()) ReadFile(o.known_pso_list, &carried);
        for (const PsoFormat& format : PsoFormats()) {
            if (o.shader_cache_dir.empty() || !ReadFile(fs::path(o.shader_cache_dir) / format.user_file, &text)) continue;
            for (const std::string& l : NormalizedPsoLines(format, carried)) known.insert(Fnv64(l));
            for (std::string& l : NormalizedPsoLines(format, text)) {
                if (pso.size() >= o.max_pso_lines) break;
                const uint64_t h = Fnv64(l);
                if (known.count(h)) continue;
                pso_hash.push_back(h);
                pso.push_back(std::move(l));
            }
        }
    }

    // Coverage: bits of exec.bin beyond the baseline, and edges of edges.txt beyond it.
    std::string bits, edges_text;
    std::vector<uint64_t> addrs;
    std::vector<std::string> edges;
    CovBaseline base;
    const bool has_cov = !o.coverage_dir.empty() && ReadFile(fs::path(o.coverage_dir) / "exec.bin", &bits) && !bits.empty();
    if (has_cov) {
        base = LoadBaseline(o.state_dir, sha, bits.size());
        for (size_t i = 0; i < bits.size() && addrs.size() < o.max_addrs; ++i) {
            const uint8_t diff = static_cast<uint8_t>(bits[i]) & ~static_cast<uint8_t>(base.bits[i]);
            for (int b = 0; diff && b < 8 && addrs.size() < o.max_addrs; ++b) if (diff & (1 << b)) addrs.push_back(i * 8 + b);
        }
        if (ReadFile(fs::path(o.coverage_dir) / "edges.txt", &edges_text)) {
            std::istringstream is(edges_text);
            std::unordered_set<std::string> seen;
            for (std::string l; std::getline(is, l) && edges.size() < o.max_edges;)
                if (IsEdgeLine(l) && !base.edges.count(l) && seen.insert(l).second) edges.push_back(l);
        }
    }
    if (pso.empty() && addrs.empty() && edges.empty()) return false;

    // Shrink until it fits the body limit.
    size_t np = pso.size(), na = addrs.size(), ne = edges.size();
    const size_t image_size = bits.size() * 8;
    std::string body;
    for (;;) {
        body = BuildBody(o, sha, install, pso, np, addrs, na, edges, ne, image_size);
        if (body.size() <= o.max_body_bytes) break;
        if (np <= 1 && na <= 1 && ne <= 1) return false;
        np = (np + 1) / 2; na = (na + 1) / 2; ne = (ne + 1) / 2;
    }

    // Queue first, commit after: a crash in between resends (the Worker dedupes), never loses.
    const fs::path file = QueueDir(o.state_dir) / QueueName();
    if (!WriteAtomic(file, body)) return false;
    AppendSentPso(o.state_dir, std::vector<uint64_t>(pso_hash.begin(), pso_hash.begin() + np));
    if (has_cov) {
        for (size_t i = 0; i < na; ++i) base.bits[addrs[i] / 8] = static_cast<char>(static_cast<uint8_t>(base.bits[addrs[i] / 8]) | (1u << (addrs[i] % 8)));
        SaveBaseline(o.state_dir, sha, base, std::vector<std::string>(edges.begin(), edges.begin() + ne));
    }
    if (stats) { stats->chunks_built++; stats->pso_lines += np; stats->addrs += na; stats->edges += ne; }
    return true;
}

void FlushQueue(const std::string& state_dir, const Sender& sender, std::chrono::steady_clock::time_point deadline, RunStats* stats) {
    for (const std::string& f : QueuedFiles(state_dir)) {
        const double left = std::chrono::duration<double>(deadline - std::chrono::steady_clock::now()).count();
        if (left < 0.2) { if (stats) stats->stop_reason = "presupuesto"; break; }
        std::string body;
        std::error_code ec;
        if (!ReadFile(f, &body) || body.empty()) { fs::remove(f, ec); continue; }
        const SendResult r = sender(body, left);
        if (r == SendResult::Retry) { if (stats) stats->stop_reason = "reintento"; break; }
        fs::remove(f, ec);
        if (stats) (r == SendResult::Sent ? stats->sent : stats->dropped)++;
    }
    if (stats) stats->still_queued = static_cast<uint32_t>(QueuedFiles(state_dir).size());
}

RunStats RunUpload(const Options& o, const std::string& sha, const Sender& sender) {
    RunStats st;
    if (o.endpoint_url.empty() || o.game_id.empty() || o.state_dir.empty()) return st;
    if (ReadConsent(o.state_dir) != Consent::Yes) return st;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(o.budget_seconds));
    while (st.chunks_built < o.max_chunks_per_exit && QueuedFiles(o.state_dir).size() < o.max_queue_files && BuildChunk(o, sha, &st)) {}
    FlushQueue(o.state_dir, sender, deadline, &st);
    return st;
}

}  // namespace macky::shared_cache
