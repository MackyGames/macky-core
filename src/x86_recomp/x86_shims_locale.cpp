// NLS shims of KERNEL32 (see x86_shims_locale.hpp). The guest is the Sims 2 CRT: at start it calls
// setlocale(LC_ALL, "") which walks EnumSystemLocalesA and GetLocaleInfoA to find the language,
// then reads separators, month/day names and formats; strcoll/strxfrm/ctype go through
// CompareString*, LCMapString* and GetStringType*.
//
// Collation: ICU's collator from libicucore (the engine CoreFoundation's
// CFStringCompareWithOptionsAndLocale uses underneath). It is called directly, with its own
// prototypes below, because the SDK ships no ucol.h and CF cannot produce sort keys: with the
// same collator behind CompareString and LCMAP_SORTKEY both agree by construction.

#include "x86_shims_locale.hpp"

#include "macky/win32_locale_data.hpp"

#include "x86_com.hpp"

#include "macky/win32_keyboard.hpp"
#include "macky/win32_system.hpp"
#include "macky/win32_vfs.hpp"

#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <tuple>

extern "C" {
struct UCollator;
UCollator* ucol_open(const char* locale, int* status);
int ucol_strcoll(const UCollator*, const char16_t*, int32_t, const char16_t*, int32_t);
int32_t ucol_getSortKey(const UCollator*, const char16_t*, int32_t, uint8_t*, int32_t);
void ucol_setAttribute(UCollator*, int attr, int value, int* status);
int32_t u_toupper(int32_t c);
int32_t u_tolower(int32_t c);
}

namespace macky {
namespace nls {

namespace {

constexpr uint32_t kErrInvalidParameter = 87u;
constexpr uint32_t kErrInsufficientBuffer = 122u;
constexpr uint32_t kErrInvalidFlags = 1004u;
constexpr uint32_t kErrNoUnicodeTranslation = 1113u;

#include "x86_shims_locale_data.inc"

const Row* FindRow(uint32_t lcid) {
    for (const Row& r : kRows) {
        if (r.lcid == lcid) return &r;
    }
    return nullptr;
}

// ANSI / OEM code page of a row: one source, macky::locale_data (the table x64 reads too).
uint32_t RowAcp(const Row& r) {
    const locale_data::LocaleId* id = locale_data::FindByLcidOrLanguage(r.lcid);
    return id ? id->acp : 1252u;
}
uint32_t RowOemcp(const Row& r) {
    const locale_data::LocaleId* id = locale_data::FindByLcidOrLanguage(r.lcid);
    return id ? id->oemcp : 437u;
}

std::vector<std::string_view> Split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    size_t pos = 0;
    for (;;) {
        const size_t i = s.find(sep, pos);
        if (i == std::string_view::npos) { out.push_back(s.substr(pos)); break; }
        out.push_back(s.substr(pos, i - pos));
        pos = i + 1;
    }
    return out;
}

std::string Fmt(const char* f, unsigned v) {
    char b[32];
    std::snprintf(b, sizeof(b), f, v);
    return b;
}

// ---- CoreFoundation helpers --------------------------------------------------------------------

struct CfStr {
    CFStringRef s = nullptr;
    CfStr() = default;
    explicit CfStr(CFStringRef r) : s(r) {}
    CfStr(const CfStr&) = delete;
    CfStr& operator=(const CfStr&) = delete;
    ~CfStr() { if (s) CFRelease(s); }
};

std::u16string ToU16(CFStringRef s) {
    const CFIndex n = CFStringGetLength(s);
    std::u16string out(static_cast<size_t>(n), u'\0');
    if (n) CFStringGetCharacters(s, CFRangeMake(0, n), reinterpret_cast<UniChar*>(&out[0]));
    return out;
}

CfStr FromU16(const std::u16string& s) {
    return CfStr(CFStringCreateWithCharacters(kCFAllocatorDefault, reinterpret_cast<const UniChar*>(s.data()), static_cast<CFIndex>(s.size())));
}

std::u16string FoldWith(const std::u16string& s, CFStringCompareFlags flags) {
    CfStr src = FromU16(s);
    CFMutableStringRef m = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, src.s);
    CFStringFold(m, flags, nullptr);
    std::u16string out = ToU16(m);
    CFRelease(m);
    return out;
}

std::u16string KanaToHiragana(const std::u16string& s) {
    CfStr src = FromU16(s);
    CFMutableStringRef m = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, src.s);
    CFStringTransform(m, nullptr, kCFStringTransformHiraganaKatakana, true); // katakana -> hiragana
    std::u16string out = ToU16(m);
    CFRelease(m);
    return out;
}

std::u16string Transform(const std::u16string& s, CFStringRef transform, bool reverse) {
    CfStr src = FromU16(s);
    CFMutableStringRef m = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, src.s);
    CFStringTransform(m, nullptr, transform, reverse);
    std::u16string out = ToU16(m);
    CFRelease(m);
    return out;
}

std::u16string FromUtf8(std::string_view s) {
    CfStr c(CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(s.data()), static_cast<CFIndex>(s.size()), kCFStringEncodingUTF8, false));
    return c.s ? ToU16(c.s) : std::u16string();
}

std::string ToUtf8(const std::u16string& s) {
    CfStr c = FromU16(s);
    if (!c.s) return {};
    CFIndex need = 0;
    CFStringGetBytes(c.s, CFRangeMake(0, CFStringGetLength(c.s)), kCFStringEncodingUTF8, '?', false, nullptr, 0, &need);
    std::string out(static_cast<size_t>(need), '\0');
    if (need) CFStringGetBytes(c.s, CFRangeMake(0, CFStringGetLength(c.s)), kCFStringEncodingUTF8, '?', false, reinterpret_cast<UInt8*>(&out[0]), need, nullptr);
    return out;
}

// ---- Code pages --------------------------------------------------------------------------------

enum class CpKind { kInvalid, k1252, kUtf8, kLatin1, kAscii, kCf };
struct CpInfo {
    CpKind kind = CpKind::kInvalid;
    CFStringEncoding enc = kCFStringEncodingInvalidId;
    bool dbcs = false;
};

CpInfo LookupCp(uint32_t cp) {
    switch (cp) {
        case 0u: case 3u: cp = nls::AnsiCodePage(0u); if (cp == 1252u) return {CpKind::k1252, kCFStringEncodingInvalidId, false}; break; // CP_ACP / CP_THREAD_ACP: GetACP of the guest language
        case 1u: cp = nls::OemCodePage(0u); break;                                                // CP_OEMCP: GetOEMCP of the guest language
        case 1252u: return {CpKind::k1252, kCFStringEncodingInvalidId, false};
        case 2u: cp = 10000u; break;                                                              // CP_MACCP
        case 65001u: return {CpKind::kUtf8, kCFStringEncodingInvalidId, false};
        case 20127u: return {CpKind::kAscii, kCFStringEncodingInvalidId, false};
        case 28591u: return {CpKind::kLatin1, kCFStringEncodingInvalidId, false};
        default: break;
    }
    static const struct { uint32_t cp; const char* iana; } kIana[] = {
        {28592, "ISO-8859-2"}, {28593, "ISO-8859-3"}, {28594, "ISO-8859-4"}, {28595, "ISO-8859-5"}, {28596, "ISO-8859-6"},
        {28597, "ISO-8859-7"}, {28598, "ISO-8859-8"}, {28599, "ISO-8859-9"}, {28603, "ISO-8859-13"}, {28605, "ISO-8859-15"},
        {20866, "KOI8-R"},     {21866, "KOI8-U"},
    };
    for (const auto& e : kIana) {
        if (e.cp != cp) continue;
        CfStr n(CFStringCreateWithCString(kCFAllocatorDefault, e.iana, kCFStringEncodingASCII));
        const CFStringEncoding enc = CFStringConvertIANACharSetNameToEncoding(n.s);
        if (enc == kCFStringEncodingInvalidId) return {};
        return {CpKind::kCf, enc, false};
    }
    static const uint32_t kWin[] = {437, 737, 775, 850, 852, 855, 857, 858, 860, 861, 862, 863, 864, 865, 866, 869, 874, 932, 936, 949, 950,
                                    1250, 1251, 1253, 1254, 1255, 1256, 1257, 1258, 10000};
    for (uint32_t w : kWin) {
        if (w != cp) continue;
        const CFStringEncoding enc = CFStringConvertWindowsCodepageToEncoding(cp);
        if (enc == kCFStringEncodingInvalidId) return {};
        return {CpKind::kCf, enc, cp == 932 || cp == 936 || cp == 949 || cp == 950};
    }
    return {};
}

// UTF-8 -> UTF-16 with Windows (Vista+) behavior: an invalid sequence becomes U+FFFD, or fails
// with MB_ERR_INVALID_CHARS.
bool DecodeUtf8(const uint8_t* s, size_t n, bool strict, std::u16string& out) {
    size_t i = 0;
    while (i < n) {
        const uint8_t b = s[i];
        if (b < 0x80) { out.push_back(b); ++i; continue; }
        uint32_t cpnt = 0;
        size_t len = 0;
        uint32_t min = 0;
        if (b >= 0xC2 && b <= 0xDF) { len = 2; cpnt = b & 0x1Fu; min = 0x80; }
        else if (b >= 0xE0 && b <= 0xEF) { len = 3; cpnt = b & 0x0Fu; min = 0x800; }
        else if (b >= 0xF0 && b <= 0xF4) { len = 4; cpnt = b & 0x07u; min = 0x10000; }
        bool ok = len != 0;
        size_t used = 1;
        if (ok) {
            for (size_t k = 1; k < len; ++k) {
                if (i + k >= n || (s[i + k] & 0xC0) != 0x80) { ok = false; break; }
                cpnt = (cpnt << 6) | (s[i + k] & 0x3Fu);
                used = k + 1;
            }
        }
        if (ok && (cpnt < min || cpnt > 0x10FFFF || (cpnt >= 0xD800 && cpnt <= 0xDFFF))) ok = false;
        if (!ok) {
            if (strict) return false;
            out.push_back(0xFFFD);
            i += used;
            continue;
        }
        if (cpnt >= 0x10000) {
            cpnt -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cpnt >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cpnt & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cpnt));
        }
        i += len;
    }
    return true;
}

