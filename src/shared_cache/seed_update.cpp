#include "macky/seed_update.hpp"

#include "macky/ed25519.hpp"
#include "state.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>

namespace macky::seed {

using namespace shared_cache::detail;

namespace {

constexpr size_t kMaxCoverage = 64u << 20;
const std::regex kShaRe("^[0-9a-f]{64}$");
const std::set<std::string> kAllowedFiles = {kPsoFile, kPsoD3D12File, kExecFile, kEdgesFile};

// ---- minimal strict JSON reader: objects, strings (no escapes), unsigned integers ----
struct Reader {
    const std::string& s;
    size_t i = 0;
    void ws() { while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i; }
    bool eat(char c) { ws(); if (i < s.size() && s[i] == c) { ++i; return true; } return false; }
    bool str(std::string* o) {
        if (!eat('"')) return false;
        o->clear();
        while (i < s.size() && s[i] != '"') { if (s[i] == '\\' || static_cast<unsigned char>(s[i]) < 0x20) return false; *o += s[i++]; }
        if (i >= s.size()) return false;
        ++i;
        return true;
    }
    bool num(uint64_t* o) {
        ws();
        size_t b = i;
        uint64_t v = 0;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) { if (v > (UINT64_MAX - 9) / 10) return false; v = v * 10 + (s[i++] - '0'); }
        *o = v;
        return i > b;
    }
};

std::string JsonStr(const std::string& s) { return "\"" + s + "\""; }

std::string Join(const std::string& dir, const char* name) { return dir + "/" + name; }

bool ReadSig(const std::string& hex, ed25519::Signature* sig) {
    std::string h = hex;
    while (!h.empty() && std::isspace(static_cast<unsigned char>(h.back()))) h.pop_back();
    return ed25519::FromHex(h, sig->data(), 64);
}

}  // namespace

bool ParseManifest(const std::string& json, Manifest* m, std::string* error) {
    Reader r{json};
    auto fail = [&](const char* e) { if (error) *error = e; return false; };
    if (!r.eat('{')) return fail("version.json is not an object");
    bool first = true, files_seen = false;
    std::set<std::string> keys;
    while (!r.eat('}')) {
        if (!first && !r.eat(',')) return fail("malformed version.json");
        first = false;
        std::string k;
        if (!r.str(&k) || !r.eat(':')) return fail("malformed version.json");
        if (!keys.insert(k).second) return fail("repeated key");
        if (k == "format" || k == "version") {
            uint64_t v;
            if (!r.num(&v)) return fail("invalid number");
            if (k == "format") m->format = static_cast<int>(v); else m->version = v;
        } else if (k == "game_id" || k == "exe_sha256" || k == "date") {
            std::string v;
            if (!r.str(&v)) return fail("invalid text");
            (k == "game_id" ? m->game_id : k == "exe_sha256" ? m->exe_sha256 : m->date) = v;
        } else if (k == "files") {
            if (!r.eat('{')) return fail("invalid files");
            bool f1 = true;
            while (!r.eat('}')) {
                if (!f1 && !r.eat(',')) return fail("malformed files");
                f1 = false;
                std::string name, sha;
                if (!r.str(&name) || !r.eat(':') || !r.str(&sha)) return fail("malformed files");
                m->files[name] = sha;
            }
            files_seen = true;
        } else {
            return fail("unknown key in version.json");
        }
    }
    r.ws();
    if (r.i != json.size()) return fail("garbage after version.json");
    if (m->format != kFormat) return fail("unsupported seed format");
    if (!files_seen || m->game_id.empty() || m->version == 0 || !std::regex_match(m->exe_sha256, kShaRe)) return fail("incomplete version.json");
    return true;
}

uint64_t LocalVersion(const std::string& state_dir) {
    std::string s;
    return ReadFile(CacheDir(state_dir) / "seed_version.txt", &s) ? std::strtoull(s.c_str(), nullptr, 10) : 0;
}
bool RecompileFlagSet(const std::string& state_dir) { return fs::exists(CacheDir(state_dir) / "recompilar.flag"); }
void ClearRecompileFlag(const std::string& state_dir) { std::error_code ec; fs::remove(CacheDir(state_dir) / "recompilar.flag", ec); }

