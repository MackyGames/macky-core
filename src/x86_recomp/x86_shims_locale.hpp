#pragma once
// NLS shims of KERNEL32 for the 32-bit guest (language, text and number/date formats).
// Registered last in RegisterBuiltinShims so they win over the older, simpler handlers in
// x86_shims_kernel*.cpp. The pure helpers in macky::nls are exposed for tests.

#include "macky/x86_hybrid.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace macky {

// EnumSystemLocalesA, GetLocaleInfoA/W, IsValidLocale, IsValidCodePage, CompareStringA/W,
// GetStringTypeA/W, LCMapStringA/W, GetDateFormatA/W, GetTimeFormatA/W,
// MultiByteToWideChar, WideCharToMultiByte. GetACP/GetOEMCP and the locale-name imports live in x86_shims_kernel.cpp and read nls::AnsiCodePage(0) / locale_data.
void RegisterLocaleShims(X86HybridExecutor& exec);

namespace nls {

constexpr uint32_t kCstrLessThan = 1, kCstrEqual = 2, kCstrGreaterThan = 3;

struct SysTime { // SYSTEMTIME
    uint16_t year = 0, month = 0, day_of_week = 0, day = 0, hour = 0, minute = 0, second = 0, ms = 0;
};

// LOCALE_USER_DEFAULT / SYSTEM_DEFAULT / NEUTRAL / INVARIANT map to the guest language
// (macky::GetGuestLcid). Returns the LCID of a supported locale, or 0; an unlisted sublanguage
// (es-CO) resolves to the first supported locale of its primary language (es-ES).
uint32_t ResolveLcid(uint32_t lcid);
// Every supported LCID, ascending.
std::vector<uint32_t> SupportedLcids();
// Value of one LCTYPE (flags already stripped) as UTF-8; false for an unknown LCTYPE.
bool LocaleInfo(uint32_t lcid, uint32_t lctype, std::string& utf8);
uint32_t AnsiCodePage(uint32_t lcid); // IDEFAULTANSICODEPAGE of the locale (0 if unknown); lcid 0 = guest language (GetACP)
uint32_t OemCodePage(uint32_t lcid);  // IDEFAULTCODEPAGE (GetOEMCP for lcid 0)
// Locale names for LCIDToLocaleName / LocaleNameToLCID / GetLocaleInfoEx, from macky::locale_data (the table x64 uses).
// LocaleNameToLcid: 0 when the name is unknown.
bool LcidToLocaleName(uint32_t lcid, std::string& name);
uint32_t LocaleNameToLcid(const std::string& name);
bool IsValidCodePage(uint32_t cp);
// GetCPInfo: MaxCharSize and the LeadByte ranges (pairs, zero-terminated) of a code page; CP_ACP, CP_OEMCP and
// CP_THREAD_ACP are the guest language's pages. False for an unknown page.
bool CodePageInfo(uint32_t cp, uint32_t& max_char_size, uint8_t lead[12]);
bool IsDbcsLeadByte(uint32_t cp, uint8_t b); // IsDBCSLeadByteEx (cp 0 = guest ANSI page)

// Linguistic comparison (CSTR_*); 0 with `error` set on invalid flags.
uint32_t Compare(uint32_t lcid, uint32_t flags, const std::u16string& a, const std::u16string& b, uint32_t& error);
// LCMAP_SORTKEY bytes of `s` (byte-wise memcmp order agrees with Compare).
std::vector<uint8_t> SortKey(uint32_t lcid, uint32_t flags, const std::u16string& s);
// LCMapString flag validation (0, or ERROR_INVALID_FLAGS) and the text mappings (case, kana, width, byte reversal) of a
// request that is not LCMAP_SORTKEY. Shared by the 32-bit and the x64 shims.
uint32_t LcMapFlagsError(uint32_t flags);
std::u16string LcMapText(uint32_t flags, const std::u16string& s);

// GetDateFormat / GetTimeFormat; `picture` null = locale format. UTF-8 result, false on error.
bool FormatDate(uint32_t lcid, uint32_t flags, const SysTime& t, const std::string* picture, std::string& out, uint32_t& error);
bool FormatTime(uint32_t lcid, uint32_t flags, const SysTime& t, const std::string* picture, std::string& out, uint32_t& error);

// MultiByteToWideChar / WideCharToMultiByte over host buffers. cch -1 = NUL-terminated and the
// NUL is converted too. Return false with `error` (Win32 code) on failure.
bool MultiByteToUtf16(uint32_t cp, uint32_t flags, const uint8_t* src, int32_t cb, std::u16string& out, uint32_t& error);
bool Utf16ToMultiByte(uint32_t cp, uint32_t flags, const char16_t* src, int32_t cch, const uint8_t* default_char,
                      bool* used_default, std::vector<uint8_t>& out, uint32_t& error);

} // namespace nls
} // namespace macky
