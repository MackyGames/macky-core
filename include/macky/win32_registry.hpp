#pragma once

// Emulated Windows registry, one store per process shared by the x86 shims
// (x86_shims_win32_ui.cpp) and the x64 shims (x64_shims_user32_registry.cpp): a value written by
// either is read by the other. Keys and value names are case-insensitive and keep the case they
// were created with (RegEnumKeyEx / RegEnumValue return it). String data is stored narrow (UTF-8,
// with its NUL); the W entry points convert to and from UTF-16 at the edge.

#include "macky/win32_system.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace macky {

// Predefined Registry Root Keys (32-bit values; an x64 guest passes them sign-extended,
// 0xFFFFFFFF8000000x: the x64 shim folds them back).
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

inline constexpr DWORD ERROR_NO_MORE_ITEMS    = 259;
inline constexpr DWORD ERROR_UNSUPPORTED_TYPE = 1630;

// RegGetValue dwFlags (winreg.h)
inline constexpr DWORD RRF_RT_REG_NONE      = 0x00000001u;
inline constexpr DWORD RRF_RT_REG_SZ        = 0x00000002u;
inline constexpr DWORD RRF_RT_REG_EXPAND_SZ = 0x00000004u;
inline constexpr DWORD RRF_RT_REG_BINARY    = 0x00000008u;
inline constexpr DWORD RRF_RT_REG_DWORD     = 0x00000010u;
inline constexpr DWORD RRF_RT_REG_MULTI_SZ  = 0x00000020u;
inline constexpr DWORD RRF_RT_REG_QWORD     = 0x00000040u;
inline constexpr DWORD RRF_RT_ANY           = 0x0000FFFFu;
inline constexpr DWORD RRF_NOEXPAND         = 0x10000000u;
inline constexpr DWORD RRF_ZEROONFAILURE    = 0x20000000u;

/**
 * In-memory Windows Registry store with case-insensitive key/value resolution
 * and optional JSON persistence outside the .app bundle.
 */
class Win32Registry {
public:
    static Win32Registry& Instance();

    /**
     * Clears all stored keys, values, open handles and the missing-read log.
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
     * Every key and value a guest tried to read and did not exist, once each, in order:
     * "HKLM\SOFTWARE\Foo" for a key, "HKLM\SOFTWARE\Foo [Bar]" for a value. Each one is also
     * printed once to stderr as "[registro] falta clave ..." / "[registro] falta valor ...".
     */
    std::vector<std::string> MissingReads() const;

    /**
     * Persists the guest's HKCU between sessions (user options the game keeps in
     * HKCU\\Software\\<Publisher>\\<Game>). Loads the HKCU entries from posix_path (a missing
     * file is not an error beyond the false return) and from then on rewrites that file
     * atomically (temp + rename) on every HKCU change and on RegCloseKey. HKLM/HKCR/HKU are never
     * saved: the host re-seeds them each launch. Empty path disables persistence.
     */
    bool EnableHkcuPersistence(const std::string& posix_path);

    /** Writes HKCU now if it changed since the last write (call at process exit, RegFlushKey). */
    void FlushHkcu();
};

// What a Windows 10 22H2 PC with the Mac's GPU shows in the registry. Defaults agree with the rest
// of the runtime: build 19045 (x64_hybrid.cpp KUSER_SHARED_DATA NtBuildNumber), WDDM 2.7 and the
// UMD path D3DKMTQueryAdapterInfo reports (x64_d3d12_bridge.cpp, KMTQAITYPE 1 / 13), the DXGI
// adapter's Description and VendorId (0x106B).
struct WindowsRegistryIdentity {
    std::string gpu_name = "Apple GPU";       // DXGI_ADAPTER_DESC1::Description, KMTQAITYPE 8
    uint32_t gpu_vendor_id = 0x106Bu;         // DXGI_ADAPTER_DESC1::VendorId
    std::string cpu_name;                     // empty: the host's machdep.cpu.brand_string
    std::string machine_model;                // empty: the host's hw.model
};

inline constexpr uint32_t kWindowsBuildNumber = 19045;   // Windows 10 22H2
inline constexpr uint32_t kWddmDriverVersion = 2700;     // KMT_DRIVERVERSION_WDDM_2_7
inline constexpr const char* kUmdPath64 = "C:\\Windows\\System32\\macky_metal_umd64.dll";
inline constexpr const char* kUmdPathWow = "C:\\Windows\\SysWOW64\\macky_metal_umd32.dll";
// Display adapter class (GUID_DEVCLASS_DISPLAY) instance 0000.
inline constexpr const char* kDisplayClassKey =
    "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\0000";

