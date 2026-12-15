// x64 shims: RtlGetVersion / RtlGetNtVersionNumbers / VerSetConditionMask / RtlVerifyVersionInfo, kernel32
// VerifyVersionInfo{A,W}, GetVersion and GetVersionEx{A,W} against 10.0.19045 (SP 0.0, workstation, SINGLEUSERTS).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_osversion.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace ov = macky::osver;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000, kBuf = kData + 0x100, kBuf2 = kData + 0x800;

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
    uint32_t Err() { return static_cast<uint32_t>(Call("kernel32.dll", "GetLastError", {})); }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    uint16_t R16(uint64_t va) { uint16_t v = 0; ex.ReadMem(va, &v, 2); return v; }
    uint8_t R8(uint64_t va) { uint8_t v = 0; ex.ReadMem(va, &v, 1); return v; }
    void Fill(uint64_t va, size_t n, uint8_t b) { assert(ex.WriteMem(va, std::vector<uint8_t>(n, b).data(), n)); }
    // Writes a wanted OSVERSIONINFOEX{W,A} at kBuf.
    void Want(bool wide, uint32_t maj, uint32_t min, uint32_t build, uint16_t spmaj = 0, uint16_t spmin = 0, uint16_t suite = 0, uint8_t pt = 0) {
        const uint32_t csd = wide ? 256 : 128, size = 20 + csd + 8;
        Fill(kBuf, size, 0);
        ex.WriteU32(kBuf, size); ex.WriteU32(kBuf + 4, maj); ex.WriteU32(kBuf + 8, min); ex.WriteU32(kBuf + 12, build);
        const uint64_t t = kBuf + 20 + csd;
        ex.WriteMem(t, &spmaj, 2); ex.WriteMem(t + 2, &spmin, 2); ex.WriteMem(t + 4, &suite, 2); ex.WriteMem(t + 6, &pt, 1);
    }
    uint64_t Mask(uint64_t m, uint32_t type, uint8_t cond) { return Call("kernel32.dll", "VerSetConditionMask", {m, type, cond}); }
};

} // namespace

