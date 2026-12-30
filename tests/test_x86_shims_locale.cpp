// NLS shims of the 32-bit guest: locale values, collation, code pages, date/time formats.
// The expected values are what Windows (Vista/7 NLS) returns for en-US, es-ES, de-DE, fr-FR,
// ja-JP and pt-BR. Two layers: the pure helpers (macky::nls) and a tiny guest program that calls
// the real imports (argument order, last error, EnumSystemLocalesA calling back into the guest).

#include "../src/x86_recomp/x86_shims_locale.hpp"

#include "macky/pe_loader.hpp"
#include "macky/win32_locale_data.hpp"
#include "macky/win32_system.hpp"
#include "macky/win32_vfs.hpp"
#include "macky/x86_hybrid.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

using macky::nls::SysTime;
namespace nls = macky::nls;

constexpr uint32_t kEnUS = 0x0409, kEsES = 0x040a, kDeDE = 0x0407, kFrFR = 0x040c, kJaJP = 0x0411, kPtBR = 0x0416, kSvSE = 0x041d;

std::string Info(uint32_t lcid, uint32_t lctype) {
    std::string s;
    const bool ok = nls::LocaleInfo(lcid, lctype, s);
    assert(ok);
    return s;
}

std::u16string W(const char* utf8) {
    std::u16string out;
    if (!*utf8) return out;
    uint32_t err = 0;
    std::vector<uint8_t> b(utf8, utf8 + std::strlen(utf8));
    const bool ok = nls::MultiByteToUtf16(65001, 0, b.data(), static_cast<int32_t>(b.size()), out, err);
    assert(ok);
    return out;
}

uint32_t Cmp(uint32_t lcid, uint32_t flags, const char* a, const char* b) {
    uint32_t err = 0;
    const uint32_t r = nls::Compare(lcid, flags, W(a), W(b), err);
    assert(r != 0);
    return r;
}

std::string Date(uint32_t lcid, uint32_t flags, const SysTime& t, const char* pic = nullptr) {
    std::string out, p = pic ? pic : "";
    uint32_t err = 0;
    const bool ok = nls::FormatDate(lcid, flags, t, pic ? &p : nullptr, out, err);
    assert(ok);
    return out;
}

std::string Time(uint32_t lcid, uint32_t flags, const SysTime& t, const char* pic = nullptr) {
    std::string out, p = pic ? pic : "";
    uint32_t err = 0;
    const bool ok = nls::FormatTime(lcid, flags, t, pic ? &p : nullptr, out, err);
    assert(ok);
    return out;
}

void TestLocaleValues() {
    // en-US
    assert(Info(kEnUS, 0x0E) == "." && Info(kEnUS, 0x0F) == "," && Info(kEnUS, 0x10) == "3;0");
    assert(Info(kEnUS, 0x1F) == "M/d/yyyy" && Info(kEnUS, 0x20) == "dddd, MMMM dd, yyyy" && Info(kEnUS, 0x1003) == "h:mm:ss tt");
    assert(Info(kEnUS, 0x1001) == "English" && Info(kEnUS, 0x1002) == "United States" && Info(kEnUS, 0x59) == "en" && Info(kEnUS, 0x5A) == "US");
    assert(Info(kEnUS, 0x1004) == "1252" && Info(kEnUS, 0x0B) == "437" && Info(kEnUS, 0x14) == "$" && Info(kEnUS, 0x21) == "0" && Info(kEnUS, 0x23) == "0");
    assert(Info(kEnUS, 0x28) == "AM" && Info(kEnUS, 0x29) == "PM" && Info(kEnUS, 0x2A) == "Monday" && Info(kEnUS, 0x38) == "January" && Info(kEnUS, 0x4F) == "Dec");
    // es-ES
    assert(Info(kEsES, 0x0E) == "," && Info(kEsES, 0x0F) == "." && Info(kEsES, 0x1F) == "dd/MM/yyyy" && Info(kEsES, 0x1003) == "H:mm:ss");
    assert(Info(kEsES, 0x1001) == "Spanish" && Info(kEsES, 0x1002) == "Spain" && Info(kEsES, 0x59) == "es" && Info(kEsES, 0x15) == "EUR" && Info(kEsES, 0x14) == "€");
    assert(Info(kEsES, 0x2A) == "lunes" && Info(kEsES, 0x2C) == "miércoles" && Info(kEsES, 0x44) == "ene" && Info(kEsES, 0x23) == "1" && Info(kEsES, 0x1B) == "3");
    assert(Info(kEsES, 0x0001) == "040a" && Info(kEsES, 0x0C) == ";" && Info(kEsES, 0x21) == "1" && Info(kEsES, 0x1004) == "1252" && Info(kEsES, 0x0B) == "850");
    // de-DE
    assert(Info(kDeDE, 0x0E) == "," && Info(kDeDE, 0x0F) == "." && Info(kDeDE, 0x1F) == "dd.MM.yyyy" && Info(kDeDE, 0x20) == "dddd, d. MMMM yyyy");
    assert(Info(kDeDE, 0x1001) == "German" && Info(kDeDE, 0x1002) == "Germany" && Info(kDeDE, 0x2A) == "Montag" && Info(kDeDE, 0x3A) == "März" && Info(kDeDE, 0x1D) == ".");
    // fr-FR: the thousands separator is the no-break space
    assert(Info(kFrFR, 0x0E) == "," && Info(kFrFR, 0x0F) == " " && Info(kFrFR, 0x1001) == "French" && Info(kFrFR, 0x38) == "janvier" && Info(kFrFR, 0x44) == "janv.");
    // ja-JP: DBCS page, no decimals in currency
    assert(Info(kJaJP, 0x1004) == "932" && Info(kJaJP, 0x0B) == "932" && Info(kJaJP, 0x19) == "0" && Info(kJaJP, 0x28) == "午前" && Info(kJaJP, 0x1F) == "yyyy/MM/dd");
    assert(Info(kJaJP, 0x1001) == "Japanese" && Info(kJaJP, 0x2A) == "月曜日" && Info(kJaJP, 0x38) == "1月" && Info(kJaJP, 0x59) == "ja");
    // pt-BR
    assert(Info(kPtBR, 0x0E) == "," && Info(kPtBR, 0x0F) == "." && Info(kPtBR, 0x14) == "R$" && Info(kPtBR, 0x1F) == "dd/MM/yyyy" && Info(kPtBR, 0x2A) == "segunda-feira");
    assert(Info(kPtBR, 0x1001) == "Portuguese" && Info(kPtBR, 0x1002) == "Brazil" && Info(kPtBR, 0x5A) == "BR" && Info(kPtBR, 0x3A) == "março");
    // A locale that does not exist, and the default aliases
    std::string s;
    assert(!nls::LocaleInfo(0x1234, 0x0E, s));
    assert(nls::ResolveLcid(0x0400) == macky::GetGuestLcid() || nls::ResolveLcid(0x0400) == kEnUS);
    assert(nls::ResolveLcid(0x240a) == kEsES && nls::ResolveLcid(0x0c0c) == kFrFR && nls::ResolveLcid(0x1234) == 0);
    assert(nls::ResolveLcid(0x10407) == 0 && nls::ResolveLcid(kDeDE) == kDeDE);
    assert(!nls::LocaleInfo(kEnUS, 0x7777, s)); // unknown LCTYPE
    // All 22 game languages are present with the page their language uses.
    const std::vector<uint32_t> all = nls::SupportedLcids();
    assert(all.size() == 22 && std::is_sorted(all.begin(), all.end()));
    for (uint32_t lcid : {0x0409u, 0x0809u, 0x040au, 0x040cu, 0x0407u, 0x0410u, 0x0413u, 0x0416u, 0x0816u, 0x0415u, 0x0419u, 0x041du, 0x0414u, 0x0406u,
                          0x040bu, 0x0405u, 0x040eu, 0x0411u, 0x0412u, 0x0804u, 0x0404u, 0x041eu}) {
        assert(std::binary_search(all.begin(), all.end(), lcid));
        assert(nls::IsValidCodePage(nls::AnsiCodePage(lcid)));
    }
    assert(nls::AnsiCodePage(0x0419) == 1251 && nls::AnsiCodePage(0x0415) == 1250 && nls::AnsiCodePage(0x0412) == 949 && nls::AnsiCodePage(0x0804) == 936);
    assert(nls::AnsiCodePage(0x0404) == 950 && nls::AnsiCodePage(0x041e) == 874);
    assert(nls::IsValidCodePage(1252) && nls::IsValidCodePage(65001) && nls::IsValidCodePage(437) && !nls::IsValidCodePage(99999) && !nls::IsValidCodePage(1));
    std::cout << "[test_x86_shims_locale] locale values OK\n";
}

