#pragma once

// Emulated Windows registry, one store per process shared by the x86 shims
// (x86_shims_win32_ui.cpp) and the x64 shims (x64_shims_user32_registry.cpp): a value written by
// either is read by the other. Keys and value names are case-insensitive and keep the case they
// were created with (RegEnumKeyEx / RegEnumValue return it). String data is stored narrow (UTF-8,
// with its NUL); the W entry points convert to and from UTF-16 at the edge.

#include "macky/win32_system.hpp"

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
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
     * printed once to stderr as "[registro] missing key ..." / "[registro] missing value ...".
     */
    std::vector<std::string> MissingReads() const;

    /**
     * Declares a key or value that a clean Windows also lacks (same format as MissingReads:
     * "HKLM\SOFTWARE\Foo" or "HKLM\SOFTWARE\Foo [Bar]", case-insensitive). A read of it still
     * fails as on Windows, but is logged as "[registro] absent as on Windows: ..." and is not
     * listed by MissingReads() nor as pending in the dev console. For a game's own probes of
     * editions or keys that do not exist on a real install (document why in the game). Survives
     * Clear(). Windows-wide ones (D3DXDoNotMute) are built in.
     */
    void ExpectAbsent(const std::string& entry);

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

// The guest's architecture. Both run on the same emulated 64-bit Windows 10 (the x86 shims answer
// IsWow64Process TRUE, x86_shims_kernel.cpp "IsWow64Process"); what changes is the CPU each
// executor's CPUID describes, so CentralProcessor\0 follows the executor that runs.
enum class WindowsGuestArch : uint8_t { X86, X64 };

// CPUID leaf 1 EAX (family / model / stepping) of each executor. Both executors say GenuineIntel
// (leaf 0) and have no brand-string leaves (0x80000002..4) nor a frequency leaf (0x16).
inline constexpr uint32_t kX86CpuidSignature = 0x000006F2u; // x86_hybrid.cpp CPUID: family 6 model 15 stepping 2
inline constexpr uint32_t kX64CpuidSignature = 0x000306C3u; // x64_hybrid.cpp Interp::Cpuid: family 6 model 60 stepping 3

// The Windows each executor tells its guest it runs on. One source of truth: the registry
// (Windows NT\\CurrentVersion) and DxDiag read it, and each executor's own answer (x86 GetVersionEx /
// GetVersion in x86_shims_kernel.cpp: 6.1.7601; x64 KUSER_SHARED_DATA in x64_hybrid.cpp: 10.0.19045)
// must equal DefaultWindowsOsVersion(arch); the tests keep them in step. build == 0 means "unset":
// SeedWindowsRegistry then takes the default of the identity's arch.
struct WindowsOsVersion {
    uint32_t major = 0, minor = 0, build = 0;
    std::string csd_version;        // "Service Pack 1"; empty when none (Windows 10)
    std::string product_name;       // ProductName
    std::string edition_id;         // EditionID
    std::string current_version;    // CurrentVersion: "6.1" on Windows 7, "6.3" on Windows 10 (as the real one)
    bool nt10_values = false;       // Windows 10 adds CurrentMajor/MinorVersionNumber, DisplayVersion, ReleaseId
    std::string display_version;    // Windows 10 only
    std::string release_id;         // Windows 10 only
};

inline constexpr uint32_t kX86WindowsBuildNumber = 7601;  // Windows 7 SP1
inline constexpr uint32_t kX64WindowsBuildNumber = 19045; // Windows 10 22H2

// What a Windows 10 22H2 PC with the Mac's GPU shows in the registry. Defaults agree with the rest
// of the runtime: build 19045 (x64_hybrid.cpp KUSER_SHARED_DATA NtBuildNumber), WDDM 2.7 and the
// UMD path D3DKMTQueryAdapterInfo reports (x64_d3d12_bridge.cpp, KMTQAITYPE 1 / 13), the DXGI
// adapter's Description and VendorId (0x106B).
struct WindowsRegistryIdentity {
    std::string gpu_name = "Apple GPU";       // DXGI_ADAPTER_DESC1::Description, KMTQAITYPE 8
    uint32_t gpu_vendor_id = 0x106Bu;         // DXGI_ADAPTER_DESC1::VendorId
    uint32_t gpu_device_id = 0;               // DXGI_ADAPTER_DESC1::DeviceId (dxgi::AppleGpuDeviceId)
    uint64_t gpu_luid = 0x00004D4Bu;          // DXGI_ADAPTER_DESC1::AdapterLuid (dxgi::kAdapterLuid)
    std::string cpu_name;                     // empty: the host's machdep.cpu.brand_string
    std::string machine_model;                // empty: the host's hw.model
    WindowsGuestArch arch = WindowsGuestArch::X64; // picks the CPUID signature of CentralProcessor\0
    WindowsOsVersion os;                      // build 0: DefaultWindowsOsVersion(arch)
};

