// Language resolution, text tables and L(). Pure C++ (the AppKit parts are in locale.mm).
#include "macky/locale.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <regex>
#include <sstream>

namespace fs = std::filesystem;

namespace macky::locale {

// ---- Catalog ----
const std::vector<LanguageInfo>& Catalog() {
    static const std::vector<LanguageInfo> kCatalog = {
        {"en", "English"},
        {"en-GB", "English (UK)"},
        {"es", "Español"},
        {"fr", "Français"},
        {"de", "Deutsch"},
        {"it", "Italiano"},
        {"nl", "Nederlands"},
        {"pt-BR", "Português (Brasil)"},
        {"pt-PT", "Português (Portugal)"},
        {"pl", "Polski"},
        {"ru", "Русский"},
        {"sv", "Svenska"},
        {"nb", "Norsk"},
        {"da", "Dansk"},
        {"fi", "Suomi"},
        {"cs", "Čeština"},
        {"hu", "Magyar"},
        {"ja", "日本語"},
        {"ko", "한국어"},
        {"zh-Hans", "简体中文"},
        {"zh-Hant", "繁體中文"},
        {"th", "ไทย"},
        {"he", "עברית"},
        {"el", "Ελληνικά"},
        {"hi", "हिन्दी"},
        {"ms", "Bahasa Melayu"},
        {"tr", "Türkçe"},
        {"vi", "Tiếng Việt"},
        {"es-MX", "Español (México)"},
    };
    return kCatalog;
}

std::string NativeName(const std::string& code) {
    for (const LanguageInfo& l : Catalog())
        if (code == l.code) return l.native_name;
    return code;
}

// ---- Tag matching ----
namespace {

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

struct Tag {
    std::string lang, script, region;
};

Tag ParseTag(const std::string& raw) {
    Tag t;
    std::vector<std::string> parts;
    std::string cur;
    for (char c : raw) {
        if (c == '-' || c == '_') { parts.push_back(cur); cur.clear(); }
        else cur += c;
    }
    parts.push_back(cur);
    t.lang = Lower(parts[0]);
    if (t.lang == "no" || t.lang == "nn") t.lang = "nb";
    else if (t.lang == "iw") t.lang = "he";
    for (size_t i = 1; i < parts.size(); ++i) {
        const std::string& p = parts[i];
        if (p.size() == 4 && t.script.empty() && std::isalpha(static_cast<unsigned char>(p[0]))) {
            t.script = Lower(p);
            t.script[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(t.script[0])));
        } else if ((p.size() == 2 && std::isalpha(static_cast<unsigned char>(p[0]))) ||
                   (p.size() == 3 && std::isdigit(static_cast<unsigned char>(p[0])))) {
            if (t.region.empty()) {
                t.region = p;
                for (char& c : t.region) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            }
        }
    }
    return t;
}

std::string LangOf(const std::string& code) { return ParseTag(code).lang; }

bool Contains(const std::vector<std::string>& v, const char* const* list, size_t n, const std::string& x) {
    (void)v;
    for (size_t i = 0; i < n; ++i)
        if (x == list[i]) return true;
    return false;
}

}  // namespace

std::string MatchSupported(const std::string& tag, const std::vector<std::string>& supported) {
    if (tag.empty()) return {};
    const Tag t = ParseTag(tag);
    if (t.lang.empty()) return {};
    auto find = [&](const std::string& want) -> std::string {
        for (const std::string& s : supported)
            if (Lower(s) == Lower(want)) return s;
        return {};
    };
    std::vector<std::string> candidates;
    auto add = [&](const std::string& c) { if (!c.empty()) candidates.push_back(c); };

    if (!t.script.empty() && !t.region.empty()) add(t.lang + "-" + t.script + "-" + t.region);
    if (!t.script.empty()) add(t.lang + "-" + t.script);
    if (t.lang == "zh" && t.script.empty()) {
        static const char* kHant[] = {"TW", "HK", "MO"};
        add(std::string("zh-") + (Contains(supported, kHant, 3, t.region) ? "Hant" : "Hans"));
    }
    if (!t.region.empty()) add(t.lang + "-" + t.region);
    if (t.lang == "pt") {
        static const char* kPt[] = {"PT", "AO", "MZ", "CV", "GW", "ST", "TL", "MO"};
        const bool portugal = !t.region.empty() && Contains(supported, kPt, 8, t.region);
        add(portugal ? "pt-PT" : "pt-BR");
        add(portugal ? "pt-BR" : "pt-PT");
    }
    if (t.lang == "en") {
        static const char* kGb[] = {"GB", "IE", "AU", "NZ", "ZA", "IN", "SG"};
        if (!t.region.empty() && Contains(supported, kGb, 7, t.region)) add("en-GB");
    }
    // Spanish of the Americas, when the game has it apart from Spain's.
    if (t.lang == "es" && !t.region.empty() && t.region != "ES") add("es-MX");
    add(t.lang);
    for (const std::string& c : candidates) {
        const std::string hit = find(c);
        if (!hit.empty()) return hit;
    }
    // Same language, any variant the game has (e.g. "es-MX" when the game only lists "es-ES").
    for (const std::string& s : supported)
        if (LangOf(s) == t.lang) return s;
    return {};
}