void EncodeUtf8(const char16_t* s, size_t n, std::vector<uint8_t>& out, bool strict, bool& bad) {
    for (size_t i = 0; i < n; ++i) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        } else if (c >= 0xD800 && c <= 0xDFFF) {
            bad = true;
            if (strict) return;
            c = 0xFFFD;
        }
        if (c < 0x80) out.push_back(static_cast<uint8_t>(c));
        else if (c < 0x800) { out.push_back(static_cast<uint8_t>(0xC0 | (c >> 6))); out.push_back(static_cast<uint8_t>(0x80 | (c & 0x3F))); }
        else if (c < 0x10000) {
            out.push_back(static_cast<uint8_t>(0xE0 | (c >> 12)));
            out.push_back(static_cast<uint8_t>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<uint8_t>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<uint8_t>(0xF0 | (c >> 18)));
            out.push_back(static_cast<uint8_t>(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(static_cast<uint8_t>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<uint8_t>(0x80 | (c & 0x3F)));
        }
    }
}

// One multi-byte character of a CoreFoundation code page; returns bytes used (0 = invalid).
size_t DecodeCfChar(const CpInfo& info, const uint8_t* s, size_t n, std::u16string& out) {
    for (size_t len = 1; len <= std::min<size_t>(n, 2); ++len) {
        CfStr c(CFStringCreateWithBytes(kCFAllocatorDefault, s, static_cast<CFIndex>(len), info.enc, false));
        if (c.s && CFStringGetLength(c.s) >= 1) {
            out += ToU16(c.s);
            return len;
        }
    }
    return 0;
}

bool Dbcs932LeadByte(uint8_t b) { return (b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xFC); }

} // namespace

bool IsValidCodePage(uint32_t cp) {
    if (cp == 0 || cp == 1 || cp == 2 || cp == 3) return false; // symbolic ids are not code pages for IsValidCodePage
    return LookupCp(cp).kind != CpKind::kInvalid;
}

bool CodePageInfo(uint32_t cp, uint32_t& max_char_size, uint8_t lead[12]) {
    switch (cp) { // CP_ACP / CP_THREAD_ACP, CP_OEMCP, CP_MACCP: the guest language's pages
        case 0u: case 3u: cp = AnsiCodePage(0u); break;
        case 1u: cp = OemCodePage(0u); break;
        case 2u: cp = 10000u; break;
        default: break;
    }
    if (LookupCp(cp).kind == CpKind::kInvalid) return false;
    std::memset(lead, 0, 12);
    max_char_size = 1u;
    switch (cp) { // LeadByte ranges as Windows reports them (pairs, zero-terminated)
        case 932u: max_char_size = 2u; lead[0] = 0x81; lead[1] = 0x9F; lead[2] = 0xE0; lead[3] = 0xFC; break;
        case 936u: case 949u: case 950u: max_char_size = 2u; lead[0] = 0x81; lead[1] = 0xFE; break;
        case 65001u: max_char_size = 4u; break;
        default: break;
    }
    return true;
}

bool IsDbcsLeadByte(uint32_t cp, uint8_t b) {
    uint32_t max = 0;
    uint8_t lead[12];
    if (!CodePageInfo(cp, max, lead) || max != 2u) return false;
    for (int i = 0; i + 1 < 12 && lead[i]; i += 2)
        if (b >= lead[i] && b <= lead[i + 1]) return true;
    return false;
}

bool MultiByteToUtf16(uint32_t cp, uint32_t flags, const uint8_t* src, int32_t cb, std::u16string& out, uint32_t& error) {
    out.clear();
    const CpInfo info = LookupCp(cp);
    if (info.kind == CpKind::kInvalid) { error = kErrInvalidParameter; return false; }
    if (!src || cb == 0 || cb < -1) { error = kErrInvalidParameter; return false; }
    const bool utf8 = info.kind == CpKind::kUtf8;
    if (utf8 ? (flags & ~8u) != 0 : ((flags & ~0xFu) != 0 || (flags & 3u) == 3u)) { error = kErrInvalidFlags; return false; }
    size_t n = 0;
    if (cb == -1) {
        while (src[n] != 0) ++n;
        ++n; // the terminator is converted too
    } else {
        n = static_cast<size_t>(cb);
    }
    const bool strict = (flags & 8u) != 0;
    switch (info.kind) {
        case CpKind::k1252:
            for (size_t i = 0; i < n; ++i) out.push_back(win32kbd::Cp1252ToUtf16(src[i]));
            break;
        case CpKind::kLatin1:
            for (size_t i = 0; i < n; ++i) out.push_back(src[i]);
            break;
        case CpKind::kAscii:
            for (size_t i = 0; i < n; ++i) {
                if (src[i] >= 0x80) {
                    if (strict) { error = kErrNoUnicodeTranslation; return false; }
                    out.push_back(0xFFFD);
                } else {
                    out.push_back(src[i]);
                }
            }
            break;
        case CpKind::kUtf8:
            if (!DecodeUtf8(src, n, strict, out)) { error = kErrNoUnicodeTranslation; return false; }
            break;
        case CpKind::kCf: {
            for (size_t i = 0; i < n;) {
                if (src[i] < 0x80) { out.push_back(src[i]); ++i; continue; }
                const size_t used = DecodeCfChar(info, src + i, n - i, out);
                if (used == 0) {
                    if (strict) { error = kErrNoUnicodeTranslation; return false; }
                    out.push_back(info.dbcs ? 0x30FB : 0x003F); // default character of the page
                    i += (info.dbcs && Dbcs932LeadByte(src[i]) && cp == 932 && i + 1 < n) ? 2 : 1;
                } else {
                    i += used;
                }
            }
            break;
        }
        default: break;
    }
    if (flags & 2u) { // MB_COMPOSITE
        const bool had_nul = cb == -1;
        if (had_nul && !out.empty()) out.pop_back();
        CfStr c = FromU16(out);
        CFMutableStringRef m = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, c.s);
        CFStringNormalize(m, kCFStringNormalizationFormD);
        out = ToU16(m);
        CFRelease(m);
        if (had_nul) out.push_back(u'\0');
    }
    return true;
}

namespace {

// Best fit for the ANSI page: a base letter plus combining marks becomes the letter (Windows'
// bestfit1252: U+0100 -> 'A').
bool BestFitCp1252(char16_t ch, uint8_t& out) {
    if (ch < 0x100) return false;
    char16_t buf[1] = {ch};
    CfStr c(CFStringCreateWithCharacters(kCFAllocatorDefault, reinterpret_cast<const UniChar*>(buf), 1));
    CFMutableStringRef m = CFStringCreateMutableCopy(kCFAllocatorDefault, 0, c.s);
    CFStringNormalize(m, kCFStringNormalizationFormD);
    const std::u16string d = ToU16(m);
    CFRelease(m);
    if (d.size() >= 2 && d[0] != ch && d[0] < 0x100) { out = static_cast<uint8_t>(d[0]); return true; }
    return false;
}

} // namespace

bool Utf16ToMultiByte(uint32_t cp, uint32_t flags, const char16_t* src, int32_t cch, const uint8_t* default_char, bool* used_default,
                      std::vector<uint8_t>& out, uint32_t& error) {
    out.clear();
    if (used_default) *used_default = false;
    const CpInfo info = LookupCp(cp);
    if (info.kind == CpKind::kInvalid) { error = kErrInvalidParameter; return false; }
    if (!src || cch == 0 || cch < -1) { error = kErrInvalidParameter; return false; }
    const bool utf8 = info.kind == CpKind::kUtf8;
    if (utf8) {
        if (default_char || used_default) { error = kErrInvalidParameter; return false; }
        if ((flags & ~0x80u) != 0) { error = kErrInvalidFlags; return false; }
    } else if ((flags & ~(0x10u | 0x20u | 0x40u | 0x200u | 0x400u)) != 0) {
        error = kErrInvalidFlags;
        return false;
    }
    size_t n = 0;
    if (cch == -1) {
        while (src[n] != 0) ++n;
        ++n;
    } else {
        n = static_cast<size_t>(cch);
    }
    if (utf8) {
        bool bad = false;
        EncodeUtf8(src, n, out, (flags & 0x80u) != 0, bad);
        if (bad && (flags & 0x80u)) { out.clear(); error = kErrNoUnicodeTranslation; return false; }
        return true;
    }
    const uint8_t def = default_char ? *default_char : static_cast<uint8_t>('?');
    const bool no_best_fit = (flags & 0x400u) != 0;
    auto put_default = [&] {
        out.push_back(def);
        if (used_default) *used_default = true;
    };
    for (size_t i = 0; i < n; ++i) {
        const char16_t ch = src[i];
        const bool lead = ch >= 0xD800 && ch <= 0xDBFF && i + 1 < n && src[i + 1] >= 0xDC00 && src[i + 1] <= 0xDFFF;
        if (lead || (ch >= 0xD800 && ch <= 0xDFFF)) { // surrogates have no character in these pages
            put_default();
            if (lead) ++i;
            continue;
        }
        switch (info.kind) {
            case CpKind::k1252: {
                uint8_t b = 0;
                if (win32kbd::Utf16ToCp1252(ch, b)) out.push_back(b);
                else if (!no_best_fit && BestFitCp1252(ch, b)) out.push_back(b);
                else put_default();
                break;
            }
            case CpKind::kLatin1:
                if (ch < 0x100) out.push_back(static_cast<uint8_t>(ch)); else put_default();
                break;
            case CpKind::kAscii:
                if (ch < 0x80) out.push_back(static_cast<uint8_t>(ch)); else put_default();
                break;
            default: {
                if (ch < 0x80) { out.push_back(static_cast<uint8_t>(ch)); break; }
                UniChar u = ch;
                CfStr c(CFStringCreateWithCharacters(kCFAllocatorDefault, &u, 1));
                uint8_t buf[8];
                CFIndex used = 0;
                const CFIndex conv = CFStringGetBytes(c.s, CFRangeMake(0, 1), info.enc, 0, false, buf, sizeof(buf), &used);
                if (conv == 1 && used > 0) out.insert(out.end(), buf, buf + used); else put_default();
                break;
            }
        }
    }
    return true;
}

