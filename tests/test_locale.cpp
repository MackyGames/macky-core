// macky/locale.hpp: tag matching, language resolution, saved choice, text tables, fallback by key,
// and the shipped tables (same keys and compatible placeholders in every language).
#include "macky/locale.hpp"
#include "macky/win32_system.hpp"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>

namespace fs = std::filesystem;
using namespace macky::locale;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            std::exit(1);                                                                 \
        }                                                                                 \
    } while (0)

using V = std::vector<std::string>;

static const V kSims2 = {"en", "en-GB", "es", "fr", "de", "it", "nl", "pt-BR", "pt-PT", "pl", "ru",
                         "sv", "nb", "da", "fi", "cs", "hu", "ja", "ko", "zh-Hans", "zh-Hant", "th"};

static std::string Slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static void TestMatching() {
    CHECK(MatchSupported("es-CO", kSims2) == "es");
    CHECK(MatchSupported("es_419", kSims2) == "es");
    CHECK(MatchSupported("ES-mx", kSims2) == "es");
    CHECK(MatchSupported("en-US", kSims2) == "en");
    CHECK(MatchSupported("en-AU", kSims2) == "en-GB");
    CHECK(MatchSupported("en-AU", V{"en", "es"}) == "en");  // the game has no en-GB
    CHECK(MatchSupported("pt-BR", kSims2) == "pt-BR");
    CHECK(MatchSupported("pt-PT", kSims2) == "pt-PT");
    CHECK(MatchSupported("pt", kSims2) == "pt-BR");
    CHECK(MatchSupported("pt-AO", kSims2) == "pt-PT");
    CHECK(MatchSupported("pt-PT", V{"en", "pt-BR"}) == "pt-BR");  // same language, other variant
    CHECK(MatchSupported("zh-Hans-CN", kSims2) == "zh-Hans");
    CHECK(MatchSupported("zh-Hant-TW", kSims2) == "zh-Hant");
    CHECK(MatchSupported("zh-TW", kSims2) == "zh-Hant");
    CHECK(MatchSupported("zh-HK", kSims2) == "zh-Hant");
    CHECK(MatchSupported("zh-CN", kSims2) == "zh-Hans");
    CHECK(MatchSupported("zh", kSims2) == "zh-Hans");
    CHECK(MatchSupported("nb-NO", kSims2) == "nb");
    CHECK(MatchSupported("no", kSims2) == "nb");
    CHECK(MatchSupported("nn-NO", kSims2) == "nb");
    CHECK(MatchSupported("ja-JP", kSims2) == "ja");
    CHECK(MatchSupported("he", kSims2).empty());
    CHECK(MatchSupported("iw", V{"en", "he"}) == "he");
    CHECK(MatchSupported("vi-VN", kSims2).empty());
    // Age of Mythology: Retold has Spain's Spanish and Mexico's.
    const V two{"en", "es", "es-MX"};
    CHECK(MatchSupported("es-CO", two) == "es-MX" && MatchSupported("es-419", two) == "es-MX" && MatchSupported("es-MX", two) == "es-MX");
    CHECK(MatchSupported("es-ES", two) == "es" && MatchSupported("es", two) == "es" && MatchSupported("es-CO", kSims2) == "es");
    CHECK(MatchSupported("", kSims2).empty());
    CHECK(NativeName("es") == "Español" && NativeName("ja") == "日本語" && NativeName("de") == "Deutsch");
    CHECK(NativeName("xx") == "xx");
    for (const std::string& c : kSims2) CHECK(NativeName(c) != c);  // every game language has its own name
}

static void TestResolve() {
    // macOS es-CO -> es, no picker.
    Resolution r = Resolve({"es-CO", "en-US"}, kSims2, "");
    CHECK(r.code == "es" && r.source == "system" && !r.needs_picker);
    // The Mac's language is not one of the game's: the player picks. Suggestion = next supported Mac language.
    r = Resolve({"vi-VN", "fr-FR"}, kSims2, "");
    CHECK(r.needs_picker && r.code.empty() && r.suggested == "fr");
    r = Resolve({"vi-VN"}, kSims2, "");
    CHECK(r.needs_picker && r.suggested == "en");
    r = Resolve({"ar"}, V{"es", "fr"}, "");  // no English in the game: first of its list
    CHECK(r.needs_picker && r.suggested == "es");
    // Saved choice wins over macOS; an unsupported saved value is ignored.
    r = Resolve({"es-CO"}, kSims2, "de");
    CHECK(r.code == "de" && r.source == "saved" && !r.needs_picker);
    r = Resolve({"es-CO"}, kSims2, "vi");
    CHECK(r.code == "es" && r.source == "system");
    r = Resolve({"vi"}, kSims2, "ja");
    CHECK(r.code == "ja" && !r.needs_picker);
    // The environment override wins over everything (testing).
    r = Resolve({"es-CO"}, kSims2, "de", "ko");
    CHECK(r.code == "ko" && r.source == "env");
    r = Resolve({"es-CO"}, kSims2, "", "klingon");
    CHECK(r.code == "es");
    // Nothing known about the Mac: fallback, no picker.
    r = Resolve({}, kSims2, "");
    CHECK(r.code == "en" && r.source == "fallback" && !r.needs_picker);
}

