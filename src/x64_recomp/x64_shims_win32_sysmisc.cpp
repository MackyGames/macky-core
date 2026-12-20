// Small Win32 core APIs for PE32+ guests (see the header): power / affinity / priority, psapi, FormatMessage, date and time
// formats, string classification and comparison, lstrlen, ExpandEnvironmentStrings, FlushViewOfFile, GetStdHandle.

#include "macky/x64_recomp/x64_shims_win32_sysmisc.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <mach/mach.h>
#include <sys/sysctl.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>

namespace macky {

namespace sysmisc {

// ---- power / affinity ------------------------------------------------------------------------------------------------

PowerStatus QueryPower() {
    PowerStatus p;
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (!info) return p;
    CFStringRef providing = IOPSGetProvidingPowerSourceType(info);
    if (providing) p.ac_line = CFStringCompare(providing, CFSTR(kIOPSACPowerValue), 0) == kCFCompareEqualTo ? 1 : 0;
    CFArrayRef list = IOPSCopyPowerSourcesList(info);
    if (list) {
        for (CFIndex i = 0; i < CFArrayGetCount(list); ++i) {
            CFDictionaryRef d = IOPSGetPowerSourceDescription(info, CFArrayGetValueAtIndex(list, i));
            if (!d) continue;
            CFStringRef type = static_cast<CFStringRef>(CFDictionaryGetValue(d, CFSTR(kIOPSTypeKey)));
            if (!type || CFStringCompare(type, CFSTR(kIOPSInternalBatteryType), 0) != kCFCompareEqualTo) continue;
            int cur = 0, max = 0, to_empty = -1;
            auto num = [&](const char* key, int& out) {
                CFStringRef k = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
                CFNumberRef n = static_cast<CFNumberRef>(CFDictionaryGetValue(d, k));
                if (n && CFGetTypeID(n) == CFNumberGetTypeID()) CFNumberGetValue(n, kCFNumberIntType, &out);
                CFRelease(k);
            };
            num(kIOPSCurrentCapacityKey, cur);
            num(kIOPSMaxCapacityKey, max);
            num(kIOPSTimeToEmptyKey, to_empty);
            CFBooleanRef charging = static_cast<CFBooleanRef>(CFDictionaryGetValue(d, CFSTR(kIOPSIsChargingKey)));
            const bool is_charging = charging && CFBooleanGetValue(charging);
            const int pct = max > 0 ? std::min(100, std::max(0, cur * 100 / max)) : 255;
            p.battery_percent = static_cast<uint8_t>(pct);
            uint8_t flag = pct == 255 ? 255 : (pct > 66 ? 1 : (pct <= 5 ? 4 : (pct <= 33 ? 2 : 0)));
            if (is_charging) flag = pct == 255 ? 8 : static_cast<uint8_t>(flag | 8);
            p.battery_flag = flag;
            p.life_time = to_empty > 0 && !is_charging ? static_cast<uint32_t>(to_empty) * 60u : 0xFFFFFFFFu;
            break;
        }
        CFRelease(list);
    }
    CFRelease(info);
    return p;
}

uint64_t SystemAffinityMask() {
    int ncpu = 1;
    size_t len = sizeof(ncpu);
    if (sysctlbyname("hw.ncpu", &ncpu, &len, nullptr, 0) != 0 || ncpu < 1) ncpu = 1;
    const int n = std::min(ncpu, 64);
    return n == 64 ? ~0ull : ((1ull << n) - 1);
}

// ---- date / time -----------------------------------------------------------------------------------------------------

namespace {

constexpr const char* kMonths[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
constexpr const char* kDays[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};

void Append(std::u16string& out, const std::string& s) {
    for (unsigned char c : s) out.push_back(c);
}
void AppendNum(std::u16string& out, unsigned v, int min_digits) {
    char b[16];
    std::snprintf(b, sizeof(b), "%0*u", min_digits, v);
    Append(out, b);
}

// One pass over the pattern; `date` picks which letters are tokens (the others of the other family are literals).
std::u16string FormatPattern(const std::u16string& pattern, const X64SystemTime& t, bool date) {
    std::u16string out;
    for (size_t i = 0; i < pattern.size();) {
        const char16_t c = pattern[i];
        if (c == u'\'') {
            if (i + 1 < pattern.size() && pattern[i + 1] == u'\'') { out.push_back(u'\''); i += 2; continue; }
            ++i;
            while (i < pattern.size()) {
                if (pattern[i] == u'\'') {
                    if (i + 1 < pattern.size() && pattern[i + 1] == u'\'') { out.push_back(u'\''); i += 2; continue; }
                    ++i;
                    break;
                }
                out.push_back(pattern[i++]);
            }
            continue;
        }
        const bool token = date ? (c == u'd' || c == u'M' || c == u'y' || c == u'g') : (c == u'h' || c == u'H' || c == u'm' || c == u's' || c == u't');
        if (!token) { out.push_back(c); ++i; continue; }
        size_t n = 1;
        while (i + n < pattern.size() && pattern[i + n] == c) ++n;
        i += n;
        switch (c) {
            case u'd':
                if (n <= 2) AppendNum(out, t.day, n == 2 ? 2 : 1);
                else { const std::string d = kDays[t.day_of_week % 7]; Append(out, n == 3 ? d.substr(0, 3) : d); }
                break;
            case u'M':
                if (n <= 2) AppendNum(out, t.month, n == 2 ? 2 : 1);
                else { const std::string m = kMonths[(t.month ? t.month - 1 : 0) % 12]; Append(out, n == 3 ? m.substr(0, 3) : m); }
                break;
            case u'y':
                if (n == 1) AppendNum(out, t.year % 100, 1);
                else if (n == 2) AppendNum(out, t.year % 100, 2);
                else AppendNum(out, t.year, 4);
                break;
            case u'g': Append(out, "A.D."); break;
            case u'h': AppendNum(out, t.hour % 12 == 0 ? 12 : t.hour % 12, n >= 2 ? 2 : 1); break;
            case u'H': AppendNum(out, t.hour, n >= 2 ? 2 : 1); break;
            case u'm': AppendNum(out, t.minute, n >= 2 ? 2 : 1); break;
            case u's': AppendNum(out, t.second, n >= 2 ? 2 : 1); break;
            case u't': Append(out, n == 1 ? (t.hour < 12 ? "A" : "P") : (t.hour < 12 ? "AM" : "PM")); break;
            default: break;
        }
    }
    return out;
}

std::u16string W(const char* s) {
    std::u16string w;
    for (; *s; ++s) w.push_back(static_cast<unsigned char>(*s));
    return w;
}

} // namespace

std::u16string FormatDatePattern(const std::u16string& pattern, const X64SystemTime& t) { return FormatPattern(pattern, t, true); }
std::u16string FormatTimePattern(const std::u16string& pattern, const X64SystemTime& t) { return FormatPattern(pattern, t, false); }

std::u16string DefaultDatePattern(uint32_t flags) {
    constexpr uint32_t kShort = 0x1, kLong = 0x2, kYearMonth = 0x8, kMonthDay = 0x80;
    const uint32_t f = flags & (kShort | kLong | kYearMonth | kMonthDay);
    switch (f) {
        case 0:
        case kShort: return W("M/d/yyyy");
        case kLong: return W("dddd, MMMM d, yyyy");
        case kYearMonth: return W("MMMM yyyy");
        case kMonthDay: return W("MMMM d");
        default: return std::u16string();
    }
}

std::u16string DefaultTimePattern(uint32_t flags) {
    constexpr uint32_t kNoMinSec = 0x1, kNoSec = 0x2, kNoMarker = 0x4, k24 = 0x8;
    std::string p = (flags & k24) ? "HH" : "h";
    if (!(flags & kNoMinSec)) {
        p += ":mm";
        if (!(flags & kNoSec)) p += ":ss";
    }
    if (!(flags & (kNoMarker | k24))) p += " tt";
    return W(p.c_str());
}

bool NormalizeDate(X64SystemTime& t) {
    X64SystemTime probe = t;
    probe.hour = probe.minute = probe.second = probe.milliseconds = 0;
    uint64_t ft = 0;
    X64SystemTime out;
    if (!X64SystemTimeToFileTime(probe, ft) || !X64FileTimeToSystemTime(ft, out)) return false;
    t.day_of_week = out.day_of_week;
    return true;
}

// ---- character classes -----------------------------------------------------------------------------------------------

namespace {

constexpr uint16_t C1_UPPER = 1, C1_LOWER = 2, C1_DIGIT = 4, C1_SPACE = 8, C1_PUNCT = 0x10, C1_CNTRL = 0x20, C1_BLANK = 0x40,
                   C1_XDIGIT = 0x80, C1_ALPHA = 0x100, C1_DEFINED = 0x200;

bool IsUpperLetter(char16_t c) {
    return (c >= u'A' && c <= u'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9) || (c >= 0x400 && c <= 0x42F) ||
           (c >= 0x100 && c <= 0x17F && (c % 2 == 0));
}
bool IsLowerLetter(char16_t c) {
    return (c >= u'a' && c <= u'z') || c == 0xAA || c == 0xB5 || c == 0xBA || (c >= 0xDF && c <= 0xFF && c != 0xF7) ||
           (c >= 0x3B1 && c <= 0x3C9) || (c >= 0x430 && c <= 0x45F) || (c >= 0x100 && c <= 0x17F && (c % 2 == 1));
}
bool IsCaselessLetter(char16_t c) {
    return (c >= 0x3040 && c <= 0x30FF) || (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0x5D0 && c <= 0x5EA) ||
           (c >= 0x620 && c <= 0x64A) || (c >= 0xE01 && c <= 0xE30);
}

char16_t Fold(char16_t c) {
    if ((c >= u'A' && c <= u'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9) || (c >= 0x410 && c <= 0x42F))
        return static_cast<char16_t>(c + 32);
    if (c >= 0x400 && c <= 0x40F) return static_cast<char16_t>(c + 80);
    if (c >= 0x100 && c <= 0x137 && c % 2 == 0) return static_cast<char16_t>(c + 1);
    return c;
}

} // namespace

uint16_t CharType1(char16_t c) {
    uint16_t r = 0;
    if (c < 0x80) {
        if (c >= u'0' && c <= u'9') return C1_DIGIT | C1_XDIGIT;
        if (c >= u'A' && c <= u'Z') return static_cast<uint16_t>(C1_UPPER | C1_ALPHA | (c <= u'F' ? C1_XDIGIT : 0));
        if (c >= u'a' && c <= u'z') return static_cast<uint16_t>(C1_LOWER | C1_ALPHA | (c <= u'f' ? C1_XDIGIT : 0));
        if (c == u' ') return C1_SPACE | C1_BLANK;
        if (c == u'\t') return C1_CNTRL | C1_SPACE | C1_BLANK;
        if (c >= 0x0A && c <= 0x0D) return C1_CNTRL | C1_SPACE;
        if (c < 0x20 || c == 0x7F) return C1_CNTRL;
        return C1_PUNCT;
    }
    if (c < 0xA0) return C1_CNTRL;
    if (c == 0xA0) return C1_SPACE | C1_BLANK;
    if (c == 0x3000 || (c >= 0x2000 && c <= 0x200A)) return C1_SPACE | C1_BLANK;
    if (IsUpperLetter(c)) r |= C1_UPPER | C1_ALPHA;
    else if (IsLowerLetter(c)) r |= C1_LOWER | C1_ALPHA;
    else if (IsCaselessLetter(c)) r |= C1_ALPHA;
    if (r) return r;
    if (c < 0x100 || (c >= 0x2010 && c <= 0x2027) || (c >= 0x3001 && c <= 0x3003)) return C1_PUNCT;
    return C1_DEFINED;
}

uint16_t CharType2(char16_t c) {
    constexpr uint16_t kL2R = 1, kEuroNum = 3, kEuroSep = 4, kEuroTerm = 5, kCommonSep = 7, kBlockSep = 8, kSegSep = 9, kWhite = 0xA, kNeutral = 0xB;
    const uint16_t t1 = CharType1(c);
    if (c >= 0x5D0 && c <= 0x5EA) return 2; // C2_RIGHTTOLEFT
    if (t1 & C1_ALPHA) return kL2R;
    if (t1 & C1_DIGIT) return kEuroNum;
    if (c == u'\t') return kSegSep;
    if (c == u'\n' || c == u'\r' || c == 0x0B || c == 0x0C) return kBlockSep;
    if (t1 & C1_SPACE) return kWhite;
    if (t1 & C1_CNTRL) return 0;
    if (c == u'+' || c == u'-') return kEuroSep;
    if (c == u'#' || c == u'$' || c == u'%' || c == 0xA2 || c == 0xA3 || c == 0xA5 || c == 0xB0) return kEuroTerm;
    if (c == u',' || c == u'.' || c == u'/' || c == u':') return kCommonSep;
    if (t1 & C1_PUNCT) return kNeutral;
    return 0;
}

uint16_t CharType3(char16_t c) {
    constexpr uint16_t kNonspacing = 0x1, kSymbol = 0x8, kKatakana = 0x10, kHiragana = 0x20, kHalfwidth = 0x40, kFullwidth = 0x80,
                       kIdeograph = 0x100, kAlpha = 0x8000, kHighSurrogate = 0x800, kLowSurrogate = 0x1000;
    if (c >= 0xD800 && c <= 0xDBFF) return kHighSurrogate;
    if (c >= 0xDC00 && c <= 0xDFFF) return kLowSurrogate;
    if (c >= 0x300 && c <= 0x36F) return kNonspacing;
    if (c >= 0x3040 && c <= 0x309F) return kHiragana | kFullwidth | kAlpha;
    if (c >= 0x30A0 && c <= 0x30FF) return kKatakana | kFullwidth | kAlpha;
    if (c >= 0xFF61 && c <= 0xFF9F) return kKatakana | kHalfwidth | kAlpha;
    if (c >= 0xFF01 && c <= 0xFF5E) return kFullwidth;
    if (c >= 0x4E00 && c <= 0x9FFF) return kIdeograph | kAlpha;
    if (c < 0x80) {
        if (c == u'$' || c == u'+' || c == u'<' || c == u'=' || c == u'>' || c == u'^' || c == u'`' || c == u'|' || c == u'~') return kSymbol;
        return (CharType1(c) & C1_ALPHA) ? kAlpha : 0;
    }
    if (c == 0xA2 || c == 0xA3 || c == 0xA4 || c == 0xA5 || c == 0xA6 || c == 0xA7 || c == 0xA9 || c == 0xAC || c == 0xAE || c == 0xB0 ||
        c == 0xB1 || c == 0xD7 || c == 0xF7)
        return kSymbol;
    return (CharType1(c) & C1_ALPHA) ? kAlpha : 0;
}

// ---- comparison ------------------------------------------------------------------------------------------------------

int CompareStrings(const std::u16string& a, const std::u16string& b, uint32_t flags) {
    constexpr uint32_t kIgnoreCase = 0x1, kIgnoreNonspace = 0x2, kIgnoreSymbols = 0x4, kDigitsAsNumbers = 0x8, kLinguisticIgnoreCase = 0x10,
                       kLinguisticIgnoreDiacritic = 0x20, kStringSort = 0x1000, kIgnoreKana = 0x10000, kIgnoreWidth = 0x20000,
                       kLinguisticCasing = 0x08000000, kUseCpAcp = 0x40000000, kNoUserOverride = 0x80000000;
    constexpr uint32_t kValid = kIgnoreCase | kIgnoreNonspace | kIgnoreSymbols | kDigitsAsNumbers | kLinguisticIgnoreCase | kLinguisticIgnoreDiacritic |
                                kStringSort | kIgnoreKana | kIgnoreWidth | kLinguisticCasing | kUseCpAcp | kNoUserOverride;
    if (flags & ~kValid) return 0;
    const bool ignore_case = (flags & (kIgnoreCase | kLinguisticIgnoreCase)) != 0;
    auto key = [&](const std::u16string& s) {
        std::u16string k;
        for (char16_t c : s) {
            if ((flags & kIgnoreSymbols) && (CharType1(c) & (C1_PUNCT | C1_SPACE))) continue;
            if ((flags & (kIgnoreNonspace | kLinguisticIgnoreDiacritic)) && CharType3(c) == 0x1) continue;
            k.push_back(ignore_case ? Fold(c) : c);
        }
        return k;
    };
    const std::u16string ka = key(a), kb = key(b);
    // Primary level: case folded. A string that is a prefix of the other is the smaller one.
    const std::u16string fa = [&] { std::u16string r; for (char16_t c : ka) r.push_back(Fold(c)); return r; }();
    const std::u16string fb = [&] { std::u16string r; for (char16_t c : kb) r.push_back(Fold(c)); return r; }();
    if (fa != fb) return fa < fb ? 1 : 3;
    if (!ignore_case) {
        // Tertiary level: on a tie lower case sorts before upper case, as Windows does.
        for (size_t i = 0; i < ka.size() && i < kb.size(); ++i) {
            if (ka[i] == kb[i]) continue;
            const bool a_lower = Fold(ka[i]) == ka[i];
            return a_lower ? 1 : 3;
        }
    }
    return 2;
}

// ---- environment -----------------------------------------------------------------------------------------------------

std::u16string ExpandEnvironment(const std::u16string& src, const std::function<bool(const std::string&, std::string&)>& lookup) {
    std::u16string out;
    for (size_t i = 0; i < src.size();) {
        if (src[i] != u'%') { out.push_back(src[i++]); continue; }
        const size_t close = src.find(u'%', i + 1);
        if (close == std::u16string::npos) { out.append(src, i, std::u16string::npos); break; }
        std::string name;
        for (size_t k = i + 1; k < close; ++k) name.push_back(src[k] < 0x80 ? static_cast<char>(src[k]) : '?');
        std::string value;
        if (close > i + 1 && lookup(name, value)) {
            Append(out, value);
        } else {
            out.append(src, i, close - i + 1);
        }
        i = close + 1;
    }
    return out;
}

// ---- system messages -------------------------------------------------------------------------------------------------

const char* SystemMessage(uint32_t code) {
    static const std::map<uint32_t, const char*> kTable = {
        {0, "The operation completed successfully.\r\n"},
        {1, "Incorrect function.\r\n"},
        {2, "The system cannot find the file specified.\r\n"},
        {3, "The system cannot find the path specified.\r\n"},
        {4, "The system cannot open the file.\r\n"},
        {5, "Access is denied.\r\n"},
        {6, "The handle is invalid.\r\n"},
        {8, "Not enough memory resources are available to process this command.\r\n"},
        {14, "Not enough memory resources are available to complete this operation.\r\n"},
        {18, "There are no more files.\r\n"},
        {21, "The device is not ready.\r\n"},
        {24, "The program issued a command but the command length is incorrect.\r\n"},
        {32, "The process cannot access the file because it is being used by another process.\r\n"},
        {38, "Reached the end of the file.\r\n"},
        {50, "The request is not supported.\r\n"},
        {55, "The specified network resource or device is no longer available.\r\n"},
        {80, "The file exists.\r\n"},
        {87, "The parameter is incorrect.\r\n"},
        {109, "The pipe has been ended.\r\n"},
        {112, "There is not enough space on the disk.\r\n"},
        {120, "This function is not supported on this system.\r\n"},
        {122, "The data area passed to a system call is too small.\r\n"},
        {123, "The filename, directory name, or volume label syntax is incorrect.\r\n"},
        {126, "The specified module could not be found.\r\n"},
        {127, "The specified procedure could not be found.\r\n"},
        {183, "Cannot create a file when that file already exists.\r\n"},
        {193, "%1 is not a valid Win32 application.\r\n"},
        {203, "The system could not find the environment option that was entered.\r\n"},
        {258, "The wait operation timed out.\r\n"},
        {259, "No more data is available.\r\n"},
        {267, "The directory name is invalid.\r\n"},
        {298, "Too many posts were made to a semaphore.\r\n"},
        {317, "The system cannot find message text for message number 0x%1 in the message file for %2.\r\n"},
        {487, "Attempt to access invalid address.\r\n"},
        {995, "The I/O operation has been aborted because of either a thread exit or an application request.\r\n"},
        {996, "Overlapped I/O event is not in a signaled state.\r\n"},
        {997, "Overlapped I/O operation is in progress.\r\n"},
        {998, "Invalid access to memory location.\r\n"},
        {1004, "Invalid flags.\r\n"},
        {1114, "A dynamic link library (DLL) initialization routine failed.\r\n"},
        {1150, "The specified program requires a newer version of Windows.\r\n"},
        {1168, "Element not found.\r\n"},
        {1400, "Invalid window handle.\r\n"},
        {1450, "Insufficient system resources exist to complete the requested service.\r\n"},
        {1460, "This operation returned because the timeout period expired.\r\n"},
        {1813, "The specified resource type cannot be found in the image file.\r\n"},
        {5023, "The group or resource is not in the correct state to perform the requested operation.\r\n"},
    };
    auto it = kTable.find(code);
    return it == kTable.end() ? nullptr : it->second;
}

std::u16string ExpandMessage(const std::u16string& tmpl, const std::function<std::u16string(uint32_t, const std::u16string&)>& insert) {
    std::u16string out;
    for (size_t i = 0; i < tmpl.size();) {
        const char16_t c = tmpl[i];
        if (c != u'%') { out.push_back(c); ++i; continue; }
        if (i + 1 >= tmpl.size()) { ++i; break; }
        const char16_t d = tmpl[i + 1];
        if (d >= u'1' && d <= u'9') {
            size_t j = i + 1;
            uint32_t idx = 0;
            while (j < tmpl.size() && tmpl[j] >= u'0' && tmpl[j] <= u'9' && idx < 100) idx = idx * 10 + (tmpl[j++] - u'0');
            std::u16string fmt = u"s";
            if (j < tmpl.size() && tmpl[j] == u'!') {
                const size_t close = tmpl.find(u'!', j + 1);
                if (close != std::u16string::npos) { fmt = tmpl.substr(j + 1, close - j - 1); j = close + 1; }
            }
            out += insert(idx, fmt);
            i = j;
            continue;
        }
        i += 2;
        switch (d) {
            case u'0': return out; // end of the message, no trailing newline
            case u'n': out += u"\r\n"; break;
            case u'r': out.push_back(u'\r'); break;
            case u't': out.push_back(u'\t'); break;
            default: out.push_back(d); break; // %% %. %! %space ...
        }
    }
    return out;
}

} // namespace sysmisc

namespace {

using R = X64CpuState;
using E = X64HybridExecutor;
constexpr uint64_t kTebLastError = 0x68;
constexpr uint32_t kErrorInvalidHandle = 6, kErrorInvalidParameter = 87, kErrorInsufficientBuffer = 122, kErrorInvalidFlags = 1004,
                   kErrorModNotFound = 126, kErrorInvalidAddress = 487, kErrorMrMidNotFound = 317, kErrorNotEnoughMemory = 8;

void SetLastError(E& e, uint32_t code) { e.WriteU32(e.Teb() + kTebLastError, code); }
void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }
bool Fail(X64CpuState& cpu, E& e, uint32_t err, uint64_t ret = 0) {
    SetLastError(e, err);
    Ret(cpu, ret);
    return true;
}

constexpr size_t kMaxChars = 1u << 20;

// Units of a guest string: `count` units, or up to the NUL when count < 0 (then `terminated` is set when the NUL was seen).
std::u16string ReadUnits(const E& e, uint64_t va, int64_t count, bool wide) {
    std::u16string s;
    const size_t limit = count < 0 ? kMaxChars : static_cast<size_t>(std::min<int64_t>(count, kMaxChars));
    for (size_t i = 0; i < limit; ++i) {
        uint16_t c = 0;
        if (!e.ReadMem(va + i * (wide ? 2 : 1), &c, wide ? 2 : 1)) break;
        if (count < 0 && c == 0) break;
        s.push_back(c);
    }
    return s;
}

std::string ToAnsi(const std::u16string& w) {
    std::string s;
    for (char16_t c : w) s.push_back(c <= 0xFF ? static_cast<char>(c) : '?');
    return s;
}

// Writes `s` (+ NUL) in `wide` or ANSI units.
void WriteUnits(E& e, uint64_t va, const std::u16string& s, bool wide) {
    if (wide) {
        std::u16string z = s;
        z.push_back(0);
        e.WriteMem(va, z.data(), 2 * z.size());
    } else {
        std::string a = ToAnsi(s);
        e.WriteMem(va, a.c_str(), a.size() + 1);
    }
}

// Case-insensitive ASCII environment variable lookup, then a few Windows defaults the Mac environment does not have.
bool LookupVar(const std::vector<std::string>& env, const std::string& name, std::string& value) {
    auto lower = [](std::string s) { for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; };
    const std::string ln = lower(name);
    for (const std::string& kv : env) {
        const size_t eq = kv.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        if (lower(kv.substr(0, eq)) == ln) { value = kv.substr(eq + 1); return true; }
    }
    static const std::map<std::string, std::string> kDefaults = {
        {"systemroot", "C:\\Windows"}, {"windir", "C:\\Windows"}, {"systemdrive", "C:"}, {"programfiles", "C:\\Program Files"},
        {"programfiles(x86)", "C:\\Program Files (x86)"}, {"programdata", "C:\\ProgramData"}, {"public", "C:\\Users\\Public"},
        {"computername", "DESKTOP"}, {"os", "Windows_NT"}, {"number_of_processors", "1"}, {"processor_architecture", "AMD64"}};
    auto it = kDefaults.find(ln);
    if (it == kDefaults.end()) return false;
    value = it->second;
    return true;
}

struct State {
    X64Win32SysMiscOptions opt;
    uint32_t priority_class = 0x20; // NORMAL_PRIORITY_CLASS
    std::map<uint32_t, uint64_t> std_handles;
    bool IsSelf(uint64_t h) const { return opt.is_current_process ? opt.is_current_process(h) : h == ~0ull; }
};

// FormatMessage insert text for one `%n!fmt!` of the guest argument array (8-byte slots, the x64 va_list layout).
std::u16string FormatInsert(E& e, uint64_t args, uint32_t index, const std::u16string& fmt, bool fn_wide) {
    if (!args || index == 0) return std::u16string();
    uint64_t v = 0;
    if (!e.ReadU64(args + 8ull * (index - 1), v)) return std::u16string();
    size_t i = 0;
    std::string flags;
    while (i < fmt.size() && std::strchr("-+ #0", static_cast<char>(fmt[i] < 0x80 ? fmt[i] : 'x'))) flags.push_back(static_cast<char>(fmt[i++]));
    int width = 0, prec = -1;
    while (i < fmt.size() && fmt[i] >= u'0' && fmt[i] <= u'9') width = width * 10 + (fmt[i++] - u'0');
    if (i < fmt.size() && fmt[i] == u'.') {
        ++i;
        prec = 0;
        while (i < fmt.size() && fmt[i] >= u'0' && fmt[i] <= u'9') prec = prec * 10 + (fmt[i++] - u'0');
    }
    bool is64 = false;
    int str_width = 0; // 1 narrow (h), 2 wide (l / w)
    for (; i < fmt.size(); ++i) {
        if (fmt[i] == u'I' && i + 2 < fmt.size() && fmt[i + 1] == u'6' && fmt[i + 2] == u'4') { is64 = true; i += 2; }
        else if (fmt[i] == u'I') is64 = true;
        else if (fmt[i] == u'l' && i + 1 < fmt.size() && fmt[i + 1] == u'l') { is64 = true; ++i; }
        else if (fmt[i] == u'l' || fmt[i] == u'w') str_width = 2;
        else if (fmt[i] == u'h') str_width = 1;
        else break;
    }
    const char conv = i < fmt.size() ? static_cast<char>(fmt[i] < 0x80 ? fmt[i] : 's') : 's';
    std::u16string text;
    switch (conv) {
        case 's':
        case 'S': {
            bool wide = conv == 's' ? fn_wide : !fn_wide;
            if (str_width == 1) wide = false;
            else if (str_width == 2) wide = true;
            text = v ? ReadUnits(e, v, -1, wide) : u"(null)";
            if (prec >= 0 && text.size() > static_cast<size_t>(prec)) text.resize(static_cast<size_t>(prec));
            break;
        }
        case 'c':
        case 'C': text.push_back(static_cast<char16_t>(v & 0xFFFF)); break;
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'o':
        case 'p': {
            std::string f = "%" + flags;
            if (width) f += std::to_string(width);
            if (prec >= 0) f += "." + std::to_string(prec);
            char buf[96];
            if (conv == 'p') { std::snprintf(buf, sizeof(buf), "%016llX", static_cast<unsigned long long>(v)); }
            else if (conv == 'd' || conv == 'i') {
                f += "lld";
                std::snprintf(buf, sizeof(buf), f.c_str(), is64 ? static_cast<long long>(v) : static_cast<long long>(static_cast<int32_t>(v)));
            } else {
                f += std::string("ll") + conv;
                std::snprintf(buf, sizeof(buf), f.c_str(), is64 ? static_cast<unsigned long long>(v) : static_cast<unsigned long long>(static_cast<uint32_t>(v)));
            }
            for (const char* q = buf; *q; ++q) text.push_back(static_cast<unsigned char>(*q));
            return text;
        }
        default: break;
    }
    if (width > 0 && text.size() < static_cast<size_t>(width)) {
        const std::u16string pad(static_cast<size_t>(width) - text.size(), u' ');
        text = flags.find('-') != std::string::npos ? text + pad : pad + text;
    }
    return text;
}

} // namespace

void RegisterX64Win32SysMiscShims(X64HybridExecutor& ex, X64Win32SysMiscOptions options) {
    using H = X64HybridExecutor::ImportHandler;
    auto st = std::make_shared<State>();
    st->opt = std::move(options);
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };

