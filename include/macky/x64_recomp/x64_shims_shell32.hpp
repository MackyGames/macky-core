#pragma once

// shell32.dll for PE32+ guests: CommandLineToArgvW, the known-folder family (SHGetKnownFolderPath, SHGetFolderPath{A,W},
// SHGetSpecialFolderPath{A,W}), ShellExecute{A,W} and, because SHGetKnownFolderPath hands out CoTaskMem memory,
// ole32's CoTaskMemAlloc / CoTaskMemRealloc / CoTaskMemFree. All of it lives on the guest heap, so CoTaskMemFree,
// LocalFree and HeapFree release the same blocks.

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace macky {

namespace shell32 {

// Windows' own CommandLineToArgvW rules. argv[0] is quote-delimited without escapes (or runs to the first blank); an empty
// line yields `exe_path` as argv[0]. The remaining arguments use the "2n backslashes + quote" rules, with "" inside a quoted
// run producing a literal quote.
std::vector<std::u16string> CommandLineToArgv(const std::u16string& cmd, const std::u16string& exe_path);

struct Guid {
    uint32_t d1 = 0;
    uint16_t d2 = 0, d3 = 0;
    uint8_t d4[8] = {};
};

// The guest's profile is C:\Users\macky (same as GetUserName). False for an unknown folder.
bool KnownFolderPath(const Guid& id, std::string& path);
bool CsidlPath(uint32_t csidl, std::string& path); // CSIDL_* (flag bits above 0xFF ignored)

} // namespace shell32

void RegisterX64Shell32Shims(X64HybridExecutor& ex, const std::string& module_path);

} // namespace macky