int main() {
    Guest g;

    // ---- pure core ---------------------------------------------------------------------------------------------
    assert(ov::SetConditionMask(0, ov::kVerMajor | ov::kVerMinor, ov::kGreaterEqual) == ((3ull << 3) | (3ull << 0)));
    assert(ov::SetConditionMask(0, ov::kVerBuild, ov::kEqual) == (1ull << 6));
    assert(ov::SetConditionMask(0x5, 0, 3) == 0x5);
    assert(ov::SetConditionMask(0, ov::kVerProductType, 0xFF) == (7ull << 21)); // condition is 3 bits

    // ---- RtlGetVersion -----------------------------------------------------------------------------------------
    assert(g.Call("ntdll.dll", "RtlGetVersion", {0}) == ov::kStatusInvalidParameter);
    g.Fill(kBuf, 512, 0xAA);
    g.ex.WriteU32(kBuf, 276);
    assert(g.Call("ntdll.dll", "RtlGetVersion", {kBuf}) == 0);
    assert(g.R32(kBuf) == 276 && g.R32(kBuf + 4) == 10 && g.R32(kBuf + 8) == 0 && g.R32(kBuf + 12) == 19045 && g.R32(kBuf + 16) == 2);
    assert(g.R16(kBuf + 20) == 0 && g.R16(kBuf + 274) == 0);
    assert(g.R8(kBuf + 276) == 0xAA); // OSVERSIONINFOW only: nothing past 276 is touched
    g.Fill(kBuf, 512, 0xAA);
    g.ex.WriteU32(kBuf, 284);
    assert(g.Call("ntdll.dll", "RtlGetVersion", {kBuf}) == 0);
    assert(g.R32(kBuf + 12) == 19045 && g.R16(kBuf + 276) == 0 && g.R16(kBuf + 278) == 0 && g.R16(kBuf + 280) == 0x100 &&
           g.R8(kBuf + 282) == 1 && g.R8(kBuf + 283) == 0 && g.R8(kBuf + 284) == 0xAA);
    g.ex.WriteU32(kBuf, 275);
    assert(g.Call("ntdll.dll", "RtlGetVersion", {kBuf}) == ov::kStatusInvalidParameter);
    g.ex.WriteU32(kBuf, 0);
    assert(g.Call("ntdll.dll", "RtlGetVersion", {kBuf}) == ov::kStatusInvalidParameter);
    g.ex.WriteU32(kBuf2, 0); g.ex.WriteU32(kBuf2 + 4, 0); g.ex.WriteU32(kBuf2 + 8, 0);
    g.Call("ntdll.dll", "RtlGetNtVersionNumbers", {kBuf2, kBuf2 + 4, kBuf2 + 8});
    assert(g.R32(kBuf2) == 10 && g.R32(kBuf2 + 4) == 0 && g.R32(kBuf2 + 8) == 0xF0004A65u);

    // RtlGetDeviceFamilyInfoEnum: a desktop (family 3, form 0) with UAPInfo = 10.0.19045.0 packed 16 bits per field.
    g.ex.WriteU32(kBuf2 + 48, 0xFFFFFFFFu); g.ex.WriteU32(kBuf2 + 52, 0xFFFFFFFFu);
    g.Call("ntdll.dll", "RtlGetDeviceFamilyInfoEnum", {kBuf2 + 32, kBuf2 + 48, kBuf2 + 52});
    assert(g.R32(kBuf2 + 32) == 0x4A650000u && g.R32(kBuf2 + 36) == 0x000A0000u && g.R32(kBuf2 + 48) == 3 && g.R32(kBuf2 + 52) == 0);
    g.Call("ntdll.dll", "RtlGetDeviceFamilyInfoEnum", {0, 0, 0}); // all out pointers optional

    // RtlConvertDeviceFamilyInfoToString: two-pass size query (in bytes) then copy of "Windows.Desktop" + "Unknown".
    g.ex.WriteU32(kBuf2 + 64, 0); g.ex.WriteU32(kBuf2 + 68, 0);
    assert(g.Call("ntdll.dll", "RtlConvertDeviceFamilyInfoToString", {kBuf2 + 64, kBuf2 + 68, 0, 0}) == 122u);
    assert(g.R32(kBuf2 + 64) == 32u && g.R32(kBuf2 + 68) == 16u);
    assert(g.Call("ntdll.dll", "RtlConvertDeviceFamilyInfoToString", {0, kBuf2 + 68, 0, 0}) == 87u);
    assert(g.Call("ntdll.dll", "RtlConvertDeviceFamilyInfoToString", {kBuf2 + 64, kBuf2 + 68, kBuf2 + 128, kBuf2 + 256}) == 0u);
    assert(g.R16(kBuf2 + 128) == 'W' && g.R16(kBuf2 + 128 + 14 * 2) == 'p' && g.R16(kBuf2 + 128 + 15 * 2) == 0);
    assert(g.R16(kBuf2 + 256) == 'U' && g.R16(kBuf2 + 256 + 6 * 2) == 'n' && g.R16(kBuf2 + 256 + 7 * 2) == 0);

    // ---- VerSetConditionMask through the guest + RtlVerifyVersionInfo ---------------------------------------------
    const uint32_t kAll3 = ov::kVerMajor | ov::kVerMinor | ov::kVerBuild;
    uint64_t m = 0;
    m = g.Mask(m, ov::kVerMajor, ov::kGreaterEqual);
    m = g.Mask(m, ov::kVerMinor, ov::kGreaterEqual);
    m = g.Mask(m, ov::kVerBuild, ov::kGreaterEqual);
    assert(m == ov::SetConditionMask(ov::SetConditionMask(ov::SetConditionMask(0, ov::kVerMajor, 3), ov::kVerMinor, 3), ov::kVerBuild, 3));

    g.Want(true, 10, 0, 19041);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, kAll3, m}) == 0);
    g.Want(true, 10, 0, 26100);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, kAll3, m}) == ov::kStatusRevisionMismatch);
    g.Want(true, 6, 3, 99999); // 10 >= 6 decides the major/minor chain
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerMajor | ov::kVerMinor, m}) == 0); // 10 >= 6 decides, minor ignored
    g.Want(true, 11, 0, 0);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerMajor | ov::kVerMinor, m}) == ov::kStatusRevisionMismatch);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, 0, m}) == ov::kStatusInvalidParameter);   // empty type mask
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerMajor, 0}) == ov::kStatusInvalidParameter); // no condition
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {0, ov::kVerMajor, m}) == ov::kStatusInvalidParameter);

    // Equality, suite (AND / OR), product type, platform, service pack.
    g.Want(true, 10, 0, 19045, 0, 0, 0x100, 1);
    const uint32_t every = kAll3 | ov::kVerPlatform | ov::kVerSpMajor | ov::kVerSpMinor | ov::kVerProductType;
    uint64_t eq = 0;
    for (uint32_t bit : {ov::kVerMajor, ov::kVerMinor, ov::kVerBuild, ov::kVerPlatform, ov::kVerSpMajor, ov::kVerSpMinor, ov::kVerProductType})
        eq = ov::SetConditionMask(eq, bit, ov::kEqual);
    g.ex.WriteU32(kBuf + 16, 2);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, every, eq}) == 0);
    g.ex.WriteU32(kBuf + 12, 19044);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, every, eq}) == ov::kStatusRevisionMismatch);
    g.Want(true, 10, 0, 19045, 0, 0, 0x100, 1);
    g.ex.WriteU32(kBuf + 16, 2);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerProductType, ov::SetConditionMask(0, ov::kVerProductType, ov::kEqual)}) == 0);
    g.Want(true, 0, 0, 0, 0, 0, 0, 3); // server
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerProductType, ov::SetConditionMask(0, ov::kVerProductType, ov::kEqual)}) == ov::kStatusRevisionMismatch);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerProductType, ov::SetConditionMask(0, ov::kVerProductType, ov::kLessEqual)}) == 0); // 1 <= 3
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerProductType, ov::SetConditionMask(0, ov::kVerProductType, ov::kLess)}) == 0);
    g.Want(true, 0, 0, 0, 0, 0, 0x100, 0);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerSuite, ov::SetConditionMask(0, ov::kVerSuite, ov::kAnd)}) == 0);
    g.Want(true, 0, 0, 0, 0, 0, 0x101, 0);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerSuite, ov::SetConditionMask(0, ov::kVerSuite, ov::kAnd)}) == ov::kStatusRevisionMismatch);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerSuite, ov::SetConditionMask(0, ov::kVerSuite, ov::kOr)}) == 0);
    g.Want(true, 0, 0, 0, 0, 0, 0x2, 0);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerSuite, ov::SetConditionMask(0, ov::kVerSuite, ov::kOr)}) == ov::kStatusRevisionMismatch);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerSuite, ov::SetConditionMask(0, ov::kVerSuite, ov::kGreater)}) == ov::kStatusInvalidParameter);
    // Service pack: 0.0 >= 1.0 fails, 0.0 < 1.0 passes.
    g.Want(true, 0, 0, 0, 1, 0, 0, 0);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerSpMajor, ov::SetConditionMask(0, ov::kVerSpMajor, ov::kGreaterEqual)}) == ov::kStatusRevisionMismatch);
    assert(g.Call("ntdll.dll", "RtlVerifyVersionInfo", {kBuf, ov::kVerSpMajor, ov::SetConditionMask(0, ov::kVerSpMajor, ov::kLess)}) == 0);

    // ---- kernel32 VerifyVersionInfoW / A ------------------------------------------------------------------------
    g.Want(true, 10, 0, 19041);
    assert(g.Call("kernel32.dll", "VerifyVersionInfoW", {kBuf, kAll3, m}) == 1);
    g.Want(true, 10, 0, 26100);
    g.ex.WriteU32(kData, 0);
    assert(g.Call("kernel32.dll", "VerifyVersionInfoW", {kBuf, kAll3, m}) == 0 && g.Err() == 1150); // ERROR_OLD_WIN_VERSION
    assert(g.Call("kernel32.dll", "VerifyVersionInfoW", {kBuf, 0, m}) == 0 && g.Err() == 87);
    assert(g.Call("kernel32.dll", "VerifyVersionInfoW", {0, kAll3, m}) == 0 && g.Err() == 87);
    g.Want(false, 10, 0, 19041, 0, 0, 0x100, 1);
    assert(g.Call("kernel32.dll", "VerifyVersionInfoA", {kBuf, kAll3 | ov::kVerSuite | ov::kVerProductType,
                                                         ov::SetConditionMask(ov::SetConditionMask(m, ov::kVerSuite, ov::kAnd), ov::kVerProductType, ov::kEqual)}) == 1);
    g.Want(false, 10, 0, 26100);
    assert(g.Call("kernel32.dll", "VerifyVersionInfoA", {kBuf, kAll3, m}) == 0 && g.Err() == 1150);

    // ---- GetVersion / GetVersionEx ------------------------------------------------------------------------------
    assert((g.Call("kernel32.dll", "GetVersion", {}) & 0xFFFFFFFF) == ((19045u << 16) | 10u));
    g.Fill(kBuf, 512, 0xAA);
    g.ex.WriteU32(kBuf, 276);
    assert(g.Call("kernel32.dll", "GetVersionExW", {kBuf}) == 1);
    assert(g.R32(kBuf + 4) == 10 && g.R32(kBuf + 12) == 19045 && g.R32(kBuf + 16) == 2 && g.R16(kBuf + 20) == 0 && g.R8(kBuf + 276) == 0xAA);
    g.ex.WriteU32(kBuf, 284);
    assert(g.Call("kernel32.dll", "GetVersionExW", {kBuf}) == 1);
    assert(g.R16(kBuf + 280) == 0x100 && g.R8(kBuf + 282) == 1);
    g.ex.WriteU32(kBuf, 100);
    assert(g.Call("kernel32.dll", "GetVersionExW", {kBuf}) == 0 && g.Err() == 122);
    g.Fill(kBuf, 512, 0xAA);
    g.ex.WriteU32(kBuf, 148);
    assert(g.Call("kernel32.dll", "GetVersionExA", {kBuf}) == 1);
    assert(g.R32(kBuf + 4) == 10 && g.R32(kBuf + 12) == 19045 && g.R8(kBuf + 20) == 0 && g.R8(kBuf + 147) == 0 && g.R8(kBuf + 148) == 0xAA);
    g.ex.WriteU32(kBuf, 156);
    assert(g.Call("kernel32.dll", "GetVersionExA", {kBuf}) == 1);
    assert(g.R16(kBuf + 152) == 0x100 && g.R8(kBuf + 154) == 1);
    assert(g.Call("kernel32.dll", "GetVersionExA", {0}) == 0 && g.Err() == 87);

    std::puts("[test_x64_osversion] RtlGetVersion, VerSetConditionMask, RtlVerifyVersionInfo, VerifyVersionInfo, GetVersion[Ex] OK.");
    return 0;
}