    // ---- power / process --------------------------------------------------------------------------------------------
    // BOOL GetSystemPowerStatus(LPSYSTEM_POWER_STATUS): the 12-byte struct; the Mac's real power source (or AC online, no battery).
    reg("GetSystemPowerStatus", [st](X64CpuState& cpu, E& e) {
        const uint64_t p = e.Arg(0);
        if (!p) return Fail(cpu, e, kErrorInvalidParameter);
        const sysmisc::PowerStatus s = st->opt.power ? st->opt.power() : sysmisc::QueryPower();
        uint8_t b[12] = {s.ac_line, s.battery_flag, s.battery_percent, s.system_flag};
        std::memcpy(b + 4, &s.life_time, 4);
        std::memcpy(b + 8, &s.full_life_time, 4);
        if (!e.WriteMem(p, b, sizeof(b))) return Fail(cpu, e, 998);
        Ret(cpu, 1);
        return true;
    });
    // BOOL GetProcessAffinityMask(HANDLE, PDWORD_PTR process, PDWORD_PTR system): both are the host's logical processors.
    reg("GetProcessAffinityMask", [st](X64CpuState& cpu, E& e) {
        if (!st->IsSelf(e.Arg(0))) return Fail(cpu, e, kErrorInvalidHandle);
        const uint64_t proc = e.Arg(1), sys = e.Arg(2);
        if (!proc || !sys) return Fail(cpu, e, kErrorInvalidParameter);
        const uint64_t m = sysmisc::SystemAffinityMask();
        e.WriteU64(proc, m);
        e.WriteU64(sys, m);
        Ret(cpu, 1);
        return true;
    });
    // DWORD GetPriorityClass(HANDLE): the stored class (NORMAL_PRIORITY_CLASS 0x20 at the start).
    reg("GetPriorityClass", [st](X64CpuState& cpu, E& e) {
        if (!st->IsSelf(e.Arg(0))) return Fail(cpu, e, kErrorInvalidHandle);
        Ret(cpu, st->priority_class);
        return true;
    });
    // BOOL SetPriorityClass(HANDLE, DWORD): IDLE 0x40, BELOW_NORMAL 0x4000, NORMAL 0x20, ABOVE_NORMAL 0x8000, HIGH 0x80, REALTIME 0x100
    // (stored as HIGH without the privilege, as Windows does); PROCESS_MODE_BACKGROUND_BEGIN / END 0x100000 / 0x200000 are accepted.
    reg("SetPriorityClass", [st](X64CpuState& cpu, E& e) {
        if (!st->IsSelf(e.Arg(0))) return Fail(cpu, e, kErrorInvalidHandle);
        const uint32_t c = static_cast<uint32_t>(e.Arg(1));
        switch (c) {
            case 0x20: case 0x40: case 0x80: case 0x4000: case 0x8000: st->priority_class = c; break;
            case 0x100: st->priority_class = 0x80; break;
            case 0x100000: case 0x200000: break;
            default: return Fail(cpu, e, kErrorInvalidParameter);
        }
        Ret(cpu, 1);
        return true;
    });

