// x64 shims: oleaut32.dll BSTR / VARIANT family (heap layout with the byte length at bstr - 4, allocation / realloc / free,
// VariantInit / Clear / Copy / ChangeType) reached both by name and by ordinal, exactly the way AoMRT_s.exe imports them (#2 #6 #7 #8 #9).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_oleaut32.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>

using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace ole = macky::oleaut32;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000, kV1 = kData + 0x100, kV2 = kData + 0x140, kPtr = kData + 0x200, kStr = kData + 0x300;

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
    uint64_t ByName(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("oleaut32.dll", fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t ByOrd(int ord, std::initializer_list<uint64_t> a) { return ByName(("#" + std::to_string(ord)).c_str(), a); }
    void Wide(uint64_t va, const char16_t* s) { size_t n = 0; while (s[n]) ++n; ex.WriteMem(va, s, 2 * (n + 1)); }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    uint64_t R64(uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; }
    uint16_t R16(uint64_t va) { uint16_t v = 0; ex.ReadMem(va, &v, 2); return v; }
    std::u16string Str(uint64_t va, size_t n) { std::u16string s(n, u'\0'); if (n) ex.ReadMem(va, s.data(), 2 * n); return s; }
    bool Live(uint64_t bstr) { return ex.HeapSize(bstr - 4) != ~0ull; }
    void SetBstrVariant(uint64_t v, uint64_t bstr) {
        const uint8_t z[24] = {};
        ex.WriteMem(v, z, 24);
        const uint16_t vt = ole::kVtBstr;
        ex.WriteMem(v, &vt, 2);
        ex.WriteU64(v + 8, bstr);
    }
};

} // namespace

