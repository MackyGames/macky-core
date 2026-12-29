#include "macky/diag_export.hpp"

#include "macky/dev_console.hpp"
#include "macky/locale.hpp"
#include "macky/pipeline_key.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <regex>
#include <sstream>
#include <vector>

#ifndef MACKY_CORE_VERSION
#define MACKY_CORE_VERSION "unknown"
#endif

namespace fs = std::filesystem;

namespace macky::diag {

namespace {

std::string SysctlString(const char* name) {
    size_t n = 0;
    if (sysctlbyname(name, nullptr, &n, nullptr, 0) != 0 || n == 0) return "";
    std::string s(n, '\0');
    if (sysctlbyname(name, s.data(), &n, nullptr, 0) != 0) return "";
    while (!s.empty() && s.back() == '\0') s.pop_back();
    return s;
}

bool ReadFile(const fs::path& p, std::string* out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool WriteFile(const fs::path& p, const std::string& data) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(f);
}

void ReplaceAll(std::string& s, const std::string& from, const std::string& to) {
    if (from.empty()) return;
    for (size_t pos = 0; (pos = s.find(from, pos)) != std::string::npos; pos += to.size()) s.replace(pos, from.size(), to);
}

// "<prefix>name..." -> replacement, where name runs up to a separator.
void ReplaceSegment(std::string& s, const std::string& prefix, const std::string& repl, const std::string& stops) {
    for (size_t pos = 0; (pos = s.find(prefix, pos)) != std::string::npos;) {
        const size_t start = pos + prefix.size();
        size_t end = s.find_first_of(stops, start);
        if (end == std::string::npos) end = s.size();
        s.replace(pos, end - pos, repl);
        pos += repl.size();
    }
}

void ReplaceEmails(std::string& s) {
    auto local = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '%' || c == '+' || c == '-'; };
    auto domain = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-'; };
    for (size_t at = 0; (at = s.find('@', at)) != std::string::npos;) {
        size_t b = at, e = at + 1;
        while (b > 0 && local(s[b - 1])) --b;
        while (e < s.size() && domain(s[e])) ++e;
        while (e > at + 1 && s[e - 1] == '.') --e; // a trailing full stop is not part of the address
        const bool dot = s.substr(at + 1, e - at - 1).find('.') != std::string::npos;
        if (b < at && dot) {
            s.replace(b, e - b, "<email>");
            at = b + 7;
        } else {
            ++at;
        }
    }
}

uint64_t CountBits(const std::string& bytes) {
    uint64_t n = 0;
    for (unsigned char c : bytes) n += static_cast<uint64_t>(__builtin_popcount(c));
    return n;
}

// ---- Minimal zip writer (deflate, one local header + central directory entry per file) ----
struct ZipEntry {
    std::string name;
    uint32_t crc = 0, csize = 0, usize = 0, offset = 0;
    uint16_t method = 8;
};

void Put16(std::string& o, uint32_t v) { o.push_back(char(v & 0xFF)); o.push_back(char((v >> 8) & 0xFF)); }
void Put32(std::string& o, uint32_t v) { Put16(o, v & 0xFFFF); Put16(o, v >> 16); }

bool Deflate(const std::string& in, std::string* out) {
    z_stream z{};
    if (deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
    out->resize(deflateBound(&z, static_cast<uLong>(in.size())));
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    z.avail_in = static_cast<uInt>(in.size());
    z.next_out = reinterpret_cast<Bytef*>(out->data());
    z.avail_out = static_cast<uInt>(out->size());
    const int r = deflate(&z, Z_FINISH);
    const size_t produced = z.total_out;
    deflateEnd(&z);
    if (r != Z_STREAM_END) return false;
    out->resize(produced);
    return true;
}

bool WriteZipFile(const fs::path& zip_path, const fs::path& base, const std::vector<std::string>& names, std::string* error) {
    std::string blob;
    std::vector<ZipEntry> entries;
    for (const std::string& name : names) {
        std::string data;
        if (!ReadFile(base / name, &data)) { *error = L("macky.diag.err.read", {name}); return false; }
        if (data.size() >= 0xFFFFFFFFull) { *error = L("macky.diag.err.too_big", {name}); return false; }
        ZipEntry e;
        e.name = name;
        e.usize = static_cast<uint32_t>(data.size());
        e.crc = static_cast<uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(data.data()), static_cast<uInt>(data.size())));
        std::string packed;
        if (!data.empty() && Deflate(data, &packed) && packed.size() < data.size()) {
            e.method = 8;
        } else {
            e.method = 0;
            packed = data;
        }
        e.csize = static_cast<uint32_t>(packed.size());
        e.offset = static_cast<uint32_t>(blob.size());
        Put32(blob, 0x04034b50);
        Put16(blob, 20); Put16(blob, 0x0800); // version, flags: UTF-8 names
        Put16(blob, e.method); Put16(blob, 0); Put16(blob, 0x21); // time 00:00, date 1980-01-01
        Put32(blob, e.crc); Put32(blob, e.csize); Put32(blob, e.usize);
        Put16(blob, static_cast<uint32_t>(name.size())); Put16(blob, 0);
        blob += name;
        blob += packed;
        entries.push_back(e);
    }
    const uint32_t cd_offset = static_cast<uint32_t>(blob.size());
    for (const ZipEntry& e : entries) {
        Put32(blob, 0x02014b50);
        Put16(blob, 20); Put16(blob, 20); Put16(blob, 0x0800);
        Put16(blob, e.method); Put16(blob, 0); Put16(blob, 0x21);
        Put32(blob, e.crc); Put32(blob, e.csize); Put32(blob, e.usize);
        Put16(blob, static_cast<uint32_t>(e.name.size()));
        Put16(blob, 0); Put16(blob, 0); Put16(blob, 0); Put16(blob, 0);
        Put32(blob, 0); Put32(blob, e.offset);
        blob += e.name;
    }
    const uint32_t cd_size = static_cast<uint32_t>(blob.size()) - cd_offset;
    Put32(blob, 0x06054b50);
    Put16(blob, 0); Put16(blob, 0);
    Put16(blob, static_cast<uint32_t>(entries.size())); Put16(blob, static_cast<uint32_t>(entries.size()));
    Put32(blob, cd_size); Put32(blob, cd_offset); Put16(blob, 0);
    std::error_code ec;
    const fs::path tmp = zip_path.string() + ".tmp";
    if (!WriteFile(tmp, blob)) { *error = L("macky.diag.err.write", {tmp.string()}); return false; }
    fs::rename(tmp, zip_path, ec);
    if (ec) { *error = L("macky.diag.err.create", {zip_path.string()}); return false; }
    return true;
}

