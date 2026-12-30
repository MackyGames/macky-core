// x64 console family (x64_shims_console): a GUI process without a console. GetConsoleWindow gives NULL without touching the
// last error; every call that needs a console fails with ERROR_INVALID_HANDLE; the names are exported lazily, only by
// PublishX64ConsoleExports (the startup export tables stay as they were). Calls go through import trampolines, as a guest
// CALL reaches them.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_console.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>

using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint32_t kErrorInvalidHandle = 6;
constexpr uint64_t kTebLastError = 0x68;

struct Guest {
    X64HybridExecutor ex;
    Guest() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::RegisterX64CrtAndKernelBaseShims(ex);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned); // flushes the loader tables
    }
    uint64_t Call(const char* dll, const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t K(const char* fn, std::initializer_list<uint64_t> args) { return Call("kernel32.dll", fn, args); }
    void SetError(uint32_t e) { assert(ex.WriteU32(ex.Teb() + kTebLastError, e)); }
    uint32_t Error() { uint32_t e = 0; assert(ex.ReadU32(ex.Teb() + kTebLastError, e)); return e; }
    bool Exports(const char* dll, const char* name) {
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
    }
};

// FNV-1a as the anti-tamper's wrapper 0x1438c4ed0 computes it: 64-bit state, seed 0x811c9dc5, prime 0x1000193, ASCII lowercased.
uint64_t NameHash(const char* s) {
    uint64_t h = 0x811c9dc5ull;
    for (; *s; ++s) {
        const uint64_t c = (*s >= 'A' && *s <= 'Z') ? static_cast<uint64_t>(*s | 0x20) : static_cast<uint64_t>(*s);
        h = (h ^ c) * 0x1000193ull;
    }
    return h;
}

const char* const kFamily[] = {"GetConsoleWindow", "GetConsoleMode", "SetConsoleMode", "GetConsoleCP", "GetConsoleOutputCP",
                               "SetConsoleCP", "SetConsoleOutputCP", "GetConsoleScreenBufferInfo", "GetConsoleTitleA",
                               "GetConsoleTitleW", "SetConsoleTitleA", "SetConsoleTitleW", "GetConsoleProcessList",
                               "AttachConsole"};

void TestHash() {
    // The hash the main thread's wrapper looks for is GetConsoleWindow's; the neighbour already published is SetConsoleCtrlHandler's.
    assert(NameHash("GetConsoleWindow") == 0xb7e62d30110fc1b0ull);
    assert(NameHash("getconsolewindow") == 0xb7e62d30110fc1b0ull);
    assert(NameHash("SetConsoleCtrlHandler") == 0x0dd72603a5ff68b7ull);
    std::puts("[x64_console] name hash OK");
}

void TestLazyExports() {
    Guest g;
    for (const char* fn : kFamily) assert(!g.Exports("kernel32.dll", fn) && !g.Exports("kernelbase.dll", fn));
    macky::PublishX64ConsoleExports(g.ex);
    assert(g.ex.Run(kCode, 0).reason == X64StopReason::Returned); // flushes the loader tables
    for (const char* fn : kFamily) assert(g.Exports("kernel32.dll", fn) && g.Exports("kernelbase.dll", fn));
    macky::PublishX64ConsoleExports(g.ex); // idempotent
    assert(g.Exports("kernel32.dll", "GetConsoleWindow") && !g.Exports("kernel32.dll", "AllocConsole"));
    std::puts("[x64_console] lazy exports OK");
}

void TestNoConsole() {
    Guest g;
    // GetConsoleWindow: NULL, and the last error is not touched (it is not a failure).
    g.SetError(0x1234);
    assert(g.K("GetConsoleWindow", {}) == 0 && g.Error() == 0x1234);
    // Through kernelbase and every path the guest may call it by.
    assert(g.Call("kernelbase.dll", "GetConsoleWindow", {}) == 0);

    const uint64_t out = kData;
    assert(g.ex.WriteU64(out, 0xAAAAAAAAAAAAAAAAull));
    struct Case { const char* fn; std::initializer_list<uint64_t> args; };
    const Case cases[] = {
        {"GetConsoleMode", {0xFFFFFFFFFFFFFFF5ull /* STD_OUTPUT_HANDLE pseudo value */, out}},
        {"GetConsoleMode", {0x1234, out}},
        {"SetConsoleMode", {0x1234, 3}},
        {"GetConsoleCP", {}},
        {"GetConsoleOutputCP", {}},
        {"SetConsoleCP", {65001}},
        {"SetConsoleOutputCP", {65001}},
        {"GetConsoleScreenBufferInfo", {0x1234, out}},
        {"GetConsoleTitleA", {out, 32}},
        {"GetConsoleTitleW", {out, 32}},
        {"SetConsoleTitleA", {out}},
        {"SetConsoleTitleW", {out}},
        {"GetConsoleProcessList", {out, 4}},
        {"AttachConsole", {0xFFFFFFFFull /* ATTACH_PARENT_PROCESS */}},
        {"AttachConsole", {4242}},
    };
    for (const Case& c : cases) {
        g.SetError(0);
        assert(g.K(c.fn, c.args) == 0);
        assert(g.Error() == kErrorInvalidHandle);
    }
    // No output buffer is written when the call fails.
    uint64_t v = 0;
    assert(g.ex.ReadU64(out, v) && v == 0xAAAAAAAAAAAAAAAAull);
    std::puts("[x64_console] no-console answers OK");
}

} // namespace

int main() {
    TestHash();
    TestLazyExports();
    TestNoConsole();
    std::puts("[x64_console] all tests passed");
    return 0;
}