// ---- Locale values -----------------------------------------------------------------------------

uint32_t ResolveLcid(uint32_t lcid) {
    if (lcid == 0u || lcid == 0x0400u || lcid == 0x0800u || lcid == 0x007Fu) {
        // The guest language goes through the same lookup as an explicit LCID (0x0C0A es-ES -> the es row).
        const uint32_t g = GetGuestLcid();
        if (FindRow(g)) return g;
        for (const Row& r : kRows) {
            if ((g >> 16) == 0u && (r.lcid & 0x3FFu) == (g & 0x3FFu)) return r.lcid;
        }
        return 0x0409u;
    }
    if (FindRow(lcid)) return lcid;
    // A sublanguage the table lacks (es-CO 0x240a, fr-CA 0x0c0c, ...): the first row of the same
    // primary language stands in for it (same code page; names and some formats are approximate).
    if ((lcid >> 16) != 0u) return 0u;
    for (const Row& r : kRows) {
        if ((r.lcid & 0x3FFu) == (lcid & 0x3FFu)) return r.lcid;
    }
    return 0u;
}

std::vector<uint32_t> SupportedLcids() {
    std::vector<uint32_t> v;
    for (const Row& r : kRows) v.push_back(r.lcid);
    return v;
}

uint32_t AnsiCodePage(uint32_t lcid) {
    const Row* r = FindRow(ResolveLcid(lcid));
    return r ? RowAcp(*r) : 0u;
}

uint32_t OemCodePage(uint32_t lcid) {
    const Row* r = FindRow(ResolveLcid(lcid));
    return r ? RowOemcp(*r) : 0u;
}

bool LcidToLocaleName(uint32_t lcid, std::string& name) {
    if (lcid == 0u || lcid == 0x0400u || lcid == 0x0800u) lcid = GetGuestLcid(); // LOCALE_USER_DEFAULT / SYSTEM_DEFAULT
    const locale_data::LocaleId* id = locale_data::FindByLcid(lcid);
    if (!id) id = locale_data::FindByLcidOrLanguage(lcid); // a sublanguage the table lacks: the language's first row
    if (!id) return false;
    name = id->name;
    return true;
}

uint32_t LocaleNameToLcid(const std::string& name) {
    const locale_data::LocaleId* id = locale_data::FindByName(name);
    return id ? id->lcid : 0u;
}

namespace {

// First of d (not a name), M, y in the picture: 0 month first, 1 day first, 2 year first.
int DateOrder(std::string_view pic) {
    bool quote = false;
    for (size_t i = 0; i < pic.size();) {
        const char c = pic[i];
        if (c == '\'') { quote = !quote; ++i; continue; }
        if (quote) { ++i; continue; }
        size_t j = i;
        while (j < pic.size() && pic[j] == c) ++j;
        const size_t run = j - i;
        if (c == 'M') return 0;
        if (c == 'y') return 2;
        if (c == 'd' && run <= 2) return 1;
        i = j;
    }
    return 0;
}

bool Contains(std::string_view s, std::string_view t) { return s.find(t) != std::string_view::npos; }

struct NegCurr { int sym_precedes, sep_space, sign_posn; };
NegCurr NegCurrInfo(unsigned ineg) {
    static const NegCurr k[16] = {{1, 0, 0}, {1, 0, 1}, {1, 0, 3}, {1, 0, 2}, {0, 0, 0}, {0, 0, 1}, {0, 0, 3}, {0, 0, 2},
                                  {0, 1, 1}, {1, 1, 1}, {0, 1, 2}, {1, 1, 2}, {1, 1, 3}, {0, 1, 2}, {1, 1, 0}, {0, 1, 0}};
    return k[ineg & 15u];
}

} // namespace

bool LocaleInfo(uint32_t lcid_in, uint32_t lctype, std::string& out) {
    const Row* r = FindRow(ResolveLcid(lcid_in));
    if (!r) return false;
    auto num = [&](unsigned v) { out = std::to_string(v); return true; };
    auto pick = [&](const char* names, unsigned idx) { auto v = Split(names, '|'); out = std::string(v[idx % v.size()]); return true; };
    if (lctype >= 0x2A && lctype <= 0x30) return pick(r->days, lctype - 0x2A);
    if (lctype >= 0x31 && lctype <= 0x37) return pick(r->adays, lctype - 0x31);
    if (lctype >= 0x38 && lctype <= 0x43) return pick(r->months, lctype - 0x38);
    if (lctype >= 0x44 && lctype <= 0x4F) return pick(r->amonths, lctype - 0x44);
    const NegCurr neg = NegCurrInfo(r->ineg);
    const NegCurr pos = NegCurrInfo(r->icurr == 0 ? 0 : r->icurr == 1 ? 5 : r->icurr == 2 ? 9 : 8); // sign-less layout of ICURRENCY
    switch (lctype) {
        case 0x0001: out = Fmt("%04x", r->lcid); return true;                                 // ILANGUAGE
        case 0x0002: out = std::string(r->eng_lang) + " (" + r->eng_ctry + ")"; return true;  // SLANGUAGE
        case 0x0003: out = r->abbr_lang; return true;
        case 0x0004: out = r->native_lang; return true;
        case 0x0005: return num(r->country);                                                  // ICOUNTRY
        case 0x0006: out = r->eng_ctry; return true;                                          // SCOUNTRY
        case 0x0007: out = r->abbr_ctry; return true;
        case 0x0008: out = r->native_ctry; return true;
        case 0x0009: out = Fmt("%04x", r->lcid); return true;                                 // IDEFAULTLANGUAGE
        case 0x000A: return num(r->country);                                                  // IDEFAULTCOUNTRY
        case 0x000B: return num(RowOemcp(*r));                                                    // IDEFAULTCODEPAGE
        case 0x000C: out = r->list; return true;
        case 0x000D: return num(r->measure);
        case 0x000E: out = r->dec; return true;
        case 0x000F: out = r->thou; return true;
        case 0x0010: out = r->group; return true;
        case 0x0011: return num(2);                                                           // IDIGITS
        case 0x0012: return num(1);                                                           // ILZERO
        case 0x0013: out = "0123456789"; return true;                                         // SNATIVEDIGITS
        case 0x0014: out = r->curr; return true;
        case 0x0015: out = r->intl; return true;
        case 0x0016: out = r->dec; return true;                                               // SMONDECIMALSEP
        case 0x0017: out = r->thou; return true;                                              // SMONTHOUSANDSEP
        case 0x0018: out = r->group; return true;                                             // SMONGROUPING
        case 0x0019: return num(r->cdigits);                                                  // ICURRDIGITS
        case 0x001A: return num(r->cdigits);                                                  // IINTLCURRDIGITS
        case 0x001B: return num(r->icurr);
        case 0x001C: return num(r->ineg);
        case 0x001D: out = r->dsep; return true;
        case 0x001E: out = r->tsep; return true;
        case 0x001F: out = r->sdate; return true;
        case 0x0020: out = r->ldate; return true;
        case 0x0021: return num(DateOrder(r->sdate));                                         // IDATE
        case 0x0022: return num(DateOrder(r->ldate));                                         // ILDATE
        case 0x0023: return num(r->itime);
        case 0x0024: return num(1);                                                           // ICENTURY
        case 0x0025: return num(Contains(r->tfmt, "HH") || Contains(r->tfmt, "hh") ? 1 : 0);  // ITLZERO
        case 0x0026: return num(Contains(r->sdate, "dd") ? 1 : 0);                            // IDAYLZERO
        case 0x0027: return num(Contains(r->sdate, "MM") ? 1 : 0);                            // IMONLZERO
        case 0x0028: out = r->am; return true;
        case 0x0029: out = r->pm; return true;
        case 0x0050: out = ""; return true;                                                   // SPOSITIVESIGN
        case 0x0051: out = "-"; return true;                                                  // SNEGATIVESIGN
        case 0x0052: return num(3);                                                           // IPOSSIGNPOSN
        case 0x0053: return num(static_cast<unsigned>(neg.sign_posn));                        // INEGSIGNPOSN
        case 0x0054: return num(static_cast<unsigned>(pos.sym_precedes));                     // IPOSSYMPRECEDES
        case 0x0055: return num(static_cast<unsigned>(pos.sep_space));                        // IPOSSEPBYSPACE
        case 0x0056: return num(static_cast<unsigned>(neg.sym_precedes));                     // INEGSYMPRECEDES
        case 0x0057: return num(static_cast<unsigned>(neg.sep_space));                        // INEGSEPBYSPACE
        case 0x0059: out = r->iso639; return true;
        case 0x005A: out = r->iso3166; return true;
        case 0x005C: out = std::string(r->iso639) + "-" + r->iso3166; return true;            // SNAME
        case 0x1001: out = r->eng_lang; return true;                                          // SENGLANGUAGE
        case 0x1002: out = r->eng_ctry; return true;                                          // SENGCOUNTRY
        case 0x1003: out = r->tfmt; return true;                                              // STIMEFORMAT
        case 0x1004: return num(RowAcp(*r));                                                      // IDEFAULTANSICODEPAGE
        case 0x1005: return num(std::strncmp(r->tfmt, "tt", 2) == 0 ? 1 : 0);                 // ITIMEMARKPOSN
        case 0x1006: out = r->ymfmt; return true;                                             // SYEARMONTH
        case 0x1007: case 0x1008: out = ""; return true;                                      // SENGCURRNAME, SNATIVECURRNAME (not modeled)
        case 0x1009: return num(r->calendar);                                                 // ICALENDARTYPE
        case 0x100A: return num(r->paper);                                                    // IPAPERSIZE
        case 0x100B: return num(0);                                                           // IOPTIONALCALENDAR
        case 0x100C: return num(r->firstday);
        case 0x100D: return num(r->firstweek);
        case 0x100E: case 0x100F: out = ""; return true;                                      // 13th month
        case 0x1010: return num(1);                                                           // INEGNUMBER
        case 0x1011: return num(r->maccp);
        case 0x1012: out = "37"; return true;                                                 // IDEFAULTEBCDICCODEPAGE
        case 0x1013: out = ""; return true;                                                   // SSORTNAME
        case 0x1014: return num(1);                                                           // IDIGITSUBSTITUTION
        default: return false;
    }
}

