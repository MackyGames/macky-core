#pragma once

#include "macky/x64_recomp/x64_hybrid.hpp"

namespace macky {

/**
 * PE image-header helpers for PE32+ guests (dbghelp / imagehlp and their ntdll Rtl* twins):
 *  - dbghelp.dll: ImageNtHeader, ImageDirectoryEntryToData, ImageDirectoryEntryToDataEx, ImageRvaToSection, ImageRvaToVa.
 *  - ntdll.dll: RtlImageNtHeader, RtlImageNtHeaderEx, RtlImageDirectoryEntryToData, RtlImageRvaToSection, RtlImageRvaToVa.
 * Semantics follow Windows (headers read from guest memory; PE32 and PE32+ optional headers). Registered as imports only:
 * AoMRT_s.exe's anti-tamper resolves ImageNtHeader by FNV-1a hash (0xa943136a665deafd, wrapper 0x1438c7350) from the
 * EnumDisplayMonitors callback, so the exports are published lazily by PublishX64ImageHlpExports (called at the first
 * EnumDisplayMonitors) and not at registration: the startup export tables, and the AomClockFlag budget, stay untouched.
 */
void RegisterX64ImageHlpShims(X64HybridExecutor& ex);
void PublishX64ImageHlpExports(X64HybridExecutor& ex);

} // namespace macky