static void TestSavedChoice(const fs::path& tmp) {
    const std::string dir = (tmp / "state").string();
    CHECK(ReadSavedLanguage(dir).empty());
    CHECK(WriteSavedLanguage(dir, "pt-BR"));
    CHECK(ReadSavedLanguage(dir) == "pt-BR");
    CHECK(WriteSavedLanguage(dir, "zh-Hant"));
    CHECK(ReadSavedLanguage(dir) == "zh-Hant");
    CHECK(!fs::exists(dir + "/idioma.cfg.tmp"));
    CHECK(!WriteSavedLanguage("", "es") && !WriteSavedLanguage(dir, ""));
}

static void TestFormatAndParse() {
    CHECK(Format("a {0} b {1}", {"x", 7}) == "a x b 7");
    CHECK(Format("{1} antes de {0}", {"a", "b"}) == "b antes de a");
    CHECK(Format("sin {2}", {"a"}) == "sin {2}");
    CHECK(Format("{x} {0}", {1.5 > 1 ? 3 : 4}) == "{x} 3");
    CHECK(Format("{0}", {Arg::Fixed(12.345, 1)}) == "12.3");
    std::vector<std::string> errors;
    auto m = ParseStrings("# c\n\nuno = Uno\ndos=Hola\\nmundo \\\\ ok\n  tres = {0} y {1}\nmala\nuno = otra\nx = \\q\n= v\n", &errors);
    CHECK(m["uno"] == "Uno" && m["dos"] == "Hola\nmundo \\ ok" && m["tres"] == "{0} y {1}");
    CHECK(m.size() == 3 && errors.size() == 4);  // no '=', duplicate, bad escape, empty key
    CHECK((Placeholders("{0} y {1} y {0} {x} { 2} {3") == std::set<int>{0, 1}));
    CHECK(ParseStrings("\xEF\xBB\xBFk = v").count("k") == 1);  // BOM
}

static void TestFallbackByKey() {
    SetTablesForTest("es", "en", {{"es", {{"a", "uno"}, {"p", "{0} cosas"}}}, {"en", {{"a", "one"}, {"b", "two"}, {"p", "{0} things"}}}});
    CHECK(macky::L("a") == "uno");
    CHECK(macky::L("b") == "two");              // missing in es: English
    CHECK(macky::L("zzz") == "zzz");            // missing everywhere: the key
    CHECK(macky::L("p", {5}) == "5 cosas");
    CHECK((MissingKeys() == V{"b", "zzz"}));    // logged once, in order
    macky::L("b");
    CHECK(MissingKeys().size() == 2);
}

static void TestInitFlow(const fs::path& tmp, const fs::path& locale_dir) {
    const fs::path state = tmp / "init";
    int picks = 0;
    Options o;
    o.game_id = "Test";
    o.state_dir = state.string();
    o.supported = kSims2;
    o.table_dirs = {locale_dir.string()};
    o.read_env = false;
    o.system_languages = [] { return V{"vi-VN", "en-US"}; };
    o.pick = [&](const V& supported, const std::string& suggested) {
        ++picks;
        CHECK(supported == kSims2 && suggested == "en");
        return std::string("de");
    };
    Resolution r = Init(o);
    CHECK(picks == 1 && r.code == "de" && r.source == "picker" && Current() == "de");
    CHECK(ReadSavedLanguage(o.state_dir) == "de");
    CHECK(macky::L("macky.diag.close") == "Schließen");
    CHECK(macky::L("macky.dialog.yes") == "Ja" && macky::L("macky.dialog.cancel") == "Abbrechen");
    // Second run: the saved choice is used, the picker stays quiet ("only once").
    r = Init(o);
    CHECK(picks == 1 && r.code == "de" && r.source == "saved");
    // macOS in a supported language: no picker, nothing saved.
    const fs::path state2 = tmp / "init2";
    o.state_dir = state2.string();
    o.system_languages = [] { return V{"es-CO"}; };
    r = Init(o);
    CHECK(picks == 1 && r.code == "es" && ReadSavedLanguage(o.state_dir).empty());
    CHECK(macky::L("macky.diag.close") == "Cerrar" && Current() == "es");
    CHECK(macky::L("macky.dialog.yes") == "Sí" && macky::L("macky.dialog.cancel") == "Cancelar");
    // A cancelled/garbled picker answer falls back to the suggestion.
    o.state_dir = (tmp / "init3").string();
    o.system_languages = [] { return V{"vi"}; };
    o.pick = [](const V&, const std::string&) { return std::string("klingon"); };
    r = Init(o);
    CHECK(r.code == "en" && macky::L("macky.diag.close") == "Close");
    CHECK(macky::L("macky.dialog.yes") == "Yes" && macky::L("macky.dialog.cancel") == "Cancel");
}