// ---- Collation ---------------------------------------------------------------------------------

namespace {

constexpr int kUcolStrength = 5, kUcolAlternate = 1;
constexpr int kUcolPrimary = 0, kUcolSecondary = 1, kUcolTertiary = 2, kUcolShifted = 20, kUcolNonIgnorable = 21;

const UCollator* GetCollator(uint32_t lcid, int strength, bool shifted) {
    static std::mutex mu;
    static std::map<std::tuple<uint32_t, int, bool>, UCollator*> cache;
    std::lock_guard<std::mutex> lock(mu);
    auto key = std::make_tuple(lcid, strength, shifted);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    const Row* r = FindRow(lcid);
    int st = 0;
    UCollator* c = ucol_open(r ? r->icu : "", &st);
    if (st > 0 || !c) { st = 0; c = ucol_open("", &st); }
    if (c) {
        int s2 = 0;
        ucol_setAttribute(c, kUcolStrength, strength, &s2);
        ucol_setAttribute(c, kUcolAlternate, shifted ? kUcolShifted : kUcolNonIgnorable, &s2);
    }
    cache[key] = c;
    return c;
}

constexpr uint32_t kValidCompareFlags = 0x1u | 0x2u | 0x4u | 0x8u | 0x10u | 0x20u | 0x1000u | 0x10000u | 0x20000u | 0x08000000u;

// Preprocess a string according to the NORM_* flags; word sort drops hyphens and apostrophes.
std::u16string Prepare(std::u16string s, uint32_t flags, bool drop_word_punct) {
    if (flags & 0x2u) s = FoldWith(s, kCFCompareDiacriticInsensitive);   // NORM_IGNORENONSPACE
    if (flags & 0x20000u) s = FoldWith(s, kCFCompareWidthInsensitive);   // NORM_IGNOREWIDTH
    if (flags & 0x10000u) s = KanaToHiragana(s);                         // NORM_IGNOREKANATYPE
    if (drop_word_punct) s.erase(std::remove_if(s.begin(), s.end(), [](char16_t c) { return c == u'-' || c == u'\''; }), s.end());
    return s;
}

void StrengthFor(uint32_t flags, int& strength, bool& shifted) {
    const bool ic = (flags & 0x1u) || (flags & 0x10u), ins = (flags & 0x2u) || (flags & 0x20u);
    strength = ic ? (ins ? kUcolPrimary : kUcolSecondary) : kUcolTertiary;
    shifted = (flags & 0x4u) != 0; // NORM_IGNORESYMBOLS
}

} // namespace

uint32_t Compare(uint32_t lcid_in, uint32_t flags, const std::u16string& a, const std::u16string& b, uint32_t& error) {
    const uint32_t lcid = ResolveLcid(lcid_in);
    if (!lcid) { error = kErrInvalidParameter; return 0; }
    if (flags & ~kValidCompareFlags) { error = kErrInvalidFlags; return 0; }
    int strength = 0;
    bool shifted = false;
    StrengthFor(flags, strength, shifted);
    const UCollator* coll = GetCollator(lcid, strength, shifted);
    const bool word_sort = (flags & 0x1000u) == 0 && !shifted; // SORT_STRINGSORT keeps hyphens
    const std::u16string pa = Prepare(a, flags, word_sort), pb = Prepare(b, flags, word_sort);
    int r = coll ? ucol_strcoll(coll, pa.data(), static_cast<int32_t>(pa.size()), pb.data(), static_cast<int32_t>(pb.size())) : 0;
    if (r == 0 && word_sort) {
        // Equal once hyphens/apostrophes are ignored: the one that has none sorts first (Windows
        // breaks the tie on those characters), then by code unit.
        const std::u16string oa = Prepare(a, flags, false), ob = Prepare(b, flags, false);
        if (oa.size() != ob.size()) r = oa.size() < ob.size() ? -1 : 1;
        else if (coll) r = ucol_strcoll(coll, oa.data(), static_cast<int32_t>(oa.size()), ob.data(), static_cast<int32_t>(ob.size()));
    }
    return r < 0 ? kCstrLessThan : r > 0 ? kCstrGreaterThan : kCstrEqual;
}

std::vector<uint8_t> SortKey(uint32_t lcid_in, uint32_t flags, const std::u16string& s) {
    const uint32_t lcid = ResolveLcid(lcid_in);
    int strength = 0;
    bool shifted = false;
    StrengthFor(flags, strength, shifted);
    const UCollator* coll = GetCollator(lcid ? lcid : 0x0409u, strength, shifted);
    const std::u16string p = Prepare(s, flags, (flags & 0x1000u) == 0 && !shifted);
    std::vector<uint8_t> key;
    if (!coll) return key;
    int32_t need = ucol_getSortKey(coll, p.data(), static_cast<int32_t>(p.size()), nullptr, 0);
    key.resize(static_cast<size_t>(need > 0 ? need : 0));
    if (need > 0) ucol_getSortKey(coll, p.data(), static_cast<int32_t>(p.size()), key.data(), need);
    return key;
}

// ---- Date and time formats ---------------------------------------------------------------------

