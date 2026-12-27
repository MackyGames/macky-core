#pragma once

// version.dll / kernelbase.dll file-version family for PE32+ guests: GetFileVersionInfoSize[Ex]{A,W},
// GetFileVersionInfo[Ex]{A,W}, VerQueryValue{A,W}.
//
// The VS_VERSIONINFO block comes from the file's own RT_VERSION resource (PE resource directory, read from the host
// file behind the guest path map) or, for system DLLs that only exist synthetically (ntdll, kernel32, user32...), from a
// generated block coherent with the Windows build the process reports (10.0.19045). VerQueryValue walks the real
// binary tree of either one.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_paths.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace macky {

namespace verinfo {

enum class LoadStatus { Ok, NotPe, NoVersionResource, IoError };

// Reads the RT_VERSION resource (type 16; language 0x0409, else neutral, else the first) of a PE32 / PE32+ file.
LoadStatus ReadPeVersionResource(const std::string& host_path, std::vector<uint8_t>& block);

// True for the DLL / EXE names the synthetic system has (bare name, or under C:\Windows[\System32|\SysWOW64]).
bool IsSyntheticSystemFile(const std::string& win_path);

// A valid VS_VERSIONINFO for a system file: VS_FIXEDFILEINFO + VarFileInfo\Translation + StringFileInfo\040904b0.
std::vector<uint8_t> BuildSyntheticBlock(const std::string& file_name);

struct QueryResult {
    size_t offset = 0;     // of the value inside the block
    uint32_t length = 0;   // characters (with the NUL) for a string value, bytes otherwise, as VerQueryValue reports
    bool is_string = false;
};
// Resolves "\\", "\\VarFileInfo\\Translation", "\\StringFileInfo\\<langcp>\\<key>"... (keys case-insensitive).
bool QueryBlock(const uint8_t* block, size_t size, const std::u16string& sub_block, QueryResult& out);

} // namespace verinfo

// `resolve` maps a Win32 path (relative to the guest's current directory) to a host lookup.
void RegisterX64VersionShims(X64HybridExecutor& ex, std::function<GuestFileLookup(const std::string&)> resolve);

} // namespace macky
