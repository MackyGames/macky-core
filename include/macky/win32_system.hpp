#pragma once

#include "macky/win32_types.hpp"

#include <cstdint>
#include <string>

namespace macky {

// Additional Win32 scalar types for system and registry APIs
using SIZE_T = uint32_t; // 32-bit guest SIZE_T for x86 compatibility
using DWORDLONG = uint64_t;
using BYTE = uint8_t;
using LPBYTE = BYTE*;
using HKEY = void*;
using PHKEY = HKEY*;
using REGSAM = DWORD;
using LSTATUS = LONG;

// Additional Win32 error codes
inline constexpr DWORD ERROR_MORE_DATA = 234;

// Maximum RAM reported to 32-bit games (4095 MB = 0xFFF00000 bytes) to provide ~4 GB
// without overflowing a 32-bit DWORD to 0 on Macs with >= 4 GB RAM (e.g. 24 GB).
inline constexpr uint64_t kMax32BitReportedRamBytes = 4095ull * 1024ull * 1024ull;

// Video memory reported to 32-bit games (D3D9 GetAvailableTextureMem, DxDiag, the x86 bridge
// budget): 2047 MB, one below 2 GB because games multiply the MB count by 1024*1024 into a
// signed int (The Sims 2: `intProp deviceLocalVideoMemorySizeDefault ($textureMemory*1024*1024)`)
// and 2048 MB wraps to a negative value.
inline constexpr uint64_t kMax32BitReportedVramMB = 2047ull;
inline constexpr uint64_t kMax32BitReportedVramBytes = kMax32BitReportedVramMB * 1024ull * 1024ull;

// Size of the virtual desktop. Every API that reports the screen (GetSystemMetrics, GetDeviceCaps,
// SPI_GETWORKAREA, GetMonitorInfo, EnumDisplayMonitors, IDirect3D9::GetAdapterDisplayMode and the
// first IDirect3D9::EnumAdapterModes entry) reads it from here: games center their window from one
// API and size it from another, so the values must agree. The host sets it once at startup from
// the Mac's primary display (same aspect ratio); until then it is 1280x720.
inline constexpr uint32_t kDefaultDesktopWidth = 1280u;
inline constexpr uint32_t kDefaultDesktopHeight = 720u;

// Thread-safe; a zero dimension restores the default.
void SetHostPrimaryDisplaySize(uint32_t width, uint32_t height);
void GetHostPrimaryDisplaySize(uint32_t& width, uint32_t& height);

// Language the guest sees as its user/system locale: GetUserDefaultLCID, GetSystemDefaultLCID,
// GetUserDefaultUILanguage, GetSystemDefaultUILanguage and GetThreadLocale all return it. The host sets it
// once at startup from the language chosen with macky/locale.hpp (the game reads it to pick its text);
// until then it is 0x0409 (en-US), exactly what the shims always returned. Thread-safe; 0 restores it.
inline constexpr uint32_t kDefaultGuestLcid = 0x0409u;
void SetGuestLcid(uint32_t lcid);
uint32_t GetGuestLcid();

struct MEMORYSTATUS {
    DWORD dwLength;
    DWORD dwMemoryLoad;
    SIZE_T dwTotalPhys;
    SIZE_T dwAvailPhys;
    SIZE_T dwTotalPageFile;
    SIZE_T dwAvailPageFile;
    SIZE_T dwTotalVirtual;
    SIZE_T dwAvailVirtual;
};

struct MEMORYSTATUSEX {
    DWORD dwLength;
    DWORD dwMemoryLoad;
    DWORDLONG ullTotalPhys;
    DWORDLONG ullAvailPhys;
    DWORDLONG ullTotalPageFile;
    DWORDLONG ullAvailPageFile;
    DWORDLONG ullTotalVirtual;
    DWORDLONG ullAvailVirtual;
    DWORDLONG ullAvailExtendedVirtual;
};

void GlobalMemoryStatus(MEMORYSTATUS* lpBuffer);
BOOL GlobalMemoryStatusEx(MEMORYSTATUSEX* lpBuffer);

} // namespace macky

// The emulated registry (Win32Registry, Reg* A/W) lives in its own module, shared by x86 and x64.
#include "macky/win32_registry.hpp"