void TestDateTimeFormats() {
    const SysTime sun{2026, 12, 0, 6, 13, 5, 9, 0}; // Sunday 2026-12-06 13:05:09 (dow is recomputed)
    assert(Date(kEnUS, 0, sun) == "12/6/2026" && Date(kEnUS, 2, sun) == "Sunday, December 06, 2026" && Time(kEnUS, 0, sun) == "1:05:09 PM");
    assert(Date(kEsES, 0, sun) == "06/12/2026" && Date(kEsES, 2, sun) == "domingo, 06 de diciembre de 2026" && Time(kEsES, 0, sun) == "13:05:09");
    assert(Date(kDeDE, 0, sun) == "06.12.2026" && Date(kDeDE, 2, sun) == "Sonntag, 6. Dezember 2026" && Time(kDeDE, 0, sun) == "13:05:09");
    assert(Date(kFrFR, 0, sun) == "06/12/2026" && Date(kFrFR, 2, sun) == "dimanche 6 décembre 2026" && Time(kFrFR, 0, sun) == "13:05:09");
    assert(Date(kJaJP, 0, sun) == "2026/12/06" && Date(kJaJP, 2, sun) == "2026年12月6日" && Time(kJaJP, 0, sun) == "13:05:09");
    assert(Date(kPtBR, 0, sun) == "06/12/2026" && Date(kPtBR, 2, sun) == "domingo, 6 de dezembro de 2026" && Time(kPtBR, 0, sun) == "13:05:09");
    // pictures, quoting, flags
    assert(Date(kEnUS, 0, sun, "ddd, MMM d yy 'of' yyyy") == "Sun, Dec 6 26 of 2026" && Date(kEnUS, 0, sun, "d 'o''clock'") == "6 o'clock");
    assert(Time(kEnUS, 0, sun, "hh:mm tt") == "01:05 PM" && Time(kEnUS, 0, sun, "H.m.s t") == "13.5.9 P");
    assert(Time(kEnUS, 2, sun) == "1:05 PM" && Time(kEnUS, 4, sun) == "1:05:09" && Time(kEnUS, 8, sun) == "13:05:09" && Time(kEnUS, 1, sun) == "1 PM");
    const SysTime midnight{2026, 1, 0, 1, 0, 0, 0, 0};
    assert(Time(kEnUS, 0, midnight) == "12:00:00 AM" && Date(kEsES, 2, midnight) == "jueves, 01 de enero de 2026");
    assert(Date(kEnUS, 8, sun) == "December, 2026"); // DATE_YEARMONTH
    // invalid date, invalid flags, picture + flags
    uint32_t err = 0;
    std::string out;
    SysTime bad = sun;
    bad.day = 31;
    bad.month = 11;
    assert(!nls::FormatDate(kEnUS, 0, bad, nullptr, out, err) && err == 87u);
    assert(!nls::FormatDate(kEnUS, 0x1000, sun, nullptr, out, err) && err == 1004u);
    const std::string pic = "d";
    assert(!nls::FormatDate(kEnUS, 1, sun, &pic, out, err) && err == 1004u);
    assert(!nls::FormatDate(0x1234, 0, sun, nullptr, out, err) && err == 87u);
    std::cout << "[test_x86_shims_locale] date and time formats OK\n";
}

