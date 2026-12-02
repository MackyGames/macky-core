#pragma once

#include "macky/x86_hybrid.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace macky {

using X86GuestReader = std::function<bool(uint32_t va, void* dst, size_t size)>;

/**
 * msvcrt.dll-compatible narrow printf formatter over a 32-bit guest va_list: consecutive 4-byte
 * stack slots, with double, __int64 (%ll, %I64) and long double (MSVC: same as double) taking 8.
 * Flags `- + space # 0`, width and precision (digits or `*`), lengths `hh h l ll L I I32 I64 w z t j`
 * and conversions `d i u o x X c C s S p e E f F g G a A %`. `%S`/`%ls`/`%ws` read a UTF-16 string and
 * `%C`/`%lc` a UTF-16 unit, narrowed to the ANSI code page (cp1252 for Latin-1 units, '?' beyond).
 * `%p` prints 8 upper-case hex digits, as msvcrt does on x86. Appends to `out` and returns false on
 * `%n`, an unknown conversion or an unreadable argument (the shim then returns -1).
 * Pending (not seen in a game yet): msvcrt's legacy text for non-finite floats ("1.#INF00",
 * "-1.#IND00"); today those print as the host libc does ("inf", "nan").
 */
bool X86FormatPrintf(const X86GuestReader& read, const std::string& format, uint32_t va_list, std::string& out);

// msvcrt sprintf, vsprintf, _snprintf, _vsnprintf, _scprintf, _vscprintf, sprintf_s, vsprintf_s
// (all __cdecl), on top of X86FormatPrintf. Who asked for them: the SteamStub 3.1 x86 loader of
// The Sims 2 Legacy Collection resolves msvcrt!vsprintf with GetProcAddress and stops on int3
// (0xa11e33e2) when it gets NULL (sims2-mac/docs/fuentes-del-juego.md).
void RegisterCrtPrintfShims(X86HybridExecutor& exec);

} // namespace macky
