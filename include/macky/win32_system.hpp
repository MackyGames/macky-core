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

// Predefined Registry Root Keys
inline const HKEY HKEY_CLASSES_ROOT  = reinterpret_cast<HKEY>(static_cast<uintptr_t>(0x80000000u));
inline const HKEY HKEY_CURRENT_USER  = reinterpret_cast<HKEY>(static_cast<uintptr_t>(0x80000001u));
inline const HKEY HKEY_LOCAL_MACHINE = reinterpret_cast<HKEY>(static_cast<uintptr_t>(0x80000002u));
inline const HKEY HKEY_USERS         = reinterpret_cast<HKEY>(static_cast<uintptr_t>(0x80000003u));

// Registry value types
inline constexpr DWORD REG_NONE      = 0;
inline constexpr DWORD REG_SZ        = 1;
inline constexpr DWORD REG_EXPAND_SZ = 2;
inline constexpr DWORD REG_BINARY    = 3;
inline constexpr DWORD REG_DWORD     = 4;
inline constexpr DWORD REG_MULTI_SZ  = 7;
inline constexpr DWORD REG_QWORD     = 11;

// Registry options & dispositions
inline constexpr DWORD REG_OPTION_NON_VOLATILE = 0x00000000u;
inline constexpr DWORD REG_CREATED_NEW_KEY     = 0x00000001u;
inline constexpr DWORD REG_OPENED_EXISTING_KEY = 0x00000002u;

// Registry access rights (accepted for API compatibility)
inline constexpr REGSAM KEY_QUERY_VALUE        = 0x0001u;
inline constexpr REGSAM KEY_SET_VALUE          = 0x0002u;
inline constexpr REGSAM KEY_CREATE_SUB_KEY     = 0x0004u;
inline constexpr REGSAM KEY_ENUMERATE_SUB_KEYS = 0x0008u;
inline constexpr REGSAM KEY_READ               = 0x00020019u;
inline constexpr REGSAM KEY_WRITE              = 0x00020006u;
inline constexpr REGSAM KEY_ALL_ACCESS         = 0x000F003Fu;

/**
 * In-memory Windows Registry store with case-insensitive key/value resolution
 * and optional JSON persistence outside the .app bundle.
 */
class Win32Registry {
public:
    static Win32Registry& Instance();

    /**
     * Clears all stored keys, values, and open handles.
     */
    void Clear();

    /**
     * Loads registry entries from a JSON file at posix_path.
     */
    bool LoadFromFile(const std::string& posix_path);

    /**
     * Atomically saves registry entries to a JSON file at posix_path (outside .app).
     */
    bool SaveToFile(const std::string& posix_path) const;

    /**
     * Persists the guest's HKCU between sessions (user options the game keeps in
     * HKCU\\Software\\<Publisher>\\<Game>). Loads the HKCU entries from posix_path (a missing
     * file is not an error beyond the false return) and from then on rewrites that file
     * atomically (temp + rename) on RegCloseKey after any HKCU change. HKLM/HKCR/HKU are never
     * saved: the host re-seeds them each launch. Empty path disables persistence.
     */
    bool EnableHkcuPersistence(const std::string& posix_path);

    /** Writes HKCU now if it changed since the last write (call at process exit). */
    void FlushHkcu();
};

LSTATUS RegOpenKeyExA(
    HKEY hKey,
    LPCSTR lpSubKey,
    DWORD ulOptions,
    REGSAM samDesired,
    PHKEY phkResult);

LSTATUS RegCreateKeyExA(
    HKEY hKey,
    LPCSTR lpSubKey,
    DWORD Reserved,
    LPCSTR lpClass,
    DWORD dwOptions,
    REGSAM samDesired,
    LPVOID lpSecurityAttributes,
    PHKEY phkResult,
    LPDWORD lpdwDisposition);

LSTATUS RegQueryValueExA(
    HKEY hKey,
    LPCSTR lpValueName,
    LPDWORD lpReserved,
    LPDWORD lpType,
    LPBYTE lpData,
    LPDWORD lpcbData);

LSTATUS RegSetValueExA(
    HKEY hKey,
    LPCSTR lpValueName,
    DWORD Reserved,
    DWORD dwType,
    const BYTE* lpData,
    DWORD cbData);

LSTATUS RegCloseKey(HKEY hKey);

} // namespace macky
