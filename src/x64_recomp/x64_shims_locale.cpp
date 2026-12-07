// UCRT locale family and kernel32 NLS locale queries for PE32+ guests (see x64_shims_locale.hpp).
//
// MSVCP140 is not touched here: no msvcp140.dll ships with Age of Mythology Retold, so its imports resolve to shims
// (the flat helpers live in x64_shims_crt.cpp). std::locale / facet code compiled into the game calls down into
// this file only through the UCRT (setlocale, localeconv, ___lc_*) and kernel32 (GetLocaleInfoEx) entry points.
//
// Layouts follow the Windows 10 UCRT headers (corecrt_internal.h):
//   __crt_locale_pointers { __crt_locale_data* locinfo; __crt_multibyte_data* mbcinfo; }
//   __crt_locale_data  { long refcount; uint lc_codepage, lc_collate_cp, lc_time_cp; int lc_clike, mb_cur_max;
//                        long* lconv_{intl,num,mon}_refcount; lconv* lconv; long* ctype1_refcount; ushort* ctype1;
//                        ushort* pctype; uchar* pclmap; uchar* pcumap; __crt_lc_time_data* lc_time_curr;
//                        wchar_t* locale_name[6]; }
//   __crt_multibyte_data { long refcount; int mbcodepage, ismbcodepage; ushort mbulinfo[6]; uchar mbctype[257];
//                          uchar mbcasemap[256]; wchar_t* mblocalename; }
// Locale objects are interned per distinct set of the five categories and never freed (a few KB each).

#include "macky/x64_recomp/x64_shims_locale.hpp"
#include "macky/x64_recomp/x64_time.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" {
// libicucore (the engine under CoreFoundation); the SDK ships no uchar.h. Unversioned names, as x86_shims_locale.cpp.
int32_t u_toupper(int32_t c);
int32_t u_tolower(int32_t c);
int8_t u_isalpha(int32_t c);
int8_t u_isupper(int32_t c);
int8_t u_islower(int32_t c);
int8_t u_ispunct(int32_t c);
int8_t u_isspace(int32_t c);
int8_t u_iscntrl(int32_t c);
int8_t u_isprint(int32_t c);
int8_t u_isgraph(int32_t c);
int8_t u_isblank(int32_t c);
int8_t u_isalnum(int32_t c);
}

namespace macky {

namespace {

using R = X64CpuState;
using E = X64HybridExecutor;

constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorInsufficientBuffer = 122;
constexpr uint32_t kErrorInvalidFlags = 1004;
constexpr uint64_t kTebLastError = 0x68;
constexpr int kEinval = 22;
constexpr int kErange = 34;

// ---- locale table -------------------------------------------------------------------------------------------------
// Values as Windows 10/11 reports them (from memory; not verified by a native speaker).

struct Row {
    const char* name;
    uint32_t lcid;
    uint16_t acp, oemcp;
    const char *lang, *ctry; // English names ("Spanish", "Colombia")
    const char *dec, *thou;  // UTF-8
    const char *cur, *intl;  // currency symbol, ISO 4217
    uint8_t cdigits, icurr;  // fraction digits; ICURRENCY 0 $1, 1 1$, 2 $ 1, 3 1 $
    const char *sdate, *tfmt, *am, *pm;
    uint8_t measure, paper, firstday; // IMEASURE (1 = US), IPAPERSIZE (1 letter, 9 A4), IFIRSTDAYOFWEEK (0 = Monday)
    const char* list;
};

constexpr const char* kNb = "\xC2\xA0";       // U+00A0
constexpr const char* kNnb = "\xE2\x80\xAF";  // U+202F

// clang-format off
const Row kRows[] = {
    {"en-US", 0x0409, 1252, 437, "English", "United States", ".", ",", "$", "USD", 2, 0, "M/d/yyyy", "h:mm:ss tt", "AM", "PM", 1, 1, 6, ","},
    {"en-GB", 0x0809, 1252, 850, "English", "United Kingdom", ".", ",", "\xC2\xA3", "GBP", 2, 0, "dd/MM/yyyy", "HH:mm:ss", "am", "pm", 0, 9, 0, ","},
    {"en-CA", 0x1009, 1252, 437, "English", "Canada", ".", ",", "$", "CAD", 2, 0, "yyyy-MM-dd", "h:mm:ss tt", "a.m.", "p.m.", 0, 1, 6, ","},
    {"en-AU", 0x0C09, 1252, 850, "English", "Australia", ".", ",", "$", "AUD", 2, 0, "d/MM/yyyy", "h:mm:ss tt", "am", "pm", 0, 9, 0, ","},
    {"es-ES", 0x0C0A, 1252, 850, "Spanish", "Spain", ",", ".", "\xE2\x82\xAC", "EUR", 2, 3, "d/M/yyyy", "H:mm:ss", "", "", 0, 9, 0, ";"},
    {"es-MX", 0x080A, 1252, 850, "Spanish", "Mexico", ".", ",", "$", "MXN", 2, 0, "dd/MM/yyyy", "hh:mm:ss tt", "a.m.", "p.m.", 0, 1, 6, ","},
    {"es-CO", 0x240A, 1252, 850, "Spanish", "Colombia", ",", ".", "$", "COP", 2, 2, "d/MM/yyyy", "h:mm:ss tt", "a. m.", "p. m.", 0, 1, 6, ";"},
    {"es-AR", 0x2C0A, 1252, 850, "Spanish", "Argentina", ",", ".", "$", "ARS", 2, 2, "d/M/yyyy", "HH:mm:ss", "a. m.", "p. m.", 0, 9, 6, ";"},
    {"es-CL", 0x340A, 1252, 850, "Spanish", "Chile", ",", ".", "$", "CLP", 0, 0, "dd-MM-yyyy", "H:mm:ss", "a. m.", "p. m.", 0, 1, 0, ";"},
    {"es-PE", 0x280A, 1252, 850, "Spanish", "Peru", ".", ",", "S/", "PEN", 2, 2, "d/MM/yyyy", "hh:mm:ss tt", "a. m.", "p. m.", 0, 9, 6, ","},
    {"es-VE", 0x200A, 1252, 850, "Spanish", "Venezuela", ",", ".", "Bs.S", "VES", 2, 2, "dd/MM/yyyy", "hh:mm:ss tt", "a. m.", "p. m.", 0, 9, 6, ";"},
    {"es-EC", 0x300A, 1252, 850, "Spanish", "Ecuador", ",", ".", "$", "USD", 2, 2, "d/M/yyyy", "H:mm:ss", "", "", 0, 9, 0, ";"},
    {"es-US", 0x540A, 1252, 437, "Spanish", "United States", ".", ",", "$", "USD", 2, 0, "d/M/yyyy", "h:mm:ss tt", "a. m.", "p. m.", 1, 1, 6, ","},
    {"fr-FR", 0x040C, 1252, 850, "French", "France", ",", kNnb, "\xE2\x82\xAC", "EUR", 2, 3, "dd/MM/yyyy", "HH:mm:ss", "", "", 0, 9, 0, ";"},
    {"fr-CA", 0x0C0C, 1252, 850, "French", "Canada", ",", kNb, "$", "CAD", 2, 3, "yyyy-MM-dd", "HH:mm:ss", "", "", 0, 1, 6, ";"},
    {"de-DE", 0x0407, 1252, 850, "German", "Germany", ",", ".", "\xE2\x82\xAC", "EUR", 2, 3, "dd.MM.yyyy", "HH:mm:ss", "", "", 0, 9, 0, ";"},
    {"it-IT", 0x0410, 1252, 850, "Italian", "Italy", ",", ".", "\xE2\x82\xAC", "EUR", 2, 3, "dd/MM/yyyy", "HH:mm:ss", "", "", 0, 9, 0, ";"},
    {"pt-BR", 0x0416, 1252, 850, "Portuguese", "Brazil", ",", ".", "R$", "BRL", 2, 2, "dd/MM/yyyy", "HH:mm:ss", "", "", 0, 9, 6, ";"},
    {"pt-PT", 0x0816, 1252, 850, "Portuguese", "Portugal", ",", kNb, "\xE2\x82\xAC", "EUR", 2, 3, "dd/MM/yyyy", "HH:mm:ss", "", "", 0, 9, 6, ";"},
    {"nl-NL", 0x0413, 1252, 850, "Dutch", "Netherlands", ",", ".", "\xE2\x82\xAC", "EUR", 2, 2, "d-M-yyyy", "HH:mm:ss", "", "", 0, 9, 0, ";"},
    {"sv-SE", 0x041D, 1252, 850, "Swedish", "Sweden", ",", kNb, "kr", "SEK", 2, 3, "yyyy-MM-dd", "HH:mm:ss", "", "", 0, 9, 0, ";"},
    {"da-DK", 0x0406, 1252, 850, "Danish", "Denmark", ",", ".", "kr.", "DKK", 2, 3, "dd-MM-yyyy", "HH:mm:ss", "", "", 0, 9, 0, ";"},
    {"nb-NO", 0x0414, 1252, 850, "Norwegian Bokm\xC3\xA5l", "Norway", ",", kNb, "kr", "NOK", 2, 2, "dd.MM.yyyy", "HH:mm:ss", "", "", 0, 9, 0, ";"},
    {"fi-FI", 0x040B, 1252, 850, "Finnish", "Finland", ",", kNb, "\xE2\x82\xAC", "EUR", 2, 3, "d.M.yyyy", "H:mm:ss", "", "", 0, 9, 0, ";"},
    {"pl-PL", 0x0415, 1250, 852, "Polish", "Poland", ",", kNb, "z\xC5\x82", "PLN", 2, 3, "d.MM.yyyy", "HH:mm:ss", "", "", 0, 9, 0, ";"},
    {"cs-CZ", 0x0405, 1250, 852, "Czech", "Czech Republic", ",", kNb, "K\xC4\x8D", "CZK", 2, 3, "d.M.yyyy", "H:mm:ss", "dop.", "odp.", 0, 9, 0, ";"},
    {"hu-HU", 0x040E, 1250, 852, "Hungarian", "Hungary", ",", kNb, "Ft", "HUF", 2, 3, "yyyy. MM. dd.", "H:mm:ss", "de.", "du.", 0, 9, 0, ";"},
    {"ro-RO", 0x0418, 1250, 852, "Romanian", "Romania", ",", ".", "RON", "RON", 2, 3, "dd.MM.yyyy", "HH:mm:ss", "AM", "PM", 0, 9, 0, ";"},
    {"ru-RU", 0x0419, 1251, 866, "Russian", "Russia", ",", kNb, "\xE2\x82\xBD", "RUB", 2, 3, "dd.MM.yyyy", "H:mm:ss", "", "", 0, 9, 0, ";"},
    {"uk-UA", 0x0422, 1251, 866, "Ukrainian", "Ukraine", ",", kNb, "\xE2\x82\xB4", "UAH", 2, 3, "dd.MM.yyyy", "H:mm:ss", "", "", 0, 9, 0, ";"},
    {"tr-TR", 0x041F, 1254, 857, "Turkish", "Turkey", ",", ".", "\xE2\x82\xBA", "TRY", 2, 0, "d.MM.yyyy", "HH:mm:ss", "", "", 0, 9, 0, ";"},
    {"el-GR", 0x0408, 1253, 737, "Greek", "Greece", ",", ".", "\xE2\x82\xAC", "EUR", 2, 3, "d/M/yyyy", "h:mm:ss tt", "\xCF\x80.\xCE\xBC.", "\xCE\xBC.\xCE\xBC.", 0, 9, 0, ";"},
    {"he-IL", 0x040D, 1255, 862, "Hebrew", "Israel", ".", ",", "\xE2\x82\xAA", "ILS", 2, 2, "dd/MM/yyyy", "H:mm:ss", "AM", "PM", 0, 9, 6, ","},
    {"ar-SA", 0x0401, 1256, 720, "Arabic", "Saudi Arabia", ".", ",", "\xD8\xB1.\xD8\xB3.\xE2\x80\x8F", "SAR", 2, 2, "dd/MM/yy", "h:mm:ss tt", "\xD8\xB5", "\xD9\x85", 0, 9, 6, ";"},
    {"th-TH", 0x041E, 874, 874, "Thai", "Thailand", ".", ",", "\xE0\xB8\xBF", "THB", 2, 0, "d/M/yyyy", "H:mm:ss", "\xE0\xB8\x81\xE0\xB9\x88\xE0\xB8\xAD\xE0\xB8\x99\xE0\xB9\x80\xE0\xB8\x97\xE0\xB8\xB5\xE0\xB9\x88\xE0\xB8\xA2\xE0\xB8\x87", "\xE0\xB8\xAB\xE0\xB8\xA5\xE0\xB8\xB1\xE0\xB8\x87\xE0\xB9\x80\xE0\xB8\x97\xE0\xB8\xB5\xE0\xB9\x88\xE0\xB8\xA2\xE0\xB8\x87", 0, 9, 6, ","},
    {"vi-VN", 0x042A, 1258, 1258, "Vietnamese", "Vietnam", ",", ".", "\xE2\x82\xAB", "VND", 0, 3, "dd/MM/yyyy", "HH:mm:ss", "SA", "CH", 0, 9, 0, ","},
    {"id-ID", 0x0421, 1252, 850, "Indonesian", "Indonesia", ",", ".", "Rp", "IDR", 2, 0, "dd/MM/yyyy", "HH.mm.ss", "", "", 0, 9, 6, ";"},
    {"ja-JP", 0x0411, 932, 932, "Japanese", "Japan", ".", ",", "\xEF\xBF\xA5", "JPY", 0, 0, "yyyy/MM/dd", "H:mm:ss", "\xE5\x8D\x88\xE5\x89\x8D", "\xE5\x8D\x88\xE5\xBE\x8C", 0, 9, 6, ","},
    {"ko-KR", 0x0412, 949, 949, "Korean", "Korea", ".", ",", "\xE2\x82\xA9", "KRW", 0, 0, "yyyy-MM-dd", "tt h:mm:ss", "\xEC\x98\xA4\xEC\xA0\x84", "\xEC\x98\xA4\xED\x9B\x84", 0, 9, 6, ","},
    {"zh-CN", 0x0804, 936, 936, "Chinese (Simplified)", "China", ".", ",", "\xC2\xA5", "CNY", 2, 0, "yyyy/M/d", "H:mm:ss", "\xE4\xB8\x8A\xE5\x8D\x88", "\xE4\xB8\x8B\xE5\x8D\x88", 0, 9, 0, ","},
    {"zh-TW", 0x0404, 950, 950, "Chinese (Traditional)", "Taiwan", ".", ",", "NT$", "TWD", 2, 0, "yyyy/M/d", "tt hh:mm:ss", "\xE4\xB8\x8A\xE5\x8D\x88", "\xE4\xB8\x8B\xE5\x8D\x88", 0, 9, 6, ","},
    {"zh-HK", 0x0C04, 950, 950, "Chinese (Traditional)", "Hong Kong SAR", ".", ",", "HK$", "HKD", 2, 0, "d/M/yyyy", "tt hh:mm:ss", "\xE4\xB8\x8A\xE5\x8D\x88", "\xE4\xB8\x8B\xE5\x8D\x88", 0, 9, 6, ","},
};
// clang-format on

// LOCALE_NAME_INVARIANT / LCID 0x7F: what Windows reports for the invariant locale.
const Row kInvariant = {"", 0x007F, 1252, 437, "Invariant Language", "Invariant Country", ".", ",", "\xC2\xA4", "XDR", 2, 0, "MM/dd/yyyy", "HH:mm:ss", "AM", "PM", 0, 9, 6, ","};

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

const Row* FindByName(const std::string& name) {
    const std::string n = Lower(name);
    for (const Row& r : kRows)
        if (Lower(r.name) == n) return &r;
    return nullptr;
}

const Row* FindByLcid(uint32_t lcid) {
    if (lcid == kInvariant.lcid) return &kInvariant;
    for (const Row& r : kRows)
        if (r.lcid == lcid) return &r;
    return nullptr;
}

std::string LangOf(const Row& r) { return std::string(r.name).substr(0, 2); }
std::string RegionOf(const Row& r) { return std::string(r.name).substr(3); }

// "Spanish_Colombia" / "Spanish" / "es" / "es-CO" (the forms the UCRT accepts, without the code page).
const Row* FindByLanguageString(const std::string& s) {
    if (const Row* r = FindByName(s)) return r;
    const std::string n = Lower(s);
    const size_t us = n.find('_');
    for (const Row& r : kRows) {
        const std::string lang = Lower(r.lang);
        if (us != std::string::npos) {
            if (n == lang + "_" + Lower(r.ctry)) return &r;
        } else if (n == lang || n == Lower(LangOf(r))) {
            // Language alone: the first row of that language (Windows picks the language's default country).
            return &r;
        }
    }
    return nullptr;
}

// ---- host (macOS) locale ------------------------------------------------------------------------------------------

std::string CfToUtf8(CFStringRef s) {
    if (!s) return {};
    char buf[256];
    if (!CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8)) return {};
    return buf;
}

const Row* NearestRow(const std::string& lang, const std::string& region, bool& exact) {
    exact = true;
    if (!lang.empty() && !region.empty())
        if (const Row* r = FindByName(lang + "-" + region)) return r;
    exact = false;
    if (!lang.empty()) {
        // Same language: prefer the row of the same country, else the language's first row.
        const Row* first = nullptr;
        for (const Row& r : kRows) {
            if (LangOf(r) != Lower(lang)) continue;
            if (!first) first = &r;
            if (Lower(RegionOf(r)) == Lower(region)) return &r;
        }
        if (first) return first;
    }
    if (!region.empty())
        for (const Row& r : kRows)
            if (Lower(RegionOf(r)) == Lower(region)) return &r;
    return FindByName("en-US");
}

X64UserLocale FromRow(const Row& r) {
    X64UserLocale u;
    u.name = r.name;
    u.lcid = r.lcid;
    u.ansi_cp = r.acp;
    u.oem_cp = r.oemcp;
    return u;
}

// "es_CO", "es-CO", "es_CO@calendar=gregorian", "zh-Hans_CN", "es-419": language and region subtags.
void SplitIdentifier(const std::string& id, std::string& lang, std::string& region) {
    std::string base = id.substr(0, id.find('@'));
    base = base.substr(0, base.find('.'));
    std::vector<std::string> parts;
    size_t p = 0;
    for (;;) {
        const size_t q = base.find_first_of("-_", p);
        parts.push_back(base.substr(p, q == std::string::npos ? q : q - p));
        if (q == std::string::npos) break;
        p = q + 1;
    }
    lang = parts.empty() ? "" : Lower(parts[0]);
    region.clear();
    for (size_t i = 1; i < parts.size(); ++i) {
        const std::string& s = parts[i];
        if (s.size() == 2) { region = s; for (char& c : region) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c))); }
        else if (s == "Hant" && lang == "zh" && region.empty()) region = "TW";
        else if (s == "Hans" && lang == "zh" && region.empty()) region = "CN";
    }
    if (lang == "zh" && region.empty()) region = "CN";
    if (lang == "no") lang = "nb";
}

} // namespace