inline constexpr uint32_t kWindowsBuildNumber = kX64WindowsBuildNumber; // Windows 10 22H2
inline constexpr uint32_t kWddmDriverVersion = 2700;     // KMT_DRIVERVERSION_WDDM_2_7
inline constexpr const char* kUmdPath64 = "C:\\Windows\\System32\\macky_metal_umd64.dll";
inline constexpr const char* kUmdPathWow = "C:\\Windows\\SysWOW64\\macky_metal_umd32.dll";
// Display adapter class (GUID_DEVCLASS_DISPLAY) instance 0000.
inline constexpr const char* kDisplayClassKey =
    "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\0000";

// ---- The one identity of the Mac's GPU -----------------------------------------------------
// Every API that names the adapter answers from here: DXGI_ADAPTER_DESC1 and D3DKMT (x64),
// IDirect3D9::GetAdapterIdentifier, DDDEVICEIDENTIFIER and DxDiag_DisplayDevices.0 (x86) and the
// display class key of the registry. Apple, as it is: no other vendor is faked (policy "identidad
// de GPU"); the game's minimums are met by caps and memory, not by a borrowed card name.

// Driver version of the display class key, "27.20.100.2700": product 27 (= WDDM 2.7, the D3DKMT
// DRIVERVERSION), version 20, subversion 100, build 2700. D3D9 packs it in LARGE_INTEGER
// DriverVersion as HIWORD/LOWORD(HighPart) = product/version, HIWORD/LOWORD(LowPart) =
// subversion/build (d3d9types.h, D3DADAPTER_IDENTIFIER9); DDDEVICEIDENTIFIER the same.
inline constexpr uint16_t kDriverVersionParts[4] = {static_cast<uint16_t>(kWddmDriverVersion / 100), 20, 100,
                                                     static_cast<uint16_t>(kWddmDriverVersion)};
std::string AdapterDriverVersionString();   // "27.20.100.2700"
uint64_t AdapterDriverVersionQuad();        // D3D9 / DirectDraw LARGE_INTEGER

// Adapter GUID: D3D9 DeviceIdentifier, DirectDraw guidDeviceIdentifier and DxDiag
// szDeviceIdentifier. The Sims 2 parses the DxDiag string with IIDFromString and compares it with
// the D3D9 field to find the adapter's video memory: the three must stay equal. Memory order.
inline constexpr uint8_t kAdapterDeviceIdentifier[16] = {0x3E, 0x1E, 0xB7, 0xD7, 0x51, 0x42, 0xCF, 0x11,
                                                         0x6A, 0x6C, 0x2A, 0x32, 0x00, 0xC2, 0xCB, 0x35};
std::string AdapterDeviceIdentifierString();   // "{D7B71E3E-4251-11CF-6A6C-2A3200C2CB35}"
// HKLM\SOFTWARE\Microsoft\DirectX\<adapter GUID>: the per-adapter key Windows 10 keeps for every
// GPU (AdapterLuid QWORD, Description SZ, VendorId / DeviceId DWORD, DriverVersion QWORD). A game
// finds its DXGI adapter there by AdapterLuid (AoM Retold's D3D12Manager::checkMinimumSpec reads
// VendorId / DeviceId from it; without the key it reports "VendorID: 0 DeviceID: 0").
std::string DirectXAdapterKey();

struct GpuAdapterIdentity {
    std::string name = "Apple GPU";   // DxgiAdapter::Name() ("Apple M4 Max"); "Apple GPU" without Metal
    uint32_t vendor_id = 0x106Bu;     // DXGI_ADAPTER_DESC1::VendorId (MACKY_DXGI_VENDOR replaces it)
    uint32_t device_id = 0;           // DXGI_ADAPTER_DESC1::DeviceId: Metal publishes no PCI device id
    uint32_t subsys_id = 0;           // DXGI_ADAPTER_DESC1::SubSysId
    uint32_t revision = 0;            // DXGI_ADAPTER_DESC1::Revision
};
inline constexpr const char* kAdapterManufacturer = "Apple";            // ProviderName, szManufacturer
inline constexpr const char* kAdapterBiosString = "Apple Silicon";      // KMTQAITYPE 8 BiosString
inline constexpr const char* kAdapterDacType = "Integrated RAMDAC";     // KMTQAITYPE 8 DacType, szDACType
inline constexpr const char* kAdapterDeviceName = "\\\\.\\DISPLAY1";   // D3D9 DeviceName

