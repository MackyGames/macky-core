#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace macky {

class X64HybridExecutor;

// `_Options` bits of the UCRT __stdio_common_v*printf* entry points (corecrt_stdio_config.h).
constexpr uint64_t kCrtPrintfLegacyVsprintfNullTermination = 0x1; // _CRT_INTERNAL_PRINTF_LEGACY_VSPRINTF_NULL_TERMINATION
constexpr uint64_t kCrtPrintfStandardSnprintf = 0x2;              // _CRT_INTERNAL_PRINTF_STANDARD_SNPRINTF_BEHAVIOR
constexpr uint64_t kCrtPrintfLegacyWide = 0x4;                    // _CRT_INTERNAL_PRINTF_LEGACY_WIDE_SPECIFIERS

using X64GuestReader = std::function<bool(uint64_t va, void* dst, size_t size)>;

/**
 * UCRT-compatible printf formatter over guest memory. `C` is char (narrow function) or char16_t
 * (wide function, UTF-16). `va_list` is the guest address of consecutive 8-byte slots (Windows
 * x64: doubles travel as their bit pattern, structs/long double by value in one slot).
 * Appends the full formatted text to `out` (no truncation); false on a format error or an
 * unreadable argument, with `*err` set to the errno the UCRT would report (EINVAL 22, EILSEQ 42).
 * `positional` enables the `%n$` forms of the _p variants.
 */
template <class C>
bool X64FormatPrintf(const X64GuestReader& read, const std::basic_string<C>& format, uint64_t va_list,
                     uint64_t options, bool positional, std::basic_string<C>& out, int* err);

// Registers the whole api-ms-win-crt-stdio __stdio_common_v[f][w]printf[_s|_p] and
// __stdio_common_vsn[w]printf_s family. `set_errno` writes the guest's errno.
void RegisterX64PrintfShims(X64HybridExecutor& ex, std::function<void(X64HybridExecutor&, uint32_t)> set_errno);

} // namespace macky