namespace {

int DowOf(int y, int m, int d) { // 0 = Sunday
    static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 3) --y;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

bool LeapYear(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

bool ValidDate(const SysTime& t) {
    static const int dm[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (t.year < 1601 || t.year > 30827 || t.month < 1 || t.month > 12 || t.day < 1) return false;
    const int max = dm[t.month - 1] + (t.month == 2 && LeapYear(t.year) ? 1 : 0);
    return t.day <= max;
}

bool ValidTime(const SysTime& t) { return t.hour < 24 && t.minute < 60 && t.second < 60 && t.ms < 1000; }

SysTime Now() {
    std::time_t tt = std::time(nullptr);
    std::tm tm{};
    localtime_r(&tt, &tm);
    SysTime s;
    s.year = static_cast<uint16_t>(tm.tm_year + 1900);
    s.month = static_cast<uint16_t>(tm.tm_mon + 1);
    s.day_of_week = static_cast<uint16_t>(tm.tm_wday);
    s.day = static_cast<uint16_t>(tm.tm_mday);
    s.hour = static_cast<uint16_t>(tm.tm_hour);
    s.minute = static_cast<uint16_t>(tm.tm_min);
    s.second = static_cast<uint16_t>(tm.tm_sec);
    return s;
}

struct Tok {
    char kind; // letter of a format token, or 0 for literal text
    int count;
    std::string lit;
};

std::vector<Tok> Tokenize(std::string_view pic, std::string_view letters) {
    std::vector<Tok> toks;
    auto lit = [&](const std::string& s) {
        if (!toks.empty() && toks.back().kind == 0) toks.back().lit += s; else toks.push_back({0, 0, s});
    };
    for (size_t i = 0; i < pic.size();) {
        const char c = pic[i];
        if (c == '\'') {
            ++i;
            std::string q;
            while (i < pic.size()) {
                if (pic[i] == '\'') {
                    if (i + 1 < pic.size() && pic[i + 1] == '\'') { q += '\''; i += 2; continue; }
                    ++i;
                    break;
                }
                q += pic[i++];
            }
            lit(q);
            continue;
        }
        if (letters.find(c) != std::string_view::npos) {
            size_t j = i;
            while (j < pic.size() && pic[j] == c) ++j;
            toks.push_back({c, static_cast<int>(j - i), {}});
            i = j;
            continue;
        }
        lit(std::string(1, c));
        ++i;
    }
    return toks;
}

std::string TwoDigits(int v) { char b[16]; std::snprintf(b, sizeof(b), "%02d", v); return b; }

std::string RenderDate(const Row& r, const std::string& pic, const SysTime& t) {
    const int dow = DowOf(t.year, t.month, t.day);
    const int year = r.calendar == 7 ? t.year + 543 : t.year; // Thai Buddhist era
    std::string out;
    for (const Tok& k : Tokenize(pic, "dMyg")) {
        switch (k.kind) {
            case 0: out += k.lit; break;
            case 'd':
                if (k.count == 1) out += std::to_string(t.day);
                else if (k.count == 2) out += TwoDigits(t.day);
                else { auto v = Split(k.count == 3 ? r.adays : r.days, '|'); out += std::string(v[(dow + 6) % 7]); }
                break;
            case 'M':
                if (k.count == 1) out += std::to_string(t.month);
                else if (k.count == 2) out += TwoDigits(t.month);
                else { auto v = Split(k.count == 3 ? r.amonths : r.months, '|'); out += std::string(v[t.month - 1]); }
                break;
            case 'y':
                if (k.count == 1) out += std::to_string(year % 100);
                else if (k.count == 2) out += TwoDigits(year % 100);
                else { char b[16]; std::snprintf(b, sizeof(b), "%04d", year); out += b; }
                break;
            case 'g': out += r.calendar == 7 ? "พ.ศ." : "A.D."; break;
            default: break;
        }
    }
    return out;
}

std::string RenderTime(const Row& r, const std::string& pic, const SysTime& t) {
    std::string out;
    const int h12 = t.hour % 12 == 0 ? 12 : t.hour % 12;
    const std::string marker = t.hour < 12 ? r.am : r.pm;
    for (const Tok& k : Tokenize(pic, "hHmst")) {
        switch (k.kind) {
            case 0: out += k.lit; break;
            case 'h': out += k.count == 1 ? std::to_string(h12) : TwoDigits(h12); break;
            case 'H': out += k.count == 1 ? std::to_string(t.hour) : TwoDigits(t.hour); break;
            case 'm': out += k.count == 1 ? std::to_string(t.minute) : TwoDigits(t.minute); break;
            case 's': out += k.count == 1 ? std::to_string(t.second) : TwoDigits(t.second); break;
            case 't': {
                if (k.count == 1) { // first character of the marker (a whole UTF-8 character)
                    const std::u16string m = FromUtf8(marker);
                    out += m.empty() ? std::string() : ToUtf8(m.substr(0, 1));
                } else {
                    out += marker;
                }
                break;
            }
            default: break;
        }
    }
    return out;
}

// Locale time format adjusted by the TIME_* flags.
std::string AdjustTimePicture(const std::string& pic, uint32_t flags) {
    std::vector<Tok> toks = Tokenize(pic, "hHmst");
    auto drop_lit_before = [&](size_t i) { if (i > 0 && toks[i - 1].kind == 0) toks[i - 1].lit.clear(); };
    for (size_t i = 0; i < toks.size(); ++i) {
        const Tok& k = toks[i];
        if (((flags & 1u) && (k.kind == 'm' || k.kind == 's')) || ((flags & 2u) && k.kind == 's')) {
            drop_lit_before(i);
            toks[i].kind = '-';
        } else if ((flags & 4u) && k.kind == 't') {
            drop_lit_before(i);
            toks[i].kind = '-';
        } else if ((flags & 8u) && k.kind == 'h') {
            toks[i].kind = 'H';
        } else if ((flags & 8u) && k.kind == 't') {
            drop_lit_before(i);
            toks[i].kind = '-';
        }
    }
    std::string out;
    for (const Tok& k : toks) {
        if (k.kind == '-' || (k.kind == 0 && k.lit.empty())) continue;
        if (k.kind == 0) {
            out += '\'';
            for (char c : k.lit) { if (c == '\'') out += "''"; else out += c; }
            out += '\'';
        } else {
            out.append(static_cast<size_t>(k.count), k.kind);
        }
    }
    return out;
}

} // namespace

bool FormatDate(uint32_t lcid_in, uint32_t flags, const SysTime& t_in, const std::string* picture, std::string& out, uint32_t& error) {
    const Row* r = FindRow(ResolveLcid(lcid_in));
    if (!r) { error = kErrInvalidParameter; return false; }
    if (flags & ~(0x1u | 0x2u | 0x4u | 0x8u | 0x10u | 0x20u | 0x40u)) { error = kErrInvalidFlags; return false; }
    if (picture && flags != 0) { error = kErrInvalidFlags; return false; }
    if (!ValidDate(t_in)) { error = kErrInvalidParameter; return false; }
    std::string pic;
    if (picture) pic = *picture;
    else if (flags & 2u) pic = r->ldate;
    else if (flags & 8u) pic = r->ymfmt;
    else pic = r->sdate;
    out = RenderDate(*r, pic, t_in);
    return true;
}

bool FormatTime(uint32_t lcid_in, uint32_t flags, const SysTime& t, const std::string* picture, std::string& out, uint32_t& error) {
    const Row* r = FindRow(ResolveLcid(lcid_in));
    if (!r) { error = kErrInvalidParameter; return false; }
    if (flags & ~0xFu) { error = kErrInvalidFlags; return false; }
    if (!ValidTime(t)) { error = kErrInvalidParameter; return false; }
    out = RenderTime(*r, picture ? *picture : AdjustTimePicture(r->tfmt, flags), t);
    return true;
}

} // namespace nls

// ================================================================================================
// Guest side: argument handling and registration.
// ================================================================================================

namespace {

std::string Fmt8(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof(b), "%08x", v);
    return b;
}

bool PopN(HybridCpuState& cpu, X86HybridExecutor& e, uint32_t* out, int n) {
    for (int i = 0; i < n; ++i) {
        if (!e.Pop32(cpu, out[i])) return false;
    }
    return true;
}

bool Fail(HybridCpuState& cpu, uint32_t error) {
    SetLastError(error);
    cpu.regs[0] = 0;
    return true;
}

constexpr uint32_t kMaxText = 1u << 24;

// `cch` counts units (-1: until NUL, the NUL included).
bool ReadGuestBytesText(X86HybridExecutor& e, uint32_t va, int32_t cch, std::vector<uint8_t>& out) {
    out.clear();
    if (cch >= 0) {
        if (static_cast<uint32_t>(cch) > kMaxText) return false;
        out.resize(static_cast<size_t>(cch));
        return cch == 0 || e.ReadGuestBytes(va, out.data(), out.size());
    }
    for (uint32_t i = 0; i < kMaxText; ++i) {
        uint8_t b = 0;
        if (!e.ReadGuestBytes(va + i, &b, 1)) return false;
        out.push_back(b);
        if (b == 0) return true;
    }
    return false;
}

bool ReadGuestWideText(X86HybridExecutor& e, uint32_t va, int32_t cch, std::u16string& out) {
    out.clear();
    if (cch >= 0) {
        if (static_cast<uint32_t>(cch) > kMaxText / 2) return false;
        out.resize(static_cast<size_t>(cch));
        return cch == 0 || e.ReadGuestBytes(va, &out[0], out.size() * 2u);
    }
    for (uint32_t i = 0; i < kMaxText / 2; ++i) {
        uint16_t c = 0;
        if (!e.ReadGuestBytes(va + i * 2u, &c, 2)) return false;
        out.push_back(c);
        if (c == 0) return true;
    }
    return false;
}

// Source string of an *A function: bytes of the locale's code page -> UTF-16 (the NUL included for -1).
bool ReadAnsiAsUtf16(X86HybridExecutor& e, uint32_t va, int32_t cch, uint32_t acp, std::u16string& out) {
    std::vector<uint8_t> b;
    if (!ReadGuestBytesText(e, va, cch, b)) return false;
    if (b.empty()) { out.clear(); return true; }
    uint32_t err = 0;
    return nls::MultiByteToUtf16(acp, 0, b.data(), static_cast<int32_t>(b.size()), out, err);
}

// Writes `bytes` to a buffer of `cap` units (0 = size query). Returns the unit count or 0 + error.
uint32_t WriteResult(HybridCpuState& cpu, X86HybridExecutor& e, uint32_t dst, uint32_t cap, const void* data, uint32_t units, uint32_t unit_size) {
    if (cap == 0) { cpu.regs[0] = units; return units; }
    if (cap < units) { Fail(cpu, 122u); return 0; }
    if (!dst || !e.WriteGuestBytes(dst, data, static_cast<size_t>(units) * unit_size)) { Fail(cpu, 87u); return 0; }
    cpu.regs[0] = units;
    return units;
}

constexpr uint32_t kLocaleUseCpAcp = 0x40000000u, kLocaleReturnNumber = 0x20000000u;

void GetLocaleInfoImpl(HybridCpuState& cpu, X86HybridExecutor& e, bool wide, uint32_t lcid_in, uint32_t lctype_in, uint32_t buf, uint32_t cch) {
    const uint32_t lcid = nls::ResolveLcid(lcid_in);
    if (!lcid) { Fail(cpu, 87u); return; }
    const uint32_t lctype = lctype_in & 0xFFFFu;
    if (cch > 0x7FFFFFFFu) { Fail(cpu, 87u); return; }
    std::string value;
    if (!nls::LocaleInfo(lcid, lctype, value)) { Fail(cpu, 1004u); return; }
    if (lctype_in & kLocaleReturnNumber) {
        uint32_t n = 0;
        if (lctype == 0x0001u || lctype == 0x0009u) n = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 16)); // hex ids
        else n = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
        const uint32_t units = wide ? 2u : 4u; // a DWORD in chars
        if (cch == 0) { cpu.regs[0] = units; return; }
        if (cch < units) { Fail(cpu, 122u); return; }
        if (!buf || !e.WriteGuestU32(buf, n)) { Fail(cpu, 87u); return; }
        cpu.regs[0] = units;
        return;
    }
    const std::u16string u = nls::FromUtf8(value);
    if (wide) {
        std::u16string w = u;
        w.push_back(u'\0');
        WriteResult(cpu, e, buf, cch, w.data(), static_cast<uint32_t>(w.size()), 2);
        return;
    }
    std::vector<uint8_t> bytes;
    uint32_t err = 0;
    const uint32_t cp = (lctype_in & kLocaleUseCpAcp) ? nls::AnsiCodePage(0u) : nls::AnsiCodePage(lcid);
    std::u16string w = u;
    w.push_back(u'\0');
    if (!nls::Utf16ToMultiByte(cp, 0, w.data(), static_cast<int32_t>(w.size()), nullptr, nullptr, bytes, err)) { Fail(cpu, err); return; }
    WriteResult(cpu, e, buf, cch, bytes.data(), static_cast<uint32_t>(bytes.size()), 1);
}