void TestCollation() {
    constexpr uint32_t L = nls::kCstrLessThan, E = nls::kCstrEqual, G = nls::kCstrGreaterThan;
    // "á" sorts with "a", before "b", in every Latin locale; ordinal order would put it after "z".
    for (uint32_t lcid : {kEnUS, kEsES, kDeDE, kFrFR, kPtBR}) {
        assert(Cmp(lcid, 0, "á", "b") == L);
        assert(Cmp(lcid, 0, "a", "á") == L);
        assert(Cmp(lcid, 0, "á", "z") == L);
        assert(Cmp(lcid, 0, "b", "á") == G);
        assert(Cmp(lcid, 0, "abc", "abc") == E);
        assert(Cmp(lcid, 1, "ABC", "abc") == E); // NORM_IGNORECASE
        assert(Cmp(lcid, 0, "a", "A") == L);     // lower case first
        assert(Cmp(lcid, 2, "á", "a") == E);     // NORM_IGNORENONSPACE
        assert(Cmp(lcid, 0, "", "a") == L && Cmp(lcid, 0, "", "") == E);
    }
    assert(Cmp(kEsES, 0, "n", "ñ") == L && Cmp(kEsES, 0, "ñ", "o") == L);
    assert(Cmp(kSvSE, 0, "å", "z") == G && Cmp(kEnUS, 0, "å", "z") == L); // Swedish å comes after z
    assert(Cmp(kEnUS, 0, "co-op", "coo") == G && Cmp(kEnUS, 0x1000, "co-op", "coo") == L); // word sort ignores hyphens, string sort does not
    assert(Cmp(kEnUS, 0, "file2", "file10") == G);
    // Sort keys agree with the comparison.
    const char* words[] = {"a", "A", "á", "b", "B", "ñ", "n", "o", "z", "co-op", "coop", "abc", "abd", ""};
    for (uint32_t lcid : {kEnUS, kEsES, kSvSE}) {
        for (const char* x : words) {
            for (const char* y : words) {
                const std::vector<uint8_t> kx = nls::SortKey(lcid, 0, W(x)), ky = nls::SortKey(lcid, 0, W(y));
                const int m = std::memcmp(kx.data(), ky.data(), std::min(kx.size(), ky.size()));
                const int ord = m != 0 ? (m < 0 ? -1 : 1) : (kx.size() == ky.size() ? 0 : (kx.size() < ky.size() ? -1 : 1));
                const uint32_t c = Cmp(lcid, 0, x, y);
                // keys can only be "equal" where Compare breaks a tie on hyphens
                if (ord != 0) assert((ord < 0) == (c == L));
                if (c != E && ord == 0) assert(std::string(x).find('-') != std::string::npos || std::string(y).find('-') != std::string::npos);
            }
        }
    }
    uint32_t err = 0;
    assert(nls::Compare(kEnUS, 0x80000000u, W("a"), W("a"), err) == 0 && err == 1004u);
    assert(nls::Compare(0x1234, 0, W("a"), W("a"), err) == 0 && err == 87u);
    std::cout << "[test_x86_shims_locale] alphabetical order OK\n";
}

void TestCodePages() {
    std::u16string w;
    uint32_t err = 0;
    const uint8_t euro[] = {0x80, 0xE9, 0};
    assert(nls::MultiByteToUtf16(1252, 0, euro, 3, w, err) && w == std::u16string({u'€', u'é', u'\0'}));
    const uint8_t cafe[] = {'c', 'a', 'f', 0xC3, 0xA9};
    assert(nls::MultiByteToUtf16(65001, 0, cafe, 5, w, err) && w == u"café");
    const uint8_t bad[] = {'a', 0xFF, 'b', 0xC3};
    assert(nls::MultiByteToUtf16(65001, 0, bad, 4, w, err) && w == std::u16string({u'a', u'�', u'b', u'�'}));
    assert(!nls::MultiByteToUtf16(65001, 8, bad, 4, w, err) && err == 1113u);
    assert(!nls::MultiByteToUtf16(65001, 1, cafe, 5, w, err) && err == 1004u);   // MB_PRECOMPOSED is invalid for UTF-8
    assert(!nls::MultiByteToUtf16(99999, 0, cafe, 5, w, err) && err == 87u);
    assert(!nls::MultiByteToUtf16(1252, 0, cafe, 0, w, err) && err == 87u);
    const uint8_t sjis[] = {0x93, 0xFA, 0x96, 0x7B, 'A'}; // 日本A in cp932
    assert(nls::MultiByteToUtf16(932, 0, sjis, 5, w, err) && w == u"日本A");
    const uint8_t cyr[] = {0xCF, 0xF0, 0xE8}; // "При" in cp1251
    assert(nls::MultiByteToUtf16(1251, 0, cyr, 3, w, err) && w == u"При");
    assert(nls::MultiByteToUtf16(1252, 2, reinterpret_cast<const uint8_t*>("\xE9"), 1, w, err) && w == u"é"); // MB_COMPOSITE

    std::vector<uint8_t> b;
    bool used = false;
    assert(nls::Utf16ToMultiByte(1252, 0, u"€é", 2, nullptr, &used, b, err) && b == std::vector<uint8_t>({0x80, 0xE9}) && !used);
    assert(nls::Utf16ToMultiByte(1252, 0, u"Ā", 1, nullptr, &used, b, err) && b == std::vector<uint8_t>({'A'}) && !used); // best fit
    assert(nls::Utf16ToMultiByte(1252, 0x400, u"Ā", 1, nullptr, &used, b, err) && b == std::vector<uint8_t>({'?'}) && used);  // WC_NO_BEST_FIT_CHARS
    const uint8_t star = '*';
    assert(nls::Utf16ToMultiByte(1252, 0, u"中", 1, &star, &used, b, err) && b == std::vector<uint8_t>({'*'}) && used);
    assert(nls::Utf16ToMultiByte(65001, 0, u"€", 1, nullptr, nullptr, b, err) && b == std::vector<uint8_t>({0xE2, 0x82, 0xAC}));
    assert(nls::Utf16ToMultiByte(65001, 0, u"\U0001F600", 2, nullptr, nullptr, b, err) && b == std::vector<uint8_t>({0xF0, 0x9F, 0x98, 0x80}));
    assert(!nls::Utf16ToMultiByte(65001, 0, u"a", 1, &star, nullptr, b, err) && err == 87u); // UTF-8 takes no default char
    assert(!nls::Utf16ToMultiByte(65001, 4, u"a", 1, nullptr, nullptr, b, err) && err == 1004u);
    assert(nls::Utf16ToMultiByte(932, 0, u"日本", 2, nullptr, &used, b, err) && b == std::vector<uint8_t>({0x93, 0xFA, 0x96, 0x7B}) && !used);
    assert(nls::Utf16ToMultiByte(1252, 0, u"ab", -1, nullptr, nullptr, b, err) && b == std::vector<uint8_t>({'a', 'b', 0}));
    std::cout << "[test_x86_shims_locale] code pages OK\n";
}