static Result Reject(const std::string& why) { Result r; r.status = Status::Rejected; r.message = why; return r; }

// Signature, manifest, game, exe and version: the cheap checks, before any big download.
static bool Precheck(const Config& cfg, const std::string& vjson, const std::string& sig_text, Manifest* m, Result* res) {
    ed25519::PublicKey pk;
    ed25519::Signature sig;
    if (!ed25519::FromHex(cfg.public_key_hex, pk.data(), 32)) { *res = Reject("invalid public key"); return false; }
    if (!ReadSig(sig_text, &sig) || !ed25519::Verify(pk, reinterpret_cast<const uint8_t*>(vjson.data()), vjson.size(), sig)) {
        *res = Reject("invalid signature");
        return false;
    }
    std::string err;
    if (!ParseManifest(vjson, m, &err)) { *res = Reject(err); return false; }
    if (m->game_id != cfg.game_id) { *res = Reject("the seed is for another game"); return false; }
    if (m->exe_sha256 != cfg.exe_sha256) { *res = Reject("the seed is for another executable"); return false; }
    const uint64_t local = LocalVersion(cfg.state_dir);
    res->version = m->version;
    if (m->version < local) { *res = Reject("version is not monotonic (rollback)"); res->version = m->version; return false; }
    if (m->version == local) { res->status = Status::UpToDate; res->message = "up to date"; return false; }
    for (const auto& [name, sha] : m->files) {
        if (!kAllowedFiles.count(name)) { *res = Reject("unexpected file in version.json: " + name.substr(0, 40)); return false; }
        if (!std::regex_match(sha, kShaRe)) { *res = Reject("invalid sha256 in version.json"); return false; }
    }
    return true;
}

