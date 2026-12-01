// Localization of MackyGames' own interface (not the game's: the game ships its own text).
//
// One language per run, decided like this (see Resolve):
//   1. MACKY_LANG=<code> in the environment (testing; never saved),
//   2. the saved choice in <state_dir>/idioma.cfg ("language=<code>"), if the game still supports it,
//   3. the FIRST language in macOS preferences, mapped to the game's languages (es-CO -> es),
//   4. otherwise the player picks once, in a native picker listing only the game's languages in their
//      own name ("Español", "Deutsch", "日本語"...); the choice is saved. Help > "Language…" reopens it.
// The game itself is configured from the same code by the game repo (e.g. sims2-mac/src/language.cpp),
// so the app and the game always end up in the same language.
//
// Text tables: UTF-8 files "<code>.strings" (one per language) in Resources/locale (the game's keys)
// and Resources/locale/macky (macky-core's keys, prefix "macky."). Format, one entry per line:
//     # comment
//     key = value        (escapes: \n \t \\ ; placeholders {0} {1}... so translations can reorder)
// A key missing in the current language falls back to the English table (and is logged once, see
// MissingKeys); a key missing in English too returns the key itself.
//
// Call macky::L("key") or macky::L("key", {arg0, arg1}) anywhere after Init. Before Init (or in tools
// that never call it) L() still works: it returns the key.
#pragma once

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

namespace macky::locale {

// ---- Language catalog (BCP 47 code -> the language's own name) ----
struct LanguageInfo {
    const char* code;         // "es", "pt-BR", "zh-Hans"
    const char* native_name;  // "Español", "Português (Brasil)", "简体中文"
};
const std::vector<LanguageInfo>& Catalog();
std::string NativeName(const std::string& code);  // the code itself when it is not in the catalog

// ---- Resolution (pure: no AppKit, unit tested) ----
// Maps one BCP 47 / macOS tag ("es-CO", "zh-Hant-TW", "no", "pt-PT") to one of `supported`, or "".
// Variants fall back to their language ("es-CO" -> "es"), zh picks the script from the region
// (TW/HK/MO -> zh-Hant), pt picks pt-PT for Portugal and Africa and pt-BR otherwise, en-GB regions
// (GB, IE, AU, NZ, ZA, IN, SG) prefer en-GB when the game has it. Legacy tags: no/nn -> nb, iw -> he.
std::string MatchSupported(const std::string& tag, const std::vector<std::string>& supported);

struct Resolution {
    std::string code;           // language to use now ("" while needs_picker)
    std::string source;         // "env", "saved", "system", "fallback", "picker" (Init only) or "" while needs_picker
    bool needs_picker = false;  // macOS' language is not one the game has: ask the player (once)
    std::string suggested;      // pre-selected entry of the picker (first supported language the Mac lists, else the fallback)
};
Resolution Resolve(const std::vector<std::string>& system_preferred, const std::vector<std::string>& supported,
                   const std::string& saved, const std::string& env_override = "", const std::string& fallback = "en");

// ---- Saved choice: <state_dir>/idioma.cfg ----
std::string ReadSavedLanguage(const std::string& state_dir);  // "" if none
bool WriteSavedLanguage(const std::string& state_dir, const std::string& code);

// ---- Text tables ----
// Parses the .strings format; malformed lines are reported in `errors` (1-based line numbers).
std::map<std::string, std::string> ParseStrings(const std::string& text, std::vector<std::string>* errors = nullptr);
// The placeholder indices a value uses ("{0} y {1}" -> {0, 1}); used to check translations.
std::set<int> Placeholders(const std::string& value);

struct Arg {
    std::string text;
    Arg(const char* s) : text(s ? s : "") {}
    Arg(const std::string& s) : text(s) {}
    template <class T, class = std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool>>>
    Arg(T v) : text(std::to_string(v)) {}
    static Arg Fixed(double v, int decimals);  // "12.5" with the given decimals
};
// Replaces {0} {1}... in `pattern`; an index with no argument is left as is.
std::string Format(const std::string& pattern, std::initializer_list<Arg> args);

// Checks for tests and tools (the same ones run for macky-core and for each game, see tests/test_locale.cpp).
// Every "<code>.strings" in `dir` against `reference` ("en"): same keys, non-empty values, the same
// placeholders, no stray braces, every key starts with "<key_prefix>.", the code is in the Catalog.
// Returns one line per problem; empty = fine. `codes` (optional) receives the languages found.
std::vector<std::string> ValidateTables(const std::string& dir, const std::string& key_prefix,
                                        std::vector<std::string>* codes = nullptr, const std::string& reference = "en");
// Keys that the sources under `src_dir` ask for with L("<key_prefix>....") and that `reference` lacks.
// `*found` (optional) counts the L("...") calls seen.
std::vector<std::string> MissingUsedKeys(const std::string& src_dir, const std::string& dir, const std::string& key_prefix,
                                         size_t* found = nullptr, const std::string& reference = "en");

struct Options {
    std::string game_id;                   // "TheSims2": names the log lines
    std::string state_dir;                 // where idioma.cfg lives
    std::vector<std::string> supported;    // BCP 47 codes the game has, e.g. {"en", "es", ...}
    std::vector<std::string> table_dirs;   // folders holding <code>.strings; empty = the bundle defaults
    std::string fallback = "en";           // table used for keys missing in the current language
    // Hooks for tests and tools: default = NSLocale preferred languages / getenv("MACKY_LANG") / native picker.
    std::function<std::vector<std::string>()> system_languages;
    std::function<std::string(const std::vector<std::string>& supported, const std::string& suggested)> pick;
    bool read_env = true;
};

// Resolves the language, runs the picker when needed (and saves its answer), loads the tables.
// Returns the resolution actually used (code is never empty afterwards).
Resolution Init(const Options& options);
const std::string& Current();                       // BCP 47 code in use ("" before Init)
const std::vector<std::string>& Supported();        // as given to Init
bool LoadTables(const std::vector<std::string>& table_dirs, const std::string& language, const std::string& fallback);
// Loads the tables of `language` directly (tests): `tables` is language -> entries.
void SetTablesForTest(const std::string& language, const std::string& fallback,
                      const std::map<std::string, std::map<std::string, std::string>>& tables);
std::vector<std::string> MissingKeys();             // keys asked for that the current language lacks (each logged once)
std::string Lookup(const std::string& key);

// ---- AppKit side (locale.mm) ----
std::string BundleLocaleDir();                        // <app>/Contents/Resources/locale, "" outside a bundle
const std::string& StateDir();                        // as given to Init
std::vector<std::string> SystemPreferredLanguages();  // NSLocale.preferredLanguages
// Native picker: a popup of `supported` in their own names. Returns the chosen code, or "" if cancelled
// (only possible when `allow_cancel`). Main thread only.
std::string PickLanguageNative(const std::vector<std::string>& supported, const std::string& selected, bool allow_cancel);
// Help > "Language…": reopens the picker, saves the answer and says it applies on the next launch.
bool InstallMenu();
}  // namespace macky::locale

namespace macky {
std::string L(const std::string& key);
std::string L(const std::string& key, std::initializer_list<locale::Arg> args);
}  // namespace macky