X64UserLocale ResolveUserLocale(const std::string& name) {
    std::string lang, region;
    SplitIdentifier(name, lang, region);
    bool exact = false;
    const Row* r = NearestRow(lang, region, exact);
    X64UserLocale u = FromRow(*r);
    u.exact = exact;
    return u;
}

X64UserLocale QueryHostUserLocale() {
    CFLocaleRef loc = CFLocaleCopyCurrent();
    std::string id = loc ? CfToUtf8(CFLocaleGetIdentifier(loc)) : std::string();
    if (loc) CFRelease(loc);
    X64UserLocale u = ResolveUserLocale(id.empty() ? "en_US" : id);
    u.host = id;
    return u;
}

namespace {

// ---- code pages ---------------------------------------------------------------------------------------------------

bool IsKnownCodePage(uint32_t cp) {
    static const uint32_t kCps[] = {437, 720, 737, 850, 852, 855, 857, 858, 862, 866, 874, 932, 936, 949, 950,
                                    1250, 1251, 1252, 1253, 1254, 1255, 1256, 1257, 1258, 20127, 28591, 65001};
    return std::find(std::begin(kCps), std::end(kCps), cp) != std::end(kCps);
}

int MbCurMax(uint32_t cp) {
    switch (cp) {
        case 932: case 936: case 949: case 950: case 1361: return 2;
        case 54936: case 65001: return 4;
        default: return 1;
    }
}

std::u16string Utf8ToU16(const std::string& s) {
    std::u16string out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = c;
        int extra = 0;
        if (c >= 0xF0) { cp = c & 7; extra = 3; }
        else if (c >= 0xE0) { cp = c & 15; extra = 2; }
        else if (c >= 0xC0) { cp = c & 31; extra = 1; }
        ++i;
        while (extra-- > 0 && i < s.size()) cp = (cp << 6) | (static_cast<unsigned char>(s[i++]) & 0x3F);
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}

std::string U16ToUtf8(const std::u16string& w) {
    std::string out;
    for (size_t i = 0; i < w.size(); ++i) {
        uint32_t c = w[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < w.size()) c = 0x10000 + ((c - 0xD800) << 10) + (w[++i] - 0xDC00);
        if (c < 0x80) out.push_back(static_cast<char>(c));
        else if (c < 0x800) { out.push_back(static_cast<char>(0xC0 | (c >> 6))); out.push_back(static_cast<char>(0x80 | (c & 63))); }
        else if (c < 0x10000) { out.push_back(static_cast<char>(0xE0 | (c >> 12))); out.push_back(static_cast<char>(0x80 | ((c >> 6) & 63))); out.push_back(static_cast<char>(0x80 | (c & 63))); }
        else { out.push_back(static_cast<char>(0xF0 | (c >> 18))); out.push_back(static_cast<char>(0x80 | ((c >> 12) & 63))); out.push_back(static_cast<char>(0x80 | ((c >> 6) & 63))); out.push_back(static_cast<char>(0x80 | (c & 63))); }
    }
    return out;
}

std::string Narrow16(const std::u16string& w) { return U16ToUtf8(w); }

// UTF-8 -> bytes of a Windows code page ('?' for what the page cannot hold; U+202F becomes the NBSP it is best-fit to).
std::string ToCodePage(const std::string& utf8, uint32_t cp) {
    bool ascii = true;
    for (unsigned char c : utf8) ascii = ascii && c < 0x80;
    if (ascii || cp == 65001) return utf8;
    std::string fixed;
    for (size_t i = 0; i < utf8.size(); ++i) {
        if (utf8.compare(i, 3, kNnb) == 0) { fixed += kNb; i += 2; }
        else fixed.push_back(utf8[i]);
    }
    std::string out;
    CFStringEncoding enc = cp ? CFStringConvertWindowsCodepageToEncoding(cp) : kCFStringEncodingInvalidId;
    CFStringRef s = CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(fixed.data()),
                                            static_cast<CFIndex>(fixed.size()), kCFStringEncodingUTF8, false);
    if (s && enc != kCFStringEncodingInvalidId) {
        std::vector<UInt8> buf(fixed.size() * 4 + 8);
        CFIndex used = 0;
        CFStringGetBytes(s, CFRangeMake(0, CFStringGetLength(s)), enc, '?', false, buf.data(), static_cast<CFIndex>(buf.size()), &used);
        out.assign(reinterpret_cast<char*>(buf.data()), static_cast<size_t>(used));
    } else {
        for (unsigned char c : fixed) out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    }
    if (s) CFRelease(s);
    return out;
}

// Unicode value of a single-byte code page byte (0 when undefined or when the page is multibyte).
uint32_t ByteToUnicode(uint32_t cp, unsigned b) {
    if (b < 0x80) return b;
    if (MbCurMax(cp) != 1) return 0;
    const CFStringEncoding enc = CFStringConvertWindowsCodepageToEncoding(cp);
    if (enc == kCFStringEncodingInvalidId) return 0;
    const UInt8 byte = static_cast<UInt8>(b);
    CFStringRef s = CFStringCreateWithBytes(kCFAllocatorDefault, &byte, 1, enc, false);
    uint32_t u = 0;
    if (s && CFStringGetLength(s) == 1) u = CFStringGetCharacterAtIndex(s, 0);
    if (s) CFRelease(s);
    return u;
}

// Single-byte code page byte of a Unicode value (the byte itself when it does not round-trip).
unsigned UnicodeToByte(uint32_t cp, uint32_t u, unsigned fallback) {
    if (u < 0x80) return u;
    const CFStringEncoding enc = CFStringConvertWindowsCodepageToEncoding(cp);
    if (enc == kCFStringEncodingInvalidId || u > 0xFFFF) return fallback;
    const UniChar ch = static_cast<UniChar>(u);
    CFStringRef s = CFStringCreateWithCharacters(kCFAllocatorDefault, &ch, 1);
    UInt8 out[4];
    CFIndex used = 0;
    unsigned r = fallback;
    if (s && CFStringGetBytes(s, CFRangeMake(0, 1), enc, 0, false, out, 4, &used) == 1 && used == 1) r = out[0];
    if (s) CFRelease(s);
    return r;
}

// ctype masks (corecrt.h).
constexpr uint16_t kUpper = 0x01, kLower = 0x02, kDigit = 0x04, kSpace = 0x08, kPunct = 0x10, kControl = 0x20,
                   kBlank = 0x40, kHex = 0x80, kAlpha = 0x100;

void BuildCtype(uint32_t cp, uint16_t ctype[257], uint8_t lmap[256], uint8_t umap[256]) {
    std::memset(ctype, 0, 257 * 2);
    for (int c = 0; c < 256; ++c) { lmap[c] = static_cast<uint8_t>(c); umap[c] = static_cast<uint8_t>(c); }
    uint16_t* t = ctype + 1; // t[-1] is EOF
    for (int c = 0; c < 128; ++c) {
        uint16_t m = 0;
        if (c < 0x20 || c == 0x7F) m = kControl;
        if (c >= 9 && c <= 13) m = kSpace | kControl;
        if (c == 0x20) m = kSpace | kBlank;
        if (c >= '0' && c <= '9') m = kDigit | kHex;
        if (c >= 'A' && c <= 'Z') { m = kUpper | kAlpha | ((c <= 'F') ? kHex : 0); lmap[c] = static_cast<uint8_t>(c + 32); }
        if (c >= 'a' && c <= 'z') { m = kLower | kAlpha | ((c <= 'f') ? kHex : 0); umap[c] = static_cast<uint8_t>(c - 32); }
        if (c > 0x20 && c < 0x7F && !(m & (kDigit | kAlpha))) m = kPunct;
        t[c] = m;
    }
    if (cp == 0 || MbCurMax(cp) != 1) return; // "C" locale and multibyte pages: ASCII only
    for (int c = 0x80; c < 256; ++c) {
        const uint32_t u = ByteToUnicode(cp, static_cast<unsigned>(c));
        uint16_t m = 0;
        if (u == 0) { t[c] = 0; continue; }
        if (c == 0xA0) m = kSpace | kBlank;
        else if (u_isupper(static_cast<int32_t>(u))) m = kUpper | kAlpha;
        else if (u_islower(static_cast<int32_t>(u))) m = kLower | kAlpha;
        else if (u_isalpha(static_cast<int32_t>(u))) m = kAlpha;
        else if (c < 0xA0 && u < 0xA0) m = kControl;
        else m = kPunct;
        t[c] = m;
        if (m & kUpper) lmap[c] = static_cast<uint8_t>(UnicodeToByte(cp, static_cast<uint32_t>(u_tolower(static_cast<int32_t>(u))), static_cast<unsigned>(c)));
        if (m & kLower) umap[c] = static_cast<uint8_t>(UnicodeToByte(cp, static_cast<uint32_t>(u_toupper(static_cast<int32_t>(u))), static_cast<unsigned>(c)));
    }
}

// ---- locale specs and the guest objects -----------------------------------------------------------------------------

constexpr int kLcAll = 0, kLcCollate = 1, kLcCtype = 2, kLcMonetary = 3, kLcNumeric = 4, kLcTime = 5;
const char* const kCategoryNames[6] = {"LC_ALL", "LC_COLLATE", "LC_CTYPE", "LC_MONETARY", "LC_NUMERIC", "LC_TIME"};

struct Spec {
    const Row* row = nullptr; // null = "C"
    uint32_t cp = 0;          // 0 for "C"
    std::string display = "C"; // what setlocale returns for this category
    bool operator==(const Spec& o) const { return row == o.row && cp == o.cp && display == o.display; }
};
struct Set {
    Spec c[6]; // [0] unused
    std::string Key() const {
        std::string k;
        for (int i = 1; i <= 5; ++i) k += c[i].display + "|" + std::to_string(c[i].cp) + "|" + (c[i].row ? c[i].row->name : "C") + ";";
        return k;
    }
};

