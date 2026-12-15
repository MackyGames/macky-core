// x64 shims: api-ms-win-crt-convert-l1-1-0 (strtol/wcstol family with 32-bit long, strtod/wcstod/strtof/_wtof in XMM0,
// atoi family, _itoa/_itow family).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using macky::X64HybridExecutor;
using macky::X64StopReason;

namespace {

constexpr const char* kDll = "api-ms-win-crt-convert-l1-1-0.dll";
constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kS = kData + 0x000, kEnd = kData + 0x800, kBuf = kData + 0x900;

struct Guest {
    X64HybridExecutor ex;
    Guest() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::RegisterX64CrtAndKernelBaseShims(ex, macky::X64CrtShimConfig{});
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t C(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(kDll, fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    double Xmm0() { double d; std::memcpy(&d, ex.Cpu().ymm[0], 8); return d; }
    float Xmm0f() { float f; std::memcpy(&f, ex.Cpu().ymm[0], 4); return f; }
    uint32_t Errno() {
        const uint64_t p = ex.CallGuest(ex.AddImportTrampoline("api-ms-win-crt-runtime-l1-1-0.dll", "_errno"), {});
        uint32_t v = 0;
        ex.ReadU32(p, v);
        return v;
    }
    void SetErrno(uint32_t v) { ex.WriteU32(ex.CallGuest(ex.AddImportTrampoline("api-ms-win-crt-runtime-l1-1-0.dll", "_errno"), {}), v); }
    void PutA(uint64_t va, const std::string& s) { assert(ex.WriteMem(va, s.c_str(), s.size() + 1)); }
    void PutW(uint64_t va, const std::string& s) {
        std::vector<uint16_t> w;
        for (unsigned char c : s) w.push_back(c);
        w.push_back(0);
        assert(ex.WriteMem(va, w.data(), w.size() * 2));
    }
    std::string AStr(uint64_t va) { return ex.ReadCString(va, 256); }
    std::string WStr(uint64_t va) {
        std::string s;
        for (;; va += 2) { uint16_t c = 0; ex.ReadMem(va, &c, 2); if (!c) return s; s.push_back(static_cast<char>(c)); }
    }
    uint64_t R64(uint64_t va) { uint64_t v = 0; ex.ReadU64(va, v); return v; }

    // Narrow / wide call: string at kS, endptr slot at kEnd. Returns rax; errno cleared first.
    uint64_t Int(const char* fn, bool wide, const std::string& s, int base) {
        wide ? PutW(kS, s) : PutA(kS, s);
        ex.WriteU64(kEnd, 0xDEAD);
        SetErrno(0);
        return C(fn, {kS, kEnd, static_cast<uint64_t>(static_cast<int64_t>(base))});
    }
    uint64_t EndOff(bool wide) { return (R64(kEnd) - kS) / (wide ? 2 : 1); }
};

int32_t I32(uint64_t r) { return static_cast<int32_t>(static_cast<uint32_t>(r)); }
uint32_t U32(uint64_t r) { return static_cast<uint32_t>(r); }

} // namespace

int main() {
    Guest g;
    const int kERange = 34, kEInval = 22;

    for (int wide = 0; wide < 2; ++wide) {
        const char* sl = wide ? "wcstol" : "strtol";
        const char* sul = wide ? "wcstoul" : "strtoul";
        const char* sll = wide ? "wcstoll" : "strtoll";
        const char* sull = wide ? "wcstoull" : "strtoull";
        const char* i64 = wide ? "_wcstoi64" : "_strtoi64";
        const char* u64 = wide ? "_wcstoui64" : "_strtoui64";

        // ---- strtol: bases 0/10/16, whitespace, sign, exact endptr ----
        assert(I32(g.Int(sl, wide, "  42abc", 10)) == 42 && g.EndOff(wide) == 4 && g.Errno() == 0);
        assert(I32(g.Int(sl, wide, "-17", 10)) == -17 && g.EndOff(wide) == 3);
        assert(I32(g.Int(sl, wide, "+8", 10)) == 8);
        assert(I32(g.Int(sl, wide, "0x1F", 0)) == 31 && g.EndOff(wide) == 4);
        assert(I32(g.Int(sl, wide, "0X1f", 16)) == 31);
        assert(I32(g.Int(sl, wide, "ff", 16)) == 255);
        assert(I32(g.Int(sl, wide, "017", 0)) == 15 && g.EndOff(wide) == 3);
        assert(I32(g.Int(sl, wide, "09", 0)) == 0 && g.EndOff(wide) == 1); // octal stops at '9'
        assert(I32(g.Int(sl, wide, "101", 2)) == 5);
        assert(I32(g.Int(sl, wide, "zz", 36)) == 35 * 36 + 35);
        assert(I32(g.Int(sl, wide, "123", 0)) == 123);
        assert(I32(g.Int(sl, wide, "abc", 10)) == 0 && g.EndOff(wide) == 0 && g.Errno() == 0); // no digits: endptr = nptr
        assert(I32(g.Int(sl, wide, "   ", 10)) == 0 && g.EndOff(wide) == 0);
        assert(I32(g.Int(sl, wide, "0xg", 16)) == 0 && g.EndOff(wide) == 0);

        // ---- LLP64: long is 32 bits ----
        assert(I32(g.Int(sl, wide, "2147483647", 10)) == INT32_MAX && g.Errno() == 0);
        assert(I32(g.Int(sl, wide, "2147483648", 10)) == INT32_MAX && g.Errno() == kERange && g.EndOff(wide) == 10);
        assert(I32(g.Int(sl, wide, "-2147483648", 10)) == INT32_MIN && g.Errno() == 0);
        assert(I32(g.Int(sl, wide, "-2147483649", 10)) == INT32_MIN && g.Errno() == kERange);
        assert(I32(g.Int(sl, wide, "99999999999999999999999", 10)) == INT32_MAX && g.Errno() == kERange && g.EndOff(wide) == 23);
        assert(I32(g.Int(sl, wide, "0x80000000", 16)) == INT32_MAX && g.Errno() == kERange);
        assert(g.Errno() == kERange);

        // ---- strtoul: ULONG_MAX is 0xFFFFFFFF ----
        assert(U32(g.Int(sul, wide, "4294967295", 10)) == 0xFFFFFFFFu && g.Errno() == 0);
        assert(U32(g.Int(sul, wide, "4294967296", 10)) == 0xFFFFFFFFu && g.Errno() == kERange);
        assert(U32(g.Int(sul, wide, "-1", 10)) == 0xFFFFFFFFu && g.Errno() == 0); // negation modulo 2^32
        assert(U32(g.Int(sul, wide, "0xDEADBEEF", 0)) == 0xDEADBEEFu && g.Errno() == 0);
        assert(U32(g.Int(sul, wide, "18446744073709551615", 10)) == 0xFFFFFFFFu && g.Errno() == kERange);
        assert((g.Int(sul, wide, "12", 10) >> 32) == 0); // zero-extended

        // ---- 64-bit ----
        assert(g.Int(sll, wide, "9223372036854775807", 10) == 0x7FFFFFFFFFFFFFFFull && g.Errno() == 0);
        assert(g.Int(sll, wide, "9223372036854775808", 10) == 0x7FFFFFFFFFFFFFFFull && g.Errno() == kERange);
        assert(g.Int(sll, wide, "-9223372036854775808", 10) == 0x8000000000000000ull && g.Errno() == 0);
        assert(g.Int(sll, wide, "-9223372036854775809", 10) == 0x8000000000000000ull && g.Errno() == kERange);
        assert(g.Int(sll, wide, "4294967296", 10) == 0x100000000ull);
        assert(g.Int(sull, wide, "18446744073709551615", 10) == ~0ull && g.Errno() == 0);
        assert(g.Int(sull, wide, "18446744073709551616", 10) == ~0ull && g.Errno() == kERange);
        assert(g.Int(sull, wide, "-1", 10) == ~0ull && g.Errno() == 0);
        assert(g.Int(sull, wide, "0xFFFFFFFFFF", 16) == 0xFFFFFFFFFFull);
        assert(g.Int(i64, wide, "-5000000000", 10) == static_cast<uint64_t>(-5000000000ll) && g.EndOff(wide) == 11);
        assert(g.Int(u64, wide, "5000000000zz", 10) == 5000000000ull && g.EndOff(wide) == 10);

        // ---- invalid base: EINVAL, endptr = nptr, 0 ----
        assert(g.Int(sl, wide, "123", 1) == 0 && g.Errno() == kEInval && g.EndOff(wide) == 0);
        assert(g.Int(sl, wide, "123", 37) == 0 && g.Errno() == kEInval);
        assert(g.Int(sl, wide, "123", -1) == 0 && g.Errno() == kEInval);
        // endptr optional
        g.PutA(kS, "77");
        assert(I32(g.C("strtol", {kS, 0, 10})) == 77);
    }
    // _l forms ignore the locale argument
    g.PutA(kS, "0x10");
    assert(I32(g.C("_strtol_l", {kS, kEnd, 16, 0})) == 16);
    g.PutW(kS, "-9");
    assert(I32(g.C("_wcstol_l", {kS, kEnd, 10, 0})) == -9);
    // wide endptr is a wchar_t* (2 bytes per unit)
    g.PutW(kS, "12 34");
    g.C("wcstol", {kS, kEnd, 10});
    assert(g.R64(kEnd) == kS + 4);

    // ---- floating point in XMM0 ----
    for (int wide = 0; wide < 2; ++wide) {
        auto put = [&](const std::string& s) { wide ? g.PutW(kS, s) : g.PutA(kS, s); };
        const char* d = wide ? "wcstod" : "strtold";
        put("3.25xyz");
        g.ex.WriteU64(kEnd, 0);
        g.SetErrno(0);
        g.C(d, {kS, kEnd});
        assert(g.Xmm0() == 3.25 && g.EndOff(wide) == 4 && g.Errno() == 0);
        put("  -1.5e3 rest");
        g.C(d, {kS, kEnd});
        assert(g.Xmm0() == -1500.0 && g.EndOff(wide) == 8);
        put("0x1p4");
        g.C(d, {kS, kEnd});
        assert(g.Xmm0() == 16.0 && g.EndOff(wide) == 5);
        put("abc");
        g.C(d, {kS, kEnd});
        assert(g.Xmm0() == 0.0 && g.EndOff(wide) == 0);
        put("1e999");
        g.SetErrno(0);
        g.C(d, {kS, kEnd});
        assert(g.Xmm0() > 1e308 && g.Errno() == kERange && g.EndOff(wide) == 5);
        put("1e-999");
        g.SetErrno(0);
        g.C(d, {kS, kEnd});
        assert(g.Xmm0() == 0.0 && g.Errno() == kERange);
        put("inf");
        g.C(d, {kS, kEnd});
        assert(g.Xmm0() > 1e308 && g.EndOff(wide) == 3);

        const char* f = wide ? "wcstof" : "strtof";
        put("2.5q");
        g.SetErrno(0);
        g.C(f, {kS, kEnd});
        assert(g.Xmm0f() == 2.5f && g.EndOff(wide) == 3 && g.Errno() == 0);
        put("1e50");
        g.SetErrno(0);
        g.C(f, {kS, kEnd});
        assert(g.Xmm0f() > 1e38f && g.Errno() == kERange); // float overflow even though a double would hold it
    }
    g.PutW(kS, "  -0.125");
    g.C("_wtof", {kS});
    assert(g.Xmm0() == -0.125);
    g.PutW(kS, "1e400");
    g.SetErrno(0);
    g.C("_wtof", {kS});
    assert(g.Xmm0() > 1e308 && g.Errno() == kERange);

    // ---- atoi family ----
    g.PutA(kS, " -123x");
    assert(I32(g.C("atoi", {kS})) == -123);
    g.PutA(kS, "3000000000");
    g.SetErrno(0);
    assert(I32(g.C("atol", {kS})) == INT32_MAX && g.Errno() == kERange); // long is 32 bits
    assert(g.C("atoll", {kS}) == 3000000000ull);
    assert(g.C("_atoi64", {kS}) == 3000000000ull);
    g.PutW(kS, "-7 ");
    assert(I32(g.C("_wtoi", {kS})) == -7);
    assert(I32(g.C("_wtol", {kS})) == -7);
    assert(g.C("_wtoll", {kS}) == static_cast<uint64_t>(-7ll));
    g.PutW(kS, "-9000000000");
    assert(g.C("_wtoi64", {kS}) == static_cast<uint64_t>(-9000000000ll));
    assert(I32(g.C("_wtol", {kS})) == INT32_MIN);
    g.PutA(kS, "x");
    assert(g.C("atoi", {kS}) == 0);
    g.SetErrno(0);
    assert(g.C("atoi", {0}) == 0 && g.Errno() == kEInval);

    // ---- integer -> string ----
    auto clear = [&] { std::vector<uint8_t> z(64, 0x7E); g.ex.WriteMem(kBuf, z.data(), z.size()); };
    clear();
    assert(g.C("_itoa_s", {static_cast<uint64_t>(static_cast<uint32_t>(-1234)), kBuf, 16, 10}) == 0 && g.AStr(kBuf) == "-1234");
    assert(g.C("_itoa_s", {0, kBuf, 16, 10}) == 0 && g.AStr(kBuf) == "0");
    assert(g.C("_itoa_s", {255, kBuf, 16, 16}) == 0 && g.AStr(kBuf) == "ff");
    assert(g.C("_itoa_s", {static_cast<uint64_t>(static_cast<uint32_t>(-1)), kBuf, 16, 16}) == 0 && g.AStr(kBuf) == "ffffffff"); // radix 16 is unsigned
    assert(g.C("_itoa_s", {5, kBuf, 16, 2}) == 0 && g.AStr(kBuf) == "101");
    assert(g.C("_itoa_s", {35, kBuf, 16, 36}) == 0 && g.AStr(kBuf) == "z");
    clear();
    g.SetErrno(0);
    assert(g.C("_itoa_s", {12345, kBuf, 5, 10}) == static_cast<uint64_t>(kERange) && g.AStr(kBuf).empty() && g.Errno() == kERange);
    assert(g.C("_itoa_s", {12345, kBuf, 6, 10}) == 0 && g.AStr(kBuf) == "12345");
    g.SetErrno(0);
    assert(g.C("_itoa_s", {1, kBuf, 16, 1}) == static_cast<uint64_t>(kEInval) && g.Errno() == kEInval && g.AStr(kBuf).empty());
    assert(g.C("_itoa_s", {1, kBuf, 16, 37}) == static_cast<uint64_t>(kEInval));
    assert(g.C("_itoa_s", {1, 0, 16, 10}) == static_cast<uint64_t>(kEInval));
    assert(g.C("_itoa_s", {1, kBuf, 0, 10}) == static_cast<uint64_t>(kEInval));

    assert(g.C("_i64toa_s", {static_cast<uint64_t>(-5000000000ll), kBuf, 32, 10}) == 0 && g.AStr(kBuf) == "-5000000000");
    assert(g.C("_i64toa_s", {~0ull, kBuf, 32, 16}) == 0 && g.AStr(kBuf) == "ffffffffffffffff");
    assert(g.C("_i64toa_s", {0x8000000000000000ull, kBuf, 32, 10}) == 0 && g.AStr(kBuf) == "-9223372036854775808");
    assert(g.C("_ui64toa_s", {~0ull, kBuf, 32, 10}) == 0 && g.AStr(kBuf) == "18446744073709551615");
    assert(g.C("_ui64toa_s", {~0ull, kBuf, 20, 10}) == static_cast<uint64_t>(kERange)); // 20 digits + NUL = 21
    assert(g.C("_ltoa_s", {static_cast<uint64_t>(static_cast<uint32_t>(INT32_MIN)), kBuf, 16, 10}) == 0 && g.AStr(kBuf) == "-2147483648");
    assert(g.C("_ultoa_s", {0xFFFFFFFFull, kBuf, 16, 10}) == 0 && g.AStr(kBuf) == "4294967295");
    assert(g.C("_ultoa_s", {0xFFFFFFFFull, kBuf, 16, 10}) == 0);

    // wide
    assert(g.C("_itow_s", {static_cast<uint64_t>(static_cast<uint32_t>(-42)), kBuf, 16, 10}) == 0 && g.WStr(kBuf) == "-42");
    assert(g.C("_i64tow_s", {static_cast<uint64_t>(-5000000000ll), kBuf, 32, 10}) == 0 && g.WStr(kBuf) == "-5000000000");
    assert(g.C("_ui64tow_s", {255, kBuf, 8, 16}) == 0 && g.WStr(kBuf) == "ff");
    assert(g.C("_ltow_s", {7, kBuf, 2, 10}) == 0 && g.WStr(kBuf) == "7");
    assert(g.C("_ultow_s", {77, kBuf, 2, 10}) == static_cast<uint64_t>(kERange) && g.WStr(kBuf).empty()); // 2 units: "77" + NUL needs 3

    // unchecked forms return the buffer
    assert(g.C("_itoa", {99, kBuf, 10}) == kBuf && g.AStr(kBuf) == "99");
    assert(g.C("_ltoa", {static_cast<uint64_t>(static_cast<uint32_t>(-3)), kBuf, 10}) == kBuf && g.AStr(kBuf) == "-3");
    assert(g.C("_ultoa", {0xFFFFFFFFull, kBuf, 16}) == kBuf && g.AStr(kBuf) == "ffffffff");
    assert(g.C("_i64toa", {static_cast<uint64_t>(-1), kBuf, 10}) == kBuf && g.AStr(kBuf) == "-1");
    assert(g.C("_ui64toa", {1ull << 40, kBuf, 16}) == kBuf && g.AStr(kBuf) == "10000000000");
    assert(g.C("_itow", {123, kBuf, 10}) == kBuf && g.WStr(kBuf) == "123");
    assert(g.C("_i64tow", {static_cast<uint64_t>(-8), kBuf, 10}) == kBuf && g.WStr(kBuf) == "-8");
    assert(g.C("_itoa", {1, kBuf, 99}) == 0); // bad radix -> NULL

    std::puts("test_x64_crt_convert: ok");
    return 0;
}