// ---- In-memory log capture (StartLogCapture) ----
struct Capture {
    devconsole::LogRing ring;
    devconsole::LogTee out_tee, err_tee;
    explicit Capture(size_t n) : ring(n) {}
};
Capture* g_capture = nullptr; // never freed: the tees live until the process ends

}  // namespace

std::string Sha256File(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "";
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    std::vector<char> buf(1 << 20);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize n = in.gcount();
        if (n > 0) CC_SHA256_Update(&ctx, buf.data(), static_cast<CC_LONG>(n));
    }
    unsigned char d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(d, &ctx);
    char hex[2 * CC_SHA256_DIGEST_LENGTH + 1];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) std::snprintf(hex + 2 * i, 3, "%02x", d[i]);
    return hex;
}

// What comes after the ? or # of an address may be a sign-in.
static void CutAddresses(std::string& l) {
    for (size_t at = l.find("://"); at != std::string::npos; at = l.find("://", at + 3)) {
        const size_t end = std::min(l.find_first_of(" \t\r\"'<>", at), l.size()), query = l.find_first_of("?#", at);
        if (query < end) l.replace(query, end - query, "?<removed>");
    }
}

// Numbers that point to a person, a Mac or a network. This Mac's own address (127.x, ::1) says nothing.
static void CutNumbers(std::string& l) {
    static const std::regex mac("(^|[^0-9A-Za-z:-])[0-9A-Fa-f]{2}([:-])[0-9A-Fa-f]{2}(?:\\2[0-9A-Fa-f]{2}){4}(?![0-9A-Za-z:-])");
    static const std::regex ip4("(^|[^0-9A-Za-z.])(?!127\\.|0\\.0\\.0\\.0)(?:(?:25[0-5]|2[0-4][0-9]|1?[0-9]?[0-9])\\.){3}(?:25[0-5]|2[0-4][0-9]|1?[0-9]?[0-9])(?![0-9A-Za-z]|\\.[0-9])");
    static const std::regex ip6("(^|[^0-9A-Za-z:_])(?:(?:[0-9A-Fa-f]{1,4}:){7}[0-9A-Fa-f]{1,4}|(?=[0-9A-Fa-f]{0,3}[0-9])[0-9A-Fa-f]{3,4}:[0-9A-Fa-f:]*:[0-9A-Fa-f:]*)(?![0-9A-Za-z:_])");
    static const std::regex steam("(^|[^0-9])7656119[0-9]{10}(?![0-9])|\\[U:1:[0-9]+\\]");
    if (l.find(':') != std::string::npos || l.find('-') != std::string::npos) l = std::regex_replace(l, mac, "$1<mac>");
    if (l.find('.') != std::string::npos) l = std::regex_replace(l, ip4, "$1<ip>");
    if (l.find("::") != std::string::npos || std::count(l.begin(), l.end(), ':') >= 7) l = std::regex_replace(l, ip6, "$1<ip>");
    if (l.find("7656119") != std::string::npos || l.find("[U:1:") != std::string::npos) l = std::regex_replace(l, steam, "$1<steam id>");
}