struct Obj {
    uint64_t locinfo = 0, mbcinfo = 0, lconv = 0, pctype = 0, names = 0, handles = 0;
    uint32_t codepage = 0, collate_cp = 0;
    int mb_cur_max = 1;
    Set set;
};

struct ThreadState {
    bool per_thread = false;
    bool has_own = false;
    Set own;
    Obj* own_obj = nullptr; // interned form of `own` (reset when it changes)
    uint32_t holdrand = 1;                                       // rand() state (srand(1) at thread start)
    uint64_t gmtime_buf = 0, localtime_buf = 0, asctime_buf = 0; // static results of gmtime / localtime / asctime
};

std::atomic<uint64_t> g_next_state_id{1};
// TEB of the guest thread whose import is being served (set by every handler wrapper below); its ClientId.UniqueThread
// is what GetCurrentThreadId returns, and the per-thread CRT state (_configthreadlocale, rand, gmtime buffers) is keyed
// by it, not by the host thread (the executor may multiplex several guest threads on one host thread).
thread_local uint64_t t_teb = X64HybridExecutor::kTebVa;
constexpr uint64_t kTebClientIdThread = 0x48;

struct State {
    uint64_t id = g_next_state_id++;
    X64UserLocale user;
    const Row* user_row = nullptr;
    std::mutex m;
    Set global;
    std::atomic<Obj*> global_obj{nullptr}; // interned form of `global` (reset when it changes)
    bool new_threads_per_thread = false;
    std::mutex thread_m;
    std::unordered_map<uint32_t, ThreadState> threads; // by guest thread id (node addresses are stable)
    std::map<std::string, std::unique_ptr<Obj>> interned;
    std::map<uint64_t, Obj*> by_locinfo;
    std::map<std::string, uint64_t> cstrings;
    std::map<std::u16string, uint64_t> wstrings;
    uint64_t errno_va = 0;
};

uint64_t Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; return v; }

void SetLastError(E& e, uint32_t code) { e.WriteU32(t_teb + kTebLastError, code); }

void SetErrno(State& st, E& e, int v) {
    if (!st.errno_va) st.errno_va = e.CallGuest(e.AddImportTrampoline("ucrtbase.dll", "_errno"), {});
    if (st.errno_va) e.WriteU32(st.errno_va, static_cast<uint32_t>(v));
}

uint64_t GuestCString(State& st, E& e, const std::string& s) {
    auto it = st.cstrings.find(s);
    if (it != st.cstrings.end()) return it->second;
    const uint64_t va = e.HeapAlloc(s.size() + 1, true);
    if (va) e.WriteMem(va, s.data(), s.size());
    st.cstrings[s] = va;
    return va;
}

uint64_t GuestWString(State& st, E& e, const std::u16string& w) {
    auto it = st.wstrings.find(w);
    if (it != st.wstrings.end()) return it->second;
    const uint64_t va = e.HeapAlloc(2 * (w.size() + 1), true);
    if (va) e.WriteMem(va, w.data(), 2 * w.size());
    st.wstrings[w] = va;
    return va;
}

std::u16string ReadW(const E& e, uint64_t va, size_t max_len = 4096) {
    std::u16string s;
    for (size_t i = 0; i < max_len; ++i) {
        uint16_t c = 0;
        if (!e.ReadMem(va + 2 * i, &c, 2) || c == 0) break;
        s.push_back(static_cast<char16_t>(c));
    }
    return s;
}

// Windows "3;0" -> lconv grouping bytes ("\3"; "3;2;0" -> "\3\2"; no trailing 0 -> CHAR_MAX to stop grouping).
std::string LconvGrouping(const std::string& win) {
    std::vector<int> g;
    size_t p = 0;
    while (p <= win.size()) {
        const size_t q = win.find(';', p);
        g.push_back(std::atoi(win.substr(p, q == std::string::npos ? q : q - p).c_str()));
        if (q == std::string::npos) break;
        p = q + 1;
    }
    std::string out;
    for (size_t i = 0; i < g.size(); ++i) {
        if (g[i] == 0 && i + 1 == g.size()) break;
        out.push_back(static_cast<char>(g[i]));
    }
    if (g.empty() || g.back() != 0) out.push_back(127);
    return out;
}

// Builds the guest structures of one locale set. Returns null when guest memory is exhausted.
Obj* Intern(State& st, E& e, const Set& set) {
    const std::string key = set.Key();
    auto it = st.interned.find(key);
    if (it != st.interned.end()) return it->second.get();

    constexpr uint64_t kBlock = 8192;
    const uint64_t base = e.HeapAlloc(kBlock, true);
    if (!base) return nullptr;
    uint64_t cur = base;
    auto take = [&](uint64_t n, uint64_t align) {
        cur = (cur + align - 1) & ~(align - 1);
        const uint64_t va = cur;
        cur += n;
        return va;
    };
    auto put_bytes = [&](const void* p, size_t n) { const uint64_t va = take(n, 1); e.WriteMem(va, p, n); return va; };
    auto put_str = [&](const std::string& s) { return put_bytes(s.c_str(), s.size() + 1); };
    auto put_wstr = [&](const std::u16string& w) { const uint64_t va = take(2 * (w.size() + 1), 2); e.WriteMem(va, w.c_str(), 2 * (w.size() + 1)); return va; };
    auto w64 = [&](uint64_t va, uint64_t v) { e.WriteU64(va, v); };
    auto w32 = [&](uint64_t va, uint32_t v) { e.WriteU32(va, v); };

    auto obj = std::make_unique<Obj>();
    obj->set = set;
    const Spec& ct = set.c[kLcCtype];
    const Spec& co = set.c[kLcCollate];
    const Spec& ti = set.c[kLcTime];
    const Spec& nu = set.c[kLcNumeric];
    const Spec& mo = set.c[kLcMonetary];
    obj->codepage = ct.cp;
    obj->collate_cp = co.cp;
    obj->mb_cur_max = MbCurMax(ct.cp);

    // ctype tables
    uint16_t ctype[257];
    uint8_t lmap[256], umap[256];
    BuildCtype(ct.cp, ctype, lmap, umap);
    const uint64_t ctype_va = put_bytes(ctype, sizeof(ctype));
    const uint64_t lmap_va = put_bytes(lmap, 256);
    const uint64_t umap_va = put_bytes(umap, 256);
    obj->pctype = ctype_va + 2;

    // names (wide) and handles
    const uint64_t names_va = take(6 * 8, 8);
    const uint64_t handles_va = take(6 * 4, 4);
    std::u16string uniform;
    bool same = true;
    for (int i = 1; i <= 5; ++i) {
        const std::u16string n = Utf8ToU16(set.c[i].row ? std::string(set.c[i].row->name) : "C");
        if (i == 1) uniform = n; else same = same && n == uniform;
        w64(names_va + 8 * i, put_wstr(n));
        w32(handles_va + 4 * i, set.c[i].row ? set.c[i].row->lcid : 0);
    }
    w64(names_va, put_wstr(same ? uniform : std::u16string()));
    obj->names = names_va;
    obj->handles = handles_va;

    // lconv (x64: 10 char*, 8 chars (+8 pad), 8 wchar_t* = 152 bytes)
    const uint64_t lc = take(152, 8);
    obj->lconv = lc;
    auto narrow = [&](const Row* r, const char* Row::*field, uint32_t cp, const char* c_value) {
        return put_str(r ? ToCodePage(r->*field, cp) : std::string(c_value));
    };
    // numeric
    const Row* nr = nu.row;
    w64(lc + 0, narrow(nr, &Row::dec, nu.cp, "."));
    w64(lc + 8, narrow(nr, &Row::thou, nu.cp, ""));
    w64(lc + 16, put_str(nr ? LconvGrouping("3;0") : std::string()));
    // monetary
    const Row* mr = mo.row;
    w64(lc + 24, put_str(mr ? std::string(mr->intl) + " " : std::string()));
    w64(lc + 32, narrow(mr, &Row::cur, mo.cp, ""));
    w64(lc + 40, narrow(mr, &Row::dec, mo.cp, ""));
    w64(lc + 48, narrow(mr, &Row::thou, mo.cp, ""));
    w64(lc + 56, put_str(mr ? LconvGrouping("3;0") : std::string()));
    w64(lc + 64, put_str(""));
    w64(lc + 72, put_str(mr ? "-" : ""));
    const int8_t kMax = 127;
    int8_t cs[8] = {kMax, kMax, kMax, kMax, kMax, kMax, kMax, kMax};
    if (mr) {
        const bool prefix = mr->icurr == 0 || mr->icurr == 2;
        const bool sep = mr->icurr >= 2;
        cs[0] = 2;                    // int_frac_digits
        cs[1] = static_cast<int8_t>(mr->cdigits);
        cs[2] = prefix ? 1 : 0;       // p_cs_precedes
        cs[3] = sep ? 1 : 0;          // p_sep_by_space
        cs[4] = prefix ? 1 : 0;       // n_cs_precedes
        cs[5] = sep ? 1 : 0;          // n_sep_by_space
        cs[6] = 3;                    // p_sign_posn
        cs[7] = prefix ? 1 : 3;       // n_sign_posn
    }
    e.WriteMem(lc + 80, cs, 8);
    auto wide = [&](const Row* r, const char* Row::*field, const char* c_value) {
        return put_wstr(Utf8ToU16(r ? std::string(r->*field) : std::string(c_value)));
    };
    w64(lc + 88, wide(nr, &Row::dec, "."));
    w64(lc + 96, wide(nr, &Row::thou, ""));
    w64(lc + 104, put_wstr(Utf8ToU16(mr ? std::string(mr->intl) + " " : std::string())));
    w64(lc + 112, wide(mr, &Row::cur, ""));
    w64(lc + 120, wide(mr, &Row::dec, ""));
    w64(lc + 128, wide(mr, &Row::thou, ""));
    w64(lc + 136, put_wstr(u""));
    w64(lc + 144, put_wstr(mr ? u"-" : u""));

    // refcount cells shared by the three lconv groups and ctype1
    const uint64_t refs = take(32, 8);
    for (int i = 0; i < 4; ++i) w32(refs + 8 * i, 1);

    // __crt_multibyte_data (0x228 = 552 bytes)
    const uint64_t mb = take(552, 8);
    w32(mb + 0, 1);
    w32(mb + 4, ct.cp);
    w32(mb + 8, ct.cp && MbCurMax(ct.cp) > 1 ? 1 : 0);
    {
        uint64_t name_va = 0;
        e.ReadU64(names_va + 8 * kLcCtype, name_va);
        w64(mb + 544, name_va);
    }
    obj->mbcinfo = mb;

    // __crt_locale_data (0x98 = 152 bytes)
    const uint64_t li = take(160, 8);
    w32(li + 0, 1);
    w32(li + 4, ct.cp);
    w32(li + 8, co.cp);
    w32(li + 12, ti.cp);
    w32(li + 16, ct.row ? 0 : 1); // lc_clike
    w32(li + 20, static_cast<uint32_t>(obj->mb_cur_max));
    w64(li + 24, refs + 0);
    w64(li + 32, refs + 8);
    w64(li + 40, refs + 16);
    w64(li + 48, lc);
    w64(li + 56, refs + 24);
    w64(li + 64, ctype_va);
    w64(li + 72, obj->pctype);
    w64(li + 80, lmap_va);
    w64(li + 88, umap_va);
    w64(li + 96, 0); // lc_time_curr: the guest does not read it through the UCRT entry points we model
    for (int i = 0; i < 6; ++i) {
        uint64_t n = 0;
        e.ReadU64(names_va + 8 * i, n);
        w64(li + 104 + 8 * i, n);
    }
    obj->locinfo = li;
    if (cur > base + kBlock) { std::fprintf(stderr, "[x64 locale] guest block overflow (%llu)\n", static_cast<unsigned long long>(cur - base)); }
    Obj* raw = obj.get();
    st.by_locinfo[li] = raw;
    st.interned[key] = std::move(obj);
    return raw;
}

// ---- name parsing --------------------------------------------------------------------------------------------------

bool ParseSpec(const State& st, const std::string& arg, Spec& out) {
    if (Lower(arg) == "c") { out = Spec{}; return true; }
    if (arg.empty()) {
        out.row = st.user_row;
        out.cp = st.user.ansi_cp;
        out.display = std::string(st.user_row->lang) + "_" + st.user_row->ctry + "." + std::to_string(out.cp);
        return true;
    }
    std::string base = arg, suffix;
    const size_t dot = arg.rfind('.');
    if (dot != std::string::npos) { base = arg.substr(0, dot); suffix = arg.substr(dot + 1); }
    const Row* row = base.empty() ? st.user_row : FindByLanguageString(base);
    if (!row) return false;
    uint32_t cp = row->acp;
    if (dot != std::string::npos) {
        const std::string sl = Lower(suffix);
        if (sl == "utf8" || sl == "utf-8") cp = 65001;
        else if (sl == "acp") cp = st.user.ansi_cp;
        else if (sl == "ocp") cp = st.user.oem_cp;
        else if (!sl.empty() && std::all_of(sl.begin(), sl.end(), [](char c) { return c >= '0' && c <= '9'; })) cp = static_cast<uint32_t>(std::atoi(sl.c_str()));
        else return false;
        if (!IsKnownCodePage(cp)) return false;
    }
    out.row = row;
    out.cp = cp;
    out.display = arg;
    return true;
}

// "LC_COLLATE=a;LC_CTYPE=b;..." (what setlocale(LC_ALL, NULL) returns when the categories differ).
bool ParseComposite(const State& st, const std::string& arg, Set& set) {
    size_t p = 0;
    int got = 0;
    while (p < arg.size()) {
        const size_t semi = arg.find(';', p);
        const std::string item = arg.substr(p, semi == std::string::npos ? semi : semi - p);
        const size_t eq = item.find('=');
        if (eq == std::string::npos) return false;
        int cat = -1;
        for (int i = 1; i <= 5; ++i)
            if (item.compare(0, eq, kCategoryNames[i]) == 0) cat = i;
        if (cat < 0 || !ParseSpec(st, item.substr(eq + 1), set.c[cat])) return false;
        ++got;
        if (semi == std::string::npos) break;
        p = semi + 1;
    }
    return got > 0;
}