Resolution Resolve(const std::vector<std::string>& system_preferred, const std::vector<std::string>& supported,
                   const std::string& saved, const std::string& env_override, const std::string& fallback) {
    Resolution r;
    if (supported.empty()) return r;
    if (!env_override.empty()) {
        const std::string m = MatchSupported(env_override, supported);
        if (!m.empty()) { r.code = m; r.source = "env"; return r; }
    }
    if (!saved.empty()) {
        const std::string m = MatchSupported(saved, supported);
        if (!m.empty()) { r.code = m; r.source = "saved"; return r; }
    }
    auto default_suggestion = [&]() {
        for (size_t i = 1; i < system_preferred.size(); ++i) {
            const std::string m = MatchSupported(system_preferred[i], supported);
            if (!m.empty()) return m;
        }
        const std::string f = MatchSupported(fallback, supported);
        return f.empty() ? supported.front() : f;
    };
    if (system_preferred.empty()) {  // nothing to go on: do not bother the player, use the fallback
        r.code = default_suggestion();
        r.source = "fallback";
        return r;
    }
    const std::string m = MatchSupported(system_preferred.front(), supported);
    if (!m.empty()) { r.code = m; r.source = "system"; return r; }
    r.needs_picker = true;
    r.suggested = default_suggestion();
    return r;
}

// ---- Saved choice ----
static fs::path SavedPath(const std::string& state_dir) { return fs::path(state_dir) / "idioma.cfg"; }

std::string ReadSavedLanguage(const std::string& state_dir) {
    if (state_dir.empty()) return {};
    std::ifstream in(SavedPath(state_dir));
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.rfind("language=", 0) == 0) return line.substr(9);
    }
    return {};
}

bool WriteSavedLanguage(const std::string& state_dir, const std::string& code) {
    if (state_dir.empty() || code.empty()) return false;
    std::error_code ec;
    fs::create_directories(state_dir, ec);
    const fs::path path = SavedPath(state_dir);
    const fs::path tmp = path.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << "# Language of the app and the game (BCP 47). Delete this file to follow macOS again.\n"
            << "language=" << code << "\n";
        if (!out.good()) return false;
    }
    fs::rename(tmp, path, ec);
    return !ec;
}

// ---- Tables ----
std::map<std::string, std::string> ParseStrings(const std::string& text, std::vector<std::string>* errors) {
    std::map<std::string, std::string> out;
    std::istringstream in(text);
    std::string line;
    int n = 0;
    auto trim = [](std::string s) {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
        size_t b = 0;
        while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
        return s.substr(b);
    };
    while (std::getline(in, line)) {
        ++n;
        if (n == 1 && line.rfind("\xEF\xBB\xBF", 0) == 0) line = line.substr(3);  // BOM
        const std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;
        const size_t eq = t.find('=');
        auto fail = [&](const char* why) {
            if (errors) errors->push_back("line " + std::to_string(n) + ": " + why);
        };
        if (eq == std::string::npos) { fail("missing '='"); continue; }
        const std::string key = trim(t.substr(0, eq));
        if (key.empty()) { fail("empty key"); continue; }
        const std::string raw = trim(t.substr(eq + 1));
        std::string value;
        bool bad = false;
        for (size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] != '\\') { value += raw[i]; continue; }
            if (++i >= raw.size()) { bad = true; break; }
            switch (raw[i]) {
                case 'n': value += '\n'; break;
                case 't': value += '\t'; break;
                case '\\': value += '\\'; break;
                default: bad = true; break;
            }
        }
        if (bad) { fail("bad escape (use \\n \\t \\\\)"); continue; }
        if (out.count(key)) { fail("duplicate key"); continue; }
        out[key] = value;
    }
    return out;
}