// ---- GetStringType ------------------------------------------------------------------------------

bool InSet(CFCharacterSetPredefinedSet set, uint32_t c) {
    return CFCharacterSetIsLongCharacterMember(CFCharacterSetGetPredefined(set), c);
}

// CT_CTYPE1: Windows bits C1_UPPER 1, LOWER 2, DIGIT 4, SPACE 8, PUNCT 0x10, CNTRL 0x20, BLANK 0x40,
// XDIGIT 0x80, ALPHA 0x100, DEFINED 0x200. The Latin-1 block is spelled out as in the NLS tables.
uint16_t CType1(uint32_t c) {
    if (c < 0x80) {
        if (c < 0x20) return c == 9 ? 0x68 : (c >= 10 && c <= 13) ? 0x28 : 0x20;
        if (c == 0x20) return 0x48;
        if (c >= '0' && c <= '9') return 0x84;
        if (c >= 'A' && c <= 'Z') return c <= 'F' ? 0x181 : 0x101;
        if (c >= 'a' && c <= 'z') return c <= 'f' ? 0x182 : 0x102;
        return c == 0x7F ? 0x20 : 0x10;
    }
    if (c < 0xA0) return 0x20;
    if (c == 0xA0) return 0x48;
    if (c <= 0xBF) return (c == 0xAA || c == 0xBA || c == 0xB5) ? 0x102 : 0x10;
    if (c <= 0xFF) return (c == 0xD7 || c == 0xF7) ? 0x10 : (c <= 0xDE ? 0x101 : 0x102);
    if (c >= 0xFF10 && c <= 0xFF19) return 0x84; // fullwidth digits
    if (InSet(kCFCharacterSetUppercaseLetter, c)) return 0x101;
    if (InSet(kCFCharacterSetLowercaseLetter, c)) return 0x102;
    if (InSet(kCFCharacterSetLetter, c)) return 0x100;
    if (InSet(kCFCharacterSetDecimalDigit, c)) return 0x04;
    if (InSet(kCFCharacterSetWhitespace, c)) return 0x48;
    if (InSet(kCFCharacterSetNewline, c)) return 0x08;
    if (InSet(kCFCharacterSetControl, c)) return 0x20;
    if (InSet(kCFCharacterSetPunctuation, c) || InSet(kCFCharacterSetSymbol, c)) return 0x10;
    return 0x200;
}

// CT_CTYPE2 (bidi class): C2_LEFTTORIGHT 1, RIGHTTOLEFT 2, EUROPENUMBER 3, EUROPESEPARATOR 4,
// EUROPETERMINATOR 5, COMMONSEPARATOR 7, BLOCKSEPARATOR 8, SEGMENTSEPARATOR 9, WHITESPACENEUTRAL 0xA, OTHERNEUTRAL 0xB.
uint16_t CType2(uint32_t c) {
    if (c < 0x20 || c == 0x7F) return c == 9 ? 9 : (c == 10 || c == 13) ? 8 : 0;
    if (c == 0x20) return 0xA;
    if (c >= '0' && c <= '9') return 3;
    if (c == '+' || c == '-') return 4;
    if (c == '#' || c == '$' || c == '%' || (c >= 0xA2 && c <= 0xA5) || c == 0xB0 || c == 0xB1) return 5;
    if (c == ',' || c == '.' || c == '/' || c == ':' || c == 0xA0) return 7;
    if ((c >= 0x0590 && c <= 0x08FF) || (c >= 0xFB1D && c <= 0xFDFF)) return InSet(kCFCharacterSetLetter, c) ? 2 : 0xB;
    if (InSet(kCFCharacterSetLetter, c)) return 1;
    if (InSet(kCFCharacterSetDecimalDigit, c)) return 3;
    return 0xB;
}

// CT_CTYPE3: NONSPACING 1, DIACRITIC 2, SYMBOL 8, KATAKANA 0x10, HIRAGANA 0x20, HALFWIDTH 0x40,
// FULLWIDTH 0x80, IDEOGRAPH 0x100, ALPHA 0x8000.
uint16_t CType3(uint32_t c) {
    uint16_t r = 0;
    if (c == '^' || c == '`' || c == 0xA8 || c == 0xAF || c == 0xB4 || c == 0xB8) r |= 0x2;
    if (InSet(kCFCharacterSetNonBase, c) && c >= 0x300) r |= 0x1;
    if (InSet(kCFCharacterSetSymbol, c)) r |= 0x8;
    if (InSet(kCFCharacterSetLetter, c) || InSet(kCFCharacterSetDecimalDigit, c)) r |= 0x8000;
    if (c >= 0x3040 && c <= 0x309F) r |= 0x20;
    if (c >= 0x30A0 && c <= 0x30FF) r |= 0x10;
    if ((c >= 0xFF61 && c <= 0xFFDC) || (c >= 0xFFE8 && c <= 0xFFEE)) r |= 0x40;
    if ((c >= 0xFF01 && c <= 0xFF60) || (c >= 0xFFE0 && c <= 0xFFE6)) r |= 0x80;
    if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0xF900 && c <= 0xFAFF)) r |= 0x100;
    return r;
}

void GetStringTypeImpl(HybridCpuState& cpu, X86HybridExecutor& e, uint32_t lcid_in, bool wide, uint32_t type, uint32_t src, int32_t cch, uint32_t out_va) {
    if (!src || !out_va || cch == 0 || cch < -1) { Fail(cpu, 87u); return; }
    if (type != 1u && type != 2u && type != 4u) { Fail(cpu, 1004u); return; }
    std::u16string s;
    if (wide) {
        if (!ReadGuestWideText(e, src, cch, s)) { Fail(cpu, 87u); return; }
    } else {
        const uint32_t lcid = nls::ResolveLcid(lcid_in);
        if (!lcid) { Fail(cpu, 87u); return; }
        if (!ReadAnsiAsUtf16(e, src, cch, nls::AnsiCodePage(lcid), s)) { Fail(cpu, 87u); return; }
    }
    std::vector<uint16_t> types;
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
            types.push_back(type == 1u ? CType1(c) : type == 2u ? CType2(c) : CType3(c));
            types.push_back(types.back()); // a pair fills two WORDs in the wide form
            if (!wide) types.pop_back();
            continue;
        }
        types.push_back(type == 1u ? CType1(c) : type == 2u ? CType2(c) : CType3(c));
    }
    if (!e.WriteGuestBytes(out_va, types.data(), types.size() * 2u)) { Fail(cpu, 87u); return; }
    cpu.regs[0] = 1u;
}

// ---- CompareString ------------------------------------------------------------------------------

void CompareStringImpl(HybridCpuState& cpu, X86HybridExecutor& e, bool wide, const uint32_t* a) {
    // a: lcid, flags, s1, c1, s2, c2
    const uint32_t lcid = nls::ResolveLcid(a[0]);
    const int32_t c1 = static_cast<int32_t>(a[3]), c2 = static_cast<int32_t>(a[5]);
    if (!lcid || !a[2] || !a[4] || c1 < -1 || c2 < -1) { Fail(cpu, 87u); return; }
    std::u16string s1, s2;
    bool ok;
    if (wide) ok = ReadGuestWideText(e, a[2], c1, s1) && ReadGuestWideText(e, a[4], c2, s2);
    else ok = ReadAnsiAsUtf16(e, a[2], c1, nls::AnsiCodePage(lcid), s1) && ReadAnsiAsUtf16(e, a[4], c2, nls::AnsiCodePage(lcid), s2);
    if (!ok) { Fail(cpu, 87u); return; }
    if (c1 == -1 && !s1.empty()) s1.pop_back(); // compare up to the terminator
    if (c2 == -1 && !s2.empty()) s2.pop_back();
    uint32_t err = 0;
    const uint32_t r = nls::Compare(lcid, a[1], s1, s2, err);
    if (r == 0) { Fail(cpu, err); return; }
    cpu.regs[0] = r;
}

// ---- LCMapString --------------------------------------------------------------------------------

} // namespace