std::string SetName(const Set& s, int category) {
    if (category != kLcAll) return s.c[category].display;
    bool uniform = true;
    for (int i = 2; i <= 5; ++i) uniform = uniform && s.c[i] == s.c[1];
    if (uniform) return s.c[1].display;
    std::string out;
    for (int i = 1; i <= 5; ++i) out += std::string(i > 1 ? ";" : "") + kCategoryNames[i] + "=" + s.c[i].display;
    return out;
}

// ---- state access ---------------------------------------------------------------------------------------------------

ThreadState& ThreadOf(State& st, E& e) {
    thread_local uint64_t last_id = 0;
    thread_local uint32_t last_tid = 0;
    thread_local ThreadState* last = nullptr;
    uint64_t tid64 = 0;
    if (!e.ReadU64(t_teb + kTebClientIdThread, tid64) || tid64 == 0) tid64 = X64HybridExecutor::kGuestThreadId;
    const uint32_t tid = static_cast<uint32_t>(tid64);
    if (last && last_id == st.id && last_tid == tid) return *last;
    std::lock_guard<std::mutex> lock(st.thread_m);
    auto it = st.threads.find(tid);
    if (it == st.threads.end()) {
        ThreadState t;
        t.per_thread = st.new_threads_per_thread;
        it = st.threads.emplace(tid, t).first;
    }
    last_id = st.id;
    last_tid = tid;
    last = &it->second;
    return *last;
}

// The locale this thread's CRT calls use: its own when per-thread locales are on and it has set one.
const Set& CurrentSet(State& st, E& e) {
    ThreadState& t = ThreadOf(st, e);
    return t.per_thread && t.has_own ? t.own : st.global;
}

Obj* CurrentObj(State& st, E& e) {
    ThreadState& t = ThreadOf(st, e);
    if (t.per_thread && t.has_own) {
        if (!t.own_obj) { std::lock_guard<std::mutex> lock(st.m); t.own_obj = Intern(st, e, t.own); }
        return t.own_obj;
    }
    Obj* o = st.global_obj.load(std::memory_order_acquire);
    if (!o) {
        std::lock_guard<std::mutex> lock(st.m);
        o = Intern(st, e, st.global);
        st.global_obj.store(o, std::memory_order_release);
    }
    return o;
}

// Locale argument of an _l function: _locale_t, or NULL for the current locale.
Obj* ObjFromLocale(State& st, E& e, uint64_t locale) {
    if (locale) {
        uint64_t locinfo = 0;
        if (e.ReadU64(locale, locinfo)) {
            std::lock_guard<std::mutex> lock(st.m);
            auto it = st.by_locinfo.find(locinfo);
            if (it != st.by_locinfo.end()) return it->second;
        }
    }
    return CurrentObj(st, e);
}

// ---- LCTYPE values ---------------------------------------------------------------------------------------------------

constexpr uint32_t kLocaleReturnNumber = 0x20000000;
constexpr uint32_t kLocaleNoUserOverride = 0x80000000;

bool IsNumericType(uint32_t t) {
    switch (t) {
        case 0x05: case 0x0B: case 0x0D: case 0x11: case 0x12: case 0x19: case 0x1B: case 0x1C: case 0x21: case 0x23:
        case 0x1004: case 0x1005: case 0x1009: case 0x100A: case 0x100C: case 0x100D: case 0x1010: case 0x1011:
            return true;
        default: return false;
    }
}

// Value of one LCTYPE as UTF-8 text (numeric ones as decimal text) and as a number. False for an unsupported type.
bool LocaleValue(const Row& r, uint32_t t, std::string& text, uint32_t& number) {
    auto num = [&](uint32_t v) { number = v; text = std::to_string(v); return true; };
    auto str = [&](const std::string& s) { text = s; return true; };
    char buf[32];
    switch (t) {
        case 0x01: std::snprintf(buf, sizeof(buf), "%04x", r.lcid); number = r.lcid; return str(buf); // LOCALE_ILANGUAGE
        case 0x09: std::snprintf(buf, sizeof(buf), "%04x", r.lcid); number = r.lcid; return str(buf); // IDEFAULTLANGUAGE
        case 0x05: return num(r.lcid == 0x7F ? 1 : (r.lcid == 0x240A ? 57 : (r.lcid == 0x0409 ? 1 : 0))); // ICOUNTRY (calling code, partial)
        case 0x0B: return num(r.oemcp);                                       // IDEFAULTCODEPAGE (OEM)
        case 0x1004: return num(r.acp);                                       // IDEFAULTANSICODEPAGE
        case 0x1011: return num(r.acp == 1252 ? 10000 : (r.acp == 1250 ? 10029 : (r.acp == 1251 ? 10007 : r.acp))); // MAC code page
        case 0x0C: return str(r.list);                                        // SLIST
        case 0x0D: return num(r.measure);                                     // IMEASURE
        case 0x0E: return str(r.dec);                                         // SDECIMAL
        case 0x0F: return str(r.thou);                                        // STHOUSAND
        case 0x10: return str("3;0");                                         // SGROUPING
        case 0x11: return num(2);                                             // IDIGITS
        case 0x12: return num(1);                                             // ILZERO
        case 0x13: return str("0123456789");                                  // SNATIVEDIGITS
        case 0x1010: return num(1);                                           // INEGNUMBER
        case 0x14: return str(r.cur);                                         // SCURRENCY
        case 0x15: return str(r.intl);                                        // SINTLSYMBOL
        case 0x16: return str(r.dec);                                         // SMONDECIMALSEP
        case 0x17: return str(r.thou);                                        // SMONTHOUSANDSEP
        case 0x18: return str("3;0");                                         // SMONGROUPING
        case 0x19: return num(r.cdigits);                                     // ICURRDIGITS
        case 0x1B: return num(r.icurr);                                       // ICURRENCY
        case 0x1C: return num(r.icurr == 0 ? 1 : (r.icurr == 1 ? 5 : (r.icurr == 2 ? 9 : 8))); // INEGCURR
        case 0x1D: { std::string d = r.sdate; for (char c : d) if (c != 'd' && c != 'M' && c != 'y' && c != ' ') return str(std::string(1, c)); return str("/"); } // SDATE
        case 0x1E: { for (const char* p = r.tfmt; *p; ++p) if (*p != 'h' && *p != 'H' && *p != 'm' && *p != 's' && *p != 't' && *p != ' ') return str(std::string(1, *p)); return str(":"); } // STIME
        case 0x1F: return str(r.sdate);                                       // SSHORTDATE
        case 0x20: return str(std::string("dddd, MMMM d, yyyy"));             // SLONGDATE (English pattern; names not modelled)
        case 0x21: return num(std::string(r.sdate).find('y') == 0 ? 2 : (std::string(r.sdate).find('d') == 0 ? 1 : 0)); // IDATE
        case 0x23: return num(std::string(r.tfmt).find('t') == std::string::npos ? 1 : 0); // ITIME (1 = 24 hour)
        case 0x1003: return str(r.tfmt);                                      // STIMEFORMAT
        case 0x28: return str(r.am);                                          // S1159
        case 0x29: return str(r.pm);                                          // S2359
        case 0x50: return str("");                                            // SPOSITIVESIGN
        case 0x51: return str("-");                                           // SNEGATIVESIGN
        case 0x59: return str(r.lcid == 0x7F ? "iv" : LangOf(r));             // SISO639LANGNAME
        case 0x5A: return str(r.lcid == 0x7F ? "IV" : RegionOf(r));           // SISO3166CTRYNAME
        case 0x5C: return str(r.name);                                        // SNAME
        case 0x72: return str(std::string(r.lang) + " (" + r.ctry + ")");     // SENGLISHDISPLAYNAME
        case 0x1001: return str(r.lang);                                      // SENGLISHLANGUAGENAME
        case 0x1002: return str(r.ctry);                                      // SENGLISHCOUNTRYNAME
        case 0x1009: return num(1);                                           // ICALENDARTYPE (Gregorian)
        case 0x100A: return num(r.paper);                                     // IPAPERSIZE
        case 0x100C: return num(r.firstday);                                  // IFIRSTDAYOFWEEK
        case 0x100D: return num(0);                                           // IFIRSTWEEKOFYEAR
        case 0x1005: return num(0);                                           // ITIMEMARKPOSN
        default: return false;
    }
}

// Common tail of GetLocaleInfo{Ex,W,A}: writes into a guest buffer of cch units; wide = UTF-16, else the code page.
uint32_t DeliverInfo(State& st, E& e, const Row& r, uint32_t lctype, uint64_t buf, int32_t cch, bool wide, uint32_t cp) {
    if (cch < 0 || (cch > 0 && !buf)) { SetLastError(e, kErrorInvalidParameter); return 0; }
    const bool want_number = (lctype & kLocaleReturnNumber) != 0;
    const uint32_t type = lctype & ~(kLocaleReturnNumber | kLocaleNoUserOverride);
    std::string text;
    uint32_t number = 0;
    if (!LocaleValue(r, type, text, number)) { SetLastError(e, kErrorInvalidFlags); return 0; }
    (void)st;
    if (want_number) {
        if (!IsNumericType(type) && type != 0x01 && type != 0x09) { SetLastError(e, kErrorInvalidFlags); return 0; }
        const uint32_t units = wide ? 2 : 4;
        if (cch == 0) return units;
        if (static_cast<uint32_t>(cch) < units) { SetLastError(e, kErrorInsufficientBuffer); return 0; }
        e.WriteU32(buf, number);
        return units;
    }
    if (wide) {
        const std::u16string w = Utf8ToU16(text);
        const uint32_t need = static_cast<uint32_t>(w.size() + 1);
        if (cch == 0) return need;
        if (static_cast<uint32_t>(cch) < need) { SetLastError(e, kErrorInsufficientBuffer); return 0; }
        std::vector<char16_t> tmp(w.begin(), w.end());
        tmp.push_back(0);
        e.WriteMem(buf, tmp.data(), 2 * tmp.size());
        return need;
    }
    const std::string a = ToCodePage(text, cp);
    const uint32_t need = static_cast<uint32_t>(a.size() + 1);
    if (cch == 0) return need;
    if (static_cast<uint32_t>(cch) < need) { SetLastError(e, kErrorInsufficientBuffer); return 0; }
    e.WriteMem(buf, a.c_str(), need);
    return need;
}

// Locale identified by a kernel32 name argument: NULL = user default, "" = invariant, "!x-sys-default-locale" = system.
const Row* RowFromName(const State& st, E& e, uint64_t name_va) {
    if (name_va == 0) return st.user_row;
    const std::string n = U16ToUtf8(ReadW(e, name_va, 85));
    if (n.empty()) return &kInvariant;
    if (n == "!x-sys-default-locale") return st.user_row;
    return FindByName(n);
}

const Row* RowFromLcid(const State& st, uint32_t lcid) {
    switch (lcid) {
        case 0x0000: case 0x0400: case 0x0800: case 0x0C00: case 0x1400: return st.user_row;
        default: return FindByLcid(lcid);
    }
}

// ---- number parsing in the locale's decimal point ---------------------------------------------------------------

// Longest numeric prefix of `s` (leading blanks, sign, digits, `dp`, digits, exponent) converted with the host's
// strtod after the locale's decimal point is replaced by '.'. inf / nan / hex floats are left to the host.
double ParseDouble(const std::string& s, const std::string& dp, size_t& consumed, bool& range) {
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || (s[i] >= 9 && s[i] <= 13))) ++i;
    std::string norm;
    size_t j = i;
    if (j < s.size() && (s[j] == '+' || s[j] == '-')) norm.push_back(s[j++]);
    const size_t digits_at = j;
    while (j < s.size() && s[j] >= '0' && s[j] <= '9') norm.push_back(s[j++]);
    const bool int_digits = j > digits_at;
    bool frac_digits = false;
    if (!dp.empty() && s.compare(j, dp.size(), dp) == 0) {
        size_t k = j + dp.size();
        std::string frac;
        while (k < s.size() && s[k] >= '0' && s[k] <= '9') frac.push_back(s[k++]);
        if (!frac.empty() || int_digits) {
            norm += "." + frac;
            frac_digits = !frac.empty();
            j = k;
        }
    }
    if (!int_digits && !frac_digits) {
        // Not a plain decimal number (inf, nan, 0x...): the host decides.
        char* end = nullptr;
        const double v = std::strtod(s.c_str() + i, &end);
        consumed = end == s.c_str() + i ? 0 : static_cast<size_t>(end - s.c_str());
        range = false;
        return v;
    }
    if (j < s.size() && (s[j] == 'e' || s[j] == 'E')) {
        size_t k = j + 1;
        std::string ex = "e";
        if (k < s.size() && (s[k] == '+' || s[k] == '-')) ex.push_back(s[k++]);
        const size_t ds = k;
        while (k < s.size() && s[k] >= '0' && s[k] <= '9') ex.push_back(s[k++]);
        if (k > ds) { norm += ex; j = k; }
    }
    errno = 0;
    const double v = std::strtod(norm.c_str(), nullptr);
    range = errno == ERANGE;
    consumed = j;
    return v;
}


// ---- C time library: civil calendar, names, strftime ---------------------------------------------------------------

struct Tm { int32_t sec = 0, min = 0, hour = 0, mday = 1, mon = 0, year = 70, wday = 4, yday = 0, isdst = 0; };

