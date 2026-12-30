// x64 shims: api-ms-win-crt-environment-l1-1-0 (getenv, _wgetenv, getenv_s, _wgetenv_s, _dupenv_s, _wdupenv_s, _putenv[_s],
// _wputenv[_s]) sharing one table with kernel32 Get/SetEnvironmentVariable.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr const char* kDll = "api-ms-win-crt-environment-l1-1-0.dll";
constexpr const char* kK32 = "kernel32.dll";
constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kA = kData + 0x000, kB = kData + 0x400, kBuf = kData + 0x800, kReq = kData + 0xC00, kPtr = kData + 0xC10;

struct Guest {
    X64HybridExecutor ex;
    explicit Guest(const macky::X64CrtShimConfig& cfg) {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t Call(const char* dll, const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t C(const char* fn, std::initializer_list<uint64_t> a) { return Call(kDll, fn, a); }
    uint64_t K(const char* fn, std::initializer_list<uint64_t> a) { return Call(kK32, fn, a); }
    int Errno() {
        const uint64_t p = ex.CallGuest(ex.AddImportTrampoline("api-ms-win-crt-runtime-l1-1-0.dll", "_errno"), {});
        uint32_t v = 0;
        ex.ReadU32(p, v);
        return static_cast<int>(v);
    }
    void SetErrno(int v) { ex.WriteU32(ex.CallGuest(ex.AddImportTrampoline("api-ms-win-crt-runtime-l1-1-0.dll", "_errno"), {}), static_cast<uint32_t>(v)); }
    void PutA(uint64_t va, const std::string& s) { assert(ex.WriteMem(va, s.c_str(), s.size() + 1)); }
    void PutW(uint64_t va, const std::string& s) {
        std::vector<uint16_t> w;
        for (unsigned char c : s) w.push_back(c);
        w.push_back(0);
        assert(ex.WriteMem(va, w.data(), w.size() * 2));
    }
    std::string AStr(uint64_t va) { return ex.ReadCString(va, 1024); }
    std::string WStr(uint64_t va) {
        std::string s;
        for (;; va += 2) { uint16_t c = 0; ex.ReadMem(va, &c, 2); if (!c) return s; s.push_back(static_cast<char>(c)); }
    }
    uint64_t R64(uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; }
    void W64(uint64_t va, uint64_t v) { ex.WriteU64(va, v); }
    uint32_t LastError() {
        uint32_t v = 0;
        ex.ReadU32(ex.Teb() + 0x68, v);
        return v;
    }
    // getenv / _wgetenv result as a string, "<null>" for NULL
    std::string GetA(const std::string& n) { PutA(kA, n); const uint64_t p = C("getenv", {kA}); return p ? AStr(p) : "<null>"; }
    std::string GetW(const std::string& n) { PutW(kA, n); const uint64_t p = C("_wgetenv", {kA}); return p ? WStr(p) : "<null>"; }
    // GetEnvironmentVariableW into kBuf; "<null>" when it fails
    std::string K32W(const std::string& n) {
        PutW(kA, n);
        const uint64_t r = K("GetEnvironmentVariableW", {kA, kBuf, 256});
        return r == 0 ? "<null>" : WStr(kBuf);
    }
    std::string K32A(const std::string& n) {
        PutA(kA, n);
        const uint64_t r = K("GetEnvironmentVariableA", {kA, kBuf, 256});
        return r == 0 ? "<null>" : AStr(kBuf);
    }
};

} // namespace

int main() {
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    cfg.environment = {"Path=C:\\Windows", "EMPTY=", "SteamAppId=1934680"};
    Guest g(cfg);

    // ---- getenv / _wgetenv: case-insensitive, absent -> NULL ----
    assert(g.GetA("SteamAppId") == "1934680");
    assert(g.GetA("STEAMAPPID") == "1934680");
    assert(g.GetA("path") == "C:\\Windows");
    assert(g.GetA("NOPE") == "<null>");
    assert(g.GetA("") == "<null>");
    assert(g.C("getenv", {0}) == 0);
    assert(g.GetW("steamappid") == "1934680");
    assert(g.GetW("NOPE") == "<null>");
    assert(g.C("_wgetenv", {0}) == 0);
    assert(g.GetA("EMPTY") == ""); // present but empty -> "" (not NULL)
    // stable pointer while the value does not change
    g.PutA(kA, "SteamAppId");
    const uint64_t p1 = g.C("getenv", {kA}), p2 = g.C("getenv", {kA});
    assert(p1 && p1 == p2);

    // ---- _putenv / roundtrip with kernel32 ----
    g.PutA(kB, "Macky_Var=hello");
    assert(g.C("_putenv", {kB}) == 0);
    assert(g.GetA("MACKY_VAR") == "hello");
    assert(g.K32W("macky_var") == "hello");
    assert(g.K32A("MACKY_VAR") == "hello");
    g.PutA(kB, "macky_var=changed"); // replaces regardless of case
    assert(g.C("_putenv", {kB}) == 0);
    assert(g.GetA("Macky_Var") == "changed");
    assert(g.K32W("Macky_Var") == "changed");
    g.PutA(kB, "Macky_Var="); // remove
    assert(g.C("_putenv", {kB}) == 0);
    assert(g.GetA("Macky_Var") == "<null>");
    assert(g.K32W("Macky_Var") == "<null>");
    // invalid forms
    g.SetErrno(0);
    assert(static_cast<int32_t>(g.C("_putenv", {0})) == -1 && g.Errno() == 22);
    g.PutA(kB, "novalue");
    g.SetErrno(0);
    assert(static_cast<int32_t>(g.C("_putenv", {kB})) == -1 && g.Errno() == 22);
    g.PutA(kB, "=x");
    assert(static_cast<int32_t>(g.C("_putenv", {kB})) == -1);

    // ---- _putenv_s / _wputenv / _wputenv_s ----
    g.PutA(kA, "S1");
    g.PutA(kB, "v1");
    assert(g.C("_putenv_s", {kA, kB}) == 0);
    assert(g.GetA("s1") == "v1");
    g.PutA(kB, ""); // empty value removes
    assert(g.C("_putenv_s", {kA, kB}) == 0);
    assert(g.GetA("S1") == "<null>");
    g.PutA(kA, "a=b");
    assert(g.C("_putenv_s", {kA, kB}) == 22); // '=' in the name
    assert(g.C("_putenv_s", {0, kB}) == 22);
    g.PutW(kA, "WVAR=wide");
    assert(g.C("_wputenv", {kA}) == 0);
    assert(g.GetW("wvar") == "wide" && g.GetA("WVAR") == "wide" && g.K32W("WVAR") == "wide");
    g.PutW(kA, "WS");
    g.PutW(kB, "ws-val");
    assert(g.C("_wputenv_s", {kA, kB}) == 0);
    assert(g.GetW("ws") == "ws-val");
    g.PutW(kA, "WVAR=");
    assert(g.C("_wputenv", {kA}) == 0);
    assert(g.GetW("WVAR") == "<null>");

    // pointer refreshed when the value changes
    g.PutA(kB, "PTR=one");
    g.C("_putenv", {kB});
    g.PutA(kA, "PTR");
    const uint64_t q1 = g.C("getenv", {kA});
    assert(g.AStr(q1) == "one");
    g.PutA(kB, "PTR=two");
    g.C("_putenv", {kB});
    const uint64_t q2 = g.C("getenv", {kA});
    assert(g.AStr(q2) == "two");

    // ---- SetEnvironmentVariable A/W -> CRT ----
    g.PutW(kA, "K32VAR");
    g.PutW(kB, "from-k32");
    assert(g.K("SetEnvironmentVariableW", {kA, kB}) == 1);
    assert(g.GetA("k32var") == "from-k32" && g.GetW("K32VAR") == "from-k32");
    g.PutA(kA, "K32VAR");
    g.PutA(kB, "again");
    assert(g.K("SetEnvironmentVariableA", {kA, kB}) == 1);
    assert(g.GetA("K32VAR") == "again" && g.K32A("K32VAR") == "again");
    assert(g.K("SetEnvironmentVariableA", {kA, 0}) == 1); // NULL value deletes
    assert(g.GetA("K32VAR") == "<null>");
    assert(g.K("SetEnvironmentVariableA", {kA, 0}) == 0 && g.LastError() == 203); // already gone
    g.PutA(kA, "bad=name");
    assert(g.K("SetEnvironmentVariableA", {kA, kB}) == 0 && g.LastError() == 87);
    assert(g.K("SetEnvironmentVariableA", {0, kB}) == 0 && g.LastError() == 87);
    // GetEnvironmentVariableA: small buffer returns the size needed; missing -> 203
    g.PutA(kA, "SteamAppId");
    assert(g.K("GetEnvironmentVariableA", {kA, kBuf, 3}) == 8);
    g.PutA(kA, "NOPE");
    assert(g.K("GetEnvironmentVariableA", {kA, kBuf, 64}) == 0 && g.LastError() == 203);

    // ---- getenv_s ----
    g.PutA(kA, "SteamAppId");
    g.W64(kReq, 0xAAAA);
    assert(g.C("getenv_s", {kReq, kBuf, 64, kA}) == 0);
    assert(g.R64(kReq) == 8 && g.AStr(kBuf) == "1934680");
    assert(g.C("getenv_s", {kReq, kBuf, 4, kA}) == 34); // ERANGE, required size reported
    assert(g.R64(kReq) == 8 && g.AStr(kBuf).empty());
    assert(g.C("getenv_s", {kReq, 0, 0, kA}) == 0 && g.R64(kReq) == 8); // size query
    g.PutA(kA, "NOPE");
    g.W64(kReq, 0xAAAA);
    assert(g.C("getenv_s", {kReq, kBuf, 64, kA}) == 0 && g.R64(kReq) == 0 && g.AStr(kBuf).empty());
    g.SetErrno(0);
    assert(g.C("getenv_s", {0, kBuf, 64, kA}) == 22 && g.Errno() == 22);
    assert(g.C("getenv_s", {kReq, 0, 5, kA}) == 22);
    assert(g.C("getenv_s", {kReq, kBuf, 0, kA}) == 22);
    g.PutW(kA, "steamappid");
    assert(g.C("_wgetenv_s", {kReq, kBuf, 64, kA}) == 0 && g.R64(kReq) == 8 && g.WStr(kBuf) == "1934680");
    assert(g.C("_wgetenv_s", {kReq, kBuf, 4, kA}) == 34);

    // ---- _dupenv_s / _wdupenv_s: malloc'd, freed with the guest free ----
    g.PutA(kA, "steamappid");
    g.W64(kPtr, 0x1234);
    assert(g.C("_dupenv_s", {kPtr, kReq, kA}) == 0);
    const uint64_t dup = g.R64(kPtr);
    assert(dup && g.AStr(dup) == "1934680" && g.R64(kReq) == 8);
    assert(g.ex.HeapFree(dup)); // a real heap block: free() works
    g.PutA(kA, "NOPE");
    g.W64(kPtr, 0x1234);
    g.W64(kReq, 99);
    assert(g.C("_dupenv_s", {kPtr, kReq, kA}) == 0 && g.R64(kPtr) == 0 && g.R64(kReq) == 0);
    assert(g.C("_dupenv_s", {kPtr, 0, kA}) == 0); // count is optional
    g.SetErrno(0);
    assert(g.C("_dupenv_s", {0, kReq, kA}) == 22 && g.Errno() == 22);
    g.PutW(kA, "Path");
    assert(g.C("_wdupenv_s", {kPtr, kReq, kA}) == 0);
    const uint64_t wdup = g.R64(kPtr);
    assert(wdup && g.WStr(wdup) == "C:\\Windows" && g.R64(kReq) == 11);
    g.C("free", {wdup}); // the CRT free takes the block
    assert(!g.ex.HeapFree(wdup)); // and it is gone
    g.PutA(kB, "DUPV=x");
    g.C("_putenv", {kB});
    g.PutA(kA, "dupv");
    assert(g.C("_dupenv_s", {kPtr, kReq, kA}) == 0 && g.AStr(g.R64(kPtr)) == "x" && g.R64(kReq) == 2);

    std::puts("test_x64_crt_env: ok");
    return 0;
}
