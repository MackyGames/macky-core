// Manifest (committable metadata TSV) and NegativeCache (failed inputs) of macky::prep
// (see include/macky/shader_prep.hpp).

#include "macky/shader_prep.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>

namespace macky::prep {

namespace fs = std::filesystem;

namespace {

std::vector<std::string_view> SplitTabs(std::string_view line) {
    std::vector<std::string_view> out;
    for (;;) {
        const size_t t = line.find('\t');
        out.push_back(line.substr(0, t));
        if (t == std::string_view::npos) break;
        line.remove_prefix(t + 1);
    }
    return out;
}

// One field of a TSV line: no tab, CR or LF.
std::string OneField(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c == '\t' || c == '\r' || c == '\n') c = ' ';
    return out;
}

bool PathStart(std::string_view s, size_t i) {
    if (s[i] == '/' && i + 1 < s.size() && s[i + 1] != ' ' && s[i + 1] != '/') return true; // "/Users/..."
    if (s[i] == '~' && i + 1 < s.size() && s[i + 1] == '/') return true;                     // "~/..."
    // "C:\..." / "C:/..." (a Windows path inside a converter message)
    return i + 2 < s.size() && std::isalpha(static_cast<unsigned char>(s[i])) && s[i + 1] == ':' &&
           (s[i + 2] == '\\' || s[i + 2] == '/');
}

} // namespace

// ---- Status -----------------------------------------------------------------------------------

const char* StatusName(Status s) {
    switch (s) {
        case Status::Ok: return "ok";
        case Status::Failed: return "failed";
        case Status::Crash: return "crash";
        case Status::Timeout: return "timeout";
        case Status::Skipped: return "skipped";
    }
    return "ok";
}

bool ParseStatus(std::string_view t, Status* out) {
    for (Status s : {Status::Ok, Status::Failed, Status::Crash, Status::Timeout, Status::Skipped}) {
        if (t == StatusName(s)) { *out = s; return true; }
    }
    return false;
}

// ---- Manifest ---------------------------------------------------------------------------------

std::string Manifest::CleanText(std::string_view s, size_t max_len) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const bool boundary = i == 0 || s[i - 1] == ' ' || s[i - 1] == '\'' || s[i - 1] == '"' || s[i - 1] == '(' ||
                              s[i - 1] == '=' || s[i - 1] == '\t' || s[i - 1] == '\n' || s[i - 1] == ':' || s[i - 1] == '[';
        if (boundary && PathStart(s, i)) {
            // An absolute path names the user's machine (home folder, user name): never kept.
            while (i < s.size() && s[i] != ' ' && s[i] != '\'' && s[i] != '"' && s[i] != ')' && s[i] != '\t' &&
                   s[i] != '\n' && s[i] != ',' && s[i] != ']') {
                ++i;
            }
            out += "<path>";
            continue;
        }
        const char c = s[i++];
        out += (c == '\t' || c == '\r' || c == '\n') ? ' ' : c;
    }
    // Collapse runs of spaces, trim.
    std::string squeezed;
    for (char c : out) {
        if (c == ' ' && (squeezed.empty() || squeezed.back() == ' ')) continue;
        squeezed += c;
    }
    while (!squeezed.empty() && squeezed.back() == ' ') squeezed.pop_back();
    if (squeezed.size() > max_len) {
        size_t cut = max_len;
        while (cut > 0 && (static_cast<unsigned char>(squeezed[cut]) & 0xC0) == 0x80) --cut; // UTF-8 boundary
        squeezed.resize(cut);
    }
    return squeezed;
}

std::string Manifest::CleanName(std::string_view s) {
    std::string n = OneField(s);
    std::replace(n.begin(), n.end(), '\\', '/');
    const bool absolute = (!n.empty() && (n[0] == '/' || n[0] == '~')) ||
                          (n.size() > 2 && std::isalpha(static_cast<unsigned char>(n[0])) && n[1] == ':' && n[2] == '/');
    if (absolute) {
        const size_t slash = n.rfind('/');
        n = slash == std::string::npos ? n : n.substr(slash + 1);
    }
    while (n.rfind("./", 0) == 0) n.erase(0, 2);
    return n;
}

void Manifest::Add(ManifestRow row) {
    row.hash = OneField(row.hash);
    row.name = CleanName(row.name);
    row.stage = OneField(row.stage);
    row.profile = OneField(row.profile);
    row.reason = CleanText(row.reason);
    auto it = index_.find(row.hash);
    if (it != index_.end()) {
        rows_[it->second] = std::move(row);
        return;
    }
    index_[row.hash] = rows_.size();
    rows_.push_back(std::move(row));
}

const ManifestRow* Manifest::Find(const std::string& hash) const {
    auto it = index_.find(hash);
    return it == index_.end() ? nullptr : &rows_[it->second];
}

size_t Manifest::Count(Status s) const {
    return static_cast<size_t>(std::count_if(rows_.begin(), rows_.end(), [s](const ManifestRow& r) { return r.status == s; }));
}