// DXGI adapter 0 (DxgiFactory::EnumAdapters(0)), read once per process, with GpuVendorOverride()
// applied. Thread-safe.
const GpuAdapterIdentity& HostGpuAdapterIdentity();
// MACKY_DXGI_VENDOR=<id> (hex 0x10DE or decimal, 0..0xFFFF): the VendorId every API reports, for
// diagnosis only (does the game branch on the vendor?). -1 when unset or invalid (logged once).
long GpuVendorOverride();
// "macky_metal_umd32.dll": file name of a UMD path. The D3D9 / DirectDraw Driver field and DxDiag
// szDriverName of a 32-bit guest are kUmdPathWow's, the UMD a WOW64 process loads.
std::string UmdFileName(const char* umd_path);
// The CPU brand of ProcessorNameString and DxDiag szProcessorEnglish: machdep.cpu.brand_string
// ("Apple M4 Max"), "Apple Silicon" when the host does not say.
std::string HostCpuName();

// "Intel64 Family 6 Model 60 Stepping 3": CentralProcessor\0 Identifier for a CPUID leaf 1 EAX, as
// 64-bit Windows writes it (a WOW64 process reads the same, HARDWARE is not redirected).
std::string WindowsCpuIdentifier(uint32_t cpuid_signature);

/**
 * Writes the Windows/DirectX/GPU/CPU keys under HKLM (DirectX, Direct3D, Windows NT\CurrentVersion,
 * the display class key, CentralProcessor\0, SystemInformation), the empty Khronos OpenCL / Vulkan
 * ICD lists, and HKCU Internet Settings. HKLM values are overwritten (the host re-seeds HKLM every
 * launch); HKCU only gets the values it lacks, so what the game saved (EnableHkcuPersistence) wins,
 * and the seed does not by itself rewrite the HKCU file. Every other key is left alone. Thread-safe.
 *
 * One view for both architectures: no Wow6432Node. A 32-bit guest opening HKLM\SOFTWARE\X finds
 * what the host seeded at SOFTWARE\X, as on Wine when SOFTWARE has no Wow6432Node child (see
 * win32_registry.cpp, "WOW64").
 */
void SeedWindowsRegistry(const WindowsRegistryIdentity& id = {});

// Who the seeded registry says the machine is, by default: the DXGI adapter's Description and
// VendorId (DxgiFactory::EnumAdapters(0); "Apple GPU" / 0x106B without Metal), the host CPU brand
// and model, and `arch`.
using WindowsRegistryIdentityFn = std::function<WindowsRegistryIdentity()>;
WindowsRegistryIdentity DefaultWindowsRegistryIdentity(WindowsGuestArch arch);
// The Windows version of each executor: x86 6.1.7601 "Windows 7 Professional" SP1; x64 10.0.19045
// "Windows 10 Pro" (CurrentVersion "6.3", as a real Windows 10 keeps it).
WindowsOsVersion DefaultWindowsOsVersion(WindowsGuestArch arch);
// DxDiag's szOSEnglish / szOSExEnglish for that version: "Windows 7 Professional 64-bit (6.1, Build 7601)"
// and the same followed by " Service Pack 1" when there is one.
std::string WindowsOsEnglish(const WindowsOsVersion& os);
std::string WindowsOsExEnglish(const WindowsOsVersion& os);

// The one place an executor seeds the registry: Ensure() runs SeedWindowsRegistry(identity()) the
// first time and does nothing after. Each executor owns one and calls Ensure() before every
// registry export (x86_shims_win32_ui.cpp, x64_shims_user32_registry.cpp).
class WindowsRegistrySeed {
public:
    explicit WindowsRegistrySeed(WindowsRegistryIdentityFn identity) : identity_(std::move(identity)) {}
    void Ensure() {
        std::call_once(once_, [this] { SeedWindowsRegistry(identity_()); });
    }

private:
    std::once_flag once_;
    WindowsRegistryIdentityFn identity_;
};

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

// Host-side seeding of a game's registry (what a real install leaves), as the game ports write it.
inline LSTATUS RegSetSz(HKEY hk, const char* name, const std::string& value) {
    return RegSetValueExA(hk, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                          static_cast<DWORD>(value.size() + 1));
}
inline LSTATUS RegSetDword(HKEY hk, const char* name, DWORD value) {
    return RegSetValueExA(hk, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
}
// The game's user options (HKCU) kept between launches in <state_dir>/registry_hkcu.json, flushed at exit too.
// HKLM stays seeded by the host every run.
void EnableHkcuPersistenceIn(const std::string& state_dir);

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
// Every key handle RegOpenKeyEx / RegCreateKeyEx / NtOpenKey returned and not yet closed, ascending (predefined roots excluded).
std::vector<uint64_t> RegListOpenKeyHandles();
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
