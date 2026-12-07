// Windows locale identity table (see macky/win32_locale_data.hpp).

#include "macky/win32_locale_data.hpp"

#include <cctype>
#include <iterator>

namespace macky::locale_data {

namespace {

// clang-format off
const LocaleId kTable[] = {
    {"en-US", 0x0409, 1252, 437, "English", "United States"},
    {"en-GB", 0x0809, 1252, 850, "English", "United Kingdom"},
    {"en-CA", 0x1009, 1252, 437, "English", "Canada"},
    {"en-AU", 0x0C09, 1252, 850, "English", "Australia"},
    {"es-ES", 0x0C0A, 1252, 850, "Spanish", "Spain"},
    {"es-MX", 0x080A, 1252, 850, "Spanish", "Mexico"},
    {"es-CO", 0x240A, 1252, 850, "Spanish", "Colombia"},
    {"es-AR", 0x2C0A, 1252, 850, "Spanish", "Argentina"},
    {"es-CL", 0x340A, 1252, 850, "Spanish", "Chile"},
    {"es-PE", 0x280A, 1252, 850, "Spanish", "Peru"},
    {"es-VE", 0x200A, 1252, 850, "Spanish", "Venezuela"},
    {"es-EC", 0x300A, 1252, 850, "Spanish", "Ecuador"},
    {"es-US", 0x540A, 1252, 437, "Spanish", "United States"},
    {"fr-FR", 0x040C, 1252, 850, "French", "France"},
    {"fr-CA", 0x0C0C, 1252, 850, "French", "Canada"},
    {"de-DE", 0x0407, 1252, 850, "German", "Germany"},
    {"it-IT", 0x0410, 1252, 850, "Italian", "Italy"},
    {"pt-BR", 0x0416, 1252, 850, "Portuguese", "Brazil"},
    {"pt-PT", 0x0816, 1252, 850, "Portuguese", "Portugal"},
    {"nl-NL", 0x0413, 1252, 850, "Dutch", "Netherlands"},
    {"sv-SE", 0x041D, 1252, 850, "Swedish", "Sweden"},
    {"da-DK", 0x0406, 1252, 850, "Danish", "Denmark"},
    {"nb-NO", 0x0414, 1252, 850, "Norwegian Bokm\xC3\xA5l", "Norway"},
    {"fi-FI", 0x040B, 1252, 850, "Finnish", "Finland"},
    {"pl-PL", 0x0415, 1250, 852, "Polish", "Poland"},
    {"cs-CZ", 0x0405, 1250, 852, "Czech", "Czech Republic"},
    {"hu-HU", 0x040E, 1250, 852, "Hungarian", "Hungary"},
    {"ro-RO", 0x0418, 1250, 852, "Romanian", "Romania"},
    {"ru-RU", 0x0419, 1251, 866, "Russian", "Russia"},
    {"uk-UA", 0x0422, 1251, 866, "Ukrainian", "Ukraine"},
    {"tr-TR", 0x041F, 1254, 857, "Turkish", "Turkey"},
    {"el-GR", 0x0408, 1253, 737, "Greek", "Greece"},
    {"he-IL", 0x040D, 1255, 862, "Hebrew", "Israel"},
    {"ar-SA", 0x0401, 1256, 720, "Arabic", "Saudi Arabia"},
    {"th-TH", 0x041E, 874, 874, "Thai", "Thailand"},
    {"vi-VN", 0x042A, 1258, 1258, "Vietnamese", "Vietnam"},
    {"id-ID", 0x0421, 1252, 850, "Indonesian", "Indonesia"},
    {"ja-JP", 0x0411, 932, 932, "Japanese", "Japan"},
    {"ko-KR", 0x0412, 949, 949, "Korean", "Korea"},
    {"zh-CN", 0x0804, 936, 936, "Chinese (Simplified)", "China"},
    {"zh-TW", 0x0404, 950, 950, "Chinese (Traditional)", "Taiwan"},
    {"zh-HK", 0x0C04, 950, 950, "Chinese (Traditional)", "Hong Kong SAR"},
};
// clang-format on

const LocaleId kInvariant = {"", 0x007F, 1252, 437, "Invariant Language", "Invariant Country"};

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

} // namespace

const LocaleId* Table(size_t& count) {
    count = std::size(kTable);
    return kTable;
}

const LocaleId& Invariant() { return kInvariant; }

std::string LangOf(const LocaleId& r) { return std::string(r.name).substr(0, 2); }
std::string RegionOf(const LocaleId& r) { return std::string(r.name).substr(3); }

const LocaleId* FindByLcid(uint32_t lcid) {
    if (lcid == kInvariant.lcid) return &kInvariant;
    for (const LocaleId& r : kTable)
        if (r.lcid == lcid) return &r;
    return nullptr;
}

const LocaleId* FindByName(const std::string& name) {
    const std::string n = Lower(name);
    for (const LocaleId& r : kTable)
        if (Lower(r.name) == n) return &r;
    return nullptr;
}

const LocaleId* FindByLanguageString(const std::string& s) {
    if (const LocaleId* r = FindByName(s)) return r;
    const std::string n = Lower(s);
    const size_t us = n.find('_');
    for (const LocaleId& r : kTable) {
        const std::string lang = Lower(r.lang);
        if (us != std::string::npos) {
            if (n == lang + "_" + Lower(r.ctry)) return &r;
        } else if (n == lang || n == Lower(LangOf(r))) {
            return &r; // language alone: the first row of that language (Windows picks the default country)
        }
    }
    return nullptr;
}

const LocaleId* Nearest(const std::string& lang, const std::string& region, bool& exact) {
    exact = true;
    if (!lang.empty() && !region.empty())
        if (const LocaleId* r = FindByName(lang + "-" + region)) return r;
    exact = false;
    if (!lang.empty()) {
        const LocaleId* first = nullptr;
        for (const LocaleId& r : kTable) {
            if (LangOf(r) != Lower(lang)) continue;
            if (!first) first = &r;
            if (Lower(RegionOf(r)) == Lower(region)) return &r;
        }
        if (first) return first;
    }
    if (!region.empty())
        for (const LocaleId& r : kTable)
            if (Lower(RegionOf(r)) == Lower(region)) return &r;
    return FindByName("en-US");
}

const LocaleId* FindByLcidOrLanguage(uint32_t lcid) {
    if (const LocaleId* r = FindByLcid(lcid)) return r;
    if ((lcid >> 16) != 0u) return nullptr;
    for (const LocaleId& r : kTable)
        if ((r.lcid & 0x3FFu) == (lcid & 0x3FFu)) return &r;
    return nullptr;
}

} // namespace macky::locale_data