Result ApplyPackage(const Config& cfg, const std::map<std::string, std::string>& files) {
    Result res;
    if (cfg.public_key_hex.empty()) { res.message = "no public key: seeds disabled"; return res; }
    const auto vj = files.find(kVersionFile), sg = files.find(kSigFile);
    if (vj == files.end() || sg == files.end()) return Reject("version.json or its signature is missing");
    Manifest m;
    if (!Precheck(cfg, vj->second, sg->second, &m, &res)) return res;
    res = Result{};
    res.version = m.version;

    // Every listed file must be present and match its sha256.
    for (const auto& [name, sha] : m.files) {
        const auto f = files.find(name);
        if (f == files.end()) return Reject("missing " + name);
        if (Sha256Hex(f->second) != sha) return Reject("sha256 mismatch for " + name);
    }

    // Validate content before touching anything.
    std::vector<std::pair<const PsoFormat*, std::vector<std::string>>> pso;
    for (const PsoFormat& format : PsoFormats()) {
        if (!m.files.count(format.seed_file)) continue;
        const std::string& text = files.at(format.seed_file);
        std::istringstream is(text);
        std::string normal;
        for (std::string l; std::getline(is, l);)
            if (!l.empty() && l[0] != '#' && !format.normalize(l, &normal)) return Reject(std::string("invalid pipeline line in ") + format.seed_file);
        pso.push_back({&format, NormalizedPsoLines(format, text)});
    }
    std::string bits, edges_text;
    std::vector<std::string> edges;
    if (m.files.count(kExecFile)) {
        if (!Gunzip(files.at(kExecFile), kMaxCoverage, &bits) || bits.empty()) return Reject("invalid exec.bin.gz");
    }
    if (m.files.count(kEdgesFile)) {
        if (!Gunzip(files.at(kEdgesFile), kMaxCoverage, &edges_text)) return Reject("invalid edges.txt.gz");
        std::istringstream is(edges_text);
        for (std::string l; std::getline(is, l);) {
            if (!IsEdgeLine(l)) return Reject("invalid edge in the seed");
            edges.push_back(l);
        }
        if (bits.empty()) return Reject("edges without exec.bin");
    }
    std::string local_bits;
    if (!bits.empty() && !cfg.coverage_dir.empty()) {
        if (ReadFile(Join(cfg.coverage_dir, "exec.bin"), &local_bits) && !local_bits.empty() && local_bits.size() != bits.size())
            return Reject("the seed's exec.bin does not match the local map");
    }

    // Apply. PSO: append the lines the local list lacks (the list only grows) and mark them as known,
    // so the shared cache never uploads what came from a seed.
    for (const auto& [format, lines] : pso) {
        if (lines.empty() || cfg.shader_cache_dir.empty()) continue;
        const fs::path p = fs::path(cfg.shader_cache_dir) / format->user_file;
        std::string existing;
        ReadFile(p, &existing);
        std::unordered_set<std::string> have;
        for (const std::string& l : NormalizedPsoLines(*format, existing)) have.insert(l);
        std::string add;
        std::vector<uint64_t> hashes;
        for (const std::string& l : lines) {
            hashes.push_back(Fnv64(l));
            if (have.insert(l).second) { add += l + "\n"; ++res.pso_added; }
        }
        if (!add.empty()) {
            std::error_code ec;
            fs::create_directories(cfg.shader_cache_dir, ec);
            const bool torn = !existing.empty() && existing.back() != '\n';
            add = (existing.empty() ? format->user_header : torn ? "\n" : "") + add;
            // One write: the game may be adding its own lines to this file (D3D12PsoList::Add does the same).
            const int fd = ::open(p.c_str(), O_WRONLY | O_APPEND | O_CREAT, 0644);
            if (fd < 0 || ::write(fd, add.data(), add.size()) != static_cast<ssize_t>(add.size())) res.pso_added = 0;
            if (fd >= 0) ::close(fd);
        }
        AppendSentPso(cfg.state_dir, hashes);
    }
    // Coverage: OR into the local map (the recorder reads it back at start) and into the "sent" baseline.
    if (!bits.empty() && !cfg.coverage_dir.empty()) {
        std::string merged = local_bits.empty() ? std::string(bits.size(), '\0') : local_bits;
        for (size_t i = 0; i < bits.size(); ++i) {
            const uint8_t n = static_cast<uint8_t>(bits[i]) & ~static_cast<uint8_t>(merged[i]);
            res.addrs_added += __builtin_popcount(n);
            merged[i] = static_cast<char>(static_cast<uint8_t>(merged[i]) | static_cast<uint8_t>(bits[i]));
        }
        std::unordered_set<std::string> have;
        std::string old_edges;
        if (ReadFile(Join(cfg.coverage_dir, "edges.txt"), &old_edges)) {
            std::istringstream is(old_edges);
            for (std::string l; std::getline(is, l);) have.insert(l);
        }
        std::string add;
        for (const std::string& e : edges) if (have.insert(e).second) { add += e + "\n"; ++res.edges_added; }
        if (res.addrs_added) WriteAtomic(Join(cfg.coverage_dir, "exec.bin"), merged);
        if (!add.empty()) {
            std::ofstream f(Join(cfg.coverage_dir, "edges.txt"), std::ios::app);
            if (!old_edges.empty() && old_edges.back() != '\n') f << '\n';
            f << add;
        }
        CovBaseline base = LoadBaseline(cfg.state_dir, cfg.exe_sha256, bits.size());
        for (size_t i = 0; i < bits.size(); ++i) base.bits[i] = static_cast<char>(static_cast<uint8_t>(base.bits[i]) | static_cast<uint8_t>(bits[i]));
        std::vector<std::string> fresh;
        for (const std::string& e : edges) if (base.edges.insert(e).second) fresh.push_back(e);
        SaveBaseline(cfg.state_dir, cfg.exe_sha256, base, fresh);
        res.recompile = res.addrs_added > 0 || res.edges_added > 0;
        if (res.recompile) WriteAtomic(CacheDir(cfg.state_dir) / "recompilar.flag", "1\n");
    }
    WriteAtomic(CacheDir(cfg.state_dir) / "seed_version.txt", std::to_string(m.version) + "\n");
    res.status = Status::Applied;
    res.message = "seed applied";
    return res;
}