int main() {
    const fs::path root = MACKY_CORE_SOURCE_DIR;
    const fs::path tmp = fs::temp_directory_path() / ("macky_locale_test_" + std::to_string(::getpid()));
    fs::remove_all(tmp);
    fs::create_directories(tmp);

    // The guest's language (GetUserDefaultLCID and friends) starts as en-US and follows SetGuestLcid.
    CHECK(macky::GetGuestLcid() == 0x0409u);
    macky::SetGuestLcid(0x040a);
    CHECK(macky::GetGuestLcid() == 0x040au);
    macky::SetGuestLcid(0);
    CHECK(macky::GetGuestLcid() == macky::kDefaultGuestLcid);

    TestMatching();
    TestResolve();
    TestSavedChoice(tmp);
    TestFormatAndParse();
    TestFallbackByKey();
    TestInitFlow(tmp, root / "locale");

    V codes;
    const V problems = ValidateTables((root / "locale").string(), "macky", &codes);
    for (const auto& p : problems) std::fprintf(stderr, "locale: %s\n", p.c_str());
    CHECK(problems.empty());
    // macky-core ships a table for every language of The Sims 2 and of Age of Mythology: Retold (es-MX reads "es").
    V wanted = kSims2;
    wanted.insert(wanted.end(), {"el", "hi", "ms", "tr", "vi"});
    CHECK(codes.size() == wanted.size());
    for (const std::string& c : wanted) {
        bool found = false;
        for (const auto& x : codes) found = found || x == c;
        CHECK(found);
    }
    size_t used = 0;
    const V missing = MissingUsedKeys((root / "src").string(), (root / "locale").string(), "macky", &used);
    for (const auto& k : missing) std::fprintf(stderr, "key used in the code but missing in en.strings: %s\n", k.c_str());
    CHECK(missing.empty() && used > 20);
    // The shared launcher asks by the end of the key: t("back"), act("start"), say("welcome") for its title and its text.
    // What only a game can say is in the game's table, under its own prefix.
    {
        const std::set<std::string> of_the_game = {"name", "packs", "pack_count", "see_packs", "pc_detail", "mods_row_detail", "mods_row_later"};
        std::ifstream table(root / "locale/en.strings");
        const auto english = macky::locale::ParseStrings(std::string(std::istreambuf_iterator<char>(table), {}));
        const std::regex call("\\b(t|act|to|say)\\(\"([a-z0-9_]+)\"");
        size_t asked = 0;
        for (const auto& file : fs::directory_iterator(root / "launcher")) {
            std::ifstream in(file.path());
            const std::string code(std::istreambuf_iterator<char>(in), {});
            for (std::sregex_iterator m(code.begin(), code.end(), call), end; m != end; ++m)
                for (const char* tail : (*m)[1] == "say" ? std::vector<const char*>{"_title", "_text"} : std::vector<const char*>{""}) {
                    const std::string key = (*m)[2].str() + tail;
                    if (of_the_game.count(key) || key.back() == '_') continue;
                    ++asked;
                    if (!english.count("macky.launcher." + key)) std::fprintf(stderr, "text of the launcher that is not in en.strings: %s (%s)\n", key.c_str(), file.path().filename().c_str());
                    CHECK(english.count("macky.launcher." + key));
                }
        }
        CHECK(asked > 150);
    }

    // The validator itself catches broken tables.
    {
        const fs::path bad = tmp / "bad";
        fs::create_directories(bad);
        std::ofstream(bad / "en.strings") << "t.a = {0} y {1}\nt.b = x\n";
        std::ofstream(bad / "es.strings") << "t.a = {0} solo\nt.c = y\n";
        std::ofstream(bad / "xx.strings") << "t.a = {0} y {1}\nt.b = {\n";
        const V p = ValidateTables(bad.string(), "t");
        auto has = [&](const char* needle) { for (const auto& x : p) if (x.find(needle) != std::string::npos) return true; return false; };
        CHECK(has("es: missing key t.b") && has("es: placeholders differ") && has("es: extra key t.c"));
        CHECK(has("xx: the language is not in the Catalog") && has("xx: stray brace in t.b"));
    }

    fs::remove_all(tmp);
    std::puts("test_locale OK");
    return 0;
}