int main() {
    Guest g;

    // ---- BSTR layout: byte length at bstr - 4, UTF-16 data, NUL terminator not counted ----------------------------------
    g.Wide(kStr, u"Hello");
    const uint64_t b = g.ByName("SysAllocString", {kStr});
    assert(b && g.Live(b));
    assert(g.R32(b - 4) == 10);                       // bytes, not characters
    assert(g.Str(b, 5) == u"Hello" && g.R16(b + 10) == 0);
    assert(g.ByName("SysStringLen", {b}) == 5 && g.ByName("SysStringByteLen", {b}) == 10);
    assert(g.ByOrd(7, {b}) == 5 && g.ByOrd(149, {b}) == 10);   // same through the ordinals
    assert(g.ByName("SysStringLen", {0}) == 0 && g.ByOrd(149, {0}) == 0);
    assert(g.ByName("SysAllocString", {0}) == 0 && g.ByOrd(2, {0}) == 0);
    const uint64_t be = g.ByOrd(2, {kStr});             // by ordinal (#2), as AoM does
    assert(be && be != b && g.Str(be, 5) == u"Hello");

    // empty string is a real BSTR
    g.Wide(kStr + 0x40, u"");
    const uint64_t e0 = g.ByName("SysAllocString", {kStr + 0x40});
    assert(e0 && g.R32(e0 - 4) == 0 && g.R16(e0) == 0 && g.ByName("SysStringLen", {e0}) == 0);
    g.ByName("SysFreeString", {e0});
    assert(!g.Live(e0));

    // ---- SysAllocStringLen / ByteLen ----------------------------------------------------------------------------------
    const uint64_t l3 = g.ByName("SysAllocStringLen", {kStr, 3});
    assert(g.R32(l3 - 4) == 6 && g.Str(l3, 3) == u"Hel" && g.R16(l3 + 6) == 0 && g.ByName("SysStringLen", {l3}) == 3);
    const uint64_t lz = g.ByOrd(4, {0, 4});             // NULL source: zero-filled
    assert(lz && g.R32(lz - 4) == 8 && g.R64(lz) == 0);
    const uint64_t l0 = g.ByName("SysAllocStringLen", {0, 0});
    assert(l0 && g.R32(l0 - 4) == 0);
    const uint64_t y5 = g.ByName("SysAllocStringByteLen", {kStr, 5});   // 5 bytes: odd lengths are legal
    assert(y5 && g.R32(y5 - 4) == 5 && g.ByName("SysStringByteLen", {y5}) == 5 && g.ByName("SysStringLen", {y5}) == 2);
    uint8_t chk[5]; g.ex.ReadMem(y5, chk, 5); assert(chk[0] == 'H' && chk[1] == 0 && chk[2] == 'e' && chk[3] == 0 && chk[4] == 'l');
    const uint64_t y0 = g.ByOrd(150, {0, 6});
    assert(y0 && g.R32(y0 - 4) == 6);
    assert(g.ByName("SysAllocStringByteLen", {0, 0xFFFFFFFFull}) == 0); // too large for prefix + terminator

    // ---- SysFreeString: NULL no-op, real free, bogus pointer ignored ------------------------------------------------------
    g.ByName("SysFreeString", {0});
    g.ByOrd(6, {0});
    g.ByOrd(6, {be});
    assert(!g.Live(be));
    g.ByName("SysFreeString", {kStr});                  // not a heap block: ignored, no crash
    assert(g.Live(b));

    // ---- SysReAllocString / Len ------------------------------------------------------------------------------------
    g.ex.WriteU64(kPtr, b);
    g.Wide(kStr + 0x80, u"World!!");
    assert(g.ByName("SysReAllocString", {kPtr, kStr + 0x80}) == 1);
    const uint64_t r1 = g.R64(kPtr);
    assert(r1 && g.Str(r1, 7) == u"World!!" && g.R32(r1 - 4) == 14 && g.R16(r1 + 14) == 0 && !g.Live(b) == (r1 != b));
    assert(g.ByOrd(5, {kPtr, r1, 3}) == 1);            // psz aliases the old string: copy before free
    const uint64_t r2 = g.R64(kPtr);
    assert(g.Str(r2, 3) == u"Wor" && g.R32(r2 - 4) == 6);
    assert(g.ByName("SysReAllocStringLen", {kPtr, 0, 2}) == 1);   // NULL psz keeps the old prefix
    assert(g.Str(g.R64(kPtr), 2) == u"Wo" && g.R32(g.R64(kPtr) - 4) == 4);
    g.ex.WriteU64(kPtr, 0);                             // a NULL BSTR can be grown
    assert(g.ByOrd(3, {kPtr, kStr}) == 1 && g.Str(g.R64(kPtr), 5) == u"Hello");
    assert(g.ByName("SysReAllocString", {0, kStr}) == 0);
    g.ByName("SysFreeString", {g.R64(kPtr)});

    // ---- VariantInit -------------------------------------------------------------------------------------------------
    g.ByName("VariantInit", {0});                       // NULL: nothing
    g.ex.WriteU32(kV1, 0xFFFF0008); g.ex.WriteU64(kV1 + 8, 0x1122334455667788ull);
    g.ByOrd(8, {kV1});                                  // #8: the AoM wall
    assert(g.R16(kV1) == ole::kVtEmpty && g.R16(kV1 + 2) == 0xFFFF && g.R64(kV1 + 8) == 0x1122334455667788ull);

    // ---- VariantClear -----------------------------------------------------------------------------------------------
    assert(static_cast<uint32_t>(g.ByName("VariantClear", {0})) == ole::kEInvalidArg);
    assert(static_cast<uint32_t>(g.ByOrd(9, {0})) == ole::kEInvalidArg);
    const uint64_t vb = g.ByName("SysAllocString", {kStr});
    g.SetBstrVariant(kV1, vb);
    assert(g.Live(vb));
    assert(static_cast<uint32_t>(g.ByOrd(9, {kV1})) == 0);
    assert(!g.Live(vb) && g.R16(kV1) == ole::kVtEmpty);
    assert(g.ByName("VariantClear", {kV1}) == 0);       // already empty
    g.ex.WriteMem(kV1, "\x03\x00", 2); g.ex.WriteU64(kV1 + 8, 42);   // VT_I4
    assert(g.ByName("VariantClear", {kV1}) == 0 && g.R16(kV1) == 0);
    const uint64_t vr = g.ByName("SysAllocString", {kStr});          // BYREF does not own its pointee
    g.SetBstrVariant(kV1, vr); const uint16_t byref = ole::kVtBstr | ole::kVtByref; g.ex.WriteMem(kV1, &byref, 2);
    assert(g.ByName("VariantClear", {kV1}) == 0 && g.Live(vr));
    g.ByName("SysFreeString", {vr});
    const uint16_t bad = 0x1234; g.ex.WriteMem(kV1, &bad, 2);
    assert(static_cast<uint32_t>(g.ByName("VariantClear", {kV1})) == ole::kDispEBadVarType && g.R16(kV1) == 0x1234);

    // ---- VariantCopy: the BSTR is duplicated, never shared ------------------------------------------------------------
    const uint64_t s1 = g.ByName("SysAllocString", {kStr});
    g.SetBstrVariant(kV1, s1);
    g.ex.WriteMem(kV2, "\x03\x00", 2);
    assert(g.ByOrd(10, {kV2, kV1}) == 0);
    const uint64_t s2 = g.R64(kV2 + 8);
    assert(g.R16(kV2) == ole::kVtBstr && s2 && s2 != s1 && g.Str(s2, 5) == u"Hello" && g.R32(s2 - 4) == 10);
    assert(g.R64(kV1 + 8) == s1);
    g.ByName("VariantClear", {kV1});                    // source freed: the copy survives intact
    assert(!g.Live(s1) && g.Live(s2) && g.Str(s2, 5) == u"Hello");
    const uint64_t s3 = g.ByName("SysAllocString", {kStr + 0x80});   // copying over a BSTR frees the old destination
    g.SetBstrVariant(kV1, s3);
    assert(g.ByName("VariantCopy", {kV2, kV1}) == 0);
    assert(!g.Live(s2) && g.Str(g.R64(kV2 + 8), 7) == u"World!!");
    assert(g.ByName("VariantCopy", {kV2, kV2}) == 0 && g.Live(g.R64(kV2 + 8)));   // self copy: untouched
    g.ByName("VariantClear", {kV1}); g.ByName("VariantClear", {kV2});
    g.ex.WriteMem(kV1, "\x05\x00", 2); g.ex.WriteU64(kV1 + 8, 0x4009000000000000ull);   // VT_R8 scalar: all 24 bytes
    g.ex.WriteU32(kV1 + 16, 0xCAFEBABE);
    assert(g.ByName("VariantCopy", {kV2, kV1}) == 0 && g.R16(kV2) == ole::kVtR8 && g.R64(kV2 + 8) == 0x4009000000000000ull && g.R32(kV2 + 16) == 0xCAFEBABE);
    assert(static_cast<uint32_t>(g.ByName("VariantCopy", {0, kV1})) == ole::kEInvalidArg);
    g.ex.WriteMem(kV1, &bad, 2);
    assert(static_cast<uint32_t>(g.ByName("VariantCopy", {kV2, kV1})) == ole::kDispEBadVarType);

    // ---- VariantChangeType ------------------------------------------------------------------------------------------
    g.ex.WriteMem(kV1, "\x03\x00", 2); g.ex.WriteU64(kV1 + 8, 123);                      // I4 123 -> BSTR "123"
    assert(g.ByOrd(12, {kV2, kV1, 0, ole::kVtBstr}) == 0 && g.R16(kV2) == ole::kVtBstr);
    const uint64_t t = g.R64(kV2 + 8);
    assert(g.Str(t, 3) == u"123" && g.R32(t - 4) == 6);
    assert(g.ByName("VariantChangeType", {kV1, kV2, 0, ole::kVtI2}) == 0);                // BSTR "123" -> I2, in place
    assert(g.R16(kV1) == ole::kVtI2 && g.R16(kV1 + 8) == 123);
    assert(g.ByName("VariantChangeType", {kV1, kV1, 0, ole::kVtR8}) == 0 && g.R16(kV1) == ole::kVtR8);
    double d; g.ex.ReadMem(kV1 + 8, &d, 8); assert(d == 123.0);
    g.ex.WriteU64(kV1 + 8, 0x4004000000000000ull);                                          // 2.5 -> I4 rounds to even (2)
    assert(g.ByName("VariantChangeType", {kV1, kV1, 0, ole::kVtI4}) == 0 && g.R32(kV1 + 8) == 2);
    g.ex.WriteMem(kV1, "\x03\x00", 2); g.ex.WriteU64(kV1 + 8, 300);
    assert(static_cast<uint32_t>(g.ByName("VariantChangeType", {kV2, kV1, 0, ole::kVtUi1})) == ole::kDispEOverflow);
    assert(static_cast<uint32_t>(g.ByName("VariantChangeType", {kV2, kV1, 0, ole::kVtNull})) == ole::kDispETypeMismatch);
    g.ByName("VariantClear", {kV2});
    const uint64_t junk = g.ByName("SysAllocString", {kStr});
    g.SetBstrVariant(kV1, junk);                                                           // "Hello" is not a number
    assert(static_cast<uint32_t>(g.ByName("VariantChangeType", {kV2, kV1, 0, ole::kVtI4})) == ole::kDispETypeMismatch);
    assert(g.ByName("VariantChangeType", {kV2, kV1, 0, ole::kVtBstr}) == 0 && g.Str(g.R64(kV2 + 8), 5) == u"Hello"); // same type: copy
    g.ByName("VariantClear", {kV1}); g.ByName("VariantClear", {kV2});

    std::printf("test_x64_oleaut32: OK\n");
    return 0;
}