// `name` as a whole word, in any case: "Ana" goes and "analysis" stays.
static void CutName(std::string& l, const std::string& name) {
    const auto low = [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); };
    const auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || static_cast<unsigned char>(c) >= 0x80; };
    for (size_t at = 0; at + name.size() <= l.size();) {
        const size_t end = at + name.size();
        if (std::equal(name.begin(), name.end(), l.begin() + static_cast<std::ptrdiff_t>(at), [&](char a, char b) { return low(a) == low(b); }) &&
            (at == 0 || !word(l[at - 1])) && (end == l.size() || !word(l[end]))) {
            l.replace(at, name.size(), "<name>");
            at += 6;
        } else ++at;
    }
}

std::string SanitizeLog(const std::string& text, const std::string& home_dir, const std::string& user_name, size_t max_lines,
                        const std::vector<std::string>& given) {
    // The longest first: "Mac-de-Maria" would not be found once "Maria" is gone.
    std::vector<std::string> names = given;
    std::stable_sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    // Keep the last max_lines lines first (cheaper), cap absurdly long ones.
    std::vector<std::string> lines;
    std::istringstream is(text);
    for (std::string l; std::getline(is, l);) {
        if (l.size() > 4000) l.resize(4000);
        lines.push_back(std::move(l));
    }
    const size_t from = lines.size() > max_lines ? lines.size() - max_lines : 0;
    std::string out;
    for (size_t i = from; i < lines.size(); ++i) {
        std::string l = lines[i];
        if (home_dir.size() > 1) ReplaceAll(l, home_dir, "~");
        ReplaceSegment(l, "/Users/", "~", "/\"' \t\r");
        ReplaceSegment(l, "/Volumes/", "/Volumes/<volume>", "/\"'\t\r:");
        if (user_name.size() >= 3) ReplaceAll(l, user_name, "<usuario>");
        ReplaceEmails(l);
        CutAddresses(l);
        ReplaceSegment(l, "/var/folders/", "/var/folders/<this Mac>", "\"' \t\r");
        for (const std::string& name : names) if (name.size() >= 3) CutName(l, name);
        CutNumbers(l);
        out += l;
        out += '\n';
    }
    return out;
}

MacInfo ThisMac() {
    uint64_t bytes = 0;
    size_t n = sizeof bytes;
    ::sysctlbyname("hw.memsize", &bytes, &n, nullptr, 0);
    return {SysctlString("hw.model"), SysctlString("machdep.cpu.brand_string"), SysctlString("kern.osproductversion"), static_cast<unsigned>(bytes >> 30)};
}
std::string CoreVersion() { return MACKY_CORE_VERSION; }