// ---- guest program --------------------------------------------------------------------------

void W16(std::vector<uint8_t>& b, size_t off, uint16_t v) { b[off] = v & 0xFF; b[off + 1] = v >> 8; }
void W32(std::vector<uint8_t>& b, size_t off, uint32_t v) { W16(b, off, v & 0xFFFF); W16(b, off + 2, v >> 16); }

constexpr uint32_t kData = 0x00402000u, kIat = 0x00403200u, kCb = 0x00401800u;
constexpr size_t kDataOff = 0x1400, kCodeOff = 0x400;

struct Guest {
    std::vector<uint8_t> code;
    std::vector<std::string> imports;
    std::vector<uint8_t> file; // built at Finish
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> inits;

    uint32_t Import(const std::string& name) {
        auto it = std::find(imports.begin(), imports.end(), name);
        if (it == imports.end()) { imports.push_back(name); it = imports.end() - 1; }
        return kIat + 4u * static_cast<uint32_t>(it - imports.begin());
    }
    void Push(uint32_t v) { code.push_back(0x68); for (int i = 0; i < 4; ++i) code.push_back((v >> (8 * i)) & 0xFF); }
    void Store(uint32_t va) { code.push_back(0xA3); for (int i = 0; i < 4; ++i) code.push_back((va >> (8 * i)) & 0xFF); }
    // stdcall: arguments given first-to-last, pushed right-to-left; EAX saved at `result_va`.
    void Call(const std::string& name, std::initializer_list<uint32_t> args, uint32_t result_va) {
        std::vector<uint32_t> a(args);
        for (size_t i = a.size(); i-- > 0;) Push(a[i]);
        const uint32_t iat = Import(name);
        code.push_back(0xFF); code.push_back(0x15);
        for (int i = 0; i < 4; ++i) code.push_back((iat >> (8 * i)) & 0xFF);
        Store(result_va);
    }
    void Bytes(uint32_t va, const void* p, size_t n) {
        inits.push_back({va, std::vector<uint8_t>(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n)});
    }
    void Str(uint32_t va, const std::string& s) { Bytes(va, s.c_str(), s.size() + 1); }

    std::vector<uint8_t> Build() {
        std::vector<uint8_t> pe(0x2C00, 0);
        W16(pe, 0x00, 0x5A4D); W32(pe, 0x3C, 0x80); W32(pe, 0x80, 0x00004550); W16(pe, 0x84, 0x014C); W16(pe, 0x86, 3); W16(pe, 0x94, 0xE0);
        W16(pe, 0x98, 0x010B); W32(pe, 0x98 + 16, 0x1000); W32(pe, 0x98 + 28, 0x00400000); W32(pe, 0x98 + 56, 0x4000); W32(pe, 0x98 + 92, 16);
        W32(pe, 0x98 + 104, 0x3000); W32(pe, 0x98 + 108, 40);
        auto sec = [&](size_t idx, const char* name, uint32_t vsize, uint32_t va, uint32_t rsize, uint32_t roff, uint32_t ch) {
            const size_t off = 0x178 + idx * 40;
            std::memcpy(pe.data() + off, name, std::strlen(name));
            W32(pe, off + 8, vsize); W32(pe, off + 12, va); W32(pe, off + 16, rsize); W32(pe, off + 20, roff); W32(pe, off + 36, ch);
        };
        sec(0, ".text", 0x1000, 0x1000, 0x1000, 0x400, 0x60000020u);
        sec(1, ".data", 0x1000, 0x2000, 0x800, 0x1400, 0xC0000040u);
        sec(2, ".idata", 0x1000, 0x3000, 0x800, 0x1C00, 0xC0000040u);
        assert(code.size() + 3 < 0x800);
        std::memcpy(pe.data() + kCodeOff, code.data(), code.size());
        pe[kCodeOff + code.size()] = 0x31; pe[kCodeOff + code.size() + 1] = 0xC0; pe[kCodeOff + code.size() + 2] = 0xC3; // xor eax,eax; ret
        // the enumeration callback at 0x401800: store the first 8 chars of the string it receives, count calls
        static const uint8_t cb[] = {0x8B, 0x44, 0x24, 0x04,                         // mov eax,[esp+4]
                                     0x8B, 0x0D, 0x00, 0x20, 0x40, 0x00,             // mov ecx,[0x402000]   counter
                                     0x8B, 0x10,                                     // mov edx,[eax]
                                     0x89, 0x14, 0xCD, 0x80, 0x20, 0x40, 0x00,       // mov [0x402080+ecx*8],edx
                                     0x8B, 0x50, 0x04,                               // mov edx,[eax+4]
                                     0x89, 0x14, 0xCD, 0x84, 0x20, 0x40, 0x00,       // mov [0x402084+ecx*8],edx
                                     0x41,                                           // inc ecx
                                     0x89, 0x0D, 0x00, 0x20, 0x40, 0x00,             // mov [0x402000],ecx
                                     0xB8, 0x01, 0x00, 0x00, 0x00,                   // mov eax,1
                                     0xC2, 0x04, 0x00};                              // ret 4
        std::memcpy(pe.data() + kCodeOff + (kCb - 0x00401000), cb, sizeof(cb));
        // imports
        W32(pe, 0x1C00 + 0, 0x3100); W32(pe, 0x1C00 + 12, 0x3300); W32(pe, 0x1C00 + 16, 0x3200);
        std::memcpy(pe.data() + 0x1C00 + 0x300, "KERNEL32.dll", 13);
        uint32_t hint = 0x3400;
        for (size_t i = 0; i < imports.size(); ++i) {
            W32(pe, 0x1C00 + 0x100 + i * 4, hint); W32(pe, 0x1C00 + 0x200 + i * 4, hint);
            std::memcpy(pe.data() + 0x1C00 + (hint - 0x3000) + 2, imports[i].c_str(), imports[i].size() + 1);
            hint += static_cast<uint32_t>((2 + imports[i].size() + 1 + 1) & ~size_t{1});
        }
        for (const auto& [va, bytes] : inits) {
            assert(va >= kData && va - kData + bytes.size() <= 0x800);
            std::memcpy(pe.data() + kDataOff + (va - kData), bytes.data(), bytes.size());
        }
        return pe;
    }
};