std::set<int> Placeholders(const std::string& v) {
    std::set<int> r;
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] != '{') continue;
        size_t j = i + 1;
        int num = 0;
        bool any = false;
        while (j < v.size() && std::isdigit(static_cast<unsigned char>(v[j]))) { num = num * 10 + (v[j] - '0'); ++j; any = true; }
        if (any && j < v.size() && v[j] == '}') { r.insert(num); i = j; }
    }
    return r;
}

Arg Arg::Fixed(double v, int decimals) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", decimals, v);
    return Arg(buf);
}

std::string Format(const std::string& p, std::initializer_list<Arg> args) {
    std::string out;
    for (size_t i = 0; i < p.size(); ++i) {
        if (p[i] == '{') {
            size_t j = i + 1;
            size_t num = 0;
            bool any = false;
            while (j < p.size() && std::isdigit(static_cast<unsigned char>(p[j]))) { num = num * 10 + static_cast<size_t>(p[j] - '0'); ++j; any = true; }
            if (any && j < p.size() && p[j] == '}' && num < args.size()) {
                out += (args.begin() + num)->text;
                i = j;
                continue;
            }
        }
        out += p[i];
    }
    return out;
}

namespace {

std::mutex g_mutex;
std::string g_current;
std::vector<std::string> g_supported;
std::string g_game_id;
std::string g_state_dir;
std::map<std::string, std::string> g_primary;   // current language
std::map<std::string, std::string> g_fallback;  // fallback language (English)
std::set<std::string> g_missing;

std::map<std::string, std::string> LoadLanguageFiles(const std::vector<std::string>& dirs, const std::string& language, bool* found) {
    std::map<std::string, std::string> all;
    for (const std::string& d : dirs) {
        const fs::path p = fs::path(d) / (language + ".strings");
        std::ifstream in(p, std::ios::binary);
        if (!in) continue;
        std::stringstream ss;
        ss << in.rdbuf();
        std::vector<std::string> errors;
        for (auto& kv : ParseStrings(ss.str(), &errors)) all.insert(kv);
        for (const std::string& e : errors) std::fprintf(stderr, "[locale] %s: %s\n", p.string().c_str(), e.c_str());
        if (found) *found = true;
    }
    return all;
}

}  // namespace

bool LoadTables(const std::vector<std::string>& table_dirs, const std::string& language, const std::string& fallback) {
    bool found = false, found_fb = false;
    auto primary = LoadLanguageFiles(table_dirs, language, &found);
    // "es-MX" is read over "es": a variant only has to bring what it says differently.
    if (const size_t dash = language.find('-'); dash != std::string::npos)
        for (auto& kv : LoadLanguageFiles(table_dirs, language.substr(0, dash), &found)) primary.insert(kv);
    auto fb = language == fallback ? primary : LoadLanguageFiles(table_dirs, fallback, &found_fb);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_current = language;
    g_primary = std::move(primary);
    g_fallback = std::move(fb);
    g_missing.clear();
    return found;
}

void SetTablesForTest(const std::string& language, const std::string& fallback,
                      const std::map<std::string, std::map<std::string, std::string>>& tables) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_current = language;
    auto get = [&](const std::string& l) {
        auto it = tables.find(l);
        return it == tables.end() ? std::map<std::string, std::string>() : it->second;
    };
    g_primary = get(language);
    g_fallback = get(fallback);
    g_missing.clear();
}

const std::string& Current() { return g_current; }
const std::vector<std::string>& Supported() { return g_supported; }
const std::string& StateDir() { return g_state_dir; }

std::vector<std::string> MissingKeys() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return std::vector<std::string>(g_missing.begin(), g_missing.end());
}

std::string Lookup(const std::string& key) {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_primary.find(key);
    if (it != g_primary.end()) return it->second;
    if (g_current.empty() && g_fallback.empty()) return key;  // before Init: nothing to report
    if (g_missing.insert(key).second)
        std::fprintf(stderr, "[locale] %s%smissing key in '%s': %s\n", g_game_id.c_str(), g_game_id.empty() ? "" : ": ", g_current.c_str(), key.c_str());
    auto fb = g_fallback.find(key);
    return fb != g_fallback.end() ? fb->second : key;
}

