// The maths of the game's own ucrtbase.dll (x64_guest_math.hpp): the DLL starts, stays out of the guest's sight, and its
// functions give the bits the same DLL gives on an x86-64 CPU, where macOS' libm gives others. The expected values come from
// calling the 10.0.18362.815 DLL natively, FMA3 on. Needs a real ucrtbase.dll: MACKY_TEST_UCRTBASE=<file>, or the one of a
// Steam copy of Age of Mythology: Retold. Skipped (77) without it. With macky_recomp as argument, the same through the
// native module.
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <string>

#include <unistd.h>

#include "macky/x64_recomp/x64_guest_math.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

namespace {

struct Case { const char* name; int size; uint64_t x, y, want; };
const Case kCases[] = {
#include "x64_guest_math_cases.inc"
};

void Check(macky::X64HybridExecutor& ex, uint64_t base) {

    const auto call = [&](const char* name, int size, uint64_t x, uint64_t y) {
        const uint64_t va = ex.GuestDllExportAt(base, name);
        assert(va);
        std::memset(ex.Cpu().ymm[0], 0, 64);
        std::memcpy(ex.Cpu().ymm[0], &x, 8);
        std::memcpy(ex.Cpu().ymm[1], &y, 8);
        ex.CallGuest(va, {});
        assert(!ex.GuestCallFailed());
        uint64_t r = 0;
        std::memcpy(&r, ex.Cpu().ymm[0], static_cast<size_t>(size));
        return r;
    };
    int bad = 0;
    for (const Case& c : kCases) {
        const uint64_t got = call(c.name, c.size, c.x, c.y);
        if (got != c.want) {
            std::printf("%s(%llx, %llx) = %llx, Windows %llx\n", c.name, (unsigned long long)c.x, (unsigned long long)c.y, (unsigned long long)got, (unsigned long long)c.want);
            ++bad;
        }
    }
    assert(bad == 0);
    // Domain errors go through the CRT's errno and exception reporting, which only works in an initialized CRT.
    const auto bits = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return uint64_t{u}; };
    const auto flt = [](uint64_t u) { const uint32_t v = static_cast<uint32_t>(u); float f; std::memcpy(&f, &v, 4); return f; };
    assert(std::isnan(flt(call("acosf", 4, bits(2.0f), 0))));
    assert(std::isinf(flt(call("logf", 4, bits(0.0f), 0))));
    assert(std::isinf(flt(call("powf", 4, bits(0.0f), bits(-2.0f)))));
    assert(std::isnan(flt(call("sinf", 4, bits(INFINITY), 0))));
}

} // namespace

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    const char* env = std::getenv("MACKY_TEST_UCRTBASE");
    const std::string dll = env ? env : "/Volumes/Teban SSD/SteamLibrary/steamapps/common/Age of Mythology Retold/ucrtbase.dll";
    if (!fs::exists(dll)) {
        std::puts("[x64_guest_math] no ucrtbase.dll, skipped");
        return 77;
    }
    const std::string cache = (fs::temp_directory_path() / ("macky_guest_math_" + std::to_string(::getpid()))).string();
    const bool native = argc > 1 && std::system(("'" + std::string(argv[1]) + "' '" + dll + "' --dll-cache '" + cache + "' > /dev/null").c_str()) == 0;
    for (int pass = 0; pass < (native ? 2 : 1); ++pass) {
        macky::X64HybridExecutor ex;
        assert(ex.Reset());
        ex.SetGuestDllModuleDirectory(pass ? cache : "");
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        std::string why;
        // No program here, so nothing to bind: the DLL is loaded and initialized all the same.
        assert(macky::LoadX64GuestMath(ex, dll, why) == 0);
        assert(ex.FindGuestDllBase("ucrtbase.dll") == 0);
        const uint64_t base = ex.LoadPrivateGuestDll(dll, &why); // already loaded: its base
        assert(base);
        Check(ex, base);
        assert(ex.HasNativeModule() == (pass == 1));
    }
    fs::remove_all(cache);
    std::printf("[x64_guest_math] %zu calls equal to Windows%s OK\n", std::size(kCases), native ? ", interpreted and native" : " (interpreted only)");
    return 0;
}
