#pragma once

// UCRT api-ms-win-crt-convert-l1-1-0 for PE32+ guests (x64_shims_crt_convert.cpp).
//
//  * string -> integer, narrow and wide: strtol / strtoul / strtoll / strtoull / _strtoi64 / _strtoui64 and the wcs* twins
//    (+ the _l forms that take a _locale_t, ignored: every modelled locale uses ASCII digits). **long is 32 bits on Windows
//    x64 (LLP64)**: strtol / strtoul clamp to LONG_MIN/LONG_MAX/ULONG_MAX of 32 bits and set errno = ERANGE, whatever
//    macOS's 64-bit long would have accepted. *endptr is written as a guest address (char* or wchar_t*).
//  * string -> floating point: strtof / strtold / wcstod / wcstof / wcstold / _wtof (strtod, atof, _strtod_l and the other
//    locale-dependent narrow ones stay in x64_shims_locale.cpp, which knows the locale's decimal point). Results go back in
//    XMM0 (double in the low 8 bytes, float in the low 4). long double is a plain double, as with MSVC.
//  * atoi / atol / atoll / _atoi64 / _wtoi / _wtol / _wtoll / _wtoi64 (+ _l forms).
//  * integer -> string: _itoa / _ltoa / _ultoa / _i64toa / _ui64toa, their _s forms (errno_t, EINVAL / ERANGE) and the
//    wide _itow ... _ui64tow[_s] twins.
// Not covered (no import seen yet): _ecvt/_fcvt/_gcvt and their _s forms.

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <functional>

namespace macky {

struct X64CrtConvertEnv {
    std::function<void(X64HybridExecutor&, int)> set_errno;      // errno of the calling thread
    std::function<void(X64HybridExecutor&)> invalid_parameter;   // _set_invalid_parameter_handler routine, when one is set
};

void RegisterX64CrtConvertShims(X64HybridExecutor& ex, X64CrtConvertEnv env);

} // namespace macky