static std::string ReadWhole(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<std::string> ValidateTables(const std::string& dir, const std::string& key_prefix, std::vector<std::string>* codes,
                                        const std::string& reference) {
    std::vector<std::string> problems;
    std::vector<std::string> errors;
    const fs::path ref_path = fs::path(dir) / (reference + ".strings");
    if (!fs::exists(ref_path)) return {ref_path.string() + ": the reference table does not exist"};
    const auto ref = ParseStrings(ReadWhole(ref_path), &errors);
    for (const auto& e : errors) problems.push_back(reference + ": " + e);
    if (ref.empty()) problems.push_back(reference + ": no entries");
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir))
        if (e.path().extension() == ".strings") files.push_back(e.path());
    std::sort(files.begin(), files.end());
    const std::regex placeholder(R"(\{\d+\})");
    for (const fs::path& f : files) {
        const std::string code = f.stem().string();
        if (codes) codes->push_back(code);
        errors.clear();
        const auto t = ParseStrings(ReadWhole(f), &errors);
        for (const auto& e : errors) problems.push_back(code + ": " + e);
        bool known = false;
        for (const LanguageInfo& l : Catalog()) known = known || code == l.code;
        if (!known) problems.push_back(code + ": the language is not in the Catalog (add its own name in locale.cpp)");
        for (const auto& [k, v] : ref) {
            const auto it = t.find(k);
            if (it == t.end()) { problems.push_back(code + ": missing key " + k); continue; }
            if (it->second.empty()) problems.push_back(code + ": empty value for " + k);
            if (Placeholders(it->second) != Placeholders(v)) problems.push_back(code + ": placeholders differ from " + reference + " in " + k);
            const std::string rest = std::regex_replace(it->second, placeholder, "");
            if (rest.find_first_of("{}") != std::string::npos) problems.push_back(code + ": stray brace in " + k);
        }
        for (const auto& [k, v] : t) {
            if (!ref.count(k)) problems.push_back(code + ": extra key " + k);
            if (k.rfind(key_prefix + ".", 0) != 0) problems.push_back(code + ": key without the prefix '" + key_prefix + ".': " + k);
        }
    }
    return problems;
}

std::vector<std::string> MissingUsedKeys(const std::string& src_dir, const std::string& dir, const std::string& key_prefix, size_t* found,
                                         const std::string& reference) {
    const auto ref = ParseStrings(ReadWhole(fs::path(dir) / (reference + ".strings")));
    const std::regex re("\\bL\\(\"(" + key_prefix + "\\.[A-Za-z0-9_.]+)\"");
    std::set<std::string> missing;
    size_t seen = 0;
    for (const auto& e : fs::recursive_directory_iterator(src_dir)) {
        if (!e.is_regular_file()) continue;
        const std::string ext = e.path().extension().string();
        if (ext != ".cpp" && ext != ".mm" && ext != ".h" && ext != ".hpp" && ext != ".swift") continue;
        const std::string text = ReadWhole(e.path());
        for (std::sregex_iterator it(text.begin(), text.end(), re), end; it != end; ++it) {
            ++seen;
            if (!ref.count((*it)[1])) missing.insert((*it)[1].str() + " (" + e.path().filename().string() + ")");
        }
    }
    if (found) *found = seen;
    return std::vector<std::string>(missing.begin(), missing.end());
}

Resolution Init(const Options& o) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_game_id = o.game_id;
        g_supported = o.supported;
        g_state_dir = o.state_dir;
    }
    std::string env;
    if (o.read_env) if (const char* e = std::getenv("MACKY_LANG")) env = e;
    const std::vector<std::string> system = o.system_languages ? o.system_languages() : SystemPreferredLanguages();
    Resolution r = Resolve(system, o.supported, ReadSavedLanguage(o.state_dir), env, o.fallback);
    std::vector<std::string> dirs = o.table_dirs;
    if (dirs.empty()) {
        const std::string res = BundleLocaleDir();
        if (!res.empty()) dirs = {res, res + "/macky"};
    }
    if (r.needs_picker) {
        // The picker's own text comes from the fallback language (the player's language is not known yet).
        LoadTables(dirs, o.fallback, o.fallback);
        std::string chosen = o.pick ? o.pick(o.supported, r.suggested) : PickLanguageNative(o.supported, r.suggested, false);
        chosen = MatchSupported(chosen, o.supported);
        if (chosen.empty()) chosen = r.suggested;
        WriteSavedLanguage(o.state_dir, chosen);
        r.code = chosen;
        r.source = "picker";
        r.needs_picker = false;
    }
    LoadTables(dirs, r.code, o.fallback);
    return r;
}

}  // namespace macky::locale

namespace macky {

std::string L(const std::string& key) { return locale::Lookup(key); }
std::string L(const std::string& key, std::initializer_list<locale::Arg> args) { return locale::Format(locale::Lookup(key), args); }

}  // namespace macky
