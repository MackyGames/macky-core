// x64 shims: user32 monitors (MonitorFrom*, GetMonitorInfo, EnumDisplayMonitors, GetSystemMetrics) agree
// with DXGI's outputs, and DuplicateHandle / NtDuplicateObject share the kernel object behind the handle.
// Calls go through import trampolines with CallGuest, the way a guest's CALL reaches them.

#include "macky/dxgi/dxgi_device.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <unistd.h>

namespace fs = std::filesystem;
using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr uint64_t kCode = 0x10000;
constexpr uint64_t kData = 0x20000;
constexpr uint64_t kPseudoProcess = ~0ull, kPseudoThread = ~0ull - 1;
constexpr uint32_t kWaitTimeout = 0x102;

struct Guest {
    X64HybridExecutor ex;
    Guest(const macky::X64CrtShimConfig& cfg) {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned); // flushes the loader tables
    }
    uint64_t Call(const char* dll, const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint32_t K32(const char* fn, std::initializer_list<uint64_t> args) {
        return static_cast<uint32_t>(Call("kernel32.dll", fn, args));
    }
    uint32_t U32(const char* fn, std::initializer_list<uint64_t> args) {
        return static_cast<uint32_t>(Call("user32.dll", fn, args));
    }
    uint64_t U64(const char* fn, std::initializer_list<uint64_t> args) { return Call("user32.dll", fn, args); }
    uint32_t LastError() { return K32("GetLastError", {}); }
    uint64_t R64(uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    // DuplicateHandle(src_proc, src, dst_proc, &out, 0, FALSE, options) -> BOOL; *out in `h`.
    uint32_t Dup(uint64_t src_proc, uint64_t src, uint64_t dst_proc, uint32_t options, uint64_t* h, bool null_target = false) {
        ex.WriteU64(kData, 0);
        const uint32_t ok = K32("DuplicateHandle", {src_proc, src, dst_proc, null_target ? 0 : kData, 0, 0, options});
        if (h) *h = R64(kData);
        return ok;
    }
};

} // namespace