namespace nls {

namespace {
constexpr uint32_t kLcmapMapFlags = 0x100u | 0x200u | 0x400u | 0x800u | 0x100000u | 0x200000u | 0x400000u | 0x800000u | 0x2000000u | 0x4000000u;
constexpr uint32_t kLcmapNormFlags = 0x1u | 0x2u | 0x4u | 0x10000u | 0x20000u | 0x1000u | 0x01000000u;

std::u16string MapCase(const std::u16string& s, bool upper) {
    std::u16string out = s;
    for (size_t i = 0; i < out.size(); ++i) {
        const uint32_t c = out[i];
        if (c >= 0xD800 && c <= 0xDFFF) continue;
        const int32_t m = upper ? u_toupper(static_cast<int32_t>(c)) : u_tolower(static_cast<int32_t>(c));
        if (m >= 0 && m <= 0xFFFF) out[i] = static_cast<char16_t>(m); // simple mappings that stay in the BMP
    }
    return out;
}
} // namespace

uint32_t LcMapFlagsError(uint32_t flags) {
    if ((flags & ~(kLcmapMapFlags | kLcmapNormFlags | 0x1000000u)) != 0 || (flags & kLcmapMapFlags) == 0 ||
        ((flags & 0x100u) && (flags & 0x200u)) || ((flags & 0x400u) && (flags & (0x100u | 0x200u | 0x800u | 0x100000u | 0x200000u | 0x400000u | 0x800000u))) ||
        ((flags & 0x100000u) && (flags & 0x200000u)) || ((flags & 0x400000u) && (flags & 0x800000u)))
        return 1004u; // ERROR_INVALID_FLAGS
    return 0;
}

std::u16string LcMapText(uint32_t flags, const std::u16string& s) {
    std::u16string m = s;
    if (flags & 0x100u) m = MapCase(m, false);
    if (flags & 0x200u) m = MapCase(m, true);
    if (flags & 0x100000u) m = Transform(m, kCFStringTransformHiraganaKatakana, true); // LCMAP_HIRAGANA (katakana -> hiragana)
    if (flags & 0x200000u) m = Transform(m, kCFStringTransformHiraganaKatakana, false); // LCMAP_KATAKANA
    if (flags & 0x400000u) m = Transform(m, kCFStringTransformFullwidthHalfwidth, false); // LCMAP_HALFWIDTH
    if (flags & 0x800000u) m = Transform(m, kCFStringTransformFullwidthHalfwidth, true); // LCMAP_FULLWIDTH
    if (flags & 0x800u) { for (char16_t& c : m) c = static_cast<char16_t>((c << 8) | (c >> 8)); } // LCMAP_BYTEREV
    return m;
}

} // namespace nls

namespace {

void LcMapStringImpl(HybridCpuState& cpu, X86HybridExecutor& e, bool wide, const uint32_t* a) {
    // a: lcid, flags, src, cchSrc, dst, cchDst
    const uint32_t lcid = nls::ResolveLcid(a[0]);
    const uint32_t flags = a[1];
    const int32_t cch = static_cast<int32_t>(a[3]), cap = static_cast<int32_t>(a[5]);
    if (!lcid || !a[2] || cch == 0 || cch < -1 || cap < 0 || (cap > 0 && !a[4])) { Fail(cpu, 87u); return; }
    if (const uint32_t ferr = nls::LcMapFlagsError(flags)) { Fail(cpu, ferr); return; }
    const uint32_t acp = nls::AnsiCodePage(lcid);
    std::u16string s;
    if (wide) { if (!ReadGuestWideText(e, a[2], cch, s)) { Fail(cpu, 87u); return; } }
    else if (!ReadAnsiAsUtf16(e, a[2], cch, acp, s)) { Fail(cpu, 87u); return; }
    const bool had_nul = cch == -1 && !s.empty();
    if (had_nul) s.pop_back();

    if (flags & 0x400u) { // LCMAP_SORTKEY
        const std::vector<uint8_t> key = nls::SortKey(lcid, flags, s);
        if (key.empty()) { Fail(cpu, 87u); return; }
        WriteResult(cpu, e, a[4], static_cast<uint32_t>(cap), key.data(), static_cast<uint32_t>(key.size()), 1);
        return;
    }
    std::u16string m = nls::LcMapText(flags, s);
    if (had_nul) m.push_back(u'\0');
    if (wide) {
        WriteResult(cpu, e, a[4], static_cast<uint32_t>(cap), m.data(), static_cast<uint32_t>(m.size()), 2);
        return;
    }
    std::vector<uint8_t> bytes;
    uint32_t err = 0;
    // A character the mapping produced that the page cannot hold keeps its original byte.
    std::vector<uint8_t> src_bytes;
    ReadGuestBytesText(e, a[2], cch, src_bytes);
    if (!nls::Utf16ToMultiByte(acp, 0x400u, m.data(), static_cast<int32_t>(m.size()), nullptr, nullptr, bytes, err)) { Fail(cpu, err); return; }
    if (bytes.size() == src_bytes.size()) {
        for (size_t i = 0; i < bytes.size(); ++i) { if (bytes[i] == '?' && src_bytes[i] != '?') bytes[i] = src_bytes[i]; }
    }
    WriteResult(cpu, e, a[4], static_cast<uint32_t>(cap), bytes.data(), static_cast<uint32_t>(bytes.size()), 1);
}

// ---- GetDateFormat / GetTimeFormat --------------------------------------------------------------

void DateTimeFormatImpl(HybridCpuState& cpu, X86HybridExecutor& e, bool wide, bool is_time, const uint32_t* a) {
    // a: lcid, flags, time, format, out, cch
    const uint32_t lcid = nls::ResolveLcid(a[0]);
    const int32_t cap = static_cast<int32_t>(a[5]);
    if (!lcid || cap < 0 || (cap > 0 && !a[4])) { Fail(cpu, 87u); return; }
    nls::SysTime t;
    if (a[2]) {
        uint16_t w[8]{};
        if (!e.ReadGuestBytes(a[2], w, sizeof(w))) { Fail(cpu, 87u); return; }
        t = {w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]};
    } else {
        std::time_t tt = std::time(nullptr);
        std::tm tm{};
        localtime_r(&tt, &tm);
        t = {static_cast<uint16_t>(tm.tm_year + 1900), static_cast<uint16_t>(tm.tm_mon + 1), static_cast<uint16_t>(tm.tm_wday), static_cast<uint16_t>(tm.tm_mday),
             static_cast<uint16_t>(tm.tm_hour), static_cast<uint16_t>(tm.tm_min), static_cast<uint16_t>(tm.tm_sec), 0};
    }
    std::string pic_utf8;
    const std::string* pic = nullptr;
    if (a[3]) {
        std::u16string p;
        if (wide) { if (!ReadGuestWideText(e, a[3], -1, p)) { Fail(cpu, 87u); return; } }
        else if (!ReadAnsiAsUtf16(e, a[3], -1, nls::AnsiCodePage(lcid), p)) { Fail(cpu, 87u); return; }
        if (!p.empty()) p.pop_back();
        pic_utf8 = nls::ToUtf8(p);
        pic = &pic_utf8;
    }
    std::string text;
    uint32_t err = 0;
    const bool ok = is_time ? nls::FormatTime(lcid, a[1], t, pic, text, err) : nls::FormatDate(lcid, a[1], t, pic, text, err);
    if (!ok) { Fail(cpu, err); return; }
    std::u16string w = nls::FromUtf8(text);
    w.push_back(u'\0');
    if (wide) {
        WriteResult(cpu, e, a[4], static_cast<uint32_t>(cap), w.data(), static_cast<uint32_t>(w.size()), 2);
        return;
    }
    std::vector<uint8_t> bytes;
    if (!nls::Utf16ToMultiByte(nls::AnsiCodePage(lcid), 0, w.data(), static_cast<int32_t>(w.size()), nullptr, nullptr, bytes, err)) { Fail(cpu, err); return; }
    WriteResult(cpu, e, a[4], static_cast<uint32_t>(cap), bytes.data(), static_cast<uint32_t>(bytes.size()), 1);
}

} // namespace

