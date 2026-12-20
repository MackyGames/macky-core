// x64 shims: GetSystemPowerStatus, GetProcessAffinityMask, Get/SetPriorityClass, psapi (GetProcessMemoryInfo, EnumProcessModules,
// GetModuleFileNameEx, GetModuleBaseName), FormatMessage{A,W}, Get{Date,Time}Format{A,W,Ex}, GetStringType*, CompareString*,
// lstrlen{A,W}, ExpandEnvironmentStrings{A,W}, FlushViewOfFile, GetStdHandle / SetStdHandle.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_win32_sysmisc.hpp"

#include <sys/sysctl.h>

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace sm = macky::sysmisc;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000, kBuf = kData + 0x100, kBuf2 = kData + 0x800, kStr = kData + 0x1000, kStr2 = kData + 0x1800,
                   kOut = kData + 0x2000, kArgs = kData + 0x3000, kUnmapped = 0x5000000;
constexpr uint64_t kSelf = ~0ull;

struct Guest {
    X64HybridExecutor ex;
    explicit Guest(bool crt, macky::X64Win32SysMiscOptions opt = {}) {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        if (crt) {
            macky::X64CrtShimConfig cfg;
            cfg.module_path = "C:\\Game\\game.exe";
            cfg.environment = {"USERNAME=Esteban", "Path=C:\\bin;C:\\tools"};
            macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        } else {
            macky::RegisterX64Win32SysMiscShims(ex, std::move(opt));
        }
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t Call(const char* dll, const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t K(const char* fn, std::initializer_list<uint64_t> a) { return Call("kernel32.dll", fn, a); }
    uint32_t Err() { uint32_t v = 0; ex.ReadU32(ex.Teb() + 0x68, v); return v; }
    void SetErr(uint32_t v) { ex.WriteU32(ex.Teb() + 0x68, v); }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    uint64_t R64(uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; }
    uint16_t R16(uint64_t va) { uint16_t v = 0; ex.ReadMem(va, &v, 2); return v; }
    uint8_t R8(uint64_t va) { uint8_t v = 0; ex.ReadMem(va, &v, 1); return v; }
    void Fill(uint64_t va, size_t n, uint8_t b) { assert(ex.WriteMem(va, std::vector<uint8_t>(n, b).data(), n)); }
    void PutA(uint64_t va, const std::string& s) { assert(ex.WriteMem(va, s.c_str(), s.size() + 1)); }
    void PutW(uint64_t va, const std::u16string& s) { assert(ex.WriteMem(va, s.c_str(), 2 * (s.size() + 1))); }
    std::string GetA(uint64_t va) { return ex.ReadCString(va, 1024); }
    std::u16string GetW(uint64_t va) {
        std::u16string s;
        for (size_t i = 0;; ++i) { const uint16_t c = R16(va + 2 * i); if (!c) break; s.push_back(c); }
        return s;
    }
    // SYSTEMTIME at va.
    void Time(uint64_t va, uint16_t y, uint16_t mo, uint16_t dow, uint16_t d, uint16_t h, uint16_t mi, uint16_t s, uint16_t ms = 0) {
        const uint16_t f[8] = {y, mo, dow, d, h, mi, s, ms};
        assert(ex.WriteMem(va, f, 16));
    }
};

std::u16string U(const char* s) { std::u16string w; for (; *s; ++s) w.push_back(static_cast<unsigned char>(*s)); return w; }

// Calls GetDateFormat/GetTimeFormat{W} and returns the string ("<fail>" with the error code in `err`).
std::string DateTimeW(Guest& g, bool date, uint32_t flags, uint64_t t, const char* fmt, uint32_t cch = 128, uint32_t* err = nullptr) {
    uint64_t pf = 0;
    if (fmt) { g.PutW(kStr, U(fmt)); pf = kStr; }
    g.Fill(kOut, 512, 0);
    const uint64_t r = g.K(date ? "GetDateFormatW" : "GetTimeFormatW", {0x409, flags, t, pf, kOut, cch});
    if (err) *err = g.Err();
    if (!r) return "<fail>";
    std::string s;
    for (char16_t c : g.GetW(kOut)) s.push_back(static_cast<char>(c));
    assert(r == s.size() + 1);
    return s;
}

} // namespace

int main() {
    // ---- pure core --------------------------------------------------------------------------------------------------
    {
        macky::X64SystemTime t{2026, 12, 1, 14, 15, 4, 9, 0};
        assert(sm::FormatDatePattern(u"yyyy-MM-dd", t) == u"2026-12-14");
        assert(sm::FormatDatePattern(u"d/M/yy ddd MMM", t) == u"14/12/26 Mon Dec");
        assert(sm::FormatDatePattern(u"'Day' d 'it''s' dddd", t) == u"Day 14 it's Monday");
        assert(sm::FormatDatePattern(u"hh:mm", t) == u"hh:mm"); // time letters are literals in a date pattern
        assert(sm::FormatTimePattern(u"hh:mm:ss tt", t) == u"03:04:09 PM");
        assert(sm::FormatTimePattern(u"H.m.s t", t) == u"15.4.9 P");
        assert(sm::FormatTimePattern(u"yyyy", t) == u"yyyy");
        assert(sm::DefaultDatePattern(0) == u"M/d/yyyy" && sm::DefaultDatePattern(2) == u"dddd, MMMM d, yyyy" && sm::DefaultDatePattern(0x3).empty());
        assert(sm::DefaultTimePattern(0) == u"h:mm:ss tt" && sm::DefaultTimePattern(8) == u"HH:mm:ss" && sm::DefaultTimePattern(2) == u"h:mm tt" &&
               sm::DefaultTimePattern(1) == u"h tt" && sm::DefaultTimePattern(4) == u"h:mm:ss");
        macky::X64SystemTime d{2026, 12, 0, 14, 0, 0, 0, 0};
        assert(sm::NormalizeDate(d) && d.day_of_week == 1);
        d.month = 2; d.day = 30;
        assert(!sm::NormalizeDate(d));
        assert(sm::CharType1(u'A') == 0x181 && sm::CharType1(u'a') == 0x182 && sm::CharType1(u'g') == 0x102 && sm::CharType1(u'7') == 0x84);
        assert(sm::CompareStrings(u"a", u"A", 0) == 1 && sm::CompareStrings(u"a", u"A", 1) == 2 && sm::CompareStrings(u"B", u"a", 0) == 3);
        assert(sm::CompareStrings(u"x", u"y", 0x100) == 0);
        auto look = [](const std::string& n, std::string& v) { if (n == "A") { v = "1"; return true; } return false; };
        assert(sm::ExpandEnvironment(u"%A%/%B%/%/50%", look) == u"1/%B%/%/50%");
        assert(sm::SystemMessage(5) && !sm::SystemMessage(0xDEAD));
        assert(sm::ExpandMessage(u"a%1!d!b%%c%n%0zzz", [](uint32_t i, const std::u16string& f) { return std::u16string(f) + char16_t(u'0' + i); }) ==
               u"ad1b%c\r\n");
        const sm::PowerStatus live = sm::QueryPower();
        assert(live.ac_line <= 1 || live.ac_line == 255);
        assert(sm::SystemAffinityMask() != 0);
    }

    // ---- Power / Affinity / Priority (a guest with only this module, fake power source and a custom "self" handle) ----------
    {
        macky::X64Win32SysMiscOptions opt;
        opt.power = [] {
            sm::PowerStatus p;
            p.ac_line = 0; p.battery_flag = 9; p.battery_percent = 87; p.system_flag = 1; p.life_time = 7200; p.full_life_time = 18000;
            return p;
        };
        opt.is_current_process = [](uint64_t h) { return h == kSelf || h == 0x1234; };
        Guest m(false, opt);

        m.Fill(kBuf, 32, 0xAA);
        assert(m.K("GetSystemPowerStatus", {kBuf}) == 1);
        assert(m.R8(kBuf) == 0 && m.R8(kBuf + 1) == 9 && m.R8(kBuf + 2) == 87 && m.R8(kBuf + 3) == 1);
        assert(m.R32(kBuf + 4) == 7200 && m.R32(kBuf + 8) == 18000 && m.R8(kBuf + 12) == 0xAA); // exactly 12 bytes
        assert(m.K("GetSystemPowerStatus", {0}) == 0 && m.Err() == 87);

        int ncpu = 1;
        size_t len = sizeof(ncpu);
        sysctlbyname("hw.ncpu", &ncpu, &len, nullptr, 0);
        const uint64_t expect = ncpu >= 64 ? ~0ull : ((1ull << ncpu) - 1);
        m.Fill(kBuf, 32, 0);
        assert(m.K("GetProcessAffinityMask", {kSelf, kBuf, kBuf + 8}) == 1);
        assert(m.R64(kBuf) == expect && m.R64(kBuf + 8) == expect);
        assert(m.K("GetProcessAffinityMask", {0x1234, kBuf, kBuf + 8}) == 1);
        assert(m.K("GetProcessAffinityMask", {0x9999, kBuf, kBuf + 8}) == 0 && m.Err() == 6);
        assert(m.K("GetProcessAffinityMask", {kSelf, 0, kBuf + 8}) == 0 && m.Err() == 87);

        assert(m.K("GetPriorityClass", {kSelf}) == 0x20);
        assert(m.K("SetPriorityClass", {kSelf, 0x4000}) == 1 && m.K("GetPriorityClass", {kSelf}) == 0x4000);
        assert(m.K("SetPriorityClass", {kSelf, 0x80}) == 1 && m.K("GetPriorityClass", {0x1234}) == 0x80);
        assert(m.K("SetPriorityClass", {kSelf, 0x100}) == 1 && m.K("GetPriorityClass", {kSelf}) == 0x80); // REALTIME needs a privilege: HIGH
        assert(m.K("SetPriorityClass", {kSelf, 0x40}) == 1 && m.K("GetPriorityClass", {kSelf}) == 0x40);
        assert(m.K("SetPriorityClass", {kSelf, 0x1234}) == 0 && m.Err() == 87 && m.K("GetPriorityClass", {kSelf}) == 0x40);
        assert(m.K("SetPriorityClass", {kSelf, 0x100000}) == 1 && m.K("GetPriorityClass", {kSelf}) == 0x40); // background mode: no change
        assert(m.K("SetPriorityClass", {0x9999, 0x20}) == 0 && m.Err() == 6);
        assert(m.K("GetPriorityClass", {0x9999}) == 0 && m.Err() == 6);
    }

    // ---- Everything else on the full startup registration (imports resolve through RegisterX64CrtAndKernelBaseShims) ---------
    Guest g(true);
    const uint64_t self = g.K("GetCurrentProcess", {});

    // real power source through the crt registration, a process handle from GetCurrentProcess
    g.Fill(kBuf, 16, 0xAA);
    assert(g.Call("api-ms-win-core-kernel32-legacy-l1-1-0.dll", "GetSystemPowerStatus", {kBuf}) == 1);
    assert((g.R8(kBuf) <= 1 || g.R8(kBuf) == 255) && g.R8(kBuf + 12) == 0xAA);
    assert(g.K("GetProcessAffinityMask", {self, kBuf, kBuf + 8}) == 1 && g.R64(kBuf) == sm::SystemAffinityMask());
    assert(g.K("GetPriorityClass", {self}) == 0x20);

    // ---- PSAPI: memory counters ----------------------------------------------------------------------------------------------
    g.Fill(kBuf, 128, 0xAA);
    assert(g.Call("api-ms-win-core-psapi-l1-1-0.dll", "K32GetProcessMemoryInfo", {self, kBuf, 72}) == 1);
    assert(g.R32(kBuf) == 72 && g.R64(kBuf + 16) > 0 && g.R64(kBuf + 8) >= g.R64(kBuf + 16) && g.R64(kBuf + 56) > 0 && g.R64(kBuf + 64) >= g.R64(kBuf + 56));
    assert(g.R8(kBuf + 72) == 0xAA); // PROCESS_MEMORY_COUNTERS only
    g.Fill(kBuf, 128, 0xAA);
    assert(g.Call("psapi.dll", "GetProcessMemoryInfo", {self, kBuf, 80}) == 1);
    assert(g.R32(kBuf) == 80 && g.R64(kBuf + 72) > 0 && g.R8(kBuf + 80) == 0xAA); // PROCESS_MEMORY_COUNTERS_EX
    assert(g.Call("psapi.dll", "GetProcessMemoryInfo", {self, kBuf, 96}) == 1 && g.R32(kBuf) == 80);
    assert(g.Call("psapi.dll", "GetProcessMemoryInfo", {self, kBuf, 64}) == 0 && g.Err() == 122);
    assert(g.Call("psapi.dll", "GetProcessMemoryInfo", {0xDEAD0, kBuf, 72}) == 0 && g.Err() == 6);
    assert(g.Call("psapi.dll", "GetProcessMemoryInfo", {self, 0, 72}) == 0 && g.Err() == 87);

    // ---- PSAPI: modules and names ----------------------------------------------------------------------------------------------
    g.ex.AddLoaderModule("kernel32.dll");
    std::vector<uint64_t> expect_mods{g.ex.ImageBase()};
    for (uint64_t b : g.ex.LoaderModuleBases())
        if (b != g.ex.ImageBase()) expect_mods.push_back(b);
    g.Fill(kBuf, 512, 0);
    g.ex.WriteU32(kBuf + 400, 0);
    assert(g.Call("kernel32.dll", "K32EnumProcessModules", {self, 0, 0, kBuf + 400}) == 1 && g.R32(kBuf + 400) == expect_mods.size() * 8);
    assert(g.Call("psapi.dll", "EnumProcessModules", {self, kBuf, 8, kBuf + 400}) == 1 && g.R32(kBuf + 400) == expect_mods.size() * 8);
    assert(g.R64(kBuf) == g.ex.ImageBase() && g.R64(kBuf + 8) == 0); // cb = 8: only the first slot is written
    assert(g.Call("psapi.dll", "EnumProcessModules", {self, kBuf, 256, kBuf + 400}) == 1);
    for (size_t i = 0; i < expect_mods.size(); ++i) assert(g.R64(kBuf + 8 * i) == expect_mods[i]);
    assert(g.Call("psapi.dll", "EnumProcessModules", {self, kBuf, 8, 0}) == 0 && g.Err() == 87);
    assert(g.Call("psapi.dll", "EnumProcessModulesEx", {self, kBuf, 256, kBuf + 400, 3}) == 1);

    assert(g.Call("psapi.dll", "GetModuleFileNameExA", {self, 0, kOut, 260}) == 16 && g.GetA(kOut) == "C:\\Game\\game.exe");
    assert(g.Call("psapi.dll", "K32GetModuleFileNameExA", {self, g.ex.ImageBase(), kOut, 260}) == 16);
    g.Fill(kOut, 64, 0xAA);
    assert(g.Call("psapi.dll", "GetModuleFileNameExW", {self, 0, kOut, 260}) == 16 && g.GetW(kOut) == u"C:\\Game\\game.exe");
    assert(g.Call("psapi.dll", "K32GetModuleFileNameExW", {self, 0, kOut, 8}) == 8 && g.Err() == 122 && g.GetW(kOut) == u"C:\\Game");
    assert(g.Call("psapi.dll", "GetModuleFileNameExA", {self, 0, kOut, 0}) == 0 && g.Err() == 122);
    assert(g.Call("psapi.dll", "GetModuleFileNameExA", {self, 0x1230000, kOut, 260}) == 0 && g.Err() == 126);
    assert(g.Call("psapi.dll", "GetModuleFileNameExA", {0xDEAD0, 0, kOut, 260}) == 0 && g.Err() == 6);
    assert(g.Call("psapi.dll", "GetModuleBaseNameA", {self, 0, kOut, 260}) == 8 && g.GetA(kOut) == "game.exe");
    assert(g.Call("psapi.dll", "K32GetModuleBaseNameW", {self, 0, kOut, 260}) == 8 && g.GetW(kOut) == u"game.exe");
    if (const uint64_t k = g.ex.LoaderModuleBase("kernel32.dll")) {
        assert(g.Call("psapi.dll", "GetModuleFileNameExA", {self, k, kOut, 260}) == 32 && g.GetA(kOut) == "C:\\Windows\\System32\\kernel32.dll");
        assert(g.Call("psapi.dll", "GetModuleBaseNameA", {self, k, kOut, 260}) == 12 && g.GetA(kOut) == "kernel32.dll");
    }

    // ---- FormatMessage ----------------------------------------------------------------------------------------------------------
    constexpr uint32_t kAlloc = 0x100, kIgnore = 0x200, kFromString = 0x400, kFromSystem = 0x1000, kArgArray = 0x2000;
    g.Fill(kOut, 256, 0xAA);
    assert(g.K("FormatMessageW", {kFromSystem, 0, 5, 0x409, kOut, 64, 0}) == 19 && g.GetW(kOut) == u"Access is denied.\r\n");
    assert(g.K("FormatMessageA", {kFromSystem | kIgnore, 0, 2, 0, kOut, 128, 0}) == 44 && g.GetA(kOut) == "The system cannot find the file specified.\r\n");
    assert(g.K("FormatMessageA", {kFromSystem, 0, 5, 0, kOut, 19, 0}) == 0 && g.Err() == 122);      // needs 20 with the NUL
    assert(g.K("FormatMessageA", {kFromSystem, 0, 5, 0, kOut, 20, 0}) == 19);
    assert(g.K("FormatMessageA", {kFromSystem, 0, 0xDEAD1, 0, kOut, 64, 0}) == 0 && g.Err() == 317);
    assert(g.K("FormatMessageA", {kFromSystem | kFromString, kStr, 5, 0, kOut, 64, 0}) == 0 && g.Err() == 87);
    assert(g.K("FormatMessageA", {kFromSystem, 0, 5, 0, 0, 64, 0}) == 0 && g.Err() == 87);
    assert(g.K("FormatMessageA", {0x800, 0, 5, 0, kOut, 64, 0}) == 0 && g.Err() == 317); // module message tables: not found
    // a line width removes the system's trailing line break
    assert(g.K("FormatMessageA", {kFromSystem | 0x50, 0, 5, 0, kOut, 64, 0}) == 17 && g.GetA(kOut) == "Access is denied.");
    // inserts: %1 is a string pointer, %2!d! an int, %3!04X! hex, a literal %%; both with a va_list-style slot array
    g.PutA(kStr2, "world");
    g.PutA(kStr, "Hello %1, n=%2!d! hex=%3!04X! 100%% done%n");
    g.ex.WriteU64(kArgs, kStr2); g.ex.WriteU64(kArgs + 8, static_cast<uint64_t>(-42)); g.ex.WriteU64(kArgs + 16, 0xBEEF);
    assert(g.K("FormatMessageA", {kFromString, kStr, 0, 0, kOut, 128, kArgs}) == 39 && g.GetA(kOut) == "Hello world, n=-42 hex=BEEF 100% done\r\n");
    assert(g.K("FormatMessageA", {kFromString | kArgArray, kStr, 0, 0, kOut, 128, kArgs}) == 39);
    assert(g.K("FormatMessageA", {kFromString | kIgnore, kStr, 0, 0, kOut, 128, 0}) == 42 && g.GetA(kOut) == "Hello %1, n=%2!d! hex=%3!04X! 100%% done%n");
    g.PutW(kStr, u"[%1!s!|%2!5s!|%2!-5s!|%3!S!]%0ignored");
    g.PutW(kStr2, u"ab");
    g.PutA(kStr2 + 0x100, "narrow");
    g.ex.WriteU64(kArgs, kStr2); g.ex.WriteU64(kArgs + 8, kStr2); g.ex.WriteU64(kArgs + 16, kStr2 + 0x100);
    assert(g.K("FormatMessageW", {kFromString, kStr, 0, 0, kOut, 128, kArgs}) == 23 && g.GetW(kOut) == u"[ab|   ab|ab   |narrow]");
    assert(g.K("FormatMessageW", {kFromSystem, 0, 193, 0, kOut, 128, kArgs}) == 38 && g.GetW(kOut) == u"ab is not a valid Win32 application.\r\n");
    // ALLOCATE_BUFFER: lpBuffer receives a pointer from the guest heap (freed with LocalFree); nSize is a minimum
    g.ex.WriteU64(kBuf, 0);
    const uint64_t n_alloc = g.K("FormatMessageW", {kFromSystem | kAlloc, 0, 6, 0, kBuf, 0, 0});
    const uint64_t p_alloc = g.R64(kBuf);
    assert(n_alloc == 24 && p_alloc != 0 && g.GetW(p_alloc) == u"The handle is invalid.\r\n");
    assert(g.K("LocalFree", {p_alloc}) == 0);
    g.ex.WriteU64(kBuf, 0);
    assert(g.K("FormatMessageA", {kFromSystem | kAlloc, 0, 87, 0, kBuf, 1000, 0}) == 29 && g.GetA(g.R64(kBuf)) == "The parameter is incorrect.\r\n");
    assert(g.K("LocalFree", {g.R64(kBuf)}) == 0);

    // ---- GetDateFormat / GetTimeFormat -------------------------------------------------------------------------------------------
    g.Time(kBuf, 2026, 12, 0, 14, 15, 4, 9); // 2026-12-14 15:04:09 (day of week is recomputed: Monday)
    uint32_t err = 0;
    assert(DateTimeW(g, true, 0, kBuf, nullptr) == "12/14/2026");
    assert(DateTimeW(g, true, 1, kBuf, nullptr) == "12/14/2026");
    assert(DateTimeW(g, true, 2, kBuf, nullptr) == "Monday, December 14, 2026");
    assert(DateTimeW(g, true, 8, kBuf, nullptr) == "December 2026" && DateTimeW(g, true, 0x80, kBuf, nullptr) == "December 14");
    assert(DateTimeW(g, true, 0, kBuf, "yyyy-MM-dd") == "2026-12-14");
    assert(DateTimeW(g, true, 0, kBuf, "dd MMM yy, ddd") == "14 Dec 26, Mon");
    assert(DateTimeW(g, true, 0, kBuf, "'Today is' dddd") == "Today is Monday");
    assert(DateTimeW(g, true, 2, kBuf, "yyyy", 128, &err) == "<fail>" && err == 1004);  // flags and a format are exclusive
    assert(DateTimeW(g, true, 3, kBuf, nullptr, 128, &err) == "<fail>" && err == 1004); // SHORT | LONG
    assert(g.K("GetDateFormatW", {0x409, 0, kBuf, 0, 0, 0}) == 11);                       // size query: 10 chars + NUL
    assert(DateTimeW(g, true, 0, kBuf, nullptr, 10, &err) == "<fail>" && err == 122);
    assert(DateTimeW(g, true, 0, kBuf, nullptr, 11) == "12/14/2026");
    g.Time(kBuf2, 2026, 13, 0, 1, 0, 0, 0);
    assert(DateTimeW(g, true, 0, kBuf2, nullptr, 128, &err) == "<fail>" && err == 87);
    g.Time(kBuf2, 2026, 2, 0, 30, 0, 0, 0);
    assert(DateTimeW(g, true, 0, kBuf2, nullptr, 128, &err) == "<fail>" && err == 87);
    assert(DateTimeW(g, true, 0, 0, "yyyy").size() == 4);                      // NULL date: the current local date
    g.PutW(kStr2, u"en-US");
    g.PutW(kStr, u"MMMM d, yyyy");
    g.Fill(kOut, 128, 0);
    assert(g.K("GetDateFormatEx", {kStr2, 0, kBuf, kStr, kOut, 64, 0}) == 18 && g.GetW(kOut) == u"December 14, 2026");
    assert(g.K("GetDateFormatEx", {0, 2, kBuf, 0, kOut, 64, 0}) == 26 && g.GetW(kOut) == u"Monday, December 14, 2026"); // NULL locale = user default
    assert(g.K("GetDateFormatEx", {kStr2, 0, kBuf, 0, kOut, 64, kStr2}) == 0 && g.Err() == 87);                          // calendar must be NULL
    g.PutA(kStr, "dd/MM/yyyy");
    g.Fill(kOut, 64, 0);
    assert(g.K("GetDateFormatA", {0x409, 0, kBuf, kStr, kOut, 64}) == 11 && g.GetA(kOut) == "14/12/2026");

    assert(DateTimeW(g, false, 0, kBuf, nullptr) == "3:04:09 PM");
    assert(DateTimeW(g, false, 8, kBuf, nullptr) == "15:04:09");
    assert(DateTimeW(g, false, 2, kBuf, nullptr) == "3:04 PM");
    assert(DateTimeW(g, false, 4, kBuf, nullptr) == "3:04:09");
    assert(DateTimeW(g, false, 1, kBuf, nullptr) == "3 PM");
    assert(DateTimeW(g, false, 0, kBuf, "hh:mm tt") == "03:04 PM");
    assert(DateTimeW(g, false, 0, kBuf, "H:m:s t") == "15:4:9 P");
    assert(DateTimeW(g, false, 0, kBuf, "HH'h'mm") == "15h04");
    assert(DateTimeW(g, false, 8, kBuf, "HH", 128, &err) == "<fail>" && err == 1004);
    g.Time(kBuf2, 2026, 1, 0, 1, 0, 5, 0);
    assert(DateTimeW(g, false, 0, kBuf2, nullptr) == "12:05:00 AM");
    g.Time(kBuf2, 2026, 1, 0, 1, 12, 0, 0);
    assert(DateTimeW(g, false, 0, kBuf2, nullptr) == "12:00:00 PM");
    g.Time(kBuf2, 2026, 1, 0, 1, 24, 0, 0);
    assert(DateTimeW(g, false, 0, kBuf2, nullptr, 128, &err) == "<fail>" && err == 87);
    assert(g.K("GetTimeFormatW", {0x409, 0, kBuf, 0, 0, 0}) == 11);
    assert(DateTimeW(g, false, 0, 0, "HH:mm").size() == 5);
    g.PutW(kStr, u"HH:mm:ss");
    g.Fill(kOut, 128, 0);
    assert(g.K("GetTimeFormatEx", {kStr2, 0, kBuf, kStr, kOut, 64}) == 9 && g.GetW(kOut) == u"15:04:09");
    assert(g.K("GetTimeFormatEx", {0, 0, kBuf, 0, kOut, 64}) == 11 && g.GetW(kOut) == u"3:04:09 PM");
    g.Fill(kOut, 64, 0);
    assert(g.K("GetTimeFormatA", {0x409, 0x8, kBuf, 0, kOut, 64}) == 9 && g.GetA(kOut) == "15:04:09");

    // ---- GetStringType ----------------------------------------------------------------------------------------------------------
    g.PutW(kStr, u"Aa1 .\t\x01z\xE9");
    g.Fill(kOut, 64, 0);
    assert(g.K("GetStringTypeExW", {0x409, 1, kStr, 9, kOut}) == 1);
    const uint16_t c1[9] = {0x181, 0x182, 0x84, 0x48, 0x10, 0x68, 0x20, 0x102, 0x102};
    for (int i = 0; i < 9; ++i) assert(g.R16(kOut + 2 * i) == c1[i]);
    assert(g.R16(kOut + 18) == 0); // nothing past cch
    g.Fill(kOut, 64, 0);
    assert(g.K("GetStringTypeW", {1, kStr, static_cast<uint64_t>(-1) & 0xFFFFFFFF, kOut}) == 1);
    assert(g.R16(kOut) == 0x181 && g.R16(kOut + 18) == 0x20); // cch = -1 includes the terminating NUL (a control character)
    g.PutW(kStr, u"A1 .$");
    assert(g.K("GetStringTypeExW", {0x409, 2, kStr, 5, kOut}) == 1);
    assert(g.R16(kOut) == 1 && g.R16(kOut + 2) == 3 && g.R16(kOut + 4) == 0xA && g.R16(kOut + 6) == 7 && g.R16(kOut + 8) == 5);
    assert(g.K("GetStringTypeExW", {0x409, 4, kStr, 5, kOut}) == 1);
    assert(g.R16(kOut) == 0x8000 && g.R16(kOut + 2) == 0 && g.R16(kOut + 8) == 8);
    assert(g.K("GetStringTypeExW", {0x409, 3, kStr, 5, kOut}) == 0 && g.Err() == 87);
    assert(g.K("GetStringTypeExW", {0x409, 1, kStr, 0, kOut}) == 0 && g.Err() == 87);
    assert(g.K("GetStringTypeExW", {0x409, 1, 0, 5, kOut}) == 0 && g.Err() == 87);
    g.PutA(kStr, "Z9");
    assert(g.K("GetStringTypeA", {0x409, 1, kStr, 2, kOut}) == 1 && g.R16(kOut) == 0x101 && g.R16(kOut + 2) == 0x84);

    // ---- CompareString ----------------------------------------------------------------------------------------------------------
    auto cmp_a = [&](const char* a, int64_t ca, const char* b, int64_t cb, uint32_t flags) {
        g.PutA(kStr, a);
        g.PutA(kStr2, b);
        return g.K("CompareStringA", {0x409, flags, kStr, static_cast<uint64_t>(ca) & 0xFFFFFFFF, kStr2, static_cast<uint64_t>(cb) & 0xFFFFFFFF});
    };
    assert(cmp_a("abc", -1, "abd", -1, 0) == 1 && cmp_a("abd", -1, "abc", -1, 0) == 3 && cmp_a("abc", -1, "abc", -1, 0) == 2);
    assert(cmp_a("a", -1, "A", -1, 0) == 1 && cmp_a("A", -1, "a", -1, 0) == 3 && cmp_a("a", -1, "A", -1, 1) == 2);
    assert(cmp_a("ABC", -1, "abc", -1, 1) == 2 && cmp_a("b", -1, "A", -1, 1) == 3 && cmp_a("a", -1, "B", -1, 0) == 1);
    assert(cmp_a("abcdef", 3, "abc", -1, 0) == 2);       // counted vs NUL-terminated
    assert(cmp_a("abcdef", 3, "abcd", 4, 0) == 1);       // prefix is smaller
    assert(cmp_a("ab", -1, "abc", -1, 0) == 1 && cmp_a("abc", -1, "", -1, 0) == 3 && cmp_a("", -1, "", -1, 0) == 2);
    assert(cmp_a("a-b", -1, "ab", -1, 4) == 2 && cmp_a("a-b", -1, "ab", -1, 0) != 2); // NORM_IGNORESYMBOLS
    assert(cmp_a("a", -1, "b", -1, 0x100) == 0 && g.Err() == 1004);                    // not a valid flag
    assert(g.K("CompareStringA", {0x409, 0, 0, 1, kStr2, 1}) == 0 && g.Err() == 87);
    g.PutW(kStr, u"\xC9" u"cole");   // École
    g.PutW(kStr2, u"\xE9" u"COLE");  // éCOLE
    assert(g.K("CompareStringW", {0x409, 1, kStr, 0xFFFFFFFF, kStr2, 0xFFFFFFFF}) == 2);
    assert(g.K("CompareStringW", {0x409, 0, kStr, 0xFFFFFFFF, kStr2, 0xFFFFFFFF}) == 3);
    g.PutW(kStr2, u"zoo");
    g.PutW(kStr, u"Zoo");
    assert(g.K("CompareStringEx", {0, 1, kStr, 0xFFFFFFFF, kStr2, 0xFFFFFFFF, 0, 0, 0}) == 2);
    g.PutW(kStr, u"abc");
    g.PutW(kStr2, u"ABC");
    assert(g.K("CompareStringOrdinal", {kStr, 0xFFFFFFFF, kStr2, 0xFFFFFFFF, 1}) == 2 && g.K("CompareStringOrdinal", {kStr, 3, kStr2, 3, 0}) == 3);

    // ---- lstrlen ----------------------------------------------------------------------------------------------------------------
    g.PutA(kStr, "hello");
    g.PutW(kStr2, u"h\xE9llo w");
    assert(g.K("lstrlenA", {kStr}) == 5 && g.K("lstrlenW", {kStr2}) == 7 && g.K("lstrlenA", {0}) == 0 && g.K("lstrlenW", {0}) == 0);
    g.PutA(kStr, "");
    assert(g.K("lstrlenA", {kStr}) == 0);
    assert(g.Call("api-ms-win-core-string-l1-1-0.dll", "lstrlenW", {kStr2}) == 7);

    // ---- ExpandEnvironmentStrings -----------------------------------------------------------------------------------------------
    g.PutA(kStr, "%USERNAME%\\docs;%path%;%NOPE%;%SystemRoot%;50%");
    const std::string want = "Esteban\\docs;C:\\bin;C:\\tools;%NOPE%;C:\\Windows;50%";
    assert(g.K("ExpandEnvironmentStringsA", {kStr, 0, 0}) == want.size() + 1);
    g.Fill(kOut, 256, 0xAA);
    assert(g.K("ExpandEnvironmentStringsA", {kStr, kOut, static_cast<uint64_t>(want.size())}) == want.size() + 1 && g.R8(kOut) == 0xAA); // too small: not written
    assert(g.K("ExpandEnvironmentStringsA", {kStr, kOut, 256}) == want.size() + 1 && g.GetA(kOut) == want);
    g.PutW(kStr, u"%username%/x");
    assert(g.K("ExpandEnvironmentStringsW", {kStr, kOut, 64}) == 10 && g.GetW(kOut) == u"Esteban/x");
    assert(g.K("ExpandEnvironmentStringsW", {kStr, 0, 0}) == 10);
    assert(g.K("ExpandEnvironmentStringsA", {0, kOut, 64}) == 0 && g.Err() == 87);
    g.PutA(kStr, "plain");
    assert(g.K("ExpandEnvironmentStringsA", {kStr, kOut, 64}) == 6 && g.GetA(kOut) == "plain");

    // ---- FlushViewOfFile ---------------------------------------------------------------------------------------------------------
    assert(g.K("FlushViewOfFile", {kData, 0x1000}) == 1);
    assert(g.K("FlushViewOfFile", {kData + 0x10, 0}) == 1);
    assert(g.K("FlushViewOfFile", {kUnmapped, 0x1000}) == 0 && g.Err() == 487);

    // ---- GetStdHandle / SetStdHandle ---------------------------------------------------------------------------------------------
    g.SetErr(0x77);
    assert(g.K("GetStdHandle", {0xFFFFFFF5u}) == 0 && g.Err() == 0); // STD_OUTPUT_HANDLE: no console, no handle, no error
    assert(g.K("GetStdHandle", {0xFFFFFFF6u}) == 0 && g.K("GetStdHandle", {0xFFFFFFF4u}) == 0);
    assert(g.K("GetStdHandle", {5}) == ~0ull && g.Err() == 6);
    assert(g.K("SetStdHandle", {0xFFFFFFF5u, 0x4242}) == 1 && g.K("GetStdHandle", {0xFFFFFFF5u}) == 0x4242);
    assert(g.K("SetStdHandle", {7, 1}) == 0 && g.Err() == 6);

    // ---- ETW eventing provider ---------------------------------------------------------------------------------------------------
    assert(g.K("EventRegister", {kData, 0, 0, kOut}) == 0 && g.R64(kOut) != 0);
    const uint64_t etw_h = g.R64(kOut);
    assert(g.K("EventSetInformation", {etw_h, 2, kData, 16}) == 0);
    assert(g.K("EventWriteTransfer", {etw_h, kData, 0, 0, 0, 0}) == 0);
    assert(g.K("EventEnabled", {etw_h, kData}) == 0);
    assert(g.K("EventUnregister", {etw_h}) == 0);
    assert(g.K("EventRegister", {0, 0, 0, kOut}) == 87);

    // ---- Classic (WPP) trace provider: registered, never enabled (no trace session) -------------------------------------------
    const uint64_t guid_regs = kArgs; // TRACE_GUID_REGISTRATION[2] = {LPCGUID Guid; HANDLE RegHandle;}
    g.ex.WriteU64(guid_regs, kData); g.ex.WriteU64(guid_regs + 8, 0);
    g.ex.WriteU64(guid_regs + 16, kData); g.ex.WriteU64(guid_regs + 24, 0);
    assert(g.K("RegisterTraceGuidsW", {kCode, 0, kData, 2, guid_regs, 0, 0, kOut + 8}) == 0);
    const uint64_t trace_h = g.R64(kOut + 8);
    assert(trace_h != 0 && g.R64(guid_regs + 8) != 0 && g.R64(guid_regs + 24) != 0 && g.R64(guid_regs + 8) != trace_h);
    assert(g.K("RegisterTraceGuidsW", {0, 0, kData, 0, 0, 0, 0, kOut + 8}) == 87);
    assert(g.K("GetTraceLoggerHandle", {kData}) == ~0ull && g.Err() == 6);
    assert(g.K("GetTraceEnableFlags", {~0ull}) == 0 && g.K("GetTraceEnableLevel", {~0ull}) == 0);
    assert(g.K("TraceMessage", {~0ull, 0, kData, 1}) == 6);
    assert(g.K("UnregisterTraceGuids", {trace_h}) == 0);

    std::puts("[test_x64_win32_sysmisc] power, affinity, priority, psapi, FormatMessage, date/time formats, string types, CompareString, lstrlen, "
              "ExpandEnvironmentStrings, FlushViewOfFile, GetStdHandle, ETW OK.");
    return 0;
}