    // ---- psapi ------------------------------------------------------------------------------------------------------
    // BOOL GetProcessMemoryInfo(HANDLE, PPROCESS_MEMORY_COUNTERS, DWORD cb): 72 bytes, 80 with PrivateUsage (_EX).
    auto memory_info = [st](X64CpuState& cpu, E& e) {
        if (!st->IsSelf(e.Arg(0))) return Fail(cpu, e, kErrorInvalidHandle);
        const uint64_t p = e.Arg(1);
        const uint32_t cb = static_cast<uint32_t>(e.Arg(2));
        if (!p) return Fail(cpu, e, kErrorInvalidParameter);
        if (cb < 72) return Fail(cpu, e, kErrorInsufficientBuffer);
        mach_task_basic_info_data_t mi{};
        mach_msg_type_number_t n = MACH_TASK_BASIC_INFO_COUNT;
        if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&mi), &n) != KERN_SUCCESS) return Fail(cpu, e, 5);
        task_events_info_data_t ev{};
        mach_msg_type_number_t en = TASK_EVENTS_INFO_COUNT;
        const uint32_t faults = task_info(mach_task_self(), TASK_EVENTS_INFO, reinterpret_cast<task_info_t>(&ev), &en) == KERN_SUCCESS
                                    ? static_cast<uint32_t>(ev.faults) : 0;
        const uint32_t full = cb >= 80 ? 80u : 72u;
        std::vector<uint8_t> b(full, 0);
        auto put64 = [&](size_t off, uint64_t v) { std::memcpy(b.data() + off, &v, 8); };
        std::memcpy(b.data(), &full, 4);
        std::memcpy(b.data() + 4, &faults, 4);
        put64(8, std::max<uint64_t>(mi.resident_size_max, mi.resident_size)); // PeakWorkingSetSize
        put64(16, mi.resident_size);                                           // WorkingSetSize
        put64(56, mi.virtual_size);                                            // PagefileUsage
        put64(64, mi.virtual_size);                                            // PeakPagefileUsage
        if (full == 80) put64(72, mi.virtual_size);                            // PrivateUsage
        if (!e.WriteMem(p, b.data(), b.size())) return Fail(cpu, e, 998);
        Ret(cpu, 1);
        return true;
    };
    reg("K32GetProcessMemoryInfo", memory_info);
    reg("GetProcessMemoryInfo", memory_info);