struct Run {
    macky::X86HybridExecutor exec;
    bool ok = false;
    uint32_t Rd(uint32_t va) { uint32_t v = 0; const bool r = exec.ReadGuestU32(va, v); assert(r); return v; }
    std::string Str(uint32_t va) { return exec.ReadGuestCString(va, 256); }
};

std::unique_ptr<Run> Execute(Guest& g) {
    auto run = std::make_unique<Run>();
    macky::PeImage pe;
    const bool l = pe.LoadFromBytes(g.Build());
    assert(l);
    const bool lp = run->exec.LoadPe(pe);
    assert(lp);
    auto res = run->exec.RunFromEntry(500000);
    if (!res.halted_cleanly) std::cerr << "[test_x86_shims_locale] guest: " << res.error << "\n";
    assert(res.halted_cleanly);
    return run;
}

constexpr uint32_t kRes = kData + 0x08, kBuf = kData + 0x200, kBuf2 = kData + 0x580, kIn = kData + 0x400, kIn2 = kData + 0x480, kSt = kData + 0x500;

void TestGuestSuccessCalls() {
    Guest g;
    // enumeration: both flags valid, FALSE-stops are not exercised here (the callback always continues)
    g.Call("EnumSystemLocalesA", {kCb, 1}, kRes + 0);
    g.Call("GetLocaleInfoA", {kEsES, 0x0E, kBuf, 8}, kRes + 4);                // SDECIMAL "," -> 2
    g.Call("GetLocaleInfoA", {kEsES, 0x0E, 0, 0}, kRes + 8);                   // size query
    g.Call("GetLocaleInfoA", {kDeDE, 0x1001, kBuf + 0x20, 32}, kRes + 12);     // "German"
    g.Call("GetLocaleInfoA", {kEsES, 0x20000000 | 0x0D, kBuf + 0x40, 4}, kRes + 16); // IMEASURE as a number
    g.Call("GetLocaleInfoW", {kFrFR, 0x38, kBuf2, 32}, kRes + 20);             // "janvier" in UTF-16
    g.Call("GetLocaleInfoA", {kFrFR, 0x0F, kBuf + 0x60, 8}, kRes + 24);        // no-break space in cp1252 = 0xA0
    g.Call("GetLocaleInfoA", {kJaJP, 0x28, kBuf + 0x80, 16}, kRes + 28);       // "午前" in cp932 (4 bytes + NUL)
    g.Str(kIn, "\xE1");                                                        // "á" in cp1252
    g.Str(kIn2, "b");
    g.Call("CompareStringA", {kEsES, 0, kIn, 0xFFFFFFFFu, kIn2, 0xFFFFFFFFu}, kRes + 32); // CSTR_LESS_THAN
    g.Call("CompareStringA", {kEnUS, 0, kIn2, 1, kIn, 1}, kRes + 36);                      // CSTR_GREATER_THAN
    g.Call("CompareStringA", {kEnUS, 1, kIn2, 1, kIn2, 0xFFFFFFFFu}, kRes + 40);           // equal
    const uint16_t sys[8] = {2026, 12, 0, 6, 13, 5, 9, 0};
    g.Bytes(kSt, sys, sizeof(sys));
    g.Call("GetDateFormatA", {kDeDE, 2, kSt, 0, kBuf + 0xA0, 64}, kRes + 44);   // "Sonntag, 6. Dezember 2026"
    g.Call("GetTimeFormatA", {kEnUS, 0, kSt, 0, kBuf + 0x100, 32}, kRes + 48);   // "1:05:09 PM"
    g.Str(kIn + 0x20, "d MMM");
    g.Call("GetDateFormatA", {kFrFR, 0, kSt, kIn + 0x20, kBuf + 0x140, 32}, kRes + 52); // "6 déc." with cp1252 é
    g.Str(kIn + 0x30, "caf\xC3\xA9");
    g.Call("MultiByteToWideChar", {65001, 0, kIn + 0x30, 0xFFFFFFFFu, kBuf2 + 0x80, 16}, kRes + 56); // 5 with NUL
    g.Call("MultiByteToWideChar", {65001, 0, kIn + 0x30, 0xFFFFFFFFu, 0, 0}, kRes + 60);              // size query
    g.Call("IsValidLocale", {kEsES, 1}, kRes + 64);
    g.Call("IsValidLocale", {0x1234, 1}, kRes + 68);
    g.Call("IsValidCodePage", {1252}, kRes + 72);
    g.Call("IsValidCodePage", {55555}, kRes + 76);
    g.Str(kIn + 0x40, "Ab1 \xE1");
    g.Call("GetStringTypeA", {kEnUS, 1, kIn + 0x40, 5, kBuf2 + 0xC0}, kRes + 80);  // C1 types of 'A','b','1',' ','á'
    g.Str(kIn + 0x50, "hello \xE9");
    g.Call("LCMapStringA", {kEnUS, 0x200, kIn + 0x50, 0xFFFFFFFFu, kBuf + 0x180, 32}, kRes + 84); // "HELLO É" in cp1252
    const uint16_t wtxt[4] = {'a', 0x00E9, 'Z', 0};
    g.Bytes(kIn + 0x60, wtxt, sizeof(wtxt));
    g.Call("LCMapStringW", {kEnUS, 0x100, kIn + 0x60, 4, kBuf2 + 0xE0, 4}, kRes + 88);  // lower case: "aéz"
    g.Call("WideCharToMultiByte", {65001, 0, kIn + 0x60, 3, kBuf + 0x1C0, 16, 0, 0}, kRes + 92); // a, C3 A9, z -> 4 bytes
    g.Call("EnumSystemLocalesW", {kCb, 1}, kRes + 96); // appends to the same list, in UTF-16
    auto run = Execute(g);
    Run& r = *run;
    assert(r.Rd(kRes + 0) == 1u && r.Rd(kRes + 96) == 1u && r.Rd(kData) == 44u);
    char16_t wide[4]{};
    assert(r.exec.ReadGuestBytes(kData + 0x80 + 22 * 8, wide, sizeof(wide)) && std::u16string(wide, 4) == u"0000");
    // first and a middle entry of the enumeration, lower-case 8-digit hex
    auto entry = [&](uint32_t i) { char b[9]{}; r.exec.ReadGuestBytes(kData + 0x80 + i * 8, b, 8); return std::string(b); };
    assert(entry(0) == "00000404" && entry(5) == "0000040a" && entry(21) == "00000816");
    assert(r.Rd(kRes + 4) == 2u && r.Str(kBuf) == ",");
    assert(r.Rd(kRes + 8) == 2u);
    assert(r.Rd(kRes + 12) == 7u && r.Str(kBuf + 0x20) == "German");
    assert(r.Rd(kRes + 16) == 4u && r.Rd(kBuf + 0x40) == 0u); // metric = 0
    uint16_t jan[8]{};
    assert(r.exec.ReadGuestBytes(kBuf2, jan, sizeof(jan)) && r.Rd(kRes + 20) == 8u && jan[0] == 'j' && jan[6] == 'r' && jan[7] == 0);
    assert(r.Rd(kRes + 24) == 2u && r.Str(kBuf + 0x60) == "\xA0");
    uint8_t am[5]{};
    assert(r.Rd(kRes + 28) == 5u && r.exec.ReadGuestBytes(kBuf + 0x80, am, 5) && am[0] == 0x8C && am[1] == 0xDF && am[2] == 0x91 && am[3] == 0x4F && am[4] == 0);
    assert(r.Rd(kRes + 32) == 1u && r.Rd(kRes + 36) == 3u && r.Rd(kRes + 40) == 2u);
    assert(r.Str(kBuf + 0xA0) == "Sonntag, 6. Dezember 2026" && r.Rd(kRes + 44) == 26u);
    assert(r.Str(kBuf + 0x100) == "1:05:09 PM" && r.Rd(kRes + 48) == 11u);
    assert(r.Str(kBuf + 0x140) == "6 d\xE9" "c." && r.Rd(kRes + 52) == 7u);
    uint16_t cafe[5]{};
    assert(r.Rd(kRes + 56) == 5u && r.exec.ReadGuestBytes(kBuf2 + 0x80, cafe, sizeof(cafe)) && cafe[3] == 0x00E9 && cafe[4] == 0);
    assert(r.Rd(kRes + 60) == 5u);
    assert(r.Rd(kRes + 64) == 1u && r.Rd(kRes + 68) == 0u && r.Rd(kRes + 72) == 1u && r.Rd(kRes + 76) == 0u);
    uint16_t ty[5]{};
    assert(r.Rd(kRes + 80) == 1u && r.exec.ReadGuestBytes(kBuf2 + 0xC0, ty, sizeof(ty)));
    assert(ty[0] == 0x181 && ty[1] == 0x182 && ty[2] == 0x84 && ty[3] == 0x48 && ty[4] == 0x102);
    assert(r.Str(kBuf + 0x180) == "HELLO \xC9" && r.Rd(kRes + 84) == 8u);
    uint16_t lo[3]{};
    assert(r.Rd(kRes + 88) == 4u && r.exec.ReadGuestBytes(kBuf2 + 0xE0, lo, sizeof(lo)) && lo[0] == 'a' && lo[1] == 0x00E9 && lo[2] == 'z');
    assert(r.Rd(kRes + 92) == 4u && r.Str(kBuf + 0x1C0) == "a\xC3\xA9" "Z");
    std::cout << "[test_x86_shims_locale] calls from the guest OK\n";
}

