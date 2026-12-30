// x64 shims: XInput with no controller. LoadLibrary finds the in-box DLLs, GetProcAddress + call answer
// ERROR_DEVICE_NOT_CONNECTED on the four slots without touching the buffer, and bad arguments are rejected.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_xinput.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace xi = macky::xinput;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000, kName = kData, kBuf = kData + 0x100;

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
    uint64_t CallVa(uint64_t va, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(va, a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t K32(const char* fn, std::initializer_list<uint64_t> a) { return CallVa(ex.AddImportTrampoline("kernel32.dll", fn), a); }
    uint64_t Str(const char* s) { assert(ex.WriteMem(kName, s, std::strlen(s) + 1)); return kName; }
};

} // namespace

int main() {
    Guest g;
    assert(g.K32("GetModuleHandleA", {g.Str("xinput1_4.dll")}) == 0); // not loaded until LoadLibrary
    assert(g.K32("LoadLibraryA", {g.Str("xinput1_3.dll")}) == 0);     // redistributable only: absent on a clean Windows
    assert(g.K32("LoadLibraryA", {g.Str("xinput9_1_0.dll")}) != 0);
    const uint64_t h = g.K32("LoadLibraryA", {g.Str("xinput1_4.dll")});
    assert(h != 0 && g.K32("GetModuleHandleA", {g.Str("XInput1_4.dll")}) == h);
    const uint64_t state = g.K32("GetProcAddress", {h, g.Str("XInputGetState")});
    const uint64_t caps = g.K32("GetProcAddress", {h, g.Str("XInputGetCapabilities")});
    assert(state && caps);

    uint8_t fill[32], got[32];
    std::memset(fill, 0xCC, sizeof fill);
    assert(g.ex.WriteMem(kBuf, fill, sizeof fill));
    for (uint64_t i = 0; i < xi::kUserMaxCount; ++i) {
        assert(g.CallVa(state, {i, kBuf}) == xi::kErrorDeviceNotConnected);
        assert(g.CallVa(caps, {i, 0, kBuf}) == xi::kErrorDeviceNotConnected);
        assert(g.CallVa(caps, {i, xi::kFlagGamepad, kBuf}) == xi::kErrorDeviceNotConnected);
    }
    assert(g.CallVa(state, {4, kBuf}) == xi::kErrorBadArguments);
    assert(g.CallVa(state, {0, 0}) == xi::kErrorBadArguments);
    assert(g.CallVa(caps, {4, 0, kBuf}) == xi::kErrorBadArguments);
    assert(g.CallVa(caps, {0, 2, kBuf}) == xi::kErrorBadArguments);
    assert(g.CallVa(caps, {0, 0, 0}) == xi::kErrorBadArguments);
    assert(g.ex.ReadMem(kBuf, got, sizeof got) && std::memcmp(fill, got, sizeof got) == 0);

    std::puts("[test_x64_xinput] LoadLibrary, XInputGetState, XInputGetCapabilities without a controller OK.");
    return 0;
}
