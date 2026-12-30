// x64 shims: winmm.dll timer family (timeBeginPeriod / timeEndPeriod balance and errors, timeGetDevCaps, timeGetTime on the
// virtual clock shared with GetTickCount, timeGetSystemTime).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_winmm.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>

using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace wm = macky::winmm;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000, kBuf = kData + 0x100;

struct Guest {
    X64HybridExecutor ex;
    Guest() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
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
    uint32_t W(const char* fn, std::initializer_list<uint64_t> a) { return static_cast<uint32_t>(Call("winmm.dll", fn, a)); }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
};

} // namespace

int main() {
    Guest g;

    // ---- timeBeginPeriod / timeEndPeriod: range, balance per period --------------------------------------------
    assert(g.W("timeBeginPeriod", {0}) == wm::kTimerrNoCandidate);
    assert(g.W("timeBeginPeriod", {1000001}) == wm::kTimerrNoCandidate);
    assert(g.W("timeBeginPeriod", {0xFFFFFFFF}) == wm::kTimerrNoCandidate);
    assert(g.W("timeEndPeriod", {1}) == wm::kTimerrNoCandidate); // nothing outstanding
    assert(g.W("timeEndPeriod", {0}) == wm::kTimerrNoCandidate);
    assert(g.W("timeEndPeriod", {1000001}) == wm::kTimerrNoCandidate);
    assert(g.W("timeBeginPeriod", {1}) == 0);
    assert(g.W("timeBeginPeriod", {1}) == 0);
    assert(g.W("timeBeginPeriod", {1000000}) == 0);
    assert(g.W("timeEndPeriod", {5}) == wm::kTimerrNoCandidate); // another period was never begun
    assert(g.W("timeEndPeriod", {1}) == 0);
    assert(g.W("timeEndPeriod", {1}) == 0);
    assert(g.W("timeEndPeriod", {1}) == wm::kTimerrNoCandidate); // balanced, a third end fails
    assert(g.W("timeEndPeriod", {1000000}) == 0);
    assert(g.W("timeEndPeriod", {1000000}) == wm::kTimerrNoCandidate);
    assert(g.W("timeBeginPeriod", {1}) == 0 && g.W("timeEndPeriod", {1}) == 0); // reusable after reaching zero

    // ---- timeGetDevCaps -------------------------------------------------------------------------------------------
    g.ex.WriteU32(kBuf, 0xAAAAAAAA); g.ex.WriteU32(kBuf + 4, 0xAAAAAAAA); g.ex.WriteU32(kBuf + 8, 0xAAAAAAAA);
    assert(g.W("timeGetDevCaps", {kBuf, 8}) == 0);
    assert(g.R32(kBuf) == 1 && g.R32(kBuf + 4) == 1000000 && g.R32(kBuf + 8) == 0xAAAAAAAA);
    g.ex.WriteU32(kBuf, 0xBBBBBBBB);
    assert(g.W("timeGetDevCaps", {kBuf, 7}) == wm::kTimerrStruct && g.R32(kBuf) == 0xBBBBBBBB); // short: untouched
    assert(g.W("timeGetDevCaps", {kBuf, 0}) == wm::kTimerrStruct);
    assert(g.W("timeGetDevCaps", {0, 8}) == wm::kTimerrNoCandidate);
    assert(g.W("timeGetDevCaps", {0, 0}) == wm::kTimerrNoCandidate);
    assert(g.W("timeGetDevCaps", {kBuf, 64}) == 0);

    // ---- timeGetTime on the shared virtual clock -------------------------------------------------------------------
    const uint64_t k0 = g.Call("kernel32.dll", "GetTickCount64", {});
    const uint32_t t0 = g.W("timeGetTime", {});
    const uint64_t k1 = g.Call("kernel32.dll", "GetTickCount64", {});
    assert(t0 >= k0 && t0 <= k1 + 1 && k1 - k0 <= 1000); // between two GetTickCount64 reads
    g.ex.AdvanceVirtualClock(250000);                      // +250 ms
    const uint32_t t1 = g.W("timeGetTime", {});
    assert(t1 >= t0 + 250 && t1 <= t0 + 260);
    assert(g.W("timeGetTime", {}) >= t1);                  // monotonic
    const uint32_t gt = static_cast<uint32_t>(g.Call("kernel32.dll", "GetTickCount", {}));
    const uint32_t t2 = g.W("timeGetTime", {});
    assert(t2 >= gt && t2 - gt <= 5);

    // ---- timeGetSystemTime ------------------------------------------------------------------------------------------
    g.ex.WriteU32(kBuf, 0); g.ex.WriteU32(kBuf + 4, 0); g.ex.WriteU32(kBuf + 8, 0xCCCCCCCC);
    const uint32_t before = g.W("timeGetTime", {});
    assert(g.W("timeGetSystemTime", {kBuf, 12}) == 0);
    const uint32_t ms = g.R32(kBuf + 4);
    assert(g.R32(kBuf) == wm::kTimeMs && ms >= before && ms - before <= 5 && g.R32(kBuf + 8) == 0xCCCCCCCC);
    assert(g.W("timeGetSystemTime", {kBuf, 11}) == wm::kTimerrStruct);
    assert(g.W("timeGetSystemTime", {0, 12}) == wm::kTimerrStruct);

    std::puts("[test_x64_winmm] timeBeginPeriod/EndPeriod, timeGetDevCaps, timeGetTime, timeGetSystemTime OK.");
    return 0;
}