// One failing call per program: the guest's last error is a single global.
uint32_t FailingCall(const std::string& name, std::initializer_list<uint32_t> args, bool with_text = false, uint32_t* result = nullptr) {
    Guest g;
    if (with_text) {
        g.Str(kIn, "caf\xC3\xA9");
        g.Str(kIn2, "a");
    }
    g.Call(name, args, kRes);
    auto run = Execute(g);
    if (result) *result = run->Rd(kRes);
    return macky::GetLastError();
}

void TestGuestErrors() {
    uint32_t r = 0xFFFF;
    macky::SetLastError(0);
    assert(FailingCall("GetLocaleInfoA", {kEsES, 0x0E, kBuf, 1}, false, &r) == 122u && r == 0u);       // buffer too small
    macky::SetLastError(0);
    assert(FailingCall("GetLocaleInfoA", {kEsES, 0x7777, kBuf, 16}, false, &r) == 1004u && r == 0u);   // unknown LCTYPE
    macky::SetLastError(0);
    assert(FailingCall("GetLocaleInfoA", {0x1234, 0x0E, kBuf, 16}, false, &r) == 87u && r == 0u);      // unknown LCID
    macky::SetLastError(0);
    assert(FailingCall("MultiByteToWideChar", {65001, 0, kIn, 0xFFFFFFFFu, kBuf2, 3}, true, &r) == 122u && r == 0u); // short buffer
    macky::SetLastError(0);
    assert(FailingCall("MultiByteToWideChar", {1252, 0, kIn, 0, kBuf2, 3}, true, &r) == 87u && r == 0u);             // cb = 0
    macky::SetLastError(0);
    assert(FailingCall("WideCharToMultiByte", {65001, 0, kIn, 0xFFFFFFFFu, kBuf, 2, 0, 0}, true, &r) == 122u && r == 0u); // short buffer
    macky::SetLastError(0);
    assert(FailingCall("CompareStringA", {kEnUS, 0x80000000u, kIn2, 1, kIn2, 1}, true, &r) == 1004u && r == 0u);      // invalid flags
    macky::SetLastError(0);
    assert(FailingCall("CompareStringA", {kEnUS, 0, 0, 1, kIn2, 1}, true, &r) == 87u && r == 0u);                      // NULL string
    macky::SetLastError(0);
    assert(FailingCall("IsValidLocale", {kEnUS, 0}, false, &r) == 1004u && r == 0u);
    macky::SetLastError(0);
    assert(FailingCall("EnumSystemLocalesA", {0, 1}, false, &r) == 87u && r == 0u);
    macky::SetLastError(0);
    assert(FailingCall("LCMapStringA", {kEnUS, 0, kIn2, 1, kBuf, 8}, true, &r) == 1004u && r == 0u);                   // no mapping flag
    macky::SetLastError(0);
    assert(FailingCall("GetDateFormatA", {kEnUS, 0, 0, 0, kBuf, 2}, false, &r) == 122u && r == 0u);                    // "dd/mm/yyyy" does not fit in 2
    std::cout << "[test_x86_shims_locale] errors and edge cases OK\n";
}