int main() {
    const fs::path root = fs::temp_directory_path() / ("macky_x64_monhandle_" + std::to_string(::getpid()));
    fs::create_directories(root);
    {
        std::ofstream f(root / "f.bin", std::ios::binary);
        f << "abcdefgh";
    }
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    cfg.path_map.emplace_back("C:\\Game", root.string());
    Guest g(cfg);
    X64HybridExecutor& ex = g.ex;

    // ---- monitors: same list, handles and names as IDXGIOutput ------------------------------------
    const auto outs = macky::dxgi::EnumerateOutputs();
    assert(!outs.empty());
    // True if the synthetic `dll` lists `name` in its PE export directory (what a name-hash walk over the loader reads).
    auto exports = [&](const char* dll, const char* name) {
        const uint64_t base = ex.LoaderModuleBase(dll);
        assert(base != 0);
        uint32_t e_lfanew = 0, dir_rva = 0, count = 0, names_rva = 0;
        assert(ex.ReadU32(base + 0x3C, e_lfanew) && ex.ReadU32(base + e_lfanew + 0x88, dir_rva));
        assert(ex.ReadU32(base + dir_rva + 0x18, count) && ex.ReadU32(base + dir_rva + 0x20, names_rva));
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t name_rva = 0;
            assert(ex.ReadU32(base + names_rva + 4ull * i, name_rva));
            if (ex.ReadCString(base + name_rva, 64) == name) return true;
        }
        return false;
    };
    // SetConsoleCtrlHandler is published at the first EnumDisplayMonitors (the anti-tamper resolves it by name hash from
    // inside the monitor callback), not at registration.
    // The OpenEvent / OpenMutex / OpenSemaphore and file-mapping families (the anti-tamper's DBWIN_* monitor thread resolves
    // them by hash a little later) are published at the same moment.
    const char* const kLazy[] = {"SetConsoleCtrlHandler", "OpenEventW", "OpenEventA", "OpenMutexW", "OpenMutexA",
                                 "OpenSemaphoreW", "OpenSemaphoreA", "OpenFileMappingW", "OpenFileMappingA",
                                 "CreateFileMappingW", "CreateFileMappingA", "MapViewOfFile", "MapViewOfFileEx", "UnmapViewOfFile",
                                 "BaseGetNamedObjectDirectory", "ReadProcessMemory", "WriteProcessMemory",
                                 "PowerCreateRequest", "PowerSetRequest", "PowerClearRequest", "SetThreadExecutionState",
                                 // console family: the main thread resolves GetConsoleWindow (FNV-1a 0xb7e62d30110fc1b0, wrapper 0x1438c4ed0)
                                 "GetConsoleWindow", "GetConsoleMode", "SetConsoleMode", "GetConsoleCP", "GetConsoleOutputCP",
                                 "SetConsoleCP", "SetConsoleOutputCP", "GetConsoleScreenBufferInfo", "GetConsoleTitleA",
                                 "GetConsoleTitleW", "SetConsoleTitleA", "SetConsoleTitleW", "GetConsoleProcessList", "AttachConsole"};
    for (const char* fn : kLazy) assert(!exports("kernel32.dll", fn) && !exports("kernelbase.dll", fn));
    // The user32 window queries (GetShellWindow, hash 0x5baf20486d6dc273, ...) the anti-tamper's window-scanning thread resolves
    // are published at that same moment, not before (the user32 module may not even exist yet).
    const char* const kLazyUser32[] = {"GetShellWindow", "GetWindowThreadProcessId", "IsWindowVisible", "GetParent", "GetAncestor",
                                       "GetWindow", "CallWindowProcA", "CallWindowProcW", "GetWindowTextA", "GetDesktopWindow",
                                       "GetForegroundWindow", "ShowWindow",
                                       // wrapper 0x1438c4058 resolves EnumDisplayDevicesW (FNV-1a 0x27ec59b77a77ed0a)
                                       "EnumDisplayDevicesA", "EnumDisplayDevicesW", "EnumDisplaySettingsA", "EnumDisplaySettingsW",
                                       "EnumDisplaySettingsExA", "EnumDisplaySettingsExW",
                                       // the EnumWindows callback (thread 0x1028, FNV-1a 0xd2be6263b1398dbd) and its siblings
                                       "EnumWindows", "EnumChildWindows", "EnumThreadWindows", "GetClassNameA", "GetClassNameW",
                                       "GetWindowLongA", "GetWindowLongW", "GetWindowLongPtrA", "GetWindowLongPtrW",
                                       "GetLayeredWindowAttributes", "IsWindow", "IsChild", "GetWindowPlacement"};
    auto user32_has = [&](const char* fn) { return ex.LoaderModuleBase("user32.dll") != 0 && exports("user32.dll", fn); };
    for (const char* fn : kLazyUser32) assert(!user32_has(fn));
    // ntdll!LdrRegisterDllNotification / LdrUnregisterDllNotification: lazy too (Ldr*, so no effect on Nt*/Zw* numbering).
    const char* const kLazyNtdll[] = {"LdrRegisterDllNotification", "LdrUnregisterDllNotification"};
    for (const char* fn : kLazyNtdll) assert(!exports("ntdll.dll", fn));
    // dbghelp / imagehlp ImageNtHeader family (the anti-tamper resolves ImageNtHeader, FNV-1a 0xa943136a665deafd, from the same
    // callback) and ntdll's Rtl twins: lazy too; the dbghelp / imagehlp modules do not exist before the first enumeration.
    const char* const kLazyImage[] = {"ImageNtHeader", "ImageDirectoryEntryToData", "ImageDirectoryEntryToDataEx",
                                      "ImageRvaToSection", "ImageRvaToVa"};
    const char* const kLazyImageNtdll[] = {"RtlImageNtHeader", "RtlImageNtHeaderEx", "RtlImageDirectoryEntryToData",
                                           "RtlImageRvaToSection", "RtlImageRvaToVa"};
    assert(ex.LoaderModuleBase("dbghelp.dll") == 0 && ex.LoaderModuleBase("imagehlp.dll") == 0);
    for (const char* fn : kLazyImageNtdll) assert(!exports("ntdll.dll", fn));
    const uint64_t cb_log = kData + 0x1000; // [0] = count, then the HMONITORs in callback order
    const uint64_t rc_va = kData + 0x2000, mi = kData + 0x2100;
    {
        // callback(HMONITOR rcx, HDC rdx, LPRECT r8, LPARAM r9): log rcx at r9[1 + n]; return `ret`.
        auto emit_cb = [&](uint64_t at, uint32_t ret) {
            const uint8_t code[] = {0x49, 0x8B, 0x01,                   // mov rax, [r9]
                                    0x49, 0x89, 0x4C, 0xC1, 0x08,       // mov [r9 + rax*8 + 8], rcx
                                    0x48, 0xFF, 0xC0,                   // inc rax
                                    0x49, 0x89, 0x01,                   // mov [r9], rax
                                    0xB8, uint8_t(ret), 0, 0, 0,        // mov eax, ret
                                    0xC3};
            assert(ex.WriteMem(at, code, sizeof(code)));
        };
        emit_cb(kCode + 0x100, 1);
        emit_cb(kCode + 0x200, 0);
        ex.WriteU64(cb_log, 0);
        assert(g.U32("EnumDisplayMonitors", {0, 0, kCode + 0x100, cb_log}) == 1);
        assert(g.R64(cb_log) == outs.size());
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned); // flushes the loader tables
        for (const char* fn : kLazy) assert(exports("kernel32.dll", fn) && exports("kernelbase.dll", fn));
        for (const char* fn : kLazyNtdll) assert(exports("ntdll.dll", fn));
        for (const char* fn : kLazyImage) assert(exports("dbghelp.dll", fn) && exports("imagehlp.dll", fn));
        for (const char* fn : kLazyImageNtdll) assert(exports("ntdll.dll", fn));
        assert(exports("ntdll.dll", "NtClose") && exports("ntdll.dll", "ZwClose")); // syscall exports still there
        for (const char* fn : kLazyUser32) assert(user32_has(fn));
        assert(!exports("kernel32.dll", "NoSuchExport"));
        for (size_t i = 0; i < outs.size(); ++i) assert(g.R64(cb_log + 8 + 8 * i) == outs[i].monitor);
        assert(outs[0].monitor == 0x00010001ull);
        // The api-set name resolves to the same shim.
        ex.WriteU64(cb_log, 0);
        assert(static_cast<uint32_t>(g.Call("api-ms-win-ntuser-sysparams-l1-1-0.dll", "EnumDisplayMonitors",
                                           {0, 0, kCode + 0x100, cb_log})) == 1);
        assert(g.R64(cb_log) == outs.size());
        // A callback that returns FALSE stops the enumeration and the call returns FALSE.
        ex.WriteU64(cb_log, 0);
        assert(g.U32("EnumDisplayMonitors", {0, 0, kCode + 0x200, cb_log}) == 0 && g.R64(cb_log) == 1);
        // The rectangle passed to the callback is the monitor's; a clip rectangle narrows it.
        const int32_t clip[4] = {outs[0].left + 10, outs[0].top + 20, outs[0].left + 110, outs[0].top + 220};
        ex.WriteMem(rc_va, clip, 16);
        ex.WriteU64(cb_log, 0);
        assert(g.U32("EnumDisplayMonitors", {0, rc_va, kCode + 0x100, cb_log}) == 1);
        assert(g.R64(cb_log) >= 1 && g.R64(cb_log + 8) == outs[0].monitor);
        assert(g.U32("EnumDisplayMonitors", {0, 0, 0, 0}) == 0); // no callback
    }

    // ---- EnumDisplayDevices / EnumDisplaySettings (the anti-tamper's wrapper 0x1438c4058 -> EnumDisplayDevicesW) ----
    {
        const uint64_t dd = kData + 0x5000, dm = kData + 0x5400, nm = kData + 0x5C00;
        auto wstr = [&](uint64_t at, const std::string& v) {
            for (size_t i = 0; i <= v.size(); ++i) { const uint16_t c = i < v.size() ? uint16_t(v[i]) : uint16_t(0); ex.WriteMem(at + 2 * i, &c, 2); }
        };
        auto rw = [&](uint64_t at, size_t chars) {
            std::string r;
            for (size_t i = 0; i < chars; ++i) { uint16_t c = 0; ex.ReadMem(at + 2 * i, &c, 2); if (!c) break; r.push_back(char(c)); }
            return r;
        };
        auto setcb = [&](uint32_t cb) { ex.WriteU32(dd, cb); };
        // Adapters: one per DXGI output, primary flagged. DISPLAY_DEVICEW is 840 bytes.
        for (size_t i = 0; i < outs.size(); ++i) {
            for (uint64_t k = 0; k < 840; k += 8) ex.WriteU64(dd + k, ~0ull);
            setcb(840);
            assert(g.U32("EnumDisplayDevicesW", {0, i, dd, 0}) == 1);
            assert(g.R32(dd) == 840 && rw(dd + 4, 32) == outs[i].device_name && rw(dd + 68, 128) == "Apple GPU");
            assert(g.R32(dd + 324) == (i == 0 ? 5u : 1u));
            assert(rw(dd + 328, 128).rfind("PCI\\VEN_106B", 0) == 0 && rw(dd + 584, 128).find("\\Control\\Video\\") != std::string::npos);
        }
        // End of the list: FALSE, last error untouched.
        ex.WriteU32(ex.Teb() + 0x68, 0x1234);
        assert(g.U32("EnumDisplayDevicesW", {0, outs.size(), dd, 0}) == 0 && g.LastError() == 0x1234);
        // Monitor of an adapter, by wide and by ANSI name; EDD_GET_DEVICE_INTERFACE_NAME changes DeviceID.
        wstr(nm, outs[0].device_name);
        setcb(840);
        assert(g.U32("EnumDisplayDevicesW", {nm, 0, dd, 0}) == 1);
        assert(rw(dd + 4, 32) == outs[0].device_name + "\\Monitor0" && rw(dd + 68, 128) == "Generic PnP Monitor" && g.R32(dd + 324) == 3);
        assert(rw(dd + 328, 128).rfind("MONITOR\\DEFAULT_MONITOR\\", 0) == 0);
        assert(g.U32("EnumDisplayDevicesW", {nm, 0, dd, 1}) == 1 && rw(dd + 328, 128).rfind("\\\\?\\DISPLAY#Default_Monitor#", 0) == 0);
        assert(g.U32("EnumDisplayDevicesW", {nm, 1, dd, 0}) == 0);   // only one monitor per adapter
        std::string lower = outs[0].device_name;
        for (char& c : lower) c = char(std::tolower(static_cast<unsigned char>(c)));
        const uint64_t an = kData + 0x5D00;
        ex.WriteMem(an, lower.c_str(), lower.size() + 1);
        setcb(424);                                                    // DISPLAY_DEVICEA is 424 bytes
        assert(g.U32("EnumDisplayDevicesA", {an, 0, dd, 0}) == 1);
        assert(ex.ReadCString(dd + 4, 32) == outs[0].device_name + "\\Monitor0" && g.R32(dd + 164) == 3);
        assert(ex.ReadCString(dd + 36, 128) == "Generic PnP Monitor");
        assert(ex.ReadCString(dd + 296, 128).find("\\Control\\Class\\") != std::string::npos);
        assert(g.U32("EnumDisplayDevicesA", {0, 0, dd, 0}) == 1 && ex.ReadCString(dd + 4, 32) == outs[0].device_name);
        // Errors: bad cb / NULL structure / unknown device -> FALSE with ERROR_INVALID_PARAMETER.
        ex.WriteU32(ex.Teb() + 0x68, 0);
        setcb(16);
        assert(g.U32("EnumDisplayDevicesA", {0, 0, dd, 0}) == 0 && g.LastError() == 87);
        ex.WriteU32(ex.Teb() + 0x68, 0);
        assert(g.U32("EnumDisplayDevicesA", {0, 0, 0, 0}) == 0 && g.LastError() == 87);
        ex.WriteU32(ex.Teb() + 0x68, 0);
        setcb(424);
        ex.WriteMem(an, "\\\\.\\NOPE9", 10);
        assert(g.U32("EnumDisplayDevicesA", {an, 0, dd, 0}) == 0 && g.LastError() == 87);
        // The api-set name resolves to the same shim.
        setcb(424);
        assert(static_cast<uint32_t>(g.Call("api-ms-win-ntuser-sysparams-l1-1-0.dll", "EnumDisplayDevicesA", {0, 0, dd, 0})) == 1);

        // EnumDisplaySettingsW (DEVMODEW, 220 bytes): current mode, then the mode list.
        const auto& o0 = outs[0];
        auto hz = [](const macky::dxgi::DXGI_RATIONAL& r) { return r.Denominator ? (r.Numerator + r.Denominator / 2) / r.Denominator : 60u; };
        for (uint64_t k = 0; k < 224; k += 8) ex.WriteU64(dm + k, ~0ull);
        assert(g.U32("EnumDisplaySettingsW", {0, uint64_t(uint32_t(-1)), dm, 0}) == 1);
        assert(rw(dm, 32) == o0.device_name);
        uint16_t spec = 0; ex.ReadMem(dm + 64, &spec, 2);
        assert(spec == 0x0401);
        uint16_t sz = 0; ex.ReadMem(dm + 68, &sz, 2);
        assert(sz == 220);
        const uint32_t fields = g.R32(dm + 72);
        assert((fields & 0x5C0000) == 0x5C0000 && (fields & 0x20) && (fields & 0x80));
        assert(int32_t(g.R32(dm + 76)) == o0.left && int32_t(g.R32(dm + 80)) == o0.top && g.R32(dm + 84) == 0);
        assert(g.R32(dm + 168) == 32 && g.R32(dm + 172) == o0.width && g.R32(dm + 176) == o0.height && g.R32(dm + 184) == hz(o0.refresh));
        assert(g.U32("EnumDisplaySettingsW", {0, uint64_t(uint32_t(-2)), dm, 0}) == 1 && g.R32(dm + 172) == o0.width);
        // Mode list: unique (w, h, hz), ends with FALSE and the last error untouched, 32 bpp, no position.
        uint32_t n = 0;
        std::vector<std::array<uint32_t, 3>> seen;
        ex.WriteU32(ex.Teb() + 0x68, 0x4321);
        for (;; ++n) {
            if (g.U32("EnumDisplaySettingsExW", {nm, n, dm, 0}) == 0) break;
            std::array<uint32_t, 3> m{g.R32(dm + 172), g.R32(dm + 176), g.R32(dm + 184)};
            assert(g.R32(dm + 168) == 32 && (g.R32(dm + 72) & 0x20) == 0 && m[0] && m[1] && m[2]);
            assert(std::find(seen.begin(), seen.end(), m) == seen.end());
            seen.push_back(m);
            assert(n < 100000);
        }
        assert(n >= 1 && g.LastError() == 0x4321);
        // ANSI form (DEVMODEA, 156 bytes) with the same first mode; a name of another case still matches.
        assert(g.U32("EnumDisplaySettingsExW", {nm, 0, dm, 0}) == 1);
        const uint64_t da = kData + 0x6000;
        assert(g.U32("EnumDisplaySettingsA", {an, 0, da, 0}) == 0 && g.LastError() == 87); // "\\.\NOPE9"
        ex.WriteMem(an, lower.c_str(), lower.size() + 1);
        assert(g.U32("EnumDisplaySettingsA", {an, 0, da, 0}) == 1);
        uint16_t sa = 0; ex.ReadMem(da + 36, &sa, 2);
        assert(sa == 156 && ex.ReadCString(da, 32) == o0.device_name);
        assert(g.R32(da + 104) == 32 && g.R32(da + 108) == g.R32(dm + 172) && g.R32(da + 112) == g.R32(dm + 176) && g.R32(da + 120) == g.R32(dm + 184));
        assert(g.U32("EnumDisplaySettingsExA", {0, uint64_t(uint32_t(-1)), da, 4}) == 1);
        assert(g.R32(da + 108) == o0.width && g.R32(da + 112) == o0.height && int32_t(g.R32(da + 44)) == o0.left);
        assert(g.U32("EnumDisplaySettingsA", {0, 0, 0, 0}) == 0);        // NULL DEVMODE
        assert(g.U32("EnumDisplaySettingsA", {0, uint64_t(uint32_t(-5)), da, 0}) == 0); // not a mode number
    }

    // ---- ImageNtHeader family over a minimal in-memory PE32+ (headers 0x200, one section) -----------------
    {
        const uint64_t B = kData + 0x4000, nt = B + 0x80, sec = nt + 0x108, out = kData + 0x3000;
        std::vector<uint8_t> hdr(0x200, 0);
        auto p16 = [&](size_t o, uint16_t v) { std::memcpy(&hdr[o], &v, 2); };
        auto p32 = [&](size_t o, uint32_t v) { std::memcpy(&hdr[o], &v, 4); };
        p16(0, 0x5A4D); p32(0x3C, 0x80);
        p32(0x80, 0x4550); p16(0x80 + 4, 0x8664); p16(0x80 + 6, 1); p16(0x80 + 20, 0xF0);
        p16(0x80 + 24, 0x20B); p32(0x80 + 24 + 60, 0x200); p32(0x80 + 24 + 108, 16);
        p32(0x80 + 0x88 + 0, 0x100); p32(0x80 + 0x88 + 4, 0x10);      // export directory: inside the headers
        p32(0x80 + 0x88 + 8, 0x1100); p32(0x80 + 0x88 + 12, 0x28);    // import directory: in the section
        p32(0x188 + 12, 0x1000); p32(0x188 + 16, 0x400); p32(0x188 + 20, 0x600);
        assert(ex.WriteMem(B, hdr.data(), hdr.size()));
        auto img = [&](const char* fn, std::initializer_list<uint64_t> a) { return g.Call("dbghelp.dll", fn, a); };
        auto rtl = [&](const char* fn, std::initializer_list<uint64_t> a) { return g.Call("ntdll.dll", fn, a); };
        assert(img("ImageNtHeader", {B}) == nt && rtl("RtlImageNtHeader", {B}) == nt);
        assert(img("ImageNtHeader", {0}) == 0 && img("ImageNtHeader", {kData + 0x8000}) == 0); // null / not an image
        assert(img("ImageNtHeader", {B | 1}) == nt);                                          // data-file mapping bit
        // Directory entries: mapped image -> base + rva; flat file -> through the section; inside the headers -> base + rva.
        ex.WriteU32(out, 0xFFFF);
        assert(img("ImageDirectoryEntryToData", {B, 1, 1, out}) == B + 0x1100 && g.R32(out) == 0x28);
        assert(img("ImageDirectoryEntryToData", {B, 0, 1, out}) == B + 0x1100 - 0x1000 + 0x600);
        assert(rtl("RtlImageDirectoryEntryToData", {B, 0, 0, out}) == B + 0x100 && g.R32(out) == 0x10);
        ex.WriteU32(out, 0xFFFF);
        assert(img("ImageDirectoryEntryToData", {B, 1, 2, out}) == 0 && g.R32(out) == 0xFFFF); // empty entry
        assert(img("ImageDirectoryEntryToData", {B, 1, 16, out}) == 0);                           // beyond NumberOfRvaAndSizes
        assert(img("ImageDirectoryEntryToData", {0, 1, 1, out}) == 0);
        ex.WriteU64(out + 8, 0xDEAD);
        assert(img("ImageDirectoryEntryToDataEx", {B, 0, 1, out, out + 8}) == B + 0x700 && g.R64(out + 8) == sec);
        assert(img("ImageDirectoryEntryToDataEx", {B, 1, 1, out, out + 8}) == B + 0x1100 && g.R64(out + 8) == 0);
        // Sections: the raw-data range [VA, VA + SizeOfRawData).
        assert(img("ImageRvaToSection", {nt, B, 0x1100}) == sec && rtl("RtlImageRvaToSection", {nt, B, 0x1000}) == sec);
        assert(img("ImageRvaToSection", {nt, B, 0x13FF}) == sec);
        assert(img("ImageRvaToSection", {nt, B, 0x1400}) == 0 && img("ImageRvaToSection", {nt, B, 0x500}) == 0);
        assert(img("ImageRvaToSection", {0, B, 0x1100}) == 0);
        ex.WriteU64(out + 16, 0);
        assert(img("ImageRvaToVa", {nt, B, 0x1234, out + 16}) == B + 0x834 && g.R64(out + 16) == sec); // caches the section
        assert(rtl("RtlImageRvaToVa", {nt, B, 0x1300, out + 16}) == B + 0x900);
        assert(img("ImageRvaToVa", {nt, B, 0x2000, out + 16}) == 0 && g.R64(out + 16) == sec);
        assert(img("ImageRvaToVa", {nt, B, 0x1010, 0}) == B + 0x610);
        // RtlImageNtHeaderEx(Flags, Base, Size, &Out).
        const uint32_t kInvalidParam = 0xC000000D, kBadImage = 0xC000007B;
        auto ex_call = [&](uint64_t flags, uint64_t base, uint64_t size) {
            ex.WriteU64(out + 24, 0x1111);
            return static_cast<uint32_t>(rtl("RtlImageNtHeaderEx", {flags, base, size, out + 24}));
        };
        assert(ex_call(0, B, 0x2000) == 0 && g.R64(out + 24) == nt);
        assert(ex_call(1, B, 0) == 0 && g.R64(out + 24) == nt);                 // no range check
        assert(ex_call(0, B, 0x40) == kBadImage && g.R64(out + 24) == 0);       // headers do not fit in Size
        assert(ex_call(0, B, 0x20) == kBadImage);                               // smaller than a DOS header
        assert(ex_call(2, B, 0x2000) == kInvalidParam && g.R64(out + 24) == 0); // unknown flag
        assert(ex_call(0, 0, 0x2000) == kInvalidParam && ex_call(0, ~0ull, 0x2000) == kInvalidParam);
        assert(ex_call(0, kData + 0x8000, 0x2000) == kBadImage);                // no MZ
        assert(static_cast<uint32_t>(rtl("RtlImageNtHeaderEx", {0, B, 0x2000, 0})) == kInvalidParam);
    }

    for (size_t i = 0; i < outs.size(); ++i) {
        const auto& o = outs[i];
        // MONITORINFOEXW (104), MONITORINFOEXA (72) and MONITORINFO (40).
        uint8_t zero[104] = {};
        ex.WriteMem(mi, zero, sizeof(zero));
        ex.WriteU32(mi, 104);
        assert(g.U32("GetMonitorInfoW", {o.monitor, mi}) == 1);
        int32_t v[10];
        ex.ReadMem(mi, v, 40);
        assert(v[0] == 104 && v[1] == o.left && v[2] == o.top && v[3] == o.right && v[4] == o.bottom);
        assert(v[5] == o.left && v[6] == o.top && v[7] == o.right && v[8] == o.bottom); // rcWork = rcMonitor
        assert(uint32_t(v[9]) == (i == 0 ? 1u : 0u));                                   // MONITORINFOF_PRIMARY
        std::string name;
        for (int c = 0; c < 32; ++c) {
            uint16_t w = 0;
            ex.ReadMem(mi + 40 + 2 * c, &w, 2);
            if (!w) break;
            name.push_back(char(w));
        }
        assert(name == o.device_name && name == "\\\\.\\DISPLAY" + std::to_string(i + 1));

        ex.WriteMem(mi, zero, sizeof(zero));
        ex.WriteU32(mi, 72);
        assert(g.U32("GetMonitorInfoA", {o.monitor, mi}) == 1);
        char a[32] = {};
        ex.ReadMem(mi + 40, a, 32);
        assert(std::string(a) == o.device_name);

        ex.WriteU32(mi, 40);
        assert(g.U32("GetMonitorInfoW", {o.monitor, mi}) == 1);
    }
    ex.WriteU32(mi, 72); // A-sized struct on the W entry point, and the reverse
    assert(g.U32("GetMonitorInfoW", {outs[0].monitor, mi}) == 0 && g.LastError() == 87);
    ex.WriteU32(mi, 104);
    assert(g.U32("GetMonitorInfoA", {outs[0].monitor, mi}) == 0 && g.LastError() == 87);
    ex.WriteU32(mi, 40);
    assert(g.U32("GetMonitorInfoW", {0xDEAD, mi}) == 0 && g.LastError() == 1461); // ERROR_INVALID_MONITOR_HANDLE
    assert(g.U32("GetMonitorInfoW", {outs[0].monitor, 0}) == 0);

    // GetSystemMetrics reads the same rectangles.
    int32_t vx = outs[0].left, vy = outs[0].top, vr = outs[0].right, vb = outs[0].bottom;
    for (const auto& o : outs) {
        vx = std::min(vx, o.left); vy = std::min(vy, o.top); vr = std::max(vr, o.right); vb = std::max(vb, o.bottom);
    }
    assert(g.U32("GetSystemMetrics", {0}) == outs[0].right - outs[0].left);
    assert(g.U32("GetSystemMetrics", {1}) == outs[0].bottom - outs[0].top);
    assert(g.U32("GetSystemMetrics", {80}) == outs.size());
    assert(int32_t(g.U32("GetSystemMetrics", {76})) == vx && int32_t(g.U32("GetSystemMetrics", {77})) == vy);
    assert(int32_t(g.U32("GetSystemMetrics", {78})) == vr - vx && int32_t(g.U32("GetSystemMetrics", {79})) == vb - vy);

    // MonitorFromPoint / Rect / Window with MONITOR_DEFAULTTO*.
    const uint64_t primary = outs[0].monitor;
    auto point = [](int32_t x, int32_t y) { return uint64_t(uint32_t(x)) | (uint64_t(uint32_t(y)) << 32); };
    for (const auto& o : outs) {
        const int32_t cx = (o.left + o.right) / 2, cy = (o.top + o.bottom) / 2;
        assert(g.U64("MonitorFromPoint", {point(cx, cy), 0}) == o.monitor);
        const int32_t r[4] = {cx - 5, cy - 5, cx + 5, cy + 5};
        ex.WriteMem(rc_va, r, 16);
        assert(g.U64("MonitorFromRect", {rc_va, 0}) == o.monitor);
    }
    // Far outside every monitor.
    const int32_t far = -100000;
    assert(g.U64("MonitorFromPoint", {point(far, far), 0}) == 0);          // DEFAULTTONULL
    assert(g.U64("MonitorFromPoint", {point(far, far), 1}) == primary);    // DEFAULTTOPRIMARY
    {
        uint64_t nearest = outs[0].monitor;
        int64_t best = INT64_MAX;
        for (const auto& o : outs) {
            const int64_t dx = std::max<int64_t>(0, o.left - int64_t(far)), dy = std::max<int64_t>(0, o.top - int64_t(far));
            if (dx * dx + dy * dy < best) { best = dx * dx + dy * dy; nearest = o.monitor; }
        }
        assert(g.U64("MonitorFromPoint", {point(far, far), 2}) == nearest);  // DEFAULTTONEAREST
    }
    const int32_t far_rect[4] = {far, far, far + 10, far + 10};
    ex.WriteMem(rc_va, far_rect, 16);
    assert(g.U64("MonitorFromRect", {rc_va, 0}) == 0 && g.U64("MonitorFromRect", {rc_va, 1}) == primary);
    // A rectangle straddling two monitors goes to the one with more of it (the primary: 3/4 inside).
    {
        const int32_t w = outs[0].right - outs[0].left;
        const int32_t r[4] = {outs[0].right - w / 4, outs[0].top, outs[0].right + w / 4 * 3, outs[0].top + 100};
        ex.WriteMem(rc_va, r, 16);
        const uint64_t m = g.U64("MonitorFromRect", {rc_va, 0});
        assert(m == primary || outs.size() > 1); // the right half is another monitor only if one is there
        if (outs.size() == 1) assert(m == primary);
    }
    assert(g.U64("MonitorFromRect", {0, 1}) == 0); // NULL rectangle
    assert(g.U64("MonitorFromWindow", {0x1234, 0}) == primary);   // a window lives on the primary monitor
    assert(g.U64("MonitorFromWindow", {0, 0}) == 0);              // no window: by flags
    assert(g.U64("MonitorFromWindow", {0, 1}) == primary);
    assert(g.U64("MonitorFromWindow", {0, 2}) == primary);

    // ---- DuplicateHandle -------------------------------------------------------------------------
    // Event: signaled through one handle, seen through the other; closing one leaves the other.
    const uint64_t ev = g.K32("CreateEventW", {0, 1, 0, 0}); // manual reset, not signaled
    assert(ev != 0);
    uint64_t ev2 = 0;
    assert(g.Dup(kPseudoProcess, ev, kPseudoProcess, 2 /*SAME_ACCESS*/, &ev2) == 1);
    assert(ev2 != 0 && ev2 != ev);
    assert(g.K32("WaitForSingleObject", {ev, 0}) == kWaitTimeout && g.K32("WaitForSingleObject", {ev2, 0}) == kWaitTimeout);
    assert(g.K32("SetEvent", {ev}) == 1);
    assert(g.K32("WaitForSingleObject", {ev2, 0}) == 0);   // visible through the duplicate
    assert(g.K32("ResetEvent", {ev2}) == 1);
    assert(g.K32("WaitForSingleObject", {ev, 0}) == kWaitTimeout); // and the reset through the original
    assert(g.K32("CloseHandle", {ev}) == 1);
    assert(g.K32("SetEvent", {ev}) == 0 && g.LastError() == 6);    // the closed handle is gone
    assert(g.K32("SetEvent", {ev2}) == 1 && g.K32("WaitForSingleObject", {ev2, 0}) == 0); // the duplicate lives
    assert(g.K32("CloseHandle", {ev2}) == 1);
    assert(g.K32("CloseHandle", {ev2}) == 0);

    // The api-set name and ntdll's NtDuplicateObject reach the same table.
    {
        const uint64_t e1 = g.K32("CreateEventW", {0, 1, 1, 0});
        ex.WriteU64(kData, 0);
        assert(static_cast<uint32_t>(g.Call("api-ms-win-core-handle-l1-1-0.dll", "DuplicateHandle",
                                           {kPseudoProcess, e1, kPseudoProcess, kData, 0, 0, 2})) == 1);
        const uint64_t e2 = g.R64(kData);
        assert(g.K32("WaitForSingleObject", {e2, 0}) == 0);
        ex.WriteU64(kData, 0);
        const uint32_t st = static_cast<uint32_t>(g.Call("ntdll.dll", "ZwDuplicateObject",
                                                         {kPseudoProcess, e1, kPseudoProcess, kData, 0, 0, 2}));
        assert(st == 0);
        const uint64_t e3 = g.R64(kData);
        assert(e3 != 0 && e3 != e1 && e3 != e2 && g.K32("WaitForSingleObject", {e3, 0}) == 0);
        assert(static_cast<uint32_t>(g.Call("ntdll.dll", "ZwDuplicateObject", {kPseudoProcess, 0xBAD0, kPseudoProcess, kData, 0, 0, 2})) == 0xC0000008);
        g.K32("CloseHandle", {e1}); g.K32("CloseHandle", {e2}); g.K32("CloseHandle", {e3});
    }

    // DUPLICATE_CLOSE_SOURCE: the source handle is closed, the new one lives.
    {
        const uint64_t e1 = g.K32("CreateEventW", {0, 1, 1, 0});
        uint64_t e2 = 0;
        assert(g.Dup(kPseudoProcess, e1, kPseudoProcess, 1 | 2, &e2) == 1 && e2 != 0 && e2 != e1);
        assert(g.K32("SetEvent", {e1}) == 0 && g.LastError() == 6);
        assert(g.K32("CloseHandle", {e1}) == 0);
        assert(g.K32("WaitForSingleObject", {e2, 0}) == 0); // state moved with it
        // Only CLOSE_SOURCE with no target handle: closes and creates nothing.
        assert(g.Dup(kPseudoProcess, e2, kPseudoProcess, 1, nullptr, true) == 1);
        assert(g.K32("SetEvent", {e2}) == 0 && g.LastError() == 6);
        assert(g.Dup(kPseudoProcess, e2, kPseudoProcess, 1, nullptr, true) == 0 && g.LastError() == 6); // already closed
        const uint64_t e3 = g.K32("CreateEventW", {0, 1, 1, 0});
        assert(g.Dup(kPseudoProcess, e3, kPseudoProcess, 2, nullptr, true) == 0 && g.LastError() == 87); // no target, no close
        assert(g.K32("SetEvent", {e3}) == 1);
        g.K32("CloseHandle", {e3});
    }

    // Invalid source / foreign process handle / unwritable target.
    {
        uint64_t h = 0;
        assert(g.Dup(kPseudoProcess, 0xBAD0, kPseudoProcess, 2, &h) == 0 && g.LastError() == 6 && h == 0);
        const uint64_t e1 = g.K32("CreateEventW", {0, 1, 0, 0});
        assert(g.Dup(0x7777, e1, kPseudoProcess, 2, &h) == 0 && g.LastError() == 6);    // someone else's process
        assert(g.Dup(kPseudoProcess, e1, 0x7777, 2, &h) == 0 && g.LastError() == 6);
        assert(g.K32("DuplicateHandle", {kPseudoProcess, e1, kPseudoProcess, 0x8, 0, 0, 2}) == 0 && g.LastError() == 998);
        assert(g.K32("SetEvent", {e1}) == 1); // the source stays valid after every failure
        g.K32("CloseHandle", {e1});
    }

    // Semaphore: the count is shared. Mutex: ownership is shared.
    {
        const uint64_t s1 = g.K32("CreateSemaphoreW", {0, 0, 5, 0});
        uint64_t s2 = 0;
        assert(g.Dup(kPseudoProcess, s1, kPseudoProcess, 2, &s2) == 1);
        assert(g.K32("WaitForSingleObject", {s2, 0}) == kWaitTimeout);
        assert(g.K32("ReleaseSemaphore", {s1, 2, 0}) == 1);
        assert(g.K32("WaitForSingleObject", {s2, 0}) == 0 && g.K32("WaitForSingleObject", {s1, 0}) == 0);
        assert(g.K32("WaitForSingleObject", {s2, 0}) == kWaitTimeout);
        g.K32("CloseHandle", {s1});
        assert(g.K32("ReleaseSemaphore", {s2, 1, 0}) == 1 && g.K32("WaitForSingleObject", {s2, 0}) == 0);
        g.K32("CloseHandle", {s2});

        const uint64_t m1 = g.K32("CreateMutexW", {0, 1, 0}); // owned
        uint64_t m2 = 0;
        assert(g.Dup(kPseudoProcess, m1, kPseudoProcess, 2, &m2) == 1);
        assert(g.K32("ReleaseMutex", {m2}) == 1);             // released through the duplicate
        assert(g.K32("ReleaseMutex", {m1}) == 0);             // not owned any more
        g.K32("CloseHandle", {m1});
        g.K32("CloseHandle", {m2});
    }

    // Pseudo handles become real handles: GetCurrentProcess() / GetCurrentThread().
    {
        uint64_t p = 0, t = 0, p2 = 0;
        assert(g.Dup(kPseudoProcess, kPseudoProcess, kPseudoProcess, 2, &p) == 1);
        assert(p != 0 && p != kPseudoProcess && p != kPseudoThread);
        assert(g.Dup(kPseudoProcess, kPseudoProcess, kPseudoProcess, 2, &p2) == 1 && p2 != p);
        assert(g.Dup(p, kPseudoThread, p, 2, &t) == 1 && t != 0 && t != p); // the new process handle names the process
        // Closing the source with CLOSE_SOURCE on a pseudo handle does not close anything.
        assert(g.Dup(kPseudoProcess, kPseudoProcess, kPseudoProcess, 1 | 2, nullptr) == 1);
        assert(g.K32("CloseHandle", {p}) == 1 && g.K32("CloseHandle", {t}) == 1 && g.K32("CloseHandle", {p2}) == 1);
        assert(g.Dup(p, kPseudoProcess, kPseudoProcess, 2, &t) == 0 && g.LastError() == 6); // p is closed now
        // A real handle to the process is also a valid process argument for another handle.
        uint64_t q = 0, e1 = g.K32("CreateEventW", {0, 1, 0, 0}), e2 = 0;
        assert(g.Dup(kPseudoProcess, kPseudoProcess, kPseudoProcess, 2, &q) == 1);
        assert(g.Dup(q, e1, q, 2, &e2) == 1 && e2 != 0);
        g.K32("CloseHandle", {q}); g.K32("CloseHandle", {e1}); g.K32("CloseHandle", {e2});
    }

    // File: both handles share the file object, so the position moves for both (NtReadFile, sync I/O).
    {
        const uint64_t us = kData + 0x3000, oa = kData + 0x3010, iosb = kData + 0x3040, ph = kData + 0x3050, buf = kData + 0x3100,
                       wide = kData + 0x3200;
        const std::u16string name = u"\\??\\C:\\Game\\f.bin";
        ex.WriteMem(wide, name.data(), 2 * name.size());
        const uint16_t l = uint16_t(2 * name.size());
        ex.WriteMem(us, &l, 2);
        ex.WriteMem(us + 2, &l, 2);
        ex.WriteU64(us + 8, wide);
        uint8_t oab[0x30] = {};
        const uint32_t oa_len = 0x30, attrs = 0x40;
        std::memcpy(oab, &oa_len, 4);
        std::memcpy(oab + 0x10, &us, 8);
        std::memcpy(oab + 0x18, &attrs, 4);
        ex.WriteMem(oa, oab, sizeof(oab));
        assert(static_cast<uint32_t>(g.Call("ntdll.dll", "ZwCreateFile",
                                           {ph, 0x80100080ull, oa, iosb, 0, 0x80, 1, 1, 0x60, 0, 0})) == 0);
        const uint64_t f1 = g.R64(ph);
        uint64_t f2 = 0;
        assert(g.Dup(kPseudoProcess, f1, kPseudoProcess, 2, &f2) == 1 && f2 != f1);
        auto read2 = [&](uint64_t h) {
            assert(static_cast<uint32_t>(g.Call("ntdll.dll", "ZwReadFile", {h, 0, 0, 0, iosb, buf, 2, 0, 0})) == 0);
            char c[3] = {};
            ex.ReadMem(buf, c, 2);
            return std::string(c);
        };
        assert(read2(f1) == "ab" && read2(f2) == "cd" && read2(f1) == "ef");
        assert(g.K32("CloseHandle", {f1}) == 1);
        assert(read2(f2) == "gh"); // the duplicate keeps the file open
        assert(g.K32("CloseHandle", {f2}) == 1);
    }

    // Thread handle from CreateThread duplicates like any other object.
    {
        const uint64_t th = g.K32("CreateThread", {0, 0, kCode, 0, 0, 0});
        assert(th != 0);
        uint64_t th2 = 0;
        assert(g.Dup(kPseudoProcess, th, kPseudoProcess, 2, &th2) == 1 && th2 != th);
        assert(g.K32("CloseHandle", {th}) == 1 && g.K32("CloseHandle", {th2}) == 1);
    }

    // SetHandleInformation / GetHandleInformation: per-handle INHERIT (1) and PROTECT_FROM_CLOSE (2).
    {
        const uint64_t mtx = g.K32("CreateMutexW", {0, 0, 0});
        assert(mtx != 0);
        const uint64_t fl = kData + 0x800;
        auto get = [&](uint64_t h, uint32_t* out) {
            ex.WriteU32(fl, 0xDEAD);
            const uint32_t r = g.K32("GetHandleInformation", {h, fl});
            *out = g.R32(fl);
            return r;
        };
        uint32_t f = 99;
        assert(get(mtx, &f) == 1 && f == 0);
        assert(g.K32("SetHandleInformation", {mtx, 3, 1}) == 1 && get(mtx, &f) == 1 && f == 1);
        assert(g.K32("SetHandleInformation", {mtx, 2, 2}) == 1 && get(mtx, &f) == 1 && f == 3); // partial mask keeps INHERIT
        assert(g.K32("SetHandleInformation", {mtx, 1, 0xFF}) == 1 && get(mtx, &f) == 1 && f == 3); // dwFlags beyond the mask ignored
        assert(g.K32("SetHandleInformation", {mtx, 0xFC, 0xFC}) == 1 && get(mtx, &f) == 1 && f == 3); // mask outside the 2 bits
        // protected: CloseHandle fails with ERROR_INVALID_HANDLE and NtClose with STATUS_HANDLE_NOT_CLOSABLE; handle stays valid
        assert(g.K32("CloseHandle", {mtx}) == 0 && g.LastError() == 6);
        assert(static_cast<uint32_t>(g.Call("ntdll.dll", "NtClose", {mtx})) == 0xC0000235);
        assert(get(mtx, &f) == 1 && f == 3);
        // a duplicate does not inherit PROTECT_FROM_CLOSE / INHERIT
        uint64_t d = 0;
        assert(g.Dup(kPseudoProcess, mtx, kPseudoProcess, 2, &d) == 1 && get(d, &f) == 1 && f == 0);
        assert(g.K32("CloseHandle", {d}) == 1);
        assert(get(d, &f) == 0 && g.LastError() == 6);
        // unprotect, then it closes
        assert(g.K32("SetHandleInformation", {mtx, 2, 0}) == 1 && get(mtx, &f) == 1 && f == 1);
        assert(g.K32("CloseHandle", {mtx}) == 1);
        // closed / null / bogus handle
        assert(get(mtx, &f) == 0 && g.LastError() == 6);
        assert(g.K32("SetHandleInformation", {mtx, 1, 1}) == 0 && g.LastError() == 6);
        assert(g.K32("SetHandleInformation", {0, 1, 1}) == 0 && g.LastError() == 6);
        assert(g.K32("GetHandleInformation", {0, fl}) == 0 && g.LastError() == 6);
        // NULL lpdwFlags on a valid handle
        const uint64_t ev = g.K32("CreateEventW", {0, 1, 0, 0});
        assert(ev != 0 && g.K32("GetHandleInformation", {ev, 0}) == 0 && g.LastError() == 87);
        // a closed handle number is not recycled with stale flags
        assert(g.K32("SetHandleInformation", {ev, 2, 2}) == 1 && g.K32("SetHandleInformation", {ev, 2, 0}) == 1);
        assert(g.K32("CloseHandle", {ev}) == 1);
        const uint64_t ev2 = g.K32("CreateEventW", {0, 1, 0, 0});
        assert(get(ev2, &f) == 1 && f == 0 && g.K32("CloseHandle", {ev2}) == 1);
        // protected file handle: DuplicateHandle CLOSE_SOURCE is not exercised; a protected one stays open through CloseHandle
        assert(get(kPseudoProcess, &f) == 1 && f == 0);
    }

    std::error_code ec;
    fs::remove_all(root, ec);
    std::puts("[x64_monitor_handle] OK");
    return 0;
}