int64_t DaysFromCivil(int64_t y, int64_t m, int64_t d) { // m 1..12; days since 1970-01-01 (H. Hinnant)
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

void CivilFromDays(int64_t z, int64_t& y, int64_t& m, int64_t& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = yoe + era * 400;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
}

Tm BreakDown(int64_t secs) { // UTC seconds -> broken-down fields
    Tm t;
    int64_t days = secs / 86400, rem = secs % 86400;
    if (rem < 0) { rem += 86400; --days; }
    int64_t y, m, d;
    CivilFromDays(days, y, m, d);
    t.year = static_cast<int32_t>(y - 1900);
    t.mon = static_cast<int32_t>(m - 1);
    t.mday = static_cast<int32_t>(d);
    t.hour = static_cast<int32_t>(rem / 3600);
    t.min = static_cast<int32_t>(rem % 3600 / 60);
    t.sec = static_cast<int32_t>(rem % 60);
    t.wday = static_cast<int32_t>(((days % 7) + 11) % 7); // 1970-01-01 was a Thursday (4)
    t.yday = static_cast<int32_t>(days - DaysFromCivil(y, 1, 1));
    return t;
}

// Fields (any overflow allowed) -> seconds as if they were UTC; normalizes `t` in place.
int64_t FromFields(Tm& t) {
    int64_t y = 1900 + static_cast<int64_t>(t.year) + (t.mon >= 0 ? t.mon / 12 : -((11 - t.mon) / 12));
    const int64_t mon = ((t.mon % 12) + 12) % 12;
    return DaysFromCivil(y, mon + 1, 1) * 86400 + (static_cast<int64_t>(t.mday) - 1) * 86400 + t.hour * 3600LL + t.min * 60LL + t.sec;
}

struct Names {
    std::string day[7], aday[7], month[12], amonth[12];
};

std::string CfArrayString(CFArrayRef a, CFIndex i) {
    return a && i < CFArrayGetCount(a) ? CfToUtf8(static_cast<CFStringRef>(CFArrayGetValueAtIndex(a, i))) : std::string();
}

Names NamesFor(const Row* row) {
    Names n;
    static const char* const kDay[7] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    static const char* const kMon[12] = {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
    for (int i = 0; i < 7; ++i) { n.day[i] = kDay[i]; n.aday[i] = n.day[i].substr(0, 3); }
    for (int i = 0; i < 12; ++i) { n.month[i] = kMon[i]; n.amonth[i] = n.month[i].substr(0, 3); }
    if (!row || row->lcid == 0x7F || std::strncmp(row->name, "en", 2) == 0) return n;
    CFStringRef id = CFStringCreateWithCString(kCFAllocatorDefault, row->name, kCFStringEncodingUTF8);
    CFLocaleRef loc = CFLocaleCreate(kCFAllocatorDefault, id);
    CFDateFormatterRef f = CFDateFormatterCreate(kCFAllocatorDefault, loc, kCFDateFormatterNoStyle, kCFDateFormatterNoStyle);
    auto get = [&](CFStringRef key) { return static_cast<CFArrayRef>(CFDateFormatterCopyProperty(f, key)); };
    CFArrayRef d = get(kCFDateFormatterWeekdaySymbols), ad = get(kCFDateFormatterShortWeekdaySymbols);
    CFArrayRef m = get(kCFDateFormatterMonthSymbols), am = get(kCFDateFormatterShortMonthSymbols);
    for (int i = 0; i < 7; ++i) {
        const std::string a = CfArrayString(d, i), b = CfArrayString(ad, i);
        if (!a.empty()) n.day[i] = a;
        if (!b.empty()) n.aday[i] = b;
    }
    for (int i = 0; i < 12; ++i) {
        const std::string a = CfArrayString(m, i), b = CfArrayString(am, i);
        if (!a.empty()) n.month[i] = a;
        if (!b.empty()) n.amonth[i] = b;
    }
    for (CFArrayRef x : {d, ad, m, am}) if (x) CFRelease(x);
    CFRelease(f);
    CFRelease(loc);
    CFRelease(id);
    return n;
}

// Windows date / time pattern ("dd/MM/yyyy", "h:mm:ss tt") -> text for `t`.
std::string ApplyPattern(const std::string& pat, const Tm& t, const Names& n, const Row* row) {
    auto two = [](int v) { char b[16]; std::snprintf(b, sizeof(b), "%02d", v); return std::string(b); };
    std::string out;
    for (size_t i = 0; i < pat.size();) {
        const char c = pat[i];
        size_t run = 1;
        while (i + run < pat.size() && pat[i + run] == c) ++run;
        const int h12 = t.hour % 12 == 0 ? 12 : t.hour % 12;
        switch (c) {
            case 'd': out += run == 1 ? std::to_string(t.mday) : run == 2 ? two(t.mday) : run == 3 ? n.aday[t.wday] : n.day[t.wday]; break;
            case 'M': out += run == 1 ? std::to_string(t.mon + 1) : run == 2 ? two(t.mon + 1) : run == 3 ? n.amonth[t.mon] : n.month[t.mon]; break;
            case 'y': out += run <= 2 ? two((t.year + 1900) % 100) : std::to_string(t.year + 1900); break;
            case 'h': out += run == 1 ? std::to_string(h12) : two(h12); break;
            case 'H': out += run == 1 ? std::to_string(t.hour) : two(t.hour); break;
            case 'm': out += run == 1 ? std::to_string(t.min) : two(t.min); break;
            case 's': out += run == 1 ? std::to_string(t.sec) : two(t.sec); break;
            case 't': { const std::string m = t.hour < 12 ? row->am : row->pm; out += run == 1 ? m.substr(0, m.empty() ? 0 : 1) : m; break; }
            default: out.append(run, c); break;
        }
        i += run;
    }
    return out;
}

// strftime in UTF-8 (the caller converts to the code page); `row` null = the "C" locale.
std::string StrFTime(const std::string& fmt, const Tm& t, const Row* row, int32_t bias_minutes, const std::string& zone_name) {
    static const Row* const kC = nullptr;
    (void)kC;
    const Row& r = row ? *row : *FindByName("en-US");
    const Names n = NamesFor(row);
    auto num = [](int v, int w, char pad = '0') { char b[32]; std::snprintf(b, sizeof(b), pad == '0' ? "%0*d" : "%*d", w, v); return std::string(b); };
    const int year = t.year + 1900;
    auto week = [&](int first_wday) { return (t.yday + 7 - ((t.wday - first_wday + 7) % 7)) / 7; };
    std::string out;
    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%' || i + 1 >= fmt.size()) { out.push_back(fmt[i]); continue; }
        char f = fmt[++i];
        if (f == '#' && i + 1 < fmt.size()) f = fmt[++i]; // '#' flag: alternate form (long date for %c / %x)
        switch (f) {
            case 'a': out += n.aday[t.wday]; break;
            case 'A': out += n.day[t.wday]; break;
            case 'b': case 'h': out += n.amonth[t.mon]; break;
            case 'B': out += n.month[t.mon]; break;
            case 'c': out += row ? StrFTime("%x %X", t, row, bias_minutes, zone_name) : StrFTime("%m/%d/%y %H:%M:%S", t, nullptr, bias_minutes, zone_name); break;
            case 'C': out += num(year / 100, 2); break;
            case 'd': out += num(t.mday, 2); break;
            case 'D': out += StrFTime("%m/%d/%y", t, row, bias_minutes, zone_name); break;
            case 'e': out += num(t.mday, 2, ' '); break;
            case 'F': out += StrFTime("%Y-%m-%d", t, row, bias_minutes, zone_name); break;
            case 'H': out += num(t.hour, 2); break;
            case 'I': out += num(t.hour % 12 == 0 ? 12 : t.hour % 12, 2); break;
            case 'j': out += num(t.yday + 1, 3); break;
            case 'm': out += num(t.mon + 1, 2); break;
            case 'M': out += num(t.min, 2); break;
            case 'n': out += '\n'; break;
            case 'p': out += row ? (t.hour < 12 ? r.am : r.pm) : (t.hour < 12 ? "AM" : "PM"); break;
            case 'r': out += StrFTime("%I:%M:%S %p", t, row, bias_minutes, zone_name); break;
            case 'R': out += StrFTime("%H:%M", t, row, bias_minutes, zone_name); break;
            case 'S': out += num(t.sec, 2); break;
            case 't': out += '\t'; break;
            case 'T': out += StrFTime("%H:%M:%S", t, row, bias_minutes, zone_name); break;
            case 'u': out += std::to_string(t.wday == 0 ? 7 : t.wday); break;
            case 'U': out += num(week(0), 2); break;
            case 'w': out += std::to_string(t.wday); break;
            case 'W': out += num(week(1), 2); break;
            case 'x': out += row ? ApplyPattern(r.sdate, t, n, row) : StrFTime("%m/%d/%y", t, nullptr, bias_minutes, zone_name); break;
            case 'X': out += row ? ApplyPattern(r.tfmt, t, n, row) : StrFTime("%H:%M:%S", t, nullptr, bias_minutes, zone_name); break;
            case 'y': out += num(year % 100, 2); break;
            case 'Y': out += std::to_string(year); break;
            case 'z': { const int total = -bias_minutes; char b[16]; std::snprintf(b, sizeof(b), "%c%02d%02d", total < 0 ? '-' : '+', std::abs(total) / 60, std::abs(total) % 60); out += b; break; }
            case 'Z': out += zone_name; break;
            case '%': out += '%'; break;
            default: return std::string("\x01"); // invalid conversion specifier: the CRT rejects it (marker for the caller)
        }
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------------

void RegisterX64LocaleShims(X64HybridExecutor& ex, std::optional<X64UserLocale> user) {
    auto st = std::make_shared<State>();
    st->user = user ? *user : QueryHostUserLocale();
    st->user_row = FindByLcid(st->user.lcid);
    if (!st->user_row || st->user_row->lcid != st->user.lcid) st->user_row = FindByName(st->user.name);
    if (!st->user_row) st->user_row = FindByName("en-US");
    st->user.name = st->user_row->name;
    st->user.lcid = st->user_row->lcid;
    st->user.ansi_cp = st->user_row->acp;
    st->user.oem_cp = st->user_row->oemcp;

    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        std::fprintf(stderr, "[x64 locale] user locale %s (LCID 0x%04X, ANSI %u, OEM %u)%s%s%s; the CRT starts in \"C\"\n",
                     st->user.name.c_str(), st->user.lcid, st->user.ansi_cp, st->user.oem_cp,
                     st->user.host.empty() ? "" : ", macOS reports ", st->user.host.c_str(),
                     st->user.exact || st->user.host.empty() ? "" : " (nearest known locale)");
    }

    using H = X64HybridExecutor::ImportHandler;
    auto reg = [&](const char* name, H h) {
        ex.RegisterImport(name, [h = std::move(h)](X64CpuState& cpu, X64HybridExecutor& e) {
            t_teb = cpu.gs_base ? cpu.gs_base : X64HybridExecutor::kTebVa;
            return h(cpu, e);
        });
    };

    // ======================================================================================================
    // UCRT: setlocale family
    // ======================================================================================================

    // Shared by setlocale / _wsetlocale: returns the guest address of the narrow name (0 = failure) and the name.
    auto do_setlocale = [st](E& e, int category, uint64_t arg_va, bool arg_wide, std::string& name_out) -> bool {
        if (category < kLcAll || category > kLcTime) { SetErrno(*st, e, kEinval); return false; }
        std::lock_guard<std::mutex> lock(st->m);
        ThreadState& t = ThreadOf(*st, e);
        const bool own = t.per_thread;
        if (arg_va == 0) { name_out = SetName(CurrentSet(*st, e), category); return true; }
        const std::string arg = arg_wide ? U16ToUtf8(ReadW(e, arg_va, 256)) : e.ReadCString(arg_va, 256);
        Set next = own && t.has_own ? t.own : st->global;
        if (category == kLcAll) {
            Spec s;
            if (arg.find('=') != std::string::npos) {
                if (!ParseComposite(*st, arg, next)) return false;
            } else {
                if (!ParseSpec(*st, arg, s)) return false;
                for (int i = 1; i <= 5; ++i) next.c[i] = s;
            }
        } else {
            Spec s;
            if (!ParseSpec(*st, arg, s)) return false;
            next.c[category] = s;
        }
        if (own) { t.own = next; t.has_own = true; t.own_obj = nullptr; }
        else { st->global = next; st->global_obj.store(nullptr, std::memory_order_release); }
        name_out = SetName(next, category);
        return true;
    };
    reg("setlocale", [st, do_setlocale](X64CpuState& cpu, E& e) {
        std::string name;
        if (!do_setlocale(e, static_cast<int32_t>(e.Arg(0)), e.Arg(1), false, name)) { Ret(cpu, 0); return true; }
        std::lock_guard<std::mutex> lock(st->m);
        Ret(cpu, GuestCString(*st, e, name));
        return true;
    });
    reg("_wsetlocale", [st, do_setlocale](X64CpuState& cpu, E& e) {
        std::string name;
        if (!do_setlocale(e, static_cast<int32_t>(e.Arg(0)), e.Arg(1), true, name)) { Ret(cpu, 0); return true; }
        std::lock_guard<std::mutex> lock(st->m);
        Ret(cpu, GuestWString(*st, e, Utf8ToU16(name)));
        return true;
    });

    // _locale_t _create_locale(int category, const char* locale) / _wcreate_locale
    auto do_create = [st](E& e, int category, uint64_t arg_va, bool arg_wide) -> uint64_t {
        if (category < kLcAll || category > kLcTime || arg_va == 0) { SetErrno(*st, e, kEinval); return 0; }
        const std::string arg = arg_wide ? U16ToUtf8(ReadW(e, arg_va, 256)) : e.ReadCString(arg_va, 256);
        Set set; // a fresh locale starts as "C" in the categories it does not name
        {
            std::lock_guard<std::mutex> lock(st->m);
            if (category == kLcAll) {
                Spec s;
                if (arg.find('=') != std::string::npos) {
                    if (!ParseComposite(*st, arg, set)) return 0;
                } else {
                    if (!ParseSpec(*st, arg, s)) return 0;
                    for (int i = 1; i <= 5; ++i) set.c[i] = s;
                }
            } else {
                Spec s;
                if (!ParseSpec(*st, arg, s)) return 0;
                set.c[category] = s;
            }
        }
        std::lock_guard<std::mutex> lock(st->m);
        Obj* o = Intern(*st, e, set);
        if (!o) return 0;
        const uint64_t p = e.HeapAlloc(16, true);
        if (p) { e.WriteU64(p, o->locinfo); e.WriteU64(p + 8, o->mbcinfo); }
        return p;
    };
    reg("_create_locale", [do_create](X64CpuState& cpu, E& e) { Ret(cpu, do_create(e, static_cast<int32_t>(e.Arg(0)), e.Arg(1), false)); return true; });
    reg("_wcreate_locale", [do_create](X64CpuState& cpu, E& e) { Ret(cpu, do_create(e, static_cast<int32_t>(e.Arg(0)), e.Arg(1), true)); return true; });
    reg("_free_locale", [](X64CpuState&, E& e) {
        if (e.Arg(0)) e.HeapFree(e.Arg(0));
        return true;
    });
    reg("_get_current_locale", [st](X64CpuState& cpu, E& e) {
        Obj* o = CurrentObj(*st, e);
        const uint64_t p = o ? e.HeapAlloc(16, true) : 0;
        if (p) { e.WriteU64(p, o->locinfo); e.WriteU64(p + 8, o->mbcinfo); }
        Ret(cpu, p);
        return true;
    });

    // int _configthreadlocale(int type): previous state (1 enabled, 2 disabled) or -1 (EINVAL). Per guest thread.
    reg("_configthreadlocale", [st](X64CpuState& cpu, E& e) {
        constexpr int kEnable = 1, kDisable = 2, kEnableGlobal = 0x10, kDisableGlobal = 0x20, kEnableNew = 0x100, kDisableNew = 0x200;
        const int type = static_cast<int32_t>(e.Arg(0));
        std::lock_guard<std::mutex> lock(st->m);
        ThreadState& t = ThreadOf(*st, e);
        const int previous = t.per_thread ? kEnable : kDisable;
        switch (type) {
            case 0: break;
            case kEnable: t.per_thread = true; break;
            case kDisable: t.per_thread = false; break;
            case kEnableGlobal: case kEnableNew: st->new_threads_per_thread = true; break;
            case kDisableGlobal: case kDisableNew: st->new_threads_per_thread = false; break;
            default:
                SetErrno(*st, e, kEinval);
                Ret(cpu, static_cast<uint32_t>(-1));
                return true;
        }
        Ret(cpu, static_cast<uint32_t>(previous));
        return true;
    });

    // struct lconv* localeconv(void)
    reg("localeconv", [st](X64CpuState& cpu, E& e) {
        Obj* o = CurrentObj(*st, e);
        Ret(cpu, o ? o->lconv : 0);
        return true;
    });
    reg("___lc_codepage_func", [st](X64CpuState& cpu, E& e) { Obj* o = CurrentObj(*st, e); Ret(cpu, o ? o->codepage : 0); return true; });
    reg("___lc_collate_cp_func", [st](X64CpuState& cpu, E& e) { Obj* o = CurrentObj(*st, e); Ret(cpu, o ? o->collate_cp : 0); return true; });
    reg("___lc_locale_name_func", [st](X64CpuState& cpu, E& e) { Obj* o = CurrentObj(*st, e); Ret(cpu, o ? o->names : 0); return true; });
    reg("___lc_handle_func", [st](X64CpuState& cpu, E& e) { Obj* o = CurrentObj(*st, e); Ret(cpu, o ? o->handles : 0); return true; });
    reg("___mb_cur_max_func", [st](X64CpuState& cpu, E& e) { Obj* o = CurrentObj(*st, e); Ret(cpu, o ? static_cast<uint32_t>(o->mb_cur_max) : 1); return true; });
    reg("___mb_cur_max_l_func", [st](X64CpuState& cpu, E& e) { Obj* o = ObjFromLocale(*st, e, e.Arg(0)); Ret(cpu, o ? static_cast<uint32_t>(o->mb_cur_max) : 1); return true; });
    reg("__pctype_func", [st](X64CpuState& cpu, E& e) { Obj* o = CurrentObj(*st, e); Ret(cpu, o ? o->pctype : 0); return true; });

    // ======================================================================================================
    // ctype and case mapping through the locale tables (narrow) / ICU (wide, outside "C")
    // ======================================================================================================

    struct Mask { const char* name; uint16_t mask; };
    static const Mask kMasks[] = {
        {"isalpha", kAlpha}, {"isdigit", kDigit}, {"isxdigit", kHex}, {"isspace", kSpace}, {"isupper", kUpper},
        {"islower", kLower}, {"iscntrl", kControl}, {"ispunct", kPunct}, {"isblank", kBlank},
        {"isalnum", static_cast<uint16_t>(kAlpha | kDigit)},
        {"isgraph", static_cast<uint16_t>(kPunct | kAlpha | kDigit)},
        {"isprint", static_cast<uint16_t>(kPunct | kAlpha | kDigit | kBlank)},
    };
    // Reads the class mask of byte c (0..255, or EOF -> 0) in the locale of `o`. isblank: tab and space, as the UCRT.
    auto class_of = [](E& e, Obj* o, int c) -> uint16_t {
        if (!o || c < 0 || c > 255) return 0;
        uint16_t m = 0;
        e.ReadMem(o->pctype + 2 * static_cast<uint64_t>(c), &m, 2);
        return m;
    };
    for (const Mask& mk : kMasks) {
        const uint16_t mask = mk.mask;
        const bool blank = std::strcmp(mk.name, "isblank") == 0;
        auto test = [class_of, mask, blank](E& e, Obj* o, int c) -> bool {
            if (blank && c == '\t') return true;
            return (class_of(e, o, c) & mask) != 0;
        };
        reg(mk.name, [st, test](X64CpuState& cpu, E& e) {
            Ret(cpu, test(e, CurrentObj(*st, e), static_cast<int32_t>(e.Arg(0))) ? 1 : 0);
            return true;
        });
        const std::string lname = std::string("_") + mk.name + "_l";
        reg(lname.c_str(), [st, test](X64CpuState& cpu, E& e) {
            Ret(cpu, test(e, ObjFromLocale(*st, e, e.Arg(1)), static_cast<int32_t>(e.Arg(0))) ? 1 : 0);
            return true;
        });
    }
    // iswalpha ... iswxdigit(wint_t): the UCRT answers wide classes from the Unicode tables, not the locale; ICU does the
    // same here. Digits stay ASCII-only (iswdigit / iswxdigit), as the standard requires.
    struct WideClass { const char* name; bool (*fn)(uint32_t); };
    static const WideClass kWide[] = {
        {"iswalpha", [](uint32_t c) { return u_isalpha(static_cast<int32_t>(c)) != 0; }},
        {"iswupper", [](uint32_t c) { return u_isupper(static_cast<int32_t>(c)) != 0; }},
        {"iswlower", [](uint32_t c) { return u_islower(static_cast<int32_t>(c)) != 0; }},
        {"iswdigit", [](uint32_t c) { return c >= '0' && c <= '9'; }},
        {"iswxdigit", [](uint32_t c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }},
        {"iswspace", [](uint32_t c) { return u_isspace(static_cast<int32_t>(c)) != 0 || (c >= 9 && c <= 13); }},
        {"iswcntrl", [](uint32_t c) { return u_iscntrl(static_cast<int32_t>(c)) != 0; }},
        {"iswpunct", [](uint32_t c) { return u_ispunct(static_cast<int32_t>(c)) != 0 || (c < 0x80 && std::ispunct(static_cast<int>(c)) != 0); }},
        {"iswblank", [](uint32_t c) { return c == '\t' || u_isblank(static_cast<int32_t>(c)) != 0; }},
        {"iswalnum", [](uint32_t c) { return u_isalnum(static_cast<int32_t>(c)) != 0; }},
        {"iswgraph", [](uint32_t c) { return u_isgraph(static_cast<int32_t>(c)) != 0; }},
        {"iswprint", [](uint32_t c) { return u_isprint(static_cast<int32_t>(c)) != 0; }},
    };
    for (const WideClass& w : kWide) {
        auto fn = w.fn;
        reg(w.name, [fn](X64CpuState& cpu, E& e) { Ret(cpu, fn(static_cast<uint32_t>(e.Arg(0) & 0xFFFF)) ? 1 : 0); return true; });
    }
    // int _isctype_l(int c, int mask, _locale_t) and _isctype(c, mask)
    reg("_isctype_l", [st, class_of](X64CpuState& cpu, E& e) {
        Ret(cpu, class_of(e, ObjFromLocale(*st, e, e.Arg(2)), static_cast<int32_t>(e.Arg(0))) & static_cast<uint16_t>(e.Arg(1)));
        return true;
    });
    reg("_isctype", [st, class_of](X64CpuState& cpu, E& e) {
        Ret(cpu, class_of(e, CurrentObj(*st, e), static_cast<int32_t>(e.Arg(0))) & static_cast<uint16_t>(e.Arg(1)));
        return true;
    });

    auto map_byte = [](E& e, Obj* o, int c, bool upper) -> int {
        if (!o || c < 0 || c > 255) return c;
        // locinfo->pclmap (+80) / pcumap (+88)
        uint64_t table = 0;
        e.ReadU64(o->locinfo + (upper ? 88 : 80), table);
        uint8_t b = 0;
        return table && e.ReadMem(table + static_cast<uint64_t>(c), &b, 1) ? b : c;
    };
    auto map_wide = [](Obj* o, uint32_t c, bool upper) -> uint32_t {
        if (c < 0x80) return upper ? (c >= 'a' && c <= 'z' ? c - 32 : c) : (c >= 'A' && c <= 'Z' ? c + 32 : c);
        if (!o || o->codepage == 0) return c; // the "C" locale maps ASCII only
        return static_cast<uint32_t>(upper ? u_toupper(static_cast<int32_t>(c)) : u_tolower(static_cast<int32_t>(c)));
    };
    for (bool upper : {false, true}) {
        const char* n = upper ? "toupper" : "tolower";
        reg(n, [st, map_byte, upper](X64CpuState& cpu, E& e) {
            Ret(cpu, static_cast<uint32_t>(map_byte(e, CurrentObj(*st, e), static_cast<int32_t>(e.Arg(0)), upper)));
            return true;
        });
        reg((std::string("_") + n).c_str(), [st, map_byte, upper](X64CpuState& cpu, E& e) {
            Ret(cpu, static_cast<uint32_t>(map_byte(e, CurrentObj(*st, e), static_cast<int32_t>(e.Arg(0)), upper)));
            return true;
        });
        reg((std::string("_") + n + "_l").c_str(), [st, map_byte, upper](X64CpuState& cpu, E& e) {
            Ret(cpu, static_cast<uint32_t>(map_byte(e, ObjFromLocale(*st, e, e.Arg(1)), static_cast<int32_t>(e.Arg(0)), upper)));
            return true;
        });
        const std::string w = upper ? "towupper" : "towlower";
        reg(w.c_str(), [st, map_wide, upper](X64CpuState& cpu, E& e) {
            Ret(cpu, map_wide(CurrentObj(*st, e), static_cast<uint32_t>(e.Arg(0) & 0xFFFF), upper));
            return true;
        });
        reg(("_" + w + "_l").c_str(), [st, map_wide, upper](X64CpuState& cpu, E& e) {
            Ret(cpu, map_wide(ObjFromLocale(*st, e, e.Arg(1)), static_cast<uint32_t>(e.Arg(0) & 0xFFFF), upper));
            return true;
        });
    }

    // Case-insensitive comparisons with a locale: _stricmp_l(a, b, loc), _strnicmp_l(a, b, n, loc), wide twins.
    auto cmp_ret = [](X64CpuState& cpu, int r) { Ret(cpu, static_cast<uint32_t>(r < 0 ? -1 : (r > 0 ? 1 : 0))); };
    reg("_stricmp_l", [st, map_byte, cmp_ret](X64CpuState& cpu, E& e) {
        Obj* o = ObjFromLocale(*st, e, e.Arg(2));
        const std::string a = e.ReadCString(e.Arg(0), 1 << 20), b = e.ReadCString(e.Arg(1), 1 << 20);
        int r = 0;
        for (size_t i = 0; i <= std::max(a.size(), b.size()) && r == 0; ++i) {
            const int ca = map_byte(e, o, i < a.size() ? static_cast<unsigned char>(a[i]) : 0, false);
            const int cb = map_byte(e, o, i < b.size() ? static_cast<unsigned char>(b[i]) : 0, false);
            r = ca - cb;
            if (ca == 0 && cb == 0) break;
        }
        cmp_ret(cpu, r);
        return true;
    });
    reg("_strnicmp_l", [st, map_byte, cmp_ret](X64CpuState& cpu, E& e) {
        Obj* o = ObjFromLocale(*st, e, e.Arg(3));
        const uint64_t n = e.Arg(2);
        const std::string a = e.ReadCString(e.Arg(0), n), b = e.ReadCString(e.Arg(1), n);
        int r = 0;
        for (size_t i = 0; i < n && r == 0; ++i) {
            const int ca = map_byte(e, o, i < a.size() ? static_cast<unsigned char>(a[i]) : 0, false);
            const int cb = map_byte(e, o, i < b.size() ? static_cast<unsigned char>(b[i]) : 0, false);
            r = ca - cb;
            if (ca == 0 && cb == 0) break;
        }
        cmp_ret(cpu, r);
        return true;
    });
    auto wicmp = [st, map_wide, cmp_ret](X64CpuState& cpu, E& e, uint64_t limit, uint64_t loc) {
        Obj* o = ObjFromLocale(*st, e, loc);
        const std::u16string a = ReadW(e, e.Arg(0), limit), b = ReadW(e, e.Arg(1), limit);
        int r = 0;
        for (size_t i = 0; i < limit && r == 0; ++i) {
            const uint32_t ca = map_wide(o, i < a.size() ? a[i] : 0, false), cb = map_wide(o, i < b.size() ? b[i] : 0, false);
            r = static_cast<int>(ca) - static_cast<int>(cb);
            if (ca == 0 && cb == 0) break;
        }
        cmp_ret(cpu, r);
    };
    reg("_wcsicmp_l", [wicmp](X64CpuState& cpu, E& e) { wicmp(cpu, e, 1 << 20, e.Arg(2)); return true; });
    reg("_wcsnicmp_l", [wicmp](X64CpuState& cpu, E& e) { wicmp(cpu, e, e.Arg(2), e.Arg(3)); return true; });

    // ======================================================================================================
    // Number parsing with the locale's decimal point
    // ======================================================================================================

    auto decimal_point = [](E& e, Obj* o) -> std::string {
        uint64_t lc = o ? o->lconv : 0, p = 0;
        if (!lc || !e.ReadU64(lc, p) || !p) return ".";
        return e.ReadCString(p, 8);
    };
    auto ret_double = [](X64CpuState& cpu, double d) {
        std::memcpy(cpu.ymm[0], &d, 8);
        std::memset(cpu.ymm[0] + 8, 0, 8);
    };
    auto strtod_impl = [st, decimal_point, ret_double](X64CpuState& cpu, E& e, uint64_t s_va, uint64_t end_va, uint64_t loc) {
        const std::string s = e.ReadCString(s_va, 4096);
        size_t consumed = 0;
        bool range = false;
        const double v = ParseDouble(s, decimal_point(e, ObjFromLocale(*st, e, loc)), consumed, range);
        if (range) SetErrno(*st, e, kErange);
        if (end_va) e.WriteU64(end_va, s_va + consumed);
        ret_double(cpu, v);
    };
    reg("_strtod_l", [strtod_impl](X64CpuState& cpu, E& e) { strtod_impl(cpu, e, e.Arg(0), e.Arg(1), e.Arg(2)); return true; });
    reg("strtod", [strtod_impl](X64CpuState& cpu, E& e) { strtod_impl(cpu, e, e.Arg(0), e.Arg(1), 0); return true; });
    reg("atof", [strtod_impl](X64CpuState& cpu, E& e) { strtod_impl(cpu, e, e.Arg(0), 0, 0); return true; });
    reg("_atof_l", [strtod_impl](X64CpuState& cpu, E& e) { strtod_impl(cpu, e, e.Arg(0), 0, e.Arg(1)); return true; });

    // _strtoi64_l(const char*, char**, int base, _locale_t) / _strtoui64_l: ASCII digits in every locale modelled.
    auto strtoll_impl = [st](X64CpuState& cpu, E& e, bool is_unsigned) {
        const uint64_t s_va = e.Arg(0), end_va = e.Arg(1);
        const int base = static_cast<int32_t>(e.Arg(2));
        const std::string s = e.ReadCString(s_va, 4096);
        if (base == 1 || base < 0 || base > 36) {
            SetErrno(*st, e, kEinval);
            if (end_va) e.WriteU64(end_va, s_va);
            Ret(cpu, 0);
            return;
        }
        char* end = nullptr;
        errno = 0;
        const uint64_t v = is_unsigned ? std::strtoull(s.c_str(), &end, base) : static_cast<uint64_t>(std::strtoll(s.c_str(), &end, base));
        if (errno == ERANGE) SetErrno(*st, e, kErange);
        if (end_va) e.WriteU64(end_va, s_va + static_cast<uint64_t>(end - s.c_str()));
        Ret(cpu, v);
    };
    reg("_strtoi64_l", [strtoll_impl](X64CpuState& cpu, E& e) { strtoll_impl(cpu, e, false); return true; });
    reg("_strtoui64_l", [strtoll_impl](X64CpuState& cpu, E& e) { strtoll_impl(cpu, e, true); return true; });

    // ======================================================================================================
    // api-ms-win-crt-utility: bsearch / qsort (the guest's comparator runs through CallGuest)
    // ======================================================================================================

    // void* bsearch(const void* key, const void* base, size_t num, size_t width, int (*compar)(const void*, const void*))
    reg("bsearch", [](X64CpuState& cpu, E& e) {
        const uint64_t key = e.Arg(0), base = e.Arg(1), width = e.Arg(3), fn = e.Arg(4);
        uint64_t lo = 0, hi = e.Arg(2);
        while (lo < hi) {
            const uint64_t mid = lo + (hi - lo) / 2;
            const int32_t r = static_cast<int32_t>(e.CallGuest(fn, {key, base + mid * width}));
            if (e.GuestCallFailed()) return false;
            if (r == 0) { Ret(cpu, base + mid * width); return true; }
            if (r < 0) hi = mid; else lo = mid + 1;
        }
        Ret(cpu, 0);
        return true;
    });
    // void qsort(void* base, size_t num, size_t width, int (*compar)(const void*, const void*)): the comparator sees
    // pointers into the untouched array; the result is permuted afterwards (equal keys keep their order).
    reg("qsort", [](X64CpuState&, E& e) {
        const uint64_t base = e.Arg(0), num = e.Arg(1), width = e.Arg(2), fn = e.Arg(3);
        if (num < 2 || width == 0) return true;
        std::vector<uint8_t> src(num * width);
        if (!e.ReadMem(base, src.data(), src.size())) return false;
        std::vector<uint64_t> order(num);
        for (uint64_t i = 0; i < num; ++i) order[i] = i;
        bool failed = false;
        std::stable_sort(order.begin(), order.end(), [&](uint64_t a, uint64_t b) {
            if (failed) return false;
            const int32_t r = static_cast<int32_t>(e.CallGuest(fn, {base + a * width, base + b * width}));
            if (e.GuestCallFailed()) failed = true;
            return r < 0;
        });
        if (failed) return false;
        std::vector<uint8_t> out(src.size());
        for (uint64_t i = 0; i < num; ++i) std::memcpy(&out[i * width], &src[order[i] * width], width);
        return e.WriteMem(base, out.data(), out.size());
    });

    // ======================================================================================================
    // api-ms-win-crt-math: host libm (floats and doubles travel in XMM0 / XMM1, results in XMM0)
    // ======================================================================================================

    auto get_d = [](const X64CpuState& cpu, int i) { double d; std::memcpy(&d, cpu.ymm[i], 8); return d; };
    auto get_f = [](const X64CpuState& cpu, int i) { float f; std::memcpy(&f, cpu.ymm[i], 4); return f; };
    auto set_d = [](X64CpuState& cpu, double d) { std::memcpy(cpu.ymm[0], &d, 8); std::memset(cpu.ymm[0] + 8, 0, 8); };
    auto set_f = [](X64CpuState& cpu, float f) { std::memcpy(cpu.ymm[0], &f, 4); std::memset(cpu.ymm[0] + 4, 0, 12); };
    struct D1 { const char* name; double (*f)(double); };
    static const D1 kD1[] = {{"sin", ::sin}, {"cos", ::cos}, {"tan", ::tan}, {"asin", ::asin}, {"acos", ::acos}, {"atan", ::atan},
                             {"exp", ::exp}, {"log", ::log}, {"log10", ::log10}, {"log2", ::log2}, {"sqrt", ::sqrt},
                             {"ceil", ::ceil}, {"floor", ::floor}, {"round", ::round}, {"_logb", ::logb}};
    for (const D1& m : kD1) {
        auto f = m.f;
        reg(m.name, [f, get_d, set_d](X64CpuState& cpu, E&) { set_d(cpu, f(get_d(cpu, 0))); return true; });
    }
    struct F1 { const char* name; float (*f)(float); };
    static const F1 kF1[] = {{"sinf", ::sinf}, {"cosf", ::cosf}, {"tanf", ::tanf}, {"asinf", ::asinf}, {"acosf", ::acosf},
                             {"atanf", ::atanf}, {"expf", ::expf}, {"exp2f", ::exp2f}, {"logf", ::logf}, {"log2f", ::log2f},
                             {"sqrtf", ::sqrtf}, {"ceilf", ::ceilf}, {"floorf", ::floorf}, {"roundf", ::roundf}};
    for (const F1& m : kF1) {
        auto f = m.f;
        reg(m.name, [f, get_f, set_f](X64CpuState& cpu, E&) { set_f(cpu, f(get_f(cpu, 0))); return true; });
    }
    struct D2 { const char* name; double (*f)(double, double); };
    static const D2 kD2[] = {{"atan2", ::atan2}, {"pow", ::pow}, {"fmod", ::fmod}};
    for (const D2& m : kD2) {
        auto f = m.f;
        reg(m.name, [f, get_d, set_d](X64CpuState& cpu, E&) { set_d(cpu, f(get_d(cpu, 0), get_d(cpu, 1))); return true; });
    }
    struct F2 { const char* name; float (*f)(float, float); };
    static const F2 kF2[] = {{"atan2f", ::atan2f}, {"powf", ::powf}, {"fmodf", ::fmodf}, {"fmaxf", ::fmaxf}, {"fminf", ::fminf},
                             {"_hypotf", ::hypotf}};
    for (const F2& m : kF2) {
        auto f = m.f;
        reg(m.name, [f, get_f, set_f](X64CpuState& cpu, E&) { set_f(cpu, f(get_f(cpu, 0), get_f(cpu, 1))); return true; });
    }
    // double modf(double, double* iptr)
    reg("modf", [get_d, set_d](X64CpuState& cpu, E& e) {
        double ip = 0;
        const double frac = ::modf(get_d(cpu, 0), &ip);
        if (e.Arg(1)) e.WriteMem(e.Arg(1), &ip, 8);
        set_d(cpu, frac);
        return true;
    });
    // short _dclass(double) / _fdclass(float): FP_NAN 2, FP_INFINITE 1, FP_ZERO 0, FP_NORMAL -1, FP_SUBNORMAL -2.
    auto classify = [](int c) -> uint32_t {
        switch (c) {
            case FP_NAN: return 2;
            case FP_INFINITE: return 1;
            case FP_ZERO: return 0;
            case FP_SUBNORMAL: return static_cast<uint16_t>(-2);
            default: return static_cast<uint16_t>(-1);
        }
    };
    reg("_dclass", [get_d, classify](X64CpuState& cpu, E&) { Ret(cpu, classify(std::fpclassify(get_d(cpu, 0)))); return true; });
    reg("_fdclass", [get_f, classify](X64CpuState& cpu, E&) { Ret(cpu, classify(std::fpclassify(get_f(cpu, 0)))); return true; });
    reg("_dsign", [get_d](X64CpuState& cpu, E&) { Ret(cpu, std::signbit(get_d(cpu, 0)) ? 0x8000 : 0); return true; });

    // ======================================================================================================
    // api-ms-win-crt-time: the 64-bit C time family over the executor's one clock and the host's time zone
    // ======================================================================================================

    struct TzCache { std::mutex m; std::map<int64_t, X64TimeZone> by_year; };
    auto tzc = std::make_shared<TzCache>();
    constexpr int64_t kEpochDiff = 11644473600LL; // seconds from 1601 to 1970
    // UTC -> (bias in minutes in force, daylight?)
    auto bias_at = [tzc](int64_t utc_secs, bool& dst) -> int32_t {
        const int64_t year = 1900 + BreakDown(utc_secs).year;
        X64TimeZone tz;
        {
            std::lock_guard<std::mutex> lock(tzc->m);
            auto it = tzc->by_year.find(year);
            if (it == tzc->by_year.end()) it = tzc->by_year.emplace(year, X64TimeZoneFromHost(static_cast<uint64_t>(year))).first;
            tz = it->second;
        }
        int32_t bias = tz.bias;
        const uint64_t ft = static_cast<uint64_t>(utc_secs + kEpochDiff) * 10000000ull;
        const uint32_t id = X64TimeZoneIdAt(tz, ft, &bias);
        dst = id == 2;
        return bias;
    };
    auto zone_name_at = [tzc](int64_t utc_secs, bool dst) -> std::string {
        const int64_t year = 1900 + BreakDown(utc_secs).year;
        std::lock_guard<std::mutex> lock(tzc->m);
        auto it = tzc->by_year.find(year);
        if (it == tzc->by_year.end()) return "";
        return Narrow16(dst ? it->second.daylight_name : it->second.standard_name);
    };
    auto now_secs = [](E& e) -> int64_t { return static_cast<int64_t>(e.SystemFileTime() / 10000000ull) - kEpochDiff; };
    auto write_tm = [](E& e, uint64_t va, const Tm& t) { const int32_t v[9] = {t.sec, t.min, t.hour, t.mday, t.mon, t.year, t.wday, t.yday, t.isdst}; return e.WriteMem(va, v, sizeof(v)); };
    auto read_tm = [](E& e, uint64_t va, Tm& t) {
        int32_t v[9];
        if (!e.ReadMem(va, v, sizeof(v))) return false;
        t = Tm{v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8]};
        return true;
    };
    constexpr int64_t kMaxGm = 253402300799LL, kMaxMk = 32535215999LL; // 9999-12-31 / 3000-12-31 23:59:59
    auto read_t64 = [](E& e, uint64_t va, int64_t& v) { uint64_t u = 0; if (!va || !e.ReadU64(va, u)) return false; v = static_cast<int64_t>(u); return true; };
    // Shared by the gm / local twins: converts, then returns the guest address (static, per thread) or fills the caller's tm.
    auto convert = [st, bias_at, write_tm, read_t64](X64CpuState& cpu, E& e, bool local, bool secure) {
        int64_t t = 0;
        const uint64_t out_va = secure ? e.Arg(0) : 0;
        const uint64_t in_va = secure ? e.Arg(1) : e.Arg(0);
        if (!read_t64(e, in_va, t) || (secure && !out_va) || t < 0 || t > kMaxGm) {
            if (secure && out_va) { Tm bad{-1, -1, -1, -1, -1, -1, -1, -1, -1}; write_tm(e, out_va, bad); }
            SetErrno(*st, e, kEinval);
            Ret(cpu, secure ? static_cast<uint64_t>(kEinval) : 0);
            return;
        }
        bool dst = false;
        int64_t shown = t;
        if (local) { const int32_t b = bias_at(t, dst); shown = t - static_cast<int64_t>(b) * 60; }
        Tm tm = BreakDown(shown);
        tm.isdst = dst ? 1 : 0;
        uint64_t dest = out_va;
        if (!secure) {
            std::lock_guard<std::mutex> lock(st->m);
            ThreadState& th = ThreadOf(*st, e);
            uint64_t& buf = local ? th.localtime_buf : th.gmtime_buf;
            if (!buf) buf = e.HeapAlloc(48, true);
            dest = buf;
        }
        write_tm(e, dest, tm);
        Ret(cpu, secure ? 0 : dest);
    };
    reg("_gmtime64", [convert](X64CpuState& cpu, E& e) { convert(cpu, e, false, false); return true; });
    reg("_gmtime64_s", [convert](X64CpuState& cpu, E& e) { convert(cpu, e, false, true); return true; });
    reg("_localtime64", [convert](X64CpuState& cpu, E& e) { convert(cpu, e, true, false); return true; });
    reg("_localtime64_s", [convert](X64CpuState& cpu, E& e) { convert(cpu, e, true, true); return true; });
    reg("_time64", [now_secs](X64CpuState& cpu, E& e) {
        const int64_t t = now_secs(e);
        if (e.Arg(0)) e.WriteU64(e.Arg(0), static_cast<uint64_t>(t));
        Ret(cpu, static_cast<uint64_t>(t));
        return true;
    });
    reg("_difftime64", [set_d](X64CpuState& cpu, E& e) {
        set_d(cpu, static_cast<double>(static_cast<int64_t>(e.Arg(0))) - static_cast<double>(static_cast<int64_t>(e.Arg(1))));
        return true;
    });
    reg("clock", [](X64CpuState& cpu, E& e) { Ret(cpu, static_cast<uint32_t>(e.VirtualMicros() / 1000)); return true; }); // CLOCKS_PER_SEC = 1000
    // __time64_t _mktime64(tm*) (local fields) / _mkgmtime64(tm*) (UTC fields): normalizes the fields in place; -1 out of range.
    auto make_time = [st, bias_at, read_tm, write_tm](X64CpuState& cpu, E& e, bool local) {
        Tm t;
        if (!read_tm(e, e.Arg(0), t)) { Ret(cpu, static_cast<uint64_t>(-1)); return; }
        const int64_t as_utc = FromFields(t);
        int64_t utc = as_utc;
        bool dst = false;
        if (local) {
            bool d0 = false, d1 = false;
            const int32_t b0 = bias_at(as_utc, d0);
            utc = as_utc + static_cast<int64_t>(b0) * 60;
            const int32_t b1 = bias_at(utc, d1);
            if (b1 != b0) { utc = as_utc + static_cast<int64_t>(b1) * 60; bias_at(utc, d1); }
            dst = d1;
        }
        if (utc < 0 || utc > kMaxMk) { SetErrno(*st, e, kEinval); Ret(cpu, static_cast<uint64_t>(-1)); return; }
        int32_t b = 0;
        if (local) { bool d = false; b = bias_at(utc, d); }
        Tm out = BreakDown(utc - static_cast<int64_t>(b) * 60);
        out.isdst = dst ? 1 : 0;
        write_tm(e, e.Arg(0), out);
        Ret(cpu, static_cast<uint64_t>(utc));
    };
    reg("_mktime64", [make_time](X64CpuState& cpu, E& e) { make_time(cpu, e, true); return true; });
    reg("_mkgmtime64", [make_time](X64CpuState& cpu, E& e) { make_time(cpu, e, false); return true; });
    // char* asctime(const tm*): "Sun Dec  6 12:00:00 2026\n" in a static buffer.
    reg("asctime", [st, read_tm](X64CpuState& cpu, E& e) {
        Tm t;
        if (!read_tm(e, e.Arg(0), t) || t.wday < 0 || t.wday > 6 || t.mon < 0 || t.mon > 11) { SetErrno(*st, e, kEinval); Ret(cpu, 0); return true; }
        static const char* const kD[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
        static const char* const kM[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
        char b[64];
        std::snprintf(b, sizeof(b), "%s %s %2d %02d:%02d:%02d %d\n", kD[t.wday], kM[t.mon], t.mday, t.hour, t.min, t.sec, t.year + 1900);
        std::lock_guard<std::mutex> lock(st->m);
        ThreadState& th = ThreadOf(*st, e);
        if (!th.asctime_buf) th.asctime_buf = e.HeapAlloc(32, true);
        e.WriteMem(th.asctime_buf, b, std::strlen(b) + 1);
        Ret(cpu, th.asctime_buf);
        return true;
    });
    // size_t strftime(char*, size_t, const char*, const tm*) / wcsftime: LC_TIME of the current locale.
    auto ftime = [st, read_tm, bias_at, zone_name_at, now_secs](X64CpuState& cpu, E& e, bool wide) {
        const uint64_t buf = e.Arg(0), cap = e.Arg(1);
        Tm t;
        std::string fmt;
        if (!buf || cap == 0 || !read_tm(e, e.Arg(3), t) || t.mon < 0 || t.mon > 11 || t.wday < 0 || t.wday > 6) {
            SetErrno(*st, e, kEinval); Ret(cpu, 0); return;
        }
        fmt = wide ? U16ToUtf8(ReadW(e, e.Arg(2), 1024)) : e.ReadCString(e.Arg(2), 1024);
        Spec spec;
        {
            std::lock_guard<std::mutex> lock(st->m);
            spec = CurrentSet(*st, e).c[kLcTime];
        }
        bool dst = false;
        const int64_t now = now_secs(e);
        const int32_t bias = bias_at(now, dst); // also fills the zone cache
        const std::string text = StrFTime(fmt, t, spec.row, bias, zone_name_at(now, t.isdst > 0));
        if (text == "\x01") { SetErrno(*st, e, kEinval); Ret(cpu, 0); return; }
        if (wide) {
            const std::u16string w = Utf8ToU16(text);
            if (w.size() + 1 > cap) { e.WriteMem(buf, "\0\0", 2); Ret(cpu, 0); return; }
            std::vector<char16_t> tmp(w.begin(), w.end());
            tmp.push_back(0);
            e.WriteMem(buf, tmp.data(), 2 * tmp.size());
            Ret(cpu, w.size());
        } else {
            const std::string a = ToCodePage(text, spec.cp);
            if (a.size() + 1 > cap) { e.WriteMem(buf, "\0", 1); Ret(cpu, 0); return; }
            e.WriteMem(buf, a.c_str(), a.size() + 1);
            Ret(cpu, a.size());
        }
    };
    reg("strftime", [ftime](X64CpuState& cpu, E& e) { ftime(cpu, e, false); return true; });
    reg("wcsftime", [ftime](X64CpuState& cpu, E& e) { ftime(cpu, e, true); return true; });

    // rand / srand: the UCRT's linear congruential generator, one state per guest thread.
    reg("srand", [st](X64CpuState&, E& e) {
        std::lock_guard<std::mutex> lock(st->m);
        ThreadOf(*st, e).holdrand = static_cast<uint32_t>(e.Arg(0));
        return true;
    });
    reg("rand", [st](X64CpuState& cpu, E& e) {
        std::lock_guard<std::mutex> lock(st->m);
        uint32_t& h = ThreadOf(*st, e).holdrand;
        h = h * 214013u + 2531011u;
        Ret(cpu, (h >> 16) & 0x7FFF);
        return true;
    });

    // ======================================================================================================
    // kernel32: fixed Windows directories (the same C:\Windows layout the loader view reports)
    // ======================================================================================================

    // UINT GetSystemDirectoryW(LPWSTR, UINT size): chars without the NUL; when too small, the size needed with it.
    auto directory = [](const char* path, bool wide) {
        return [path, wide](X64CpuState& cpu, E& e) {
            const std::string p = path;
            const uint64_t buf = e.Arg(0);
            const uint32_t size = static_cast<uint32_t>(e.Arg(1));
            if (size < p.size() + 1) { Ret(cpu, p.size() + 1); return true; }
            if (!buf) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
            if (wide) {
                std::vector<char16_t> tmp(p.begin(), p.end());
                tmp.push_back(0);
                e.WriteMem(buf, tmp.data(), 2 * tmp.size());
            } else {
                e.WriteMem(buf, p.c_str(), p.size() + 1);
            }
            Ret(cpu, p.size());
            return true;
        };
    };
    reg("GetSystemDirectoryW", directory("C:\\Windows\\System32", true));
    reg("GetSystemDirectoryA", directory("C:\\Windows\\System32", false));
    reg("GetWindowsDirectoryW", directory("C:\\Windows", true));
    reg("GetWindowsDirectoryA", directory("C:\\Windows", false));
    reg("GetSystemWindowsDirectoryW", directory("C:\\Windows", true));
    reg("GetSystemWindowsDirectoryA", directory("C:\\Windows", false));

    // ======================================================================================================
    // ntdll!LdrLoadDll (AoMRT_s.exe's anti-tamper finds it by name hash 0x50ba7b632688747f and loads IPHLPAPI,
    // Advapi32, Shlwapi through it, as LoadLibrary would)
    // ======================================================================================================

    // NTSTATUS LdrLoadDll(PWSTR SearchPath, PULONG Flags, PUNICODE_STRING Name, PVOID* Handle). Same answers as
    // kernel32!LoadLibrary: a module already in the loader view (every DLL the image imports, plus ntdll, kernel32,
    // kernelbase, ucrtbase) succeeds; anything else is STATUS_DLL_NOT_FOUND.
    ex.AddLoaderExport("ntdll.dll", "LdrLoadDll");
    reg("LdrLoadDll", [](X64CpuState& cpu, E& e) {
        constexpr uint32_t kStatusDllNotFound = 0xC0000135, kStatusInvalidParameter = 0xC000000D;
        uint16_t len = 0;
        uint64_t buf = 0;
        if (!e.ReadMem(e.Arg(2), &len, 2) || !e.ReadU64(e.Arg(2) + 8, buf) || !e.Arg(3)) { Ret(cpu, kStatusInvalidParameter); return true; }
        std::string name = Lower(U16ToUtf8(ReadW(e, buf, len / 2)));
        const size_t slash = name.find_last_of("\\/");
        if (slash != std::string::npos) name = name.substr(slash + 1);
        if (name.find('.') == std::string::npos) name += ".dll";
        uint64_t base = e.LoaderModuleBase(name);
        if (!base && (name == "kernel32.dll" || name == "kernelbase.dll" || name == "ntdll.dll")) base = e.AddLoaderModule(name);
        if (!base) { Ret(cpu, kStatusDllNotFound); return true; }
        e.WriteU64(e.Arg(3), base);
        Ret(cpu, 0);
        return true;
    });

    // ======================================================================================================
    // kernel32 / api-ms-win-core-localization
    // ======================================================================================================

    reg("GetLocaleInfoEx", [st](X64CpuState& cpu, E& e) {
        const Row* r = RowFromName(*st, e, e.Arg(0));
        if (!r) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, DeliverInfo(*st, e, *r, static_cast<uint32_t>(e.Arg(1)), e.Arg(2), static_cast<int32_t>(e.Arg(3)), true, 0));
        return true;
    });
    reg("GetLocaleInfoW", [st](X64CpuState& cpu, E& e) {
        const Row* r = RowFromLcid(*st, static_cast<uint32_t>(e.Arg(0)));
        if (!r) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, DeliverInfo(*st, e, *r, static_cast<uint32_t>(e.Arg(1)), e.Arg(2), static_cast<int32_t>(e.Arg(3)), true, 0));
        return true;
    });
    reg("GetLocaleInfoA", [st](X64CpuState& cpu, E& e) {
        const Row* r = RowFromLcid(*st, static_cast<uint32_t>(e.Arg(0)));
        if (!r) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, DeliverInfo(*st, e, *r, static_cast<uint32_t>(e.Arg(1)), e.Arg(2), static_cast<int32_t>(e.Arg(3)), false, r->acp));
        return true;
    });

    // int GetUserDefaultLocaleName(LPWSTR, int cch) / GetSystemDefaultLocaleName: chars written including the NUL.
    auto locale_name_out = [st](X64CpuState& cpu, E& e) {
        const std::u16string n = Utf8ToU16(st->user_row->name);
        const int32_t cch = static_cast<int32_t>(e.Arg(1));
        if (cch < 0 || (cch > 0 && !e.Arg(0))) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        const uint32_t need = static_cast<uint32_t>(n.size() + 1);
        if (static_cast<uint32_t>(cch) < need) { SetLastError(e, kErrorInsufficientBuffer); Ret(cpu, 0); return true; }
        std::vector<char16_t> tmp(n.begin(), n.end());
        tmp.push_back(0);
        e.WriteMem(e.Arg(0), tmp.data(), 2 * tmp.size());
        Ret(cpu, need);
        return true;
    };
    reg("GetUserDefaultLocaleName", locale_name_out);
    reg("GetSystemDefaultLocaleName", locale_name_out);
    auto user_lcid = [st](X64CpuState& cpu, E&) { Ret(cpu, st->user_row->lcid); return true; };
    reg("GetUserDefaultLCID", user_lcid);
    reg("GetSystemDefaultLCID", user_lcid);
    reg("GetThreadLocale", user_lcid);
    reg("SetThreadLocale", [](X64CpuState& cpu, E&) { Ret(cpu, 1); return true; });
    auto user_langid = [st](X64CpuState& cpu, E&) { Ret(cpu, st->user_row->lcid & 0xFFFF); return true; };
    reg("GetUserDefaultLangID", user_langid);
    reg("GetSystemDefaultLangID", user_langid);
    reg("GetUserDefaultUILanguage", user_langid);
    reg("GetSystemDefaultUILanguage", user_langid);
    reg("GetACP", [st](X64CpuState& cpu, E&) { Ret(cpu, st->user_row->acp); return true; });
    reg("GetOEMCP", [st](X64CpuState& cpu, E&) { Ret(cpu, st->user_row->oemcp); return true; });

    // int LCIDToLocaleName(LCID, LPWSTR, int cch, DWORD flags) / LCID LocaleNameToLCID(LPCWSTR, DWORD flags)
    reg("LCIDToLocaleName", [st](X64CpuState& cpu, E& e) {
        const Row* r = RowFromLcid(*st, static_cast<uint32_t>(e.Arg(0)));
        if (!r) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        const std::u16string n = Utf8ToU16(r->name);
        const int32_t cch = static_cast<int32_t>(e.Arg(2));
        const uint32_t need = static_cast<uint32_t>(n.size() + 1);
        if (cch == 0) { Ret(cpu, need); return true; }
        if (cch < 0 || static_cast<uint32_t>(cch) < need || !e.Arg(1)) { SetLastError(e, kErrorInsufficientBuffer); Ret(cpu, 0); return true; }
        std::vector<char16_t> tmp(n.begin(), n.end());
        tmp.push_back(0);
        e.WriteMem(e.Arg(1), tmp.data(), 2 * tmp.size());
        Ret(cpu, need);
        return true;
    });
    reg("LocaleNameToLCID", [st](X64CpuState& cpu, E& e) {
        const Row* r = RowFromName(*st, e, e.Arg(0));
        if (!r) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        Ret(cpu, r->lcid);
        return true;
    });
    // BOOL AreFileApisANSI(): the file APIs use the ANSI code page (the default). BOOL IsDBCSLeadByteEx(UINT cp, BYTE):
    // none of the single-byte pages the table holds has lead bytes.
    reg("AreFileApisANSI", [](X64CpuState& cpu, E&) { Ret(cpu, 1); return true; });
    reg("IsDBCSLeadByteEx", [](X64CpuState& cpu, E&) { Ret(cpu, 0); return true; });
    reg("IsDBCSLeadByte", [](X64CpuState& cpu, E&) { Ret(cpu, 0); return true; });
    reg("IsValidLocaleName", [st](X64CpuState& cpu, E& e) {
        const std::string n = U16ToUtf8(ReadW(e, e.Arg(0), 85));
        Ret(cpu, e.Arg(0) && FindByName(n) ? 1 : 0);
        return true;
    });
}

} // namespace macky