    // BOOL EnumProcessModules(HANDLE, HMODULE*, DWORD cb, LPDWORD needed): main image first, then the loader's modules.
    auto enum_modules = [st](X64CpuState& cpu, E& e) {
        if (!st->IsSelf(e.Arg(0))) return Fail(cpu, e, kErrorInvalidHandle);
        const uint64_t out = e.Arg(1), needed = e.Arg(3);
        const uint32_t cb = static_cast<uint32_t>(e.Arg(2));
        if (!needed) return Fail(cpu, e, kErrorInvalidParameter);
        std::vector<uint64_t> mods{e.ImageBase()};
        for (uint64_t b : e.LoaderModuleBases())
            if (b != e.ImageBase()) mods.push_back(b);
        const uint32_t total = static_cast<uint32_t>(mods.size() * 8);
        const uint32_t fits = std::min<uint32_t>(cb / 8 * 8, total);
        if (out && fits) e.WriteMem(out, mods.data(), fits);
        e.WriteU32(needed, total);
        Ret(cpu, 1);
        return true;
    };
    reg("K32EnumProcessModules", enum_modules);
    reg("EnumProcessModules", enum_modules);
    reg("K32EnumProcessModulesEx", enum_modules); // dwFilterFlag (arg 4) is accepted: every module is "32 and 64 bit"
    reg("EnumProcessModulesEx", enum_modules);