std::string ExpandSeedUrl(std::string url, const std::string& game_id, const std::string& exe_sha256) {
    const std::pair<std::string, std::string> values[] = {
        {"{game_id}", game_id}, {"{exe_sha256}", exe_sha256}, {"{exe_sha12}", exe_sha256.substr(0, 12)}};
    for (const auto& [name, value] : values)
        for (size_t p = 0; (p = url.find(name, p)) != std::string::npos; p += value.size()) url.replace(p, name.size(), value);
    if (!url.empty() && url.back() != '/') url += '/';
    return url;
}

Result Update(const Config& cfg, const HttpGet& get) {
    Result res;
    if (cfg.public_key_hex.empty() || cfg.base_url.empty()) { res.message = "seeds disabled"; return res; }
    std::map<std::string, std::string> files;
    if (!get(cfg.base_url + kVersionFile, &files[kVersionFile]) || !get(cfg.base_url + kSigFile, &files[kSigFile])) {
        res.status = Status::NetworkError;
        res.message = "no network or no published seed";
        return res;
    }
    Manifest m;
    if (!Precheck(cfg, files[kVersionFile], files[kSigFile], &m, &res)) return res;
    for (const auto& [name, sha] : m.files) {
        if (!get(cfg.base_url + name, &files[name])) { res = Result{}; res.status = Status::NetworkError; res.message = "could not download " + name; return res; }
    }
    return ApplyPackage(cfg, files);
}

std::map<std::string, std::string> BuildPackage(const std::string& game_id, const std::string& exe_sha256, uint64_t version, const std::string& date,
                                                const std::string& pso_text, const std::string& exec_bin, const std::string& edges_text,
                                                const std::string& seed_hex, std::string* error, const std::string& pso_d3d12_text) {
    std::map<std::string, std::string> out;
    auto fail = [&](const char* e) { if (error) *error = e; return std::map<std::string, std::string>{}; };
    ed25519::Seed seed;
    if (!ed25519::FromHex(seed_hex, seed.data(), 32)) return fail("invalid private key (64 hex)");
    if (!std::regex_match(exe_sha256, kShaRe) || game_id.empty() || version == 0) return fail("invalid publishing data");
    std::map<std::string, std::string> files;
    for (const PsoFormat& format : PsoFormats()) {
        const auto lines = NormalizedPsoLines(format, format.seed_file == std::string(kPsoFile) ? pso_text : pso_d3d12_text);
        if (lines.empty()) continue;
        std::string t = format.seed_header;
        for (const auto& l : lines) t += l + "\n";
        files[format.seed_file] = t;
    }
    if (!exec_bin.empty()) {
        std::string gz;
        if (!Gzip(exec_bin, &gz)) return fail("could not compress exec.bin");
        files[kExecFile] = gz;
        std::string ok_edges;
        std::istringstream is(edges_text);
        for (std::string l; std::getline(is, l);) if (IsEdgeLine(l)) ok_edges += l + "\n";
        if (!Gzip(ok_edges, &gz)) return fail("could not compress edges.txt");
        files[kEdgesFile] = gz;
    }
    if (files.empty()) return fail("nothing to publish");
    std::string vj = "{\"format\":" + std::to_string(kFormat) + ",\"game_id\":" + JsonStr(game_id) + ",\"exe_sha256\":" + JsonStr(exe_sha256) +
                     ",\"version\":" + std::to_string(version) + ",\"date\":" + JsonStr(date) + ",\"files\":{";
    bool first = true;
    for (const auto& [name, data] : files) { vj += (first ? "" : ",") + JsonStr(name) + ":" + JsonStr(Sha256Hex(data)); first = false; }
    vj += "}}";
    const auto sig = ed25519::Sign(seed, reinterpret_cast<const uint8_t*>(vj.data()), vj.size());
    out = files;
    out[kVersionFile] = vj;
    out[kSigFile] = ed25519::ToHex(sig.data(), 64) + "\n";
    return out;
}

}  // namespace macky::seed