void RegisterLocaleShims(X86HybridExecutor& exec) {
    // EnumSystemLocalesA / W(LOCALE_ENUMPROC, dwFlags): calls the guest procedure with "%08x" of each
    // supported LCID until it returns FALSE. The CRT's setlocale uses it to find a language.
    for (const bool wide : {false, true}) {
        exec.RegisterImportHandler(wide ? "EnumSystemLocalesW" : "EnumSystemLocalesA", [wide](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[2]{};
            if (!PopN(cpu, e, a, 2)) return false;
            if (!a[0]) return Fail(cpu, 87u);
            if (a[1] == 0u || (a[1] & ~7u)) return Fail(cpu, 1004u); // LCID_INSTALLED | LCID_SUPPORTED | LCID_ALTERNATE_SORTS
            const std::vector<uint32_t> lcids = nls::SupportedLcids();
            const uint32_t buf = e.HeapAllocBlock(32u, true);
            if (!buf) return Fail(cpu, 8u); // ERROR_NOT_ENOUGH_MEMORY
            cpu.regs[0] = com::GuestEnum(
                e, a[0], lcids.size(),
                [lcids, buf, wide](X86HybridExecutor& ex, size_t i) {
                    const std::string s = Fmt8(lcids[i]);
                    const std::u16string w(s.begin(), s.end());
                    if (wide) ex.WriteGuestBytes(buf, w.c_str(), (w.size() + 1u) * 2u);
                    else ex.WriteGuestBytes(buf, s.c_str(), s.size() + 1u);
                    return std::vector<uint32_t>{buf};
                },
                [buf](X86HybridExecutor& ex) { ex.HeapFreeBlock(buf); }, 1u);
            return true;
        });
    }

    exec.RegisterImportHandler("GetLocaleInfoA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{}; // Locale, LCType, lpLCData, cchData
        if (!PopN(cpu, e, a, 4)) return false;
        GetLocaleInfoImpl(cpu, e, false, a[0], a[1], a[2], a[3]);
        return true;
    });
    exec.RegisterImportHandler("GetLocaleInfoW", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        GetLocaleInfoImpl(cpu, e, true, a[0], a[1], a[2], a[3]);
        return true;
    });
    // GetLocaleInfoEx(name, LCType, buf, cch): the same values as GetLocaleInfoW for the named locale (null = user default).
    exec.RegisterImportHandler("GetLocaleInfoEx", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        uint32_t lcid = 0u; // LOCALE_USER_DEFAULT
        if (a[0]) {
            std::u16string n;
            if (!ReadGuestWideText(e, a[0], -1, n)) { Fail(cpu, 87u); return true; }
            if (!n.empty() && n.back() == u'\0') n.pop_back();
            lcid = nls::LocaleNameToLcid(nls::ToUtf8(n));
            if (!n.empty() && lcid == 0u) { Fail(cpu, 87u); return true; }
        }
        GetLocaleInfoImpl(cpu, e, true, lcid, a[1], a[2], a[3]);
        return true;
    });
    // int LCIDToLocaleName(LCID, LPWSTR, int cch, DWORD flags) / LCID LocaleNameToLCID(LPCWSTR, DWORD flags)
    exec.RegisterImportHandler("LCIDToLocaleName", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        std::string name;
        if (!nls::LcidToLocaleName(a[0], name)) { Fail(cpu, 87u); return true; }
        const std::u16string w = nls::FromUtf8(name) + u'\0';
        WriteResult(cpu, e, a[1], a[2], w.data(), static_cast<uint32_t>(w.size()), 2);
        return true;
    });
    exec.RegisterImportHandler("LocaleNameToLCID", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        if (!a[0]) { cpu.regs[0] = GetGuestLcid(); return true; } // LOCALE_NAME_USER_DEFAULT
        std::u16string n;
        if (!ReadGuestWideText(e, a[0], -1, n)) { Fail(cpu, 87u); return true; }
        if (!n.empty() && n.back() == u'\0') n.pop_back();
        const uint32_t lcid = n.empty() ? 0x007Fu : nls::LocaleNameToLcid(nls::ToUtf8(n)); // L"" is the invariant locale
        if (lcid == 0u) { Fail(cpu, 87u); return true; }
        cpu.regs[0] = lcid;
        return true;
    });
    for (const char* dn : {"GetUserDefaultLocaleName", "GetSystemDefaultLocaleName"}) {
        exec.RegisterImportHandler(dn, [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[2]{}; // buf, cch
            if (!PopN(cpu, e, a, 2)) return false;
            std::string name;
            if (!nls::LcidToLocaleName(0u, name)) name = "en-US";
            const std::u16string w = nls::FromUtf8(name) + u'\0';
            WriteResult(cpu, e, a[0], a[1], w.data(), static_cast<uint32_t>(w.size()), 2);
            return true;
        });
    }
    exec.RegisterImportHandler("IsValidLocale", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{}; // Locale, dwFlags (LCID_INSTALLED 1 / LCID_SUPPORTED 2)
        if (!PopN(cpu, e, a, 2)) return false;
        if (a[1] != 1u && a[1] != 2u) return Fail(cpu, 1004u);
        cpu.regs[0] = nls::ResolveLcid(a[0]) != 0u ? 1u : 0u;
        return true;
    });
    // CPINFO { UINT MaxCharSize; BYTE DefaultChar[2]; BYTE LeadByte[12]; } (20 bytes with padding). A DBCS
    // guest page (932/936/949/950) must report its lead bytes: the CRT's mbctype table and the game's own
    // typed-text path count bytes per character with them.
    exec.RegisterImportHandler("GetCPInfo", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{}; // CodePage, lpCPInfo
        if (!PopN(cpu, e, a, 2)) return false;
        uint32_t max = 0;
        uint8_t lead[12];
        if (!a[1] || !nls::CodePageInfo(a[0], max, lead)) return Fail(cpu, 87u);
        uint8_t info[20]{};
        std::memcpy(info, &max, 4);
        info[4] = '?'; // DefaultChar
        std::memcpy(info + 6, lead, 12);
        e.WriteGuestBytes(a[1], info, sizeof(info));
        cpu.regs[0] = 1u;
        return true;
    });
    exec.RegisterImportHandler("IsDBCSLeadByteEx", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{}; // CodePage, TestChar
        if (!PopN(cpu, e, a, 2)) return false;
        cpu.regs[0] = nls::IsDbcsLeadByte(a[0], static_cast<uint8_t>(a[1])) ? 1u : 0u;
        return true;
    });
    exec.RegisterImportHandler("IsDBCSLeadByte", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t b = 0;
        if (!e.Pop32(cpu, b)) return false;
        cpu.regs[0] = nls::IsDbcsLeadByte(0u, static_cast<uint8_t>(b)) ? 1u : 0u;
        return true;
    });
    exec.RegisterImportHandler("IsValidCodePage", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t cp = 0;
        if (!e.Pop32(cpu, cp)) return false;
        cpu.regs[0] = nls::IsValidCodePage(cp) ? 1u : 0u;
        return true;
    });
    exec.RegisterImportHandler("CompareStringA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[6]{};
        if (!PopN(cpu, e, a, 6)) return false;
        CompareStringImpl(cpu, e, false, a);
        return true;
    });
    exec.RegisterImportHandler("CompareStringW", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[6]{};
        if (!PopN(cpu, e, a, 6)) return false;
        CompareStringImpl(cpu, e, true, a);
        return true;
    });
    exec.RegisterImportHandler("GetStringTypeA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[5]{}; // Locale, dwInfoType, lpSrcStr, cchSrc, lpCharType
        if (!PopN(cpu, e, a, 5)) return false;
        GetStringTypeImpl(cpu, e, a[0], false, a[1], a[2], static_cast<int32_t>(a[3]), a[4]);
        return true;
    });
    exec.RegisterImportHandler("GetStringTypeW", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{}; // dwInfoType, lpSrcStr, cchSrc, lpCharType
        if (!PopN(cpu, e, a, 4)) return false;
        GetStringTypeImpl(cpu, e, 0, true, a[0], a[1], static_cast<int32_t>(a[2]), a[3]);
        return true;
    });
    exec.RegisterImportHandler("LCMapStringA", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[6]{};
        if (!PopN(cpu, e, a, 6)) return false;
        LcMapStringImpl(cpu, e, false, a);
        return true;
    });
    exec.RegisterImportHandler("LCMapStringW", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[6]{};
        if (!PopN(cpu, e, a, 6)) return false;
        LcMapStringImpl(cpu, e, true, a);
        return true;
    });
    for (const char* name : {"GetDateFormatA", "GetDateFormatW", "GetTimeFormatA", "GetTimeFormatW"}) {
        const std::string n = name;
        const bool wide = n.back() == 'W', is_time = n.find("Time") != std::string::npos;
        exec.RegisterImportHandler(n, [wide, is_time](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[6]{};
            if (!PopN(cpu, e, a, 6)) return false;
            DateTimeFormatImpl(cpu, e, wide, is_time, a);
            return true;
        });
    }

    exec.RegisterImportHandler("MultiByteToWideChar", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[6]{}; // CodePage, dwFlags, lpMultiByteStr, cbMultiByte, lpWideCharStr, cchWideChar
        if (!PopN(cpu, e, a, 6)) return false;
        const int32_t cb = static_cast<int32_t>(a[3]), cap = static_cast<int32_t>(a[5]);
        if (!a[2] || cap < 0 || (cap > 0 && !a[4])) return Fail(cpu, 87u);
        std::vector<uint8_t> src;
        if (cb == 0 || cb < -1 || !ReadGuestBytesText(e, a[2], cb, src)) return Fail(cpu, 87u);
        std::u16string out;
        uint32_t err = 0;
        if (!nls::MultiByteToUtf16(a[0], a[1], src.data(), static_cast<int32_t>(src.size()), out, err)) return Fail(cpu, err);
        // A NUL-terminated read already carries its NUL; convert with the explicit length.
        WriteResult(cpu, e, a[4], static_cast<uint32_t>(cap), out.data(), static_cast<uint32_t>(out.size()), 2);
        return true;
    });
    exec.RegisterImportHandler("WideCharToMultiByte", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[8]{}; // CodePage, dwFlags, lpWideCharStr, cchWideChar, lpMultiByteStr, cbMultiByte, lpDefaultChar, lpUsedDefaultChar
        if (!PopN(cpu, e, a, 8)) return false;
        const int32_t cch = static_cast<int32_t>(a[3]), cap = static_cast<int32_t>(a[5]);
        if (!a[2] || cap < 0 || (cap > 0 && !a[4])) return Fail(cpu, 87u);
        std::u16string src;
        if (cch == 0 || cch < -1 || !ReadGuestWideText(e, a[2], cch, src)) return Fail(cpu, 87u);
        const bool utf = a[0] == 65001u;
        uint8_t def = '?';
        const uint8_t* defp = nullptr;
        if (a[6] && e.ReadGuestBytes(a[6], &def, 1)) defp = &def;
        bool used = false;
        std::vector<uint8_t> out;
        uint32_t err = 0;
        // UTF-8 takes neither pointer (ERROR_INVALID_PARAMETER); other pages always track "used".
        if (!nls::Utf16ToMultiByte(a[0], a[1], src.data(), static_cast<int32_t>(src.size()), defp, (utf && !a[7]) ? nullptr : &used, out, err)) {
            return Fail(cpu, err);
        }
        if (a[7] && !utf) e.WriteGuestU32(a[7], used ? 1u : 0u);
        WriteResult(cpu, e, a[4], static_cast<uint32_t>(cap), out.data(), static_cast<uint32_t>(out.size()), 1);
        return true;
    });
}

} // namespace macky
