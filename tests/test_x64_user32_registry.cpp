// x64 advapi32 registry + user32 window / DPI shims. Calls go through import trampolines with
// CallGuest, the way a guest's CALL reaches them. The registry is the store x86 uses too
// (macky/win32_registry.hpp): a value written through one side is read through the other.

#include "macky/dxgi/dxgi_device.hpp"
#include "macky/win32_registry.hpp"
#include "macky/x64_recomp/x64_d3d12_bridge.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_user32_registry.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr uint64_t kCode = 0x10000;
constexpr uint64_t kData = 0x20000;
constexpr uint64_t kDataSize = 0x20000;
constexpr uint64_t kHklm = 0xFFFFFFFF80000002ull; // HKEY_LOCAL_MACHINE as a 64-bit guest passes it
constexpr uint64_t kHkcu = 0xFFFFFFFF80000001ull;
constexpr uint32_t kErrorFileNotFound = 2, kErrorMoreData = 234, kErrorNoMoreItems = 259;

struct Guest {
    X64HybridExecutor ex;
    std::shared_ptr<macky::X64D3d12Bridge> bridge;
    uint64_t next = kData;

    Guest() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, kDataSize, "data"));
        macky::RegisterX64CrtAndKernelBaseShims(ex); // registers the registry / user32 shims too
        bridge = macky::RegisterX64D3d12Bridge(ex);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t Call(const char* dll, const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint32_t Adv(const char* fn, std::initializer_list<uint64_t> args) {
        return static_cast<uint32_t>(Call("advapi32.dll", fn, args));
    }
    uint64_t U32(const char* fn, std::initializer_list<uint64_t> args) { return Call("user32.dll", fn, args); }
    uint64_t Alloc(size_t n) {
        const uint64_t va = next;
        next += (n + 15) & ~size_t(15);
        assert(next <= kData + kDataSize);
        std::vector<uint8_t> z(n, 0);
        ex.WriteMem(va, z.data(), n);
        return va;
    }
    uint64_t W(const std::u16string& s) {
        const uint64_t va = Alloc(2 * (s.size() + 1));
        ex.WriteMem(va, s.c_str(), 2 * (s.size() + 1));
        return va;
    }
    uint64_t A(const std::string& s) {
        const uint64_t va = Alloc(s.size() + 1);
        ex.WriteMem(va, s.c_str(), s.size() + 1);
        return va;
    }
    uint64_t R64(uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    std::u16string RW(uint64_t va, size_t max = 512) {
        std::u16string s;
        for (size_t i = 0; i < max; ++i) {
            char16_t c = 0;
            ex.ReadMem(va + 2 * i, &c, 2);
            if (!c) break;
            s.push_back(c);
        }
        return s;
    }

    uint64_t OpenW(uint64_t root, const std::u16string& sub) {
        const uint64_t out = Alloc(8);
        assert(Adv("RegOpenKeyExW", {root, W(sub), 0, 0x20019, out}) == 0);
        return R64(out);
    }
    // REG_SZ / first entry of a REG_MULTI_SZ, through RegQueryValueExW with a size probe first.
    std::u16string QueryW(uint64_t key, const std::u16string& name, uint32_t* type = nullptr) {
        const uint64_t t = Alloc(4), cb = Alloc(4), n = W(name);
        assert(Adv("RegQueryValueExW", {key, n, 0, t, 0, cb}) == 0);
        const uint32_t size = R32(cb);
        assert(size % 2 == 0 && size >= 2);
        ex.WriteU32(cb, size - 2); // one character short: ERROR_MORE_DATA with the size
        const uint64_t buf = Alloc(size);
        assert(Adv("RegQueryValueExW", {key, n, 0, t, buf, cb}) == kErrorMoreData && R32(cb) == size);
        assert(Adv("RegQueryValueExW", {key, n, 0, t, buf, cb}) == 0 && R32(cb) == size);
        if (type) *type = R32(t);
        return RW(buf);
    }
    uint32_t QueryDword(uint64_t key, const std::string& name) {
        const uint64_t t = Alloc(4), cb = Alloc(4), buf = Alloc(4);
        ex.WriteU32(cb, 4);
        assert(Adv("RegQueryValueExA", {key, A(name), 0, t, buf, cb}) == 0 && R32(t) == macky::REG_DWORD);
        return R32(buf);
    }
};

std::string N(const std::u16string& w) { return macky::RegistryNarrow(w); }

// ---- registry: every key AoMRT_s.exe reads, against D3DKMT, DXGI and the executor --------------

void TestAomKeys() {
    macky::Win32Registry::Instance().Clear();
    Guest g;

    // DirectX 9.0c
    const uint64_t dx = g.OpenW(kHklm, u"SOFTWARE\\Microsoft\\DirectX");
    uint32_t type = 0;
    assert(g.QueryW(dx, u"Version", &type) == u"4.09.00.0904" && type == macky::REG_SZ);
    {
        const uint64_t t = g.Alloc(4), cb = g.Alloc(4), buf = g.Alloc(8);
        g.ex.WriteU32(cb, 8);
        assert(g.Adv("RegQueryValueExA", {dx, g.A("InstalledVersion"), 0, t, buf, cb}) == 0);
        assert(g.R32(t) == macky::REG_BINARY && g.R32(cb) == 8 && g.R64(buf) == 0x0000000009000000ull);
    }
    // One subkey per adapter, found by AdapterLuid (AoM Retold's D3D12Manager::checkMinimumSpec reads
    // VendorId / DeviceId there): the DXGI identity, Apple and a non-zero DeviceId, never zeros.
    {
        const uint64_t name = g.Alloc(128), cch = g.Alloc(4);
        g.ex.WriteU32(cch, 64);
        assert(g.Adv("RegEnumKeyExW", {dx, 0, name, cch, 0, 0, 0, 0}) == 0);
        const std::u16string guid = g.RW(name);
        assert(N(guid) == macky::AdapterDeviceIdentifierString());
        g.ex.WriteU32(cch, 64);
        assert(g.Adv("RegEnumKeyExW", {dx, 1, name, cch, 0, 0, 0, 0}) == kErrorNoMoreItems);
        const uint64_t ad = g.OpenW(dx, guid);
        auto qword = [&](const char* v) {
            const uint64_t t = g.Alloc(4), cb = g.Alloc(4), buf = g.Alloc(8);
            g.ex.WriteU32(cb, 8);
            assert(g.Adv("RegQueryValueExA", {ad, g.A(v), 0, t, buf, cb}) == 0 && g.R32(t) == macky::REG_QWORD &&
                   g.R32(cb) == 8);
            return g.R64(buf);
        };
        const macky::GpuAdapterIdentity& gpu = macky::HostGpuAdapterIdentity();
        assert(qword("AdapterLuid") == macky::dxgi::kAdapterLuid.LowPart && macky::dxgi::kAdapterLuid.HighPart == 0);
        assert(qword("DriverVersion") == macky::AdapterDriverVersionQuad());
        assert(N(g.QueryW(ad, u"Description")) == gpu.name);
        assert(g.QueryDword(ad, "VendorId") == gpu.vendor_id);
        assert(g.QueryDword(ad, "VendorId") == 0x106Bu || std::getenv("MACKY_DXGI_VENDOR"));
        assert(g.QueryDword(ad, "DeviceId") == gpu.device_id && gpu.device_id != 0);
        assert(gpu.device_id == macky::dxgi::AppleGpuDeviceId(gpu.name));
        g.Adv("RegCloseKey", {ad});
    }
    assert(g.Adv("RegCloseKey", {dx}) == 0);

    // Windows NT\CurrentVersion: the build the executor reports (KUSER_SHARED_DATA NtBuildNumber).
    uint32_t nt_build = 0;
    assert(g.ex.ReadU32(X64HybridExecutor::kUserSharedData + 0x260, nt_build));
    const uint64_t cv = g.OpenW(kHklm, u"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion");
    assert(N(g.QueryW(cv, u"CurrentBuildNumber")) == std::to_string(nt_build));
    assert(N(g.QueryW(cv, u"CurrentBuild")) == std::to_string(nt_build));
    assert(nt_build == macky::kWindowsBuildNumber);
    assert(g.QueryW(cv, u"ProductName") == u"Windows 10 Pro");
    assert(g.QueryW(cv, u"DisplayVersion") == u"22H2");
    assert(std::stoi(N(g.QueryW(cv, u"ReleaseId"))) >= 1803); // AoM's minimum ("Requires ... 1803")
    assert(g.QueryDword(cv, "CurrentMajorVersionNumber") == 10);
    // One Windows for the executor (KUSER_SHARED_DATA, what GetVersionEx / RtlGetVersion read), the
    // registry and DefaultWindowsOsVersion: 10.0.19045, "6.3" in CurrentVersion as a real Windows 10.
    {
        const macky::WindowsOsVersion os = macky::DefaultWindowsOsVersion(macky::WindowsGuestArch::X64);
        uint32_t nt_major = 0, nt_minor = 0;
        assert(g.ex.ReadU32(X64HybridExecutor::kUserSharedData + 0x26C, nt_major));
        assert(g.ex.ReadU32(X64HybridExecutor::kUserSharedData + 0x270, nt_minor));
        assert(nt_major == os.major && nt_minor == os.minor && nt_build == os.build);
        assert(os.major == 10 && os.minor == 0 && os.build == 19045 && os.csd_version.empty());
        assert(g.QueryW(cv, u"ProductName") == macky::RegistryWiden(os.product_name));
        assert(g.QueryW(cv, u"CurrentVersion") == u"6.3");
        assert(g.QueryDword(cv, "CurrentMajorVersionNumber") == nt_major);
        assert(g.QueryDword(cv, "CurrentMinorVersionNumber") == nt_minor);
    }
    g.Adv("RegCloseKey", {cv});

    // Display class 0000 against D3DKMT (KMTQAITYPE 1, 8, 13) and DXGI.
    const uint64_t cls_out = g.Alloc(8);
    assert(g.Adv("RegOpenKeyExA", {kHklm, g.A(macky::kDisplayClassKey), 0, 0x20019, cls_out}) == 0);
    const uint64_t cls = g.R64(cls_out);
    uint32_t umd_type = 0;
    const std::string umd = N(g.QueryW(cls, u"UserModeDriverName", &umd_type));
    assert(umd_type == macky::REG_MULTI_SZ && umd == macky::kUmdPath64);
    assert(N(g.QueryW(cls, u"UserModeDriverNameWow")) == macky::kUmdPathWow);
    assert(N(g.QueryW(cls, u"UserModeDListDriverName")) == macky::kUmdPath64);
    assert(N(g.QueryW(cls, u"DriverSupportModules")) == macky::kUmdPath64);
    assert(N(g.QueryW(cls, u"DriverSupportModulesWow")) == macky::kUmdPathWow);
    const std::string drv = N(g.QueryW(cls, u"DriverVersion"));
    assert(std::stoi(drv.substr(0, drv.find('.'))) == static_cast<int>(macky::kWddmDriverVersion / 100)); // 27 = WDDM 2.7
    assert(g.QueryW(cls, u"VendorId") == u"0x106B" || std::getenv("MACKY_DXGI_VENDOR")); // the override reaches the registry too
    const std::string desc = N(g.QueryW(cls, u"DriverDesc"));

    // D3DKMT through the bridge: EnumAdapters2 -> handle, QueryAdapterInfo 1 / 8 / 13.
    const uint64_t arr = g.Alloc(20), enum2 = g.Alloc(16);
    g.ex.WriteU32(enum2, 1);
    g.ex.WriteU64(enum2 + 8, arr);
    assert(g.Call("gdi32.dll", "D3DKMTEnumAdapters2", {enum2}) == 0);
    if (g.R32(enum2) == 1) {
        const uint32_t handle = g.R32(arr);
        auto query = [&](uint32_t qtype, uint32_t size) {
            const uint64_t data = g.Alloc(size), q = g.Alloc(24);
            g.ex.WriteU32(q, handle);
            g.ex.WriteU32(q + 4, qtype);
            g.ex.WriteU64(q + 8, data);
            g.ex.WriteU32(q + 16, size);
            assert(g.Call("gdi32.dll", "D3DKMTQueryAdapterInfo", {q}) == 0);
            return data;
        };
        assert(N(g.RW(query(1, 4 + 520) + 4)) == umd);                     // UMDRIVERNAME
        assert(N(g.RW(query(8, 4 * 520))) == desc);                         // ADAPTERREGISTRYINFO AdapterString
        assert(g.R32(query(13, 4)) == macky::kWddmDriverVersion);          // DRIVERVERSION
        // DXGI: the same adapter name and vendor.
        macky::dxgi::DxgiFactory f;
        std::unique_ptr<macky::dxgi::DxgiAdapter> a;
        assert(f.EnumAdapters(0, &a) == macky::dxgi::S_OK);
        macky::dxgi::DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        assert(a->Name() == desc && d.VendorId == 0x106B);
    } else {
        std::printf("[x64_user32_registry] no Metal GPU: D3DKMT comparison skipped\n");
    }
    g.Adv("RegCloseKey", {cls});

    // CPU: the vendor the executor's CPUID reports.
    const uint64_t cpu = g.OpenW(kHklm, u"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0");
    assert(g.QueryW(cpu, u"VendorIdentifier") == u"GenuineIntel");
    assert(!g.QueryW(cpu, u"ProcessorNameString").empty());
    g.Adv("RegCloseKey", {cpu});

    // Khronos: keys present, no ICD.
    for (const char16_t* p : {u"SOFTWARE\\Khronos\\OpenCL\\Vendors", u"SOFTWARE\\Khronos\\Vulkan\\Drivers"}) {
        const uint64_t k = g.OpenW(kHklm, p);
        const uint64_t name = g.Alloc(64), cch = g.Alloc(4);
        g.ex.WriteU32(cch, 32);
        assert(g.Adv("RegEnumValueW", {k, 0, name, cch, 0, 0, 0, 0}) == kErrorNoMoreItems);
        assert(g.Adv("RegEnumKeyExW", {k, 0, name, cch, 0, 0, 0, 0}) == kErrorNoMoreItems);
        const uint64_t nsub = g.Alloc(4), nval = g.Alloc(4);
        g.ex.WriteU32(nsub, 7);
        g.ex.WriteU32(nval, 7);
        assert(g.Adv("RegQueryInfoKeyW", {k, 0, 0, 0, nsub, 0, 0, nval, 0, 0, 0, 0}) == 0);
        assert(g.R32(nsub) == 0 && g.R32(nval) == 0);
        g.Adv("RegCloseKey", {k});
    }

    // RegGetValueW, type filter and the case kept on enumeration.
    {
        const uint64_t buf = g.Alloc(64), cb = g.Alloc(4), t = g.Alloc(4);
        g.ex.WriteU32(cb, 64);
        assert(g.Adv("RegGetValueW", {kHklm, g.W(u"software\\microsoft\\windows nt\\currentversion"), g.W(u"currentbuild"),
                                      macky::RRF_RT_REG_SZ, t, buf, cb}) == 0);
        assert(g.RW(buf) == u"19045" && g.R32(cb) == 12 && g.R32(t) == macky::REG_SZ);
        g.ex.WriteU32(cb, 64);
        assert(g.Adv("RegGetValueW", {kHklm, g.W(u"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion"),
                                      g.W(u"CurrentBuild"), macky::RRF_RT_REG_DWORD, t, buf, cb}) ==
               macky::ERROR_UNSUPPORTED_TYPE);
        const uint64_t khr = g.OpenW(kHklm, u"SOFTWARE\\Khronos");
        const uint64_t name = g.Alloc(64), cch = g.Alloc(4);
        g.ex.WriteU32(cch, 32);
        assert(g.Adv("RegEnumKeyExW", {khr, 0, name, cch, 0, 0, 0, 0}) == 0 && g.RW(name) == u"OpenCL" && g.R32(cch) == 6);
        g.ex.WriteU32(cch, 32);
        assert(g.Adv("RegEnumKeyExW", {khr, 1, name, cch, 0, 0, 0, 0}) == 0 && g.RW(name) == u"Vulkan");
        g.ex.WriteU32(cch, 32);
        assert(g.Adv("RegEnumKeyExW", {khr, 2, name, cch, 0, 0, 0, 0}) == kErrorNoMoreItems);
    }

    // A missing key / value is logged once each.
    const uint64_t out = g.Alloc(8);
    for (int i = 0; i < 2; ++i) {
        assert(g.Adv("RegOpenKeyExW", {kHklm, g.W(u"SOFTWARE\\Microsoft\\Microsoft Games\\Age of Mythology Retold"),
                                       0, 0x20019, out}) == kErrorFileNotFound);
        const uint64_t cb = g.Alloc(4);
        assert(g.Adv("RegQueryValueExA", {kHklm, g.A("NoSuchValue"), 0, 0, 0, cb}) == kErrorFileNotFound);
    }
    const auto missing = macky::Win32Registry::Instance().MissingReads();
    assert(std::count(missing.begin(), missing.end(),
                      "HKLM\\SOFTWARE\\Microsoft\\Microsoft Games\\Age of Mythology Retold") == 1);
    assert(std::count(missing.begin(), missing.end(), "HKLM [NoSuchValue]") == 1);

    // RegOpenCurrentUser: HKEY_CURRENT_USER, sign-extended.
    assert(g.Adv("RegOpenCurrentUser", {0x20019, out}) == 0 && g.R64(out) == kHkcu);
}

// ---- one registry for x86 and x64 --------------------------------------------------------------

void TestSharedWithX86() {
    macky::Win32Registry::Instance().Clear();
    // The x86 shims call these (x86_shims_win32_ui.cpp RegCreateKeyExA / RegSetValueExA / ...W).
    macky::HKEY k = nullptr;
    assert(macky::RegCreateKeyExA(macky::HKEY_CURRENT_USER, "Software\\MackyGames\\Shared", 0, nullptr, 0,
                                  macky::KEY_ALL_ACCESS, nullptr, &k, nullptr) == 0);
    const char from_x86[] = "escrito por x86 \xc3\xb1";
    assert(macky::RegSetValueExA(k, "DesdeX86", 0, macky::REG_SZ, reinterpret_cast<const macky::BYTE*>(from_x86),
                                 sizeof(from_x86)) == 0);
    macky::RegCloseKey(k);

    Guest g;
    const uint64_t key = g.OpenW(kHkcu, u"SOFTWARE\\mackygames\\SHARED");
    assert(g.QueryW(key, u"desdex86") == u"escrito por x86 ñ");
    assert(g.Adv("RegFlushKey", {key}) == 0); // ERROR_SUCCESS on HKCU, as x86
    const std::u16string from_x64 = u"escrito por x64";
    assert(g.Adv("RegSetValueExW", {key, g.W(u"DesdeX64"), 0, macky::REG_SZ, g.W(from_x64),
                                    2 * (from_x64.size() + 1)}) == 0);
    const uint32_t dw = 0x12345678;
    const uint64_t dwva = g.Alloc(4);
    g.ex.WriteU32(dwva, dw);
    assert(g.Adv("RegSetValueExA", {key, g.A("Numero"), 0, macky::REG_DWORD, dwva, 4}) == 0);

    // Back on the x86 side (A and W paths).
    assert(macky::RegOpenKeyExA(macky::HKEY_CURRENT_USER, "Software\\MackyGames\\Shared", 0, macky::KEY_READ, &k) == 0);
    char buf[64] = {};
    macky::DWORD cb = sizeof(buf), type = 0;
    assert(macky::RegQueryValueExA(k, "DesdeX64", nullptr, &type, reinterpret_cast<macky::LPBYTE>(buf), &cb) == 0);
    assert(type == macky::REG_SZ && std::string(buf) == "escrito por x64" && cb == 16);
    char16_t wbuf[64] = {};
    cb = sizeof(wbuf);
    assert(macky::RegQueryValueExW(k, u"DESDEX64", nullptr, &type, reinterpret_cast<macky::LPBYTE>(wbuf), &cb) == 0);
    assert(std::u16string(wbuf) == from_x64 && cb == 32);
    macky::DWORD n = 0;
    cb = 4;
    assert(macky::RegQueryValueExA(k, "numero", nullptr, &type, reinterpret_cast<macky::LPBYTE>(&n), &cb) == 0 && n == dw);
    macky::RegKeyInfo info;
    assert(macky::RegQueryInfoKey(k, false, &info) == 0 && info.values == 3 && info.subkeys == 0);
    char name[32];
    macky::DWORD cch = sizeof(name);
    assert(macky::RegEnumValueA(k, 0, name, &cch, nullptr, nullptr, nullptr) == 0 && std::string(name) == "DesdeX64");
    macky::RegCloseKey(k);
}

// ---- user32: window rectangles and DPI ---------------------------------------------------------

void TestWindowAndDpi() {
    Guest g;
    const auto outs = macky::dxgi::EnumerateOutputs();
    assert(!outs.empty());
    const auto& o = outs.front();
    const uint64_t rc = g.Alloc(16);
    auto rect = [&](int i) { return static_cast<int32_t>(g.R32(rc + 4 * i)); };

    // No window table: a window is the primary output, in pixels.
    const uint64_t hwnd = 0x30002;
    assert(g.U32("GetClientRect", {hwnd, rc}) == 1);
    assert(rect(0) == 0 && rect(1) == 0 && rect(2) == o.right - o.left && rect(3) == o.bottom - o.top);
    assert(g.U32("GetWindowRect", {g.U32("GetDesktopWindow", {}), rc}) == 1);
    assert(rect(0) == o.left && rect(2) == o.right && rect(3) == o.bottom);
    assert(g.U32("GetClientRect", {0, rc}) == 0);

    // With the X64WindowRectFn hook (the one MonitorFromWindow takes).
    macky::RegisterX64User32AndRegistryShims(g.ex, [](uint64_t h, int32_t r[4]) {
        if (h != 0x30002) return false;
        r[0] = 100; r[1] = 50; r[2] = 100 + 1600; r[3] = 50 + 900;
        return true;
    });
    assert(g.U32("GetClientRect", {hwnd, rc}) == 1);
    assert(rect(0) == 0 && rect(1) == 0 && rect(2) == 1600 && rect(3) == 900);
    assert(g.U32("GetWindowRect", {hwnd, rc}) == 1);
    assert(rect(0) == 100 && rect(1) == 50 && rect(2) == 1700 && rect(3) == 950);
    const uint64_t pt = g.Alloc(8);
    g.ex.WriteU32(pt, 10);
    g.ex.WriteU32(pt + 4, 20);
    assert(g.U32("ClientToScreen", {hwnd, pt}) == 1 && g.R32(pt) == 110 && g.R32(pt + 4) == 70);
    assert(g.U32("ScreenToClient", {hwnd, pt}) == 1 && g.R32(pt) == 10 && g.R32(pt + 4) == 20);
    const uint32_t delta = static_cast<uint32_t>(g.U32("MapWindowPoints", {hwnd, 0, pt, 1}));
    assert(delta == ((50u << 16) | 100u) && g.R32(pt) == 110);

    // AdjustWindowRect: WS_OVERLAPPEDWINDOW adds the 4 px frame and the 23 px caption (SM_CYCAPTION).
    const int32_t client[4] = {0, 0, 800, 600};
    g.ex.WriteMem(rc, client, 16);
    assert(g.U32("AdjustWindowRect", {rc, 0x00CF0000, 0}) == 1);
    assert(rect(0) == -4 && rect(1) == -27 && rect(2) == 804 && rect(3) == 604);
    g.ex.WriteMem(rc, client, 16);
    assert(g.U32("AdjustWindowRectEx", {rc, 0x80000000u, 0, 0}) == 1 && rect(0) == 0 && rect(3) == 600); // WS_POPUP
    assert(g.U32("IsRectEmpty", {rc}) == 0);
    assert(g.U32("SetRectEmpty", {rc}) == 1 && g.U32("IsRectEmpty", {rc}) == 1);

    // DPI: 96 until SetProcessDPIAware, then the panel's (EnumerateOutputs dpi, 192 on Retina).
    assert(g.U32("GetDpiForWindow", {hwnd}) == 96);
    assert(g.U32("SetProcessDPIAware", {}) == 1);
    assert(g.U32("GetDpiForWindow", {hwnd}) == o.dpi && g.U32("GetDpiForSystem", {}) == o.dpi);
    assert(g.U32("SetThreadDpiAwarenessContext", {~0ull - 3}) == ~0ull - 1); // previous: SYSTEM_AWARE

    // shcore.dll is not provided: SetProcessDpiAwareness / GetDpiForMonitor stay unreachable.
    assert(g.Call("kernel32.dll", "LoadLibraryA", {g.A("shcore.dll")}) == 0);
}

} // namespace