    // Full Windows path of a module of this process: the main image or a loader module under System32.
    auto module_path = [st](E& e, uint64_t hmod, std::string& path) {
        if (hmod == 0 || hmod == e.ImageBase()) { path = st->opt.module_path; return true; }
        const std::string dll = e.LoaderModuleName(hmod);
        if (dll.empty()) return false;
        path = "C:\\Windows\\System32\\" + dll;
        return true;
    };
    // DWORD GetModuleFileNameEx{A,W}(HANDLE, HMODULE, buf, size) and GetModuleBaseName{A,W}: the same resolution as GetModuleFileName;
    // truncates to size - 1 units and reports ERROR_INSUFFICIENT_BUFFER (the return is `size` then).
    auto name_of = [st, module_path](bool wide, bool base_only) {
        return [st, module_path, wide, base_only](X64CpuState& cpu, E& e) {
            if (!st->IsSelf(e.Arg(0))) return Fail(cpu, e, kErrorInvalidHandle);
            const uint64_t buf = e.Arg(2);
            const uint32_t size = static_cast<uint32_t>(e.Arg(3));
            std::string path;
            if (!module_path(e, e.Arg(1), path)) return Fail(cpu, e, kErrorModNotFound);
            if (base_only) { const size_t sl = path.rfind('\\'); if (sl != std::string::npos) path = path.substr(sl + 1); }
            if (size == 0 || !buf) return Fail(cpu, e, kErrorInsufficientBuffer);
            const size_t n = std::min<size_t>(path.size(), size - 1);
            std::u16string w;
            for (unsigned char c : path.substr(0, n)) w.push_back(c);
            WriteUnits(e, buf, w, wide);
            if (n < path.size()) { SetLastError(e, kErrorInsufficientBuffer); Ret(cpu, size); }
            else Ret(cpu, n);
            return true;
        };
    };
    reg("K32GetModuleFileNameExA", name_of(false, false));
    reg("K32GetModuleFileNameExW", name_of(true, false));
    reg("GetModuleFileNameExA", name_of(false, false));
    reg("GetModuleFileNameExW", name_of(true, false));
    reg("K32GetModuleBaseNameA", name_of(false, true));
    reg("K32GetModuleBaseNameW", name_of(true, true));
    reg("GetModuleBaseNameA", name_of(false, true));
    reg("GetModuleBaseNameW", name_of(true, true));