/**
 * Writes the Windows/DirectX/GPU/CPU keys under HKLM (DirectX, Windows NT\CurrentVersion, the
 * display class key, CentralProcessor\0, SystemInformation) and the empty Khronos OpenCL / Vulkan
 * ICD lists. Overwrites those values; leaves every other key alone. Thread-safe.
 */
void SeedWindowsRegistry(const WindowsRegistryIdentity& id = {});

// ---- narrow (A) API ----------------------------------------------------------------------------

LSTATUS RegOpenKeyExA(HKEY hKey, LPCSTR lpSubKey, DWORD ulOptions, REGSAM samDesired, PHKEY phkResult);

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

LSTATUS RegQueryValueExA(HKEY hKey, LPCSTR lpValueName, LPDWORD lpReserved, LPDWORD lpType, LPBYTE lpData,
                         LPDWORD lpcbData);

LSTATUS RegSetValueExA(HKEY hKey, LPCSTR lpValueName, DWORD Reserved, DWORD dwType, const BYTE* lpData,
                       DWORD cbData);

LSTATUS RegCloseKey(HKEY hKey);

// lpcchName: in, buffer size in characters with the NUL; out, length without it. Subkeys in
// case-insensitive name order. ERROR_NO_MORE_ITEMS past the last one, ERROR_MORE_DATA if short.
LSTATUS RegEnumKeyExA(HKEY hKey, DWORD dwIndex, char* lpName, LPDWORD lpcchName);
// Values in case-insensitive name order; data as RegQueryValueExA.
LSTATUS RegEnumValueA(HKEY hKey, DWORD dwIndex, char* lpValueName, LPDWORD lpcchValueName, LPDWORD lpType,
                      LPBYTE lpData, LPDWORD lpcbData);

// RegQueryInfoKey: counts and maximum lengths (characters without the NUL; data in bytes, as the
// A or W call would return it).
struct RegKeyInfo {
    DWORD subkeys = 0, max_subkey_len = 0, values = 0, max_value_name_len = 0, max_value_len = 0;
};
LSTATUS RegQueryInfoKey(HKEY hKey, bool wide, RegKeyInfo* out);

// True for a handle that RegOpenKeyEx / RegCreateKeyEx returned and RegCloseKey has not closed
// (not for the predefined roots). Handle values are 2 mod 4.
bool RegIsKeyHandle(HKEY hKey);
// The key's path as created, root first ("HKLM\SOFTWARE\Foo"); ERROR_INVALID_HANDLE if hKey is
// neither an open key nor a predefined root.
LSTATUS RegGetKeyPath(HKEY hKey, std::string* path);

// RegGetValueA: opens lpSubKey (NULL: hKey itself), checks the type against RRF_RT_*, NUL-terminates
// strings. REG_EXPAND_SZ is returned as is (no environment expansion).
LSTATUS RegGetValueA(HKEY hKey, LPCSTR lpSubKey, LPCSTR lpValue, DWORD dwFlags, LPDWORD pdwType, LPVOID pvData,
                     LPDWORD pcbData);

// ---- wide (W) API: UTF-16 names; REG_SZ / REG_EXPAND_SZ / REG_MULTI_SZ data in UTF-16 ------------

LSTATUS RegOpenKeyExW(HKEY hKey, const char16_t* lpSubKey, DWORD ulOptions, REGSAM samDesired, PHKEY phkResult);
LSTATUS RegCreateKeyExW(HKEY hKey, const char16_t* lpSubKey, DWORD dwOptions, REGSAM samDesired, PHKEY phkResult,
                        LPDWORD lpdwDisposition);
LSTATUS RegQueryValueExW(HKEY hKey, const char16_t* lpValueName, LPDWORD lpReserved, LPDWORD lpType, LPBYTE lpData,
                         LPDWORD lpcbData);
LSTATUS RegSetValueExW(HKEY hKey, const char16_t* lpValueName, DWORD Reserved, DWORD dwType, const BYTE* lpData,
                       DWORD cbData);
LSTATUS RegEnumKeyExW(HKEY hKey, DWORD dwIndex, char16_t* lpName, LPDWORD lpcchName);
LSTATUS RegEnumValueW(HKEY hKey, DWORD dwIndex, char16_t* lpValueName, LPDWORD lpcchValueName, LPDWORD lpType,
                      LPBYTE lpData, LPDWORD lpcbData);
LSTATUS RegGetValueW(HKEY hKey, const char16_t* lpSubKey, const char16_t* lpValue, DWORD dwFlags, LPDWORD pdwType,
                     LPVOID pvData, LPDWORD pcbData);

// UTF-8 <-> UTF-16 as the registry converts (invalid UTF-8 bytes map to U+0000..U+00FF).
std::u16string RegistryWiden(const std::string& utf8);
std::string RegistryNarrow(const std::u16string& utf16);

} // namespace macky
