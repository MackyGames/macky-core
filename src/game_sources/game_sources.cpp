#include "macky/game_sources.hpp"

#include "macky/diag_export.hpp" // Sha256File

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace macky::sources {

namespace {

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool ReadText(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

bool IsDir(const std::string& p) {
    std::error_code ec;
    return fs::is_directory(p, ec);
}

std::string Home() {
    const char* h = std::getenv("HOME");
    return h ? h : "";
}

// Children directories of `parent` (sorted, so results are stable); empty when it does not exist.
std::vector<std::string> SubDirs(const std::string& parent) {
    std::vector<std::string> out;
    std::error_code ec;
    if (!fs::is_directory(parent, ec)) return out;
    for (fs::directory_iterator it(parent, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.empty() || name[0] == '.') continue; // ._AppleDouble and hidden folders
        if (it->is_directory(ec)) out.push_back(it->path().string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

// Case-insensitive lookup of one path component under `dir` (exFAT/HFS are case-insensitive, but
// APFS volumes may not be).
bool HasEntryNoCase(const std::string& dir, const std::string& name) {
    std::error_code ec;
    if (fs::exists(fs::path(dir) / name, ec)) return true;
    const std::string want = Lower(name);
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        if (Lower(it->path().filename().string()) == want) return true;
    }
    return false;
}

// ---- KeyValues tokenizer ----
struct KvLexer {
    const std::string& t;
    size_t i = 0;
    enum Kind { End, Str, Open, Close, Bad };
    Kind Next(std::string& tok) {
        tok.clear();
        for (;;) {
            while (i < t.size() && std::isspace(static_cast<unsigned char>(t[i]))) ++i;
            if (i + 1 < t.size() && t[i] == '/' && t[i + 1] == '/') {
                while (i < t.size() && t[i] != '\n') ++i;
                continue;
            }
            break;
        }
        if (i >= t.size()) return End;
        const char c = t[i];
        if (c == '{') { ++i; return Open; }
        if (c == '}') { ++i; return Close; }
        if (c == '"') {
            ++i;
            while (i < t.size() && t[i] != '"') {
                if (t[i] == '\\' && i + 1 < t.size()) {
                    const char e = t[i + 1];
                    tok.push_back(e == 'n' ? '\n' : e == 't' ? '\t' : e);
                    i += 2;
                } else {
                    tok.push_back(t[i++]);
                }
            }
            if (i >= t.size()) return Bad;
            ++i;
            return Str;
        }
        while (i < t.size() && !std::isspace(static_cast<unsigned char>(t[i])) && t[i] != '{' && t[i] != '}' && t[i] != '"')
            tok.push_back(t[i++]);
        return Str;
    }
};

bool ParseBlock(KvLexer& lx, KvNode& node, bool top) {
    node.is_block = true;
    std::string key, tok;
    for (;;) {
        const KvLexer::Kind k = lx.Next(key);
        if (k == KvLexer::End) return top;
        if (k == KvLexer::Close) return !top;
        if (k != KvLexer::Str) return false;
        const KvLexer::Kind v = lx.Next(tok);
        KvNode& child = node.children[key];
        if (v == KvLexer::Str) {
            child.value = tok;
        } else if (v == KvLexer::Open) {
            if (!ParseBlock(lx, child, false)) return false;
        } else {
            return false;
        }
    }
}

uint16_t U16(const std::vector<uint8_t>& b, size_t o) { return o + 2 <= b.size() ? static_cast<uint16_t>(b[o] | (b[o + 1] << 8)) : 0; }
uint32_t U32(const std::vector<uint8_t>& b, size_t o) {
    return o + 4 <= b.size() ? static_cast<uint32_t>(b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (static_cast<uint32_t>(b[o + 3]) << 24)) : 0;
}

} // namespace

const KvNode* KvNode::Child(const std::string& key) const {
    auto it = children.find(key);
    if (it != children.end()) return &it->second;
    const std::string want = Lower(key);
    for (const auto& [k, v] : children)
        if (Lower(k) == want) return &v;
    return nullptr;
}

std::string KvNode::Get(const std::string& key) const {
    const KvNode* c = Child(key);
    return c && !c->is_block ? c->value : std::string();
}

bool ParseKeyValues(const std::string& text, KvNode& root) {
    root = KvNode{};
    KvLexer lx{text};
    return ParseBlock(lx, root, true);
}

std::string DefaultSteamRoot() {
    if (const char* e = std::getenv("MACKY_STEAM_ROOT"); e && *e) return e;
    return Home() + "/Library/Application Support/Steam";
}

std::vector<std::string> SteamLibraries(const std::string& steam_root) {
    std::vector<std::string> libs;
    auto add = [&libs](const std::string& p) {
        if (p.empty() || !IsDir(p)) return;
        if (std::find(libs.begin(), libs.end(), p) == libs.end()) libs.push_back(p);
    };
    add(steam_root);
    std::string text;
    KvNode root;
    if (!ReadText(steam_root + "/steamapps/libraryfolders.vdf", text) || !ParseKeyValues(text, root)) return libs;
    const KvNode* folders = root.Child("libraryfolders");
    if (!folders) folders = root.Child("LibraryFolders");
    if (!folders) return libs;
    for (const auto& [key, entry] : folders->children) {
        // New format: "0" { "path" "..." }; old format: "1" "/path".
        add(entry.is_block ? entry.Get("path") : entry.value);
    }
    return libs;
}

bool FindSteamApp(const std::vector<std::string>& libraries, uint32_t app_id, SteamApp& out) {
    for (const auto& lib : libraries) {
        std::string text;
        KvNode root;
        if (!ReadText(lib + "/steamapps/appmanifest_" + std::to_string(app_id) + ".acf", text) || !ParseKeyValues(text, root)) continue;
        const KvNode* st = root.Child("AppState");
        if (!st) continue;
        const std::string dir = st->Get("installdir");
        if (dir.empty()) continue;
        out = SteamApp{};
        out.app_id = app_id;
        out.name = st->Get("name");
        out.library = lib;
        out.install_dir = lib + "/steamapps/common/" + dir;
        out.build_id = st->Get("buildid");
        out.fully_installed = (std::strtoul(st->Get("StateFlags").c_str(), nullptr, 10) & 4u) != 0;
        if (IsDir(out.install_dir)) return true;
    }
    return false;
}

std::vector<std::string> FindBottleDriveCs(const std::vector<std::string>& extra_roots) {
    std::vector<std::string> out;
    auto add_bottles_in = [&out](const std::string& parent) {
        for (const auto& b : SubDirs(parent))
            if (IsDir(b + "/drive_c")) out.push_back(b + "/drive_c");
    };
    const std::string home = Home();
    add_bottles_in(home + "/Library/Application Support/CrossOver/Bottles");
    add_bottles_in(home + "/Library/Containers/com.isaacmarovitz.Whisky/Bottles");
    for (const std::string apps : {home + "/Applications", std::string("/Applications"), home + "/Applications/Sikarugir",
                                   home + "/Applications/Wineskin"}) {
        std::error_code ec;
        if (!fs::is_directory(apps, ec)) continue;
        for (fs::directory_iterator it(apps, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string p = it->path().string() + "/Contents/SharedSupport/prefix/drive_c";
            if (it->path().extension() == ".app" && IsDir(p)) out.push_back(p);
        }
    }
    if (IsDir(home + "/.wine/drive_c")) out.push_back(home + "/.wine/drive_c");
    const char* vr = std::getenv("MACKY_VOLUMES_ROOT");
    for (const auto& vol : SubDirs(vr && *vr ? vr : "/Volumes")) add_bottles_in(vol + "/Bottles");
    for (const auto& r : extra_roots) add_bottles_in(r);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<std::string> FindInBottles(const std::vector<std::string>& drive_cs, const std::vector<std::string>& relative_paths) {
    std::vector<std::string> out;
    for (const auto& c : drive_cs)
        for (const auto& rel : relative_paths)
            if (IsDir(c + "/" + rel)) out.push_back(c + "/" + rel);
    return out;
}

std::vector<std::string> FindMountedVolumesWith(const std::vector<std::string>& markers) {
    std::vector<std::string> out;
    const char* vr = std::getenv("MACKY_VOLUMES_ROOT");
    for (const auto& vol : SubDirs(vr && *vr ? vr : "/Volumes")) {
        bool all = !markers.empty();
        for (const auto& m : markers) {
            if (!HasEntryNoCase(vol, m)) { all = false; break; }
        }
        if (all) out.push_back(vol);
    }
    return out;
}

const char* ProtectionName(Protection p) {
    switch (p) {
    case Protection::None: return "none";
    case Protection::SteamStub: return "steamstub";
    case Protection::OriginOoa: return "origin-ooa";
    case Protection::SecuRom: return "securom";
    case Protection::SafeDisc: return "safedisc";
    case Protection::Unknown: return "unknown";
    }
    return "unknown";
}

ExeInfo InspectExe(const std::string& path) {
    ExeInfo info;
    std::ifstream in(path, std::ios::binary);
    if (!in) { info.error = "no se puede leer"; return info; }
    in.seekg(0, std::ios::end);
    info.file_size = static_cast<uint64_t>(in.tellg());
    in.seekg(0);
    // Headers + section table fit in the first 64 KB of any PE we care about.
    std::vector<uint8_t> h(static_cast<size_t>(std::min<uint64_t>(info.file_size, 0x10000)));
    in.read(reinterpret_cast<char*>(h.data()), static_cast<std::streamsize>(h.size()));
    if (h.size() < 0x40 || h[0] != 'M' || h[1] != 'Z') { info.error = "no es un ejecutable MZ"; return info; }
    const uint32_t pe = U32(h, 0x3C);
    if (pe + 24 > h.size() || U32(h, pe) != 0x00004550u) { info.error = "sin firma PE"; return info; }
    info.machine = U16(h, pe + 4);
    const uint16_t nsec = U16(h, pe + 6);
    info.timestamp = U32(h, pe + 8);
    const uint16_t opt_size = U16(h, pe + 20);
    const uint16_t chars = U16(h, pe + 22);
    info.large_address_aware = (chars & 0x0020u) != 0;
    const size_t opt = pe + 24;
    const uint16_t magic = U16(h, opt);
    const bool pe64 = magic == 0x20B;
    if (magic != 0x10B && !pe64) { info.error = "cabecera opcional desconocida"; return info; }
    info.entry_rva = U32(h, opt + 16);
    info.image_base = pe64 ? (static_cast<uint64_t>(U32(h, opt + 28)) << 32 | U32(h, opt + 24)) : U32(h, opt + 28);
    info.size_of_image = U32(h, opt + 56);
    info.dynamic_base = (U16(h, opt + 70) & 0x0040u) != 0;
    const size_t dirs = opt + (pe64 ? 112 : 96);
    const uint32_t import_rva = U32(h, dirs + 8);
    info.has_relocations = U32(h, dirs + 5 * 8 + 4) != 0 && (chars & 0x0001u) == 0;

    struct Sec { std::string name; uint32_t va, vsize, raw, rawsize, flags; };
    std::vector<Sec> secs;
    const size_t st = opt + opt_size;
    for (uint16_t i = 0; i < nsec && st + 40u * (i + 1u) <= h.size(); ++i) {
        const size_t o = st + 40u * i;
        Sec s;
        s.name.assign(reinterpret_cast<const char*>(&h[o]), strnlen(reinterpret_cast<const char*>(&h[o]), 8));
        s.vsize = U32(h, o + 8);
        s.va = U32(h, o + 12);
        s.rawsize = U32(h, o + 16);
        s.raw = U32(h, o + 20);
        s.flags = U32(h, o + 36);
        info.sections.push_back(s.name);
        secs.push_back(s);
        if (info.entry_rva >= s.va && info.entry_rva < s.va + std::max(s.vsize, s.rawsize)) info.entry_section = s.name;
    }
    auto has = [&](const char* n) {
        return std::any_of(secs.begin(), secs.end(), [n](const Sec& s) { return Lower(s.name) == n; });
    };
    if (info.entry_section == ".bind" || (has(".bind") && info.entry_section.empty())) info.protection = Protection::SteamStub;
    else if (has(".ooa")) info.protection = Protection::OriginOoa;
    else if (has(".securom")) info.protection = Protection::SecuRom;
    else if (has("stxt371") || has("stxt774")) info.protection = Protection::SafeDisc;
    else if (info.entry_section.empty()) info.protection = Protection::Unknown;

    // Import directory: names of the DLLs (descriptors of 20 bytes, name RVA at +12).
    auto rva_to_off = [&secs](uint32_t rva, uint32_t& off) {
        for (const auto& s : secs) {
            if (rva >= s.va && rva < s.va + std::max(s.vsize, s.rawsize) && rva - s.va < s.rawsize) {
                off = s.raw + (rva - s.va);
                return true;
            }
        }
        return false;
    };
    uint32_t imp_off = 0;
    if (import_rva && rva_to_off(import_rva, imp_off)) {
        for (int i = 0; i < 512; ++i) {
            uint8_t d[20]{};
            in.clear();
            in.seekg(imp_off + 20u * i);
            if (!in.read(reinterpret_cast<char*>(d), 20)) break;
            std::vector<uint8_t> dv(d, d + 20);
            const uint32_t name_rva = U32(dv, 12);
            if (name_rva == 0 && U32(dv, 16) == 0) break;
            uint32_t name_off = 0;
            if (!rva_to_off(name_rva, name_off)) continue;
            char name[260]{};
            in.clear();
            in.seekg(name_off);
            in.read(name, sizeof(name) - 1);
            info.import_dlls.emplace_back(name, strnlen(name, sizeof(name) - 1));
        }
    }
    info.sha256 = macky::diag::Sha256File(path);
    info.ok = true;
    return info;
}

} // namespace macky::sources