    // ---- FormatMessage ----------------------------------------------------------------------------------------------
    // DWORD FormatMessage{A,W}(flags, source, id, lang, buffer, size, va_list args): the length without the NUL, 0 on failure.
    auto format_message = [](bool wide) {
        return [wide](X64CpuState& cpu, E& e) {
            constexpr uint32_t kAlloc = 0x100, kIgnoreInserts = 0x200, kFromString = 0x400, kFromHmodule = 0x800, kFromSystem = 0x1000, kWidthMask = 0xFF;
            const uint32_t flags = static_cast<uint32_t>(e.Arg(0));
            const uint64_t source = e.Arg(1), buffer = e.Arg(4), args = e.Arg(6);
            const uint32_t id = static_cast<uint32_t>(e.Arg(2)), nsize = static_cast<uint32_t>(e.Arg(5));
            if (!buffer || ((flags & kFromString) && (flags & (kFromHmodule | kFromSystem)))) return Fail(cpu, e, kErrorInvalidParameter);
            std::u16string text;
            bool system_text = false;
            if (flags & kFromString) {
                if (!source) return Fail(cpu, e, kErrorInvalidParameter);
                text = ReadUnits(e, source, -1, wide);
            } else if (flags & kFromSystem) {
                const char* m = sysmisc::SystemMessage(id & 0xFFFF);
                if (!m) return Fail(cpu, e, kErrorMrMidNotFound);
                for (const char* p = m; *p; ++p) text.push_back(static_cast<unsigned char>(*p));
                system_text = true;
            } else {
                return Fail(cpu, e, kErrorMrMidNotFound); // message tables of modules are not modelled
            }
            const uint32_t width = flags & kWidthMask;
            if (width != 0) { // line breaks of the definition become spaces (0xFF keeps them); the trailing one goes away
                if (width != kWidthMask) {
                    std::u16string t;
                    for (size_t i = 0; i < text.size(); ++i) {
                        if (text[i] == u'\r' && i + 1 < text.size() && text[i + 1] == u'\n') { t.push_back(u' '); ++i; }
                        else if (text[i] == u'\n') t.push_back(u' ');
                        else t.push_back(text[i]);
                    }
                    text = t;
                }
                while (!text.empty() && (text.back() == u'\n' || text.back() == u'\r' || (system_text && width != kWidthMask && text.back() == u' '))) text.pop_back();
            }
            if (!(flags & kIgnoreInserts)) text = sysmisc::ExpandMessage(text, [&](uint32_t i, const std::u16string& f) { return FormatInsert(e, args, i, f, wide); });
            const size_t unit = wide ? 2 : 1;
            const size_t len = wide ? text.size() : ToAnsi(text).size();
            if (flags & kAlloc) {
                const uint64_t p = e.HeapAlloc(std::max<uint64_t>(len + 1, nsize) * unit, true);
                if (!p) return Fail(cpu, e, kErrorNotEnoughMemory);
                WriteUnits(e, p, text, wide);
                e.WriteU64(buffer, p);
            } else {
                if (nsize < len + 1) return Fail(cpu, e, kErrorInsufficientBuffer);
                WriteUnits(e, buffer, text, wide);
            }
            SetLastError(e, 0);
            Ret(cpu, len);
            return true;
        };
    };
    reg("FormatMessageA", format_message(false));
    reg("FormatMessageW", format_message(true));