std::string Manifest::Text() const {
    std::vector<const ManifestRow*> sorted;
    sorted.reserve(rows_.size());
    for (const ManifestRow& r : rows_) sorted.push_back(&r);
    std::sort(sorted.begin(), sorted.end(), [](const ManifestRow* a, const ManifestRow* b) {
        return a->name != b->name ? a->name < b->name : a->hash < b->hash;
    });
    std::string out = std::string(kHeader) + "\n" + kColumns + "\n";
    for (const ManifestRow* r : sorted) {
        out += r->hash + '\t' + r->name + '\t' + r->stage + '\t' + r->profile + '\t' + std::to_string(r->size) + '\t' +
               StatusName(r->status) + '\t' + r->reason + '\n';
    }
    return out;
}

bool Manifest::Save(const std::string& path) const {
    return WriteFileAtomic(path, Text());
}

bool Manifest::Load(const std::string& path) {
    rows_.clear();
    index_.clear();
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::string line;
    if (!std::getline(in, line) || line != kHeader) return false;
    if (!std::getline(in, line) || line != kColumns) return false;
    Manifest m;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        const std::vector<std::string_view> f = SplitTabs(line);
        if (f.size() != 7 || f[0].empty()) return false;
        ManifestRow r;
        r.hash = std::string(f[0]);
        r.name = std::string(f[1]);
        r.stage = std::string(f[2]);
        r.profile = std::string(f[3]);
        const auto res = std::from_chars(f[4].data(), f[4].data() + f[4].size(), r.size);
        if (res.ec != std::errc() || res.ptr != f[4].data() + f[4].size()) return false;
        if (!ParseStatus(f[5], &r.status)) return false;
        r.reason = std::string(f[6]);
        m.Add(std::move(r));
    }
    *this = std::move(m);
    return true;
}

// ---- Negative cache ---------------------------------------------------------------------------
//
// File:  # macky-prep-negative 1\t<translator version>\t<tool identity>
//        <key>\t<failed|crash|timeout>\t<os build or ->\t<reason>

namespace {
constexpr const char* kNegativeMagic = "# macky-prep-negative 1";

bool ParseKind(std::string_view t, NegativeKind* k) {
    for (NegativeKind x : {NegativeKind::Failed, NegativeKind::Crash, NegativeKind::Timeout}) {
        if (t == NegativeKindName(x)) { *k = x; return true; }
    }
    return false;
}
} // namespace

const char* NegativeKindName(NegativeKind k) {
    switch (k) {
        case NegativeKind::Failed: return "failed";
        case NegativeKind::Crash: return "crash";
        case NegativeKind::Timeout: return "timeout";
    }
    return "failed";
}

bool NegativeCache::Open(const std::string& path, const std::string& translator_version, const std::string& tool_identity) {
    std::lock_guard<std::mutex> lock(mu_);
    path_ = path;
    os_ = OsBuild();
    reset_ = false;
    entries_.clear();
    const std::string header = std::string(kNegativeMagic) + '\t' + OneField(translator_version) + '\t' + OneField(tool_identity);
    std::ifstream in(path, std::ios::binary);
    std::string line;
    if (in && std::getline(in, line) && line == header) {
        while (std::getline(in, line)) {
            const std::vector<std::string_view> f = SplitTabs(line);
            NegativeKind kind;
            if (f.size() != 4 || f[0].empty() || !ParseKind(f[1], &kind)) continue; // torn last line
            NegativeEntry e;
            e.kind = kind;
            e.os_build = f[2] == "-" ? "" : std::string(f[2]);
            e.reason = std::string(f[3]);
            entries_[std::string(f[0])] = std::move(e); // a later line wins
        }
        return true;
    }
    // Absent, another translator / tool, or damaged: start over. Old verdicts no longer apply.
    std::error_code ec;
    reset_ = fs::exists(path, ec);
    return WriteFileAtomic(path, header + "\n");
}

std::optional<NegativeEntry> NegativeCache::Find(const std::string& key) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = entries_.find(key);
    if (it == entries_.end()) return std::nullopt;
    // Crash / timeout always carry their OS build; a refusal only when the caller tied it to one
    // (a Metal pipeline refused by this OS's compiler). Another OS build retries.
    if (!it->second.os_build.empty() && it->second.os_build != os_) return std::nullopt;
    return it->second;
}

bool NegativeCache::Add(const std::string& key_in, NegativeKind kind, const std::string& reason, const std::string& os_build) {
    const std::string key = OneField(key_in);
    if (key.empty()) return false;
    NegativeEntry e;
    e.kind = kind;
    e.os_build = !os_build.empty() ? OneField(os_build) : kind == NegativeKind::Failed ? "" : OsBuild();
    e.reason = Manifest::CleanText(reason);
    std::lock_guard<std::mutex> lock(mu_);
    entries_[key] = e;
    if (path_.empty()) return false;
    std::string line = key + '\t' + NegativeKindName(kind) + '\t' + (e.os_build.empty() ? "-" : e.os_build) + '\t' + e.reason + '\n';
    const int fd = ::open(path_.c_str(), O_RDWR | O_APPEND | O_CREAT, 0644);
    if (fd < 0) return false;
    struct stat st {};
    char last = '\n';
    if (::fstat(fd, &st) == 0 && st.st_size > 0 && ::pread(fd, &last, 1, st.st_size - 1) == 1 && last != '\n') {
        line.insert(line.begin(), '\n'); // a torn last line stays alone (and is skipped on read)
    }
    const bool ok = ::write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size()); // one write
    ::close(fd);
    return ok;
}

size_t NegativeCache::Size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return entries_.size();
}

} // namespace macky::prep
