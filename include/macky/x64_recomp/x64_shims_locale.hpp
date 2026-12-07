#pragma once

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace macky {

// Windows user locale as the guest sees it (a name, LCID and code pages from the table shared with x86).
struct X64UserLocale {
    std::string name = "en-US"; // BCP-47, e.g. "es-CO"
    uint32_t lcid = 0x0409;
    uint32_t ansi_cp = 1252;
    uint32_t oem_cp = 437;
    std::string host;            // where it came from ("guest LCID 0x0C0A"), "" when the caller gave the name
    bool exact = true;           // false when the requested locale had no row of its own and a neighbour was used
};

// The language the player chose for the game: macky::GetGuestLcid() (MACKY_LANG > idioma.cfg > macOS language, resolved
// by the host and applied with SetGuestLcid; 0x0409 by default). The macOS region is NOT read here. An LCID without a
// row of its own resolves to the first locale of its language (exact = false).
X64UserLocale GuestUserLocale();
// Same mapping for a name or macOS identifier ("es_CO", "es-CO", "es"); unknown -> en-US with exact = false.
X64UserLocale ResolveUserLocale(const std::string& name);

/**
 * UCRT locale family + kernel32 NLS locale queries for PE32+ guests (x64_shims_locale.cpp).
 *  - ucrt: setlocale/_wsetlocale, _create_locale/_wcreate_locale/_free_locale/_get_current_locale,
 *    _configthreadlocale (per guest thread), localeconv, ___lc_codepage_func, ___lc_collate_cp_func,
 *    ___lc_locale_name_func, ___lc_handle_func, ___mb_cur_max_func/_l, __pctype_func, _strtod_l/_strtoi64_l/
 *    _strtoui64_l (and strtod/atof following the current LC_NUMERIC), is*, to*, _is*_l, _to*_l, _stricmp_l family.
 *    The guest sees real __crt_locale_pointers / __crt_locale_data / __crt_multibyte_data / lconv structures.
 *  - kernel32: GetLocaleInfoEx/W/A, GetUserDefaultLocaleName, GetSystemDefaultLocaleName, GetUserDefaultLCID,
 *    GetSystemDefaultLCID, GetThreadLocale, Get{User,System}Default{LangID,UILanguage}, LCIDToLocaleName,
 *    LocaleNameToLCID, IsValidLocaleName, GetACP, GetOEMCP.
 * The CRT starts in the "C" locale. setlocale(LC_ALL, "") and the kernel32 user-default queries answer with
 * `user` (default: GuestUserLocale(), read once when this function runs, so SetGuestLcid must come first; a later
 * change is not seen by the CRT or by kernel32). Nothing is forced. Logged once per process to stderr.
 */
void RegisterX64LocaleShims(X64HybridExecutor& ex, std::optional<X64UserLocale> user = std::nullopt);

} // namespace macky