BundleResult BuildBundle(const Options& o, const std::string& dir) {
    BundleResult r;
    std::error_code ec;
    fs::create_directories(fs::path(dir) / "coverage", ec);
    if (ec) { r.error = L("macky.diag.err.create", {dir}); return r; }

    r.exe_sha256 = o.exe_path.empty() ? "" : Sha256File(o.exe_path);
    if (r.exe_sha256.empty()) { r.error = L("macky.diag.err.read_exe"); return r; }

    const char* env_home = std::getenv("HOME");
    const char* env_user = std::getenv("USER");
    const std::string home = !o.home_dir.empty() ? o.home_dir : (env_home ? env_home : "");
    const std::string user = !o.user_name.empty() ? o.user_name : (env_user ? env_user : "");

    // Pipelines: re-exported through the list's own parser, so only valid P-lines survive.
    if (!o.shader_cache_dir.empty()) {
        const fs::path pso = fs::path(o.shader_cache_dir) / "pso_user.tsv";
        if (fs::exists(pso, ec)) {
            PsoListStats st;
            const std::string text = ExportPsoSeed({pso.string()}, &st);
            std::istringstream is(text);
            for (std::string l; std::getline(is, l);) if (!l.empty() && l[0] != '#') ++r.pso_keys;
            r.pso_corrupt = st.corrupt;
            if (r.pso_keys > 0 && WriteFile(fs::path(dir) / "pso_user.tsv", text)) r.files.push_back("pso_user.tsv");
        }
    }

    // Coverage map.
    if (!o.coverage_dir.empty()) {
        std::string bits, edges;
        if (ReadFile(fs::path(o.coverage_dir) / "exec.bin", &bits) && !bits.empty()) {
            ReadFile(fs::path(o.coverage_dir) / "edges.txt", &edges);
            WriteFile(fs::path(dir) / "coverage/exec.bin", bits);
            WriteFile(fs::path(dir) / "coverage/edges.txt", edges);
            r.coverage_instructions = CountBits(bits);
            for (char c : edges) r.coverage_edges += (c == '\n');
            r.files.push_back("coverage/exec.bin");
            r.files.push_back("coverage/edges.txt");
        }
    }
    if (r.pso_keys == 0 && r.coverage_instructions == 0) {
        r.error = L("macky.diag.err.no_data");
        return r;
    }

    // Log: the captured one, else the file the app named.
    std::string log;
    if (g_capture) {
        for (const std::string& l : g_capture->ring.Lines()) { log += l; log += '\n'; }
    }
    if (log.empty() && !o.log_path.empty()) ReadFile(o.log_path, &log);
    if (!log.empty()) {
        if (WriteFile(fs::path(dir) / "log.txt", SanitizeLog(log, home, user, o.log_max_lines, PrivateNames()))) {
            r.has_log = true;
            r.files.push_back("log.txt");
        }
    }

    // info.txt last: it lists what the zip holds.
    const std::string gpu = !o.gpu_name.empty() ? o.gpu_name : DefaultGpuName();
    std::string info;
    auto kv = [&](const std::string& k, const std::string& v) { info += k + "=" + v + "\n"; };
    kv("format", kBundleFormat);
    kv("app", o.app_name);
    kv("app_version", !o.app_version.empty() ? o.app_version : BundleVersion());
    kv("core_version", !o.core_version.empty() ? o.core_version : MACKY_CORE_VERSION);
    kv("exe_sha256", r.exe_sha256);
    kv("mac_model", SysctlString("hw.model"));
    kv("cpu", SysctlString("machdep.cpu.brand_string"));
    kv("gpu", gpu);
    kv("macos", SysctlString("kern.osproductversion"));
    kv("pso_keys", std::to_string(r.pso_keys));
    kv("coverage_instructions", std::to_string(r.coverage_instructions));
    kv("coverage_edges", std::to_string(r.coverage_edges));
    for (const auto& [k, v] : o.extra_info) kv(k, v);
    if (!WriteFile(fs::path(dir) / "info.txt", info)) { r.error = L("macky.diag.err.write", {std::string("info.txt")}); return r; }
    r.files.insert(r.files.begin(), "info.txt");
    r.ok = true;
    return r;
}

BundleResult BuildZip(const Options& o, const std::string& zip_path) {
    std::error_code ec;
    const fs::path tmp = fs::temp_directory_path(ec) / ("macky_diag_" + std::to_string(::getpid()) + "_" + std::to_string(std::time(nullptr)));
    BundleResult r = BuildBundle(o, tmp.string());
    if (r.ok) {
        std::string err;
        if (!WriteZipFile(zip_path, tmp, r.files, &err)) { r.ok = false; r.error = err; }
    }
    fs::remove_all(tmp, ec);
    return r;
}

bool StartLogCapture(size_t max_lines) {
    if (g_capture) return true;
    auto* c = new Capture(max_lines);
    const bool a = c->out_tee.Attach(1, &c->ring);
    const bool b = c->err_tee.Attach(2, &c->ring);
    if (!a && !b) { delete c; return false; }
    g_capture = c;
    return true;
}

}  // namespace macky::diag