// GetACP / GetOEMCP / locale names / GetLocaleInfoEx / CP_ACP follow macky::SetGuestLcid through the real imports; with the
// default LCID (0x0409) every answer is what the executor always gave (1252, 437, en-US). GetVersionExW reads the common helper.
void TestGuestFollowsGuestLcid() {
    struct Case { uint32_t lcid; const char16_t* name; uint32_t acp, oem; const char16_t* eng_lang; uint16_t ch_e4; };
    const Case cases[] = {
        {0x0409, u"en-US", 1252, 437, u"English", 0x00E4},  // default: unchanged
        {0x0C0A, u"es-ES", 1252, 850, u"Spanish", 0x00E4},  // es-ES (modern sort id; the x86 table row is 0x040a)
        {0x0419, u"ru-RU", 1251, 866, u"Russian", 0x0434},  // cp1251: byte 0xE4 is Cyrillic "d"
    };
    for (const Case& c : cases) {
        macky::SetGuestLcid(c.lcid);
        Guest g;
        const uint32_t k_lang = kBuf + 0xA0, k_ch = kBuf + 0xE0, k_name = kBuf + 0x40, k_num = kBuf + 0x80;
        g.Bytes(kIn, c.name, 2 * (std::char_traits<char16_t>::length(c.name) + 1));
        g.Str(kIn2, "\xE4");
        g.Call("GetACP", {}, kRes + 0);
        g.Call("GetOEMCP", {}, kRes + 4);
        g.Call("GetUserDefaultLocaleName", {kBuf, 16}, kRes + 8);
        g.Call("LCIDToLocaleName", {c.lcid, k_name, 16, 0}, kRes + 12);
        g.Call("LocaleNameToLCID", {kIn, 0}, kRes + 16);
        g.Call("GetLocaleInfoEx", {kIn, 0x20000000u | 0x1004u, k_num, 2}, kRes + 20);
        g.Call("GetLocaleInfoEx", {0, 0x1001, k_lang, 32}, kRes + 24);
        g.Call("MultiByteToWideChar", {0, 0, kIn2, 1, k_ch, 2}, kRes + 28);
        g.Call("GetLocaleInfoA", {0x0409, 0x0B, kBuf + 0x100, 8}, kRes + 32); // explicit LCID keeps its own row (en-US OEM)
        auto run = Execute(g);
        assert(run->Rd(kRes + 0) == c.acp && run->Rd(kRes + 4) == c.oem);
        const uint32_t n = static_cast<uint32_t>(std::char_traits<char16_t>::length(c.name)) + 1;
        char16_t got[16] = {};
        assert(run->Rd(kRes + 8) == n && run->exec.ReadGuestBytes(kBuf, got, 2 * n) && std::u16string(got) == c.name);
        std::memset(got, 0, sizeof(got));
        assert(run->Rd(kRes + 12) == n && run->exec.ReadGuestBytes(k_name, got, 2 * n) && std::u16string(got) == c.name);
        const macky::locale_data::LocaleId* id = macky::locale_data::FindByLcid(c.lcid);
        assert(id && run->Rd(kRes + 16) == id->lcid);
        assert(run->Rd(kRes + 20) == 2u && (run->Rd(k_num) & 0xFFFFu) == c.acp);
        char16_t lang[32] = {};
        assert(run->exec.ReadGuestBytes(k_lang, lang, sizeof(lang)) && std::u16string(lang) == c.eng_lang);
        uint16_t ch = 0;
        assert(run->Rd(kRes + 28) == 1u && run->exec.ReadGuestBytes(k_ch, &ch, 2) && ch == c.ch_e4); // CP_ACP follows GetACP
        assert(run->Rd(kRes + 32) == 4u && run->Str(kBuf + 0x100) == "437");
    }
    macky::SetGuestLcid(macky::kDefaultGuestLcid);

    // An unknown locale name fails like Windows (0 + ERROR_INVALID_PARAMETER), not as en-US.
    {
        Guest g;
        g.Bytes(kIn, u"xx-YY", 12);
        g.Call("LocaleNameToLCID", {kIn, 0}, kRes + 0);
        macky::SetLastError(0);
        auto run = Execute(g);
        assert(run->Rd(kRes + 0) == 0u);
    }

    // GetVersionExW / GetVersion equal DefaultWindowsOsVersion(x86), unchanged: 6.1.7601.
    const macky::WindowsOsVersion os = macky::DefaultWindowsOsVersion(macky::WindowsGuestArch::X86);
    assert(os.major == 6 && os.minor == 1 && os.build == 7601);
    Guest g;
    const uint32_t sz = 276; // OSVERSIONINFOW
    g.Bytes(kBuf2, &sz, 4);
    g.Call("GetVersionExW", {kBuf2}, kRes + 0);
    g.Call("GetVersion", {}, kRes + 4);
    auto run = Execute(g);
    assert(run->Rd(kRes + 0) == 1u);
    assert(run->Rd(kBuf2 + 4) == os.major && run->Rd(kBuf2 + 8) == os.minor && run->Rd(kBuf2 + 12) == os.build && run->Rd(kBuf2 + 16) == 2u);
    assert(run->Rd(kRes + 4) == 0x1DB10106u);
    std::cout << "[test_x86_shims_locale] GetACP, locale names and GetLocaleInfoEx follow SetGuestLcid (0x0409 / 0x0C0A / 0x0419) OK\n";
}

