#pragma once
// Windows locale identity table shared by the x86 and x64 guests: BCP-47 name <-> LCID <-> ANSI / OEM code page, with
// the English language and country names the UCRT accepts ("Spanish_Colombia"). Data and lookups only; the shims
// (GetLocaleInfo*, setlocale...) live in x86_recomp/ and x64_recomp/. Values as Windows 10/11 reports them.

#include <cstddef>
#include <cstdint>
#include <string>

namespace macky::locale_data {

struct LocaleId {
    const char* name;  // "es-CO"
    uint32_t lcid;
    uint16_t acp, oemcp;
    const char *lang, *ctry; // English names ("Spanish", "Colombia")
};

// The known locales, in lookup order (the first row of a language is that language's default country).
const LocaleId* Table(size_t& count);
// LOCALE_NAME_INVARIANT / LCID 0x7F.
const LocaleId& Invariant();

const LocaleId* FindByLcid(uint32_t lcid);              // exact LCID (0x7F -> invariant); nullptr if unknown
const LocaleId* FindByName(const std::string& name);    // case-insensitive "es-CO"; nullptr if unknown
// "Spanish_Colombia" / "Spanish" / "es" / "es-CO": the forms the UCRT accepts, without the code page.
const LocaleId* FindByLanguageString(const std::string& s);
// Language and region subtags: exact name, else same language (same region first, else the language's first row),
// else same region, else en-US. `exact` is true only for the first case.
const LocaleId* Nearest(const std::string& lang, const std::string& region, bool& exact);
// An LCID whose sublanguage is not in the table (es-CO 0x240A on a table without it, fr-CA...) resolves to the first
// row of the same primary language; unknown -> nullptr.
const LocaleId* FindByLcidOrLanguage(uint32_t lcid);

std::string LangOf(const LocaleId& r);   // "es"
std::string RegionOf(const LocaleId& r); // "CO"

} // namespace macky::locale_data