    // ---- date / time ------------------------------------------------------------------------------------------------
    auto local_now = [](E& e) {
        const uint64_t ft = e.SystemFileTime();
        X64SystemTime utc;
        X64FileTimeToSystemTime(ft, utc);
        int32_t bias = 0;
        X64TimeZoneIdAt(X64TimeZoneFromHost(utc.year), ft, &bias);
        X64SystemTime local = utc;
        X64FileTimeToSystemTime(ft - static_cast<int64_t>(bias) * 600000000ll, local);
        return local;
    };
    // int GetDateFormat{A,W,Ex}(locale, flags, SYSTEMTIME*, format, buf, cch[, calendar]) and GetTimeFormat{A,W,Ex}: same positions.
    // The result counts the NUL; cch == 0 asks for the size. With an explicit format the flags must not pick a pattern.
    auto date_time = [local_now](bool date, bool wide, bool ex) {
        return [=](X64CpuState& cpu, E& e) {
            const uint32_t flags = static_cast<uint32_t>(e.Arg(1));
            const uint64_t pt = e.Arg(2), pf = e.Arg(3), buf = e.Arg(4);
            const int32_t cch = static_cast<int32_t>(e.Arg(5));
            if (cch < 0 || (cch > 0 && !buf) || (ex && date && e.Arg(6) != 0)) return Fail(cpu, e, kErrorInvalidParameter);
            X64SystemTime t = local_now(e);
            if (pt) {
                uint8_t b[16];
                if (!e.ReadMem(pt, b, 16)) return Fail(cpu, e, kErrorInvalidParameter);
                uint16_t f[8];
                std::memcpy(f, b, 16);
                t = {f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7]};
                const bool ok = date ? sysmisc::NormalizeDate(t) : (t.hour < 24 && t.minute < 60 && t.second < 60 && t.milliseconds < 1000);
                if (!ok) return Fail(cpu, e, kErrorInvalidParameter);
            }
            std::u16string pattern;
            if (pf) {
                if (flags & (date ? 0x8Bu : 0xFu)) return Fail(cpu, e, kErrorInvalidFlags);
                pattern = ReadUnits(e, pf, -1, wide);
            } else {
                pattern = date ? sysmisc::DefaultDatePattern(flags) : sysmisc::DefaultTimePattern(flags);
                if (pattern.empty()) return Fail(cpu, e, kErrorInvalidFlags);
            }
            const std::u16string text = date ? sysmisc::FormatDatePattern(pattern, t) : sysmisc::FormatTimePattern(pattern, t);
            const uint32_t need = static_cast<uint32_t>(text.size() + 1);
            if (cch == 0) { SetLastError(e, 0); Ret(cpu, need); return true; }
            if (static_cast<uint32_t>(cch) < need) return Fail(cpu, e, kErrorInsufficientBuffer);
            WriteUnits(e, buf, text, wide);
            SetLastError(e, 0);
            Ret(cpu, need);
            return true;
        };
    };
    reg("GetDateFormatEx", date_time(true, true, true));
    reg("GetDateFormatW", date_time(true, true, false));
    reg("GetDateFormatA", date_time(true, false, false));
    reg("GetTimeFormatEx", date_time(false, true, true));
    reg("GetTimeFormatW", date_time(false, true, false));
    reg("GetTimeFormatA", date_time(false, false, false));

    // ---- strings ----------------------------------------------------------------------------------------------------
    // BOOL GetStringTypeExW(locale, type, src, cch, WORD* out) / GetStringTypeW(type, src, cch, out) / ...A: one WORD per unit
    // (cch == -1 counts the NUL too). CT_CTYPE1 1, CT_CTYPE2 2, CT_CTYPE3 4.
    auto string_type = [](bool wide, bool with_locale) {
        return [wide, with_locale](X64CpuState& cpu, E& e) {
            const int o = with_locale ? 1 : 0;
            const uint32_t type = static_cast<uint32_t>(e.Arg(o));
            const uint64_t src = e.Arg(o + 1), out = e.Arg(o + 3);
            int32_t cch = static_cast<int32_t>(e.Arg(o + 2));
            if ((type != 1 && type != 2 && type != 4) || !src || !out || cch == 0 || cch < -1) return Fail(cpu, e, kErrorInvalidParameter);
            std::u16string s = ReadUnits(e, src, cch, wide);
            if (cch == -1) s.push_back(0);
            std::vector<uint16_t> r;
            for (char16_t c : s) r.push_back(type == 1 ? sysmisc::CharType1(c) : type == 2 ? sysmisc::CharType2(c) : sysmisc::CharType3(c));
            if (!e.WriteMem(out, r.data(), 2 * r.size())) return Fail(cpu, e, 998);
            Ret(cpu, 1);
            return true;
        };
    };
    reg("GetStringTypeExW", string_type(true, true));
    reg("GetStringTypeExA", string_type(false, true));
    reg("GetStringTypeA", string_type(false, true));
    reg("GetStringTypeW", string_type(true, false));

    // int CompareString{A,W}(locale, flags, s1, c1, s2, c2); CompareStringEx(name, flags, s1, c1, s2, c2, version, reserved, lparam).
    auto compare = [](bool wide) {
        return [wide](X64CpuState& cpu, E& e) {
            const uint64_t a = e.Arg(2), b = e.Arg(4);
            const int32_t ca = static_cast<int32_t>(e.Arg(3)), cb = static_cast<int32_t>(e.Arg(5));
            if (!a || !b || ca < -1 || cb < -1) return Fail(cpu, e, kErrorInvalidParameter);
            const int r = sysmisc::CompareStrings(ReadUnits(e, a, ca, wide), ReadUnits(e, b, cb, wide), static_cast<uint32_t>(e.Arg(1)));
            if (r == 0) return Fail(cpu, e, kErrorInvalidFlags);
            SetLastError(e, 0);
            Ret(cpu, r);
            return true;
        };
    };
    reg("CompareStringA", compare(false));
    reg("CompareStringW", compare(true));
    reg("CompareStringEx", compare(true));
    // int CompareStringOrdinal(s1, c1, s2, c2, BOOL ignoreCase): by code unit (upper-cased when ignoring case).
    reg("CompareStringOrdinal", [](X64CpuState& cpu, E& e) {
        const uint64_t a = e.Arg(0), b = e.Arg(2);
        const int32_t ca = static_cast<int32_t>(e.Arg(1)), cb = static_cast<int32_t>(e.Arg(3));
        if (!a || !b || ca < -1 || cb < -1) return Fail(cpu, e, kErrorInvalidParameter);
        std::u16string sa = ReadUnits(e, a, ca, true), sb = ReadUnits(e, b, cb, true);
        if (e.Arg(4) & 0xFF) {
            auto up = [](std::u16string& s) { for (char16_t& c : s) if (c >= u'a' && c <= u'z') c -= 32; else if (c >= 0xE0 && c <= 0xFE && c != 0xF7) c -= 32; };
            up(sa);
            up(sb);
        }
        Ret(cpu, sa == sb ? 2 : (sa < sb ? 1 : 3));
        return true;
    });
    // int lstrlen{A,W}(str): NULL (or an unreadable pointer) is 0, as on Windows.
    reg("lstrlenA", [](X64CpuState& cpu, E& e) { Ret(cpu, e.Arg(0) ? ReadUnits(e, e.Arg(0), -1, false).size() : 0); return true; });
    reg("lstrlenW", [](X64CpuState& cpu, E& e) { Ret(cpu, e.Arg(0) ? ReadUnits(e, e.Arg(0), -1, true).size() : 0); return true; });

    // ---- environment / memory / console ---------------------------------------------------------------------------------
    // DWORD ExpandEnvironmentStrings{A,W}(src, dst, size): the size needed with the NUL; nothing is written when it does not fit.
    auto expand = [st](bool wide) {
        return [st, wide](X64CpuState& cpu, E& e) {
            const uint64_t src = e.Arg(0), dst = e.Arg(1);
            const uint32_t size = static_cast<uint32_t>(e.Arg(2));
            if (!src) return Fail(cpu, e, kErrorInvalidParameter);
            const std::u16string out = sysmisc::ExpandEnvironment(
                ReadUnits(e, src, -1, wide), [&](const std::string& n, std::string& v) { return LookupVar(st->opt.environment, n, v); });
            const uint32_t need = static_cast<uint32_t>((wide ? out.size() : ToAnsi(out).size()) + 1);
            if (dst && size >= need) WriteUnits(e, dst, out, wide);
            SetLastError(e, 0);
            Ret(cpu, need);
            return true;
        };
    };
    reg("ExpandEnvironmentStringsA", expand(false));
    reg("ExpandEnvironmentStringsW", expand(true));
    // BOOL FlushViewOfFile(base, bytes): the address must be mapped; the guest's views live in guest memory and are
    // written back when they are unmapped, so there is nothing else to flush.
    reg("FlushViewOfFile", [](X64CpuState& cpu, E& e) {
        if (!e.Memory().IsMapped(e.Arg(0), 1)) return Fail(cpu, e, kErrorInvalidAddress);
        Ret(cpu, 1);
        return true;
    });
    // HANDLE GetStdHandle(DWORD -10 / -11 / -12): a process without a console has none (NULL, no error) until SetStdHandle.
    reg("GetStdHandle", [st](X64CpuState& cpu, E& e) {
        const uint32_t n = static_cast<uint32_t>(e.Arg(0));
        if (n != 0xFFFFFFF6u && n != 0xFFFFFFF5u && n != 0xFFFFFFF4u) return Fail(cpu, e, kErrorInvalidHandle, ~0ull); // INVALID_HANDLE_VALUE
        auto it = st->std_handles.find(n);
        SetLastError(e, 0);
        Ret(cpu, it == st->std_handles.end() ? 0 : it->second);
        return true;
    });
    reg("SetStdHandle", [st](X64CpuState& cpu, E& e) {
        const uint32_t n = static_cast<uint32_t>(e.Arg(0));
        if (n != 0xFFFFFFF6u && n != 0xFFFFFFF5u && n != 0xFFFFFFF4u) return Fail(cpu, e, kErrorInvalidHandle);
        st->std_handles[n] = e.Arg(1);
        Ret(cpu, 1);
        return true;
    });

    // ---- ETW eventing provider (api-ms-win-eventing-provider-l1-1-0.dll / advapi32 / ntdll) ----------------------------
    // No ETW trace sessions are active on macOS: registration hands out unique non-zero REGHANDLEs and writes succeed as no-ops.
    auto next_etw = std::make_shared<uint64_t>(0x4554570000000001ull);
    auto etw_register = [next_etw](X64CpuState& cpu, E& e) {
        const uint64_t reg_handle = e.Arg(3);
        if (!e.Arg(0) || !reg_handle) { Ret(cpu, kErrorInvalidParameter); return true; }
        e.WriteU64(reg_handle, (*next_etw)++);
        Ret(cpu, 0);
        return true;
    };
    auto etw_ok = [](X64CpuState& cpu, E&) { Ret(cpu, 0); return true; };
    auto etw_disabled = [](X64CpuState& cpu, E&) { Ret(cpu, 0); return true; }; // BOOLEAN FALSE (not enabled)
    reg("EventRegister", etw_register);
    reg("EtwEventRegister", etw_register);
    reg("EventUnregister", etw_ok);
    reg("EtwEventUnregister", etw_ok);
    reg("EventWrite", etw_ok);
    reg("EtwEventWrite", etw_ok);
    reg("EventWriteTransfer", etw_ok);
    reg("EtwEventWriteTransfer", etw_ok);
    reg("EventWriteEx", etw_ok);
    reg("EtwEventWriteEx", etw_ok);
    reg("EventWriteString", etw_ok);
    reg("EventSetInformation", etw_ok);
    reg("EtwEventSetInformation", etw_ok);
    reg("EventEnabled", etw_disabled);
    reg("EtwEventEnabled", etw_disabled);
    reg("EventProviderEnabled", etw_disabled);
    reg("EtwEventProviderEnabled", etw_disabled);
    // ---- Classic (WPP / MOF) trace providers (api-ms-win-eventing-classicprovider-l1-1-0.dll / advapi32) ---------------
    // As on a Windows with no trace session enabling the provider: registration succeeds and hands out handles, the
    // control callback (RequestAddress) is never called, so the logger handle, enable flags and level stay 0.
    reg("RegisterTraceGuidsW", [next_etw](X64CpuState& cpu, E& e) {
        const uint64_t request = e.Arg(0), control_guid = e.Arg(2), count = e.Arg(3) & 0xFFFFFFFFull, regs = e.Arg(4);
        const uint64_t out = e.Arg(7);
        if (!request || !control_guid || !out || (count && !regs)) { Ret(cpu, kErrorInvalidParameter); return true; }
        for (uint64_t i = 0; i < count; ++i) e.WriteU64(regs + 16 * i + 8, (*next_etw)++); // TRACE_GUID_REGISTRATION.RegHandle
        e.WriteU64(out, (*next_etw)++);
        Ret(cpu, 0);
        return true;
    });
    reg("UnregisterTraceGuids", etw_ok);
    // Only valid inside the control callback (the WNODE_HEADER it receives); no session ever calls it here.
    reg("GetTraceLoggerHandle", [](X64CpuState& cpu, E& e) {
        SetLastError(e, kErrorInvalidHandle);
        Ret(cpu, ~0ull); // (TRACEHANDLE)INVALID_HANDLE_VALUE
        return true;
    });
    auto trace_disabled = [](X64CpuState& cpu, E& e) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; };
    reg("GetTraceEnableFlags", trace_disabled);
    reg("GetTraceEnableLevel", trace_disabled);
    // WPP only calls it once a session enabled the provider; with the no-session logger handle it fails like Windows.
    reg("TraceMessage", [](X64CpuState& cpu, E&) { Ret(cpu, kErrorInvalidHandle); return true; });
    reg("TraceMessageVa", [](X64CpuState& cpu, E&) { Ret(cpu, kErrorInvalidHandle); return true; });
    reg("EventActivityIdControl", [](X64CpuState& cpu, E& e) {
        const uint32_t code = static_cast<uint32_t>(e.Arg(0));
        const uint64_t guid = e.Arg(1);
        if (!guid) { Ret(cpu, kErrorInvalidParameter); return true; }
        if (code == 1 || code == 3) { // EVENT_ACTIVITY_CTRL_GET_ID / CREATE_ID
            uint64_t z[2] = {0x4554574143540001ull, 0x0000000000000001ull};
            e.WriteMem(guid, z, 16);
        }
        Ret(cpu, 0);
        return true;
    });
}

} // namespace macky