// GetCPInfo reports the lead bytes of a DBCS guest page (the CRT's mbctype and Sims 2's typed text count bytes with
// them), IsDBCSLeadByte(Ex) agree, and GetKeyboardLayout carries the guest language over the US device layout.
void TestGuestCodePageInfo() {
    struct Case { uint32_t lcid, hkl, max; uint8_t lead[4]; uint32_t lead82; };
    const Case cases[] = {
        {0x0409, 0x04090409u, 1, {0, 0, 0, 0}, 0},             // en-US: unchanged layout, SBCS
        {0x0411, 0x04090411u, 2, {0x81, 0x9F, 0xE0, 0xFC}, 1}, // ja-JP: cp932
        {0x0412, 0x04090412u, 2, {0x81, 0xFE, 0, 0}, 1},       // ko-KR: cp949
        {0x0419, 0x04090419u, 1, {0, 0, 0, 0}, 0},             // ru-RU: cp1251, SBCS
    };
    for (const Case& c : cases) {
        macky::SetGuestLcid(c.lcid);
        Guest g;
        g.Call("GetCPInfo", {0, kBuf}, kRes + 0);              // CP_ACP
        g.Call("IsDBCSLeadByte", {0x82}, kRes + 4);
        g.Call("IsDBCSLeadByteEx", {932, 0x82}, kRes + 8);
        g.Call("IsDBCSLeadByteEx", {932, 0xA0}, kRes + 12);    // half-width katakana: single byte
        g.Call("GetKeyboardLayout", {0}, kRes + 16);
        g.Call("GetCPInfo", {1252, kBuf + 0x40}, kRes + 20);
        g.Call("GetCPInfo", {12345, kBuf + 0x80}, kRes + 24);  // unknown page
        auto run = Execute(g);
        assert(run->Rd(kRes + 0) == 1u && run->Rd(kBuf) == c.max);
        uint8_t info[20] = {};
        assert(run->exec.ReadGuestBytes(kBuf, info, sizeof(info)));
        assert(info[4] == '?' && info[5] == 0);
        assert(std::memcmp(info + 6, c.lead, 4) == 0 && info[10] == 0);
        assert(run->Rd(kRes + 4) == c.lead82);
        assert(run->Rd(kRes + 8) == 1u && run->Rd(kRes + 12) == 0u);
        assert(run->Rd(kRes + 16) == c.hkl);
        assert(run->Rd(kRes + 20) == 1u && run->Rd(kBuf + 0x40) == 1u);
        assert(run->Rd(kRes + 24) == 0u);
    }
    macky::SetGuestLcid(macky::kDefaultGuestLcid);
    std::cout << "[test_x86_shims_locale] GetCPInfo, IsDBCSLeadByte(Ex) y GetKeyboardLayout siguen SetGuestLcid OK\n";
}

} // namespace

// The x86 NLS table and the identity table shared with x64 must agree on code pages and primary language.
static void TestSharedLocaleData() {
    for (uint32_t lcid : macky::nls::SupportedLcids()) {
        const macky::locale_data::LocaleId* id = macky::locale_data::FindByLcid(lcid);
        if (!id) id = macky::locale_data::FindByLcidOrLanguage(lcid);
        assert(id != nullptr);
        assert(macky::nls::AnsiCodePage(lcid) == id->acp);
        assert((id->lcid & 0x3FFu) == (lcid & 0x3FFu));
    }
}

int main() {
    TestSharedLocaleData();
    TestLocaleValues();
    TestDateTimeFormats();
    TestCollation();
    TestCodePages();
    TestGuestSuccessCalls();
    TestGuestErrors();
    TestGuestFollowsGuestLcid();
    TestGuestCodePageInfo();
    std::cout << "[test_x86_shims_locale] OK\n";
    return 0;
}