// ---- the Windows / hardware seed for an x64 guest ----------------------------------------------

// CentralProcessor\0 matches this executor's CPUID; Direct3D and HKCU Internet Settings exist; the
// same keys read back through the x86 entry points (the one store, no Wow6432Node).
void TestSeedX64() {
    macky::Win32Registry::Instance().Clear();
    Guest g;
    const uint8_t code[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0x0F, 0xA2, 0xC3}; // mov eax, 1; cpuid; ret
    assert(g.ex.WriteMem(kCode + 0x100, code, sizeof(code)));
    assert(g.ex.Run(kCode + 0x100, 0).reason == X64StopReason::Returned);
    const uint32_t sig = static_cast<uint32_t>(g.ex.Cpu().gpr[macky::X64CpuState::RAX]);
    assert(sig == macky::kX64CpuidSignature);

    const uint64_t cpu = g.OpenW(kHklm, u"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0");
    assert(N(g.QueryW(cpu, u"Identifier")) == macky::WindowsCpuIdentifier(sig));
    assert(g.QueryW(cpu, u"Identifier") == u"Intel64 Family 6 Model 60 Stepping 3");
    assert(g.QueryW(cpu, u"VendorIdentifier") == u"GenuineIntel");
    assert(g.QueryDword(cpu, "~MHz") == 3200);
    g.Adv("RegCloseKey", {cpu});

    // Direct3D: the key, no values.
    const uint64_t d3d = g.OpenW(kHklm, u"SOFTWARE\\Microsoft\\Direct3D");
    const uint64_t nval = g.Alloc(4);
    g.ex.WriteU32(nval, 7);
    assert(g.Adv("RegQueryInfoKeyW", {d3d, 0, 0, 0, 0, 0, 0, nval, 0, 0, 0, 0}) == 0 && g.R32(nval) == 0);
    g.Adv("RegCloseKey", {d3d});

    // Internet Settings: no proxy, and nothing that would name one.
    const uint64_t inet = g.OpenW(kHkcu, u"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings");
    assert(g.QueryDword(inet, "ProxyEnable") == 0);
    const uint64_t cb = g.Alloc(4);
    for (const char* absent : {"ProxyServer", "ProxyOverride", "AutoConfigURL"})
        assert(g.Adv("RegQueryValueExA", {inet, g.A(absent), 0, 0, 0, cb}) == kErrorFileNotFound);
    g.Adv("RegCloseKey", {inet});

    // The x86 entry points read the same values.
    macky::HKEY k = nullptr;
    assert(macky::RegOpenKeyExA(macky::HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0,
                                macky::KEY_READ, &k) == 0);
    char buf[64] = {};
    macky::DWORD n = sizeof(buf), type = 0;
    assert(macky::RegQueryValueExA(k, "Identifier", nullptr, &type, reinterpret_cast<macky::LPBYTE>(buf), &n) == 0);
    assert(type == macky::REG_SZ && std::string(buf) == "Intel64 Family 6 Model 60 Stepping 3");
    macky::RegCloseKey(k);
    assert(macky::RegOpenKeyExA(macky::HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Direct3D", 0, macky::KEY_READ, &k) == 0);
    macky::RegCloseKey(k);

    // Identifier for each executor's signature, and the seed per architecture.
    assert(macky::WindowsCpuIdentifier(macky::kX86CpuidSignature) == "Intel64 Family 6 Model 15 Stepping 2");
    macky::WindowsRegistryIdentity x86;
    x86.arch = macky::WindowsGuestArch::X86;
    macky::SeedWindowsRegistry(x86);
    assert(macky::RegOpenKeyExA(macky::HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0,
                                macky::KEY_READ, &k) == 0);
    n = sizeof(buf);
    assert(macky::RegQueryValueExA(k, "Identifier", nullptr, &type, reinterpret_cast<macky::LPBYTE>(buf), &n) == 0);
    assert(std::string(buf) == "Intel64 Family 6 Model 15 Stepping 2");
    macky::RegCloseKey(k);
}

int main() {
    TestAomKeys();
    TestSharedWithX86();
    TestSeedX64();
    TestWindowAndDpi();
    std::printf("test_x64_user32_registry: OK\n");
    return 0;
}
