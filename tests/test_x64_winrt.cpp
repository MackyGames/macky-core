// x64 shims: WinRT HSTRING family and activation (api-ms-win-core-winrt-string / winrt / combase).

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_com.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_winrt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>

using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace com = macky::com;
namespace winrt = macky::winrt;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;
constexpr uint64_t kSrc = kData + 0x100, kHdr = kData + 0x400, kHdr2 = kData + 0x440, kOut = kData + 0x500, kOut2 = kData + 0x540,
                   kLen = kData + 0x580, kGuid = kData + 0x600;
constexpr const char* kStr = "api-ms-win-core-winrt-string-l1-1-0.dll";
constexpr const char* kRo = "api-ms-win-core-winrt-l1-1-0.dll";
constexpr uint32_t S_OK = 0, S_FALSE = 1;

struct Guest {
    X64HybridExecutor ex;
    Guest() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg); // registers the winrt family too
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t Call(const char* dll, const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint32_t S(const char* fn, std::initializer_list<uint64_t> a) { return static_cast<uint32_t>(Call(kStr, fn, a)); }
    uint32_t Ro(const char* fn, std::initializer_list<uint64_t> a) { return static_cast<uint32_t>(Call(kRo, fn, a)); }
    uint64_t R64(uint64_t va) { uint64_t v = ~0ull; ex.ReadU64(va, v); return v; }
    uint32_t R32(uint64_t va) { uint32_t v = ~0u; ex.ReadU32(va, v); return v; }
    void PutWide(uint64_t va, const std::u16string& s) {
        std::u16string z = s;
        z.push_back(u'\0');
        ex.WriteMem(va, z.data(), z.size() * 2);
    }
    std::u16string GetWide(uint64_t va, size_t n) {
        std::u16string s(n, u'\0');
        if (n) ex.ReadMem(va, s.data(), n * 2);
        return s;
    }
    // text of an HSTRING through the public API
    std::u16string Text(uint64_t h) {
        const uint64_t p = Call(kStr, "WindowsGetStringRawBuffer", {h, kLen});
        return GetWide(p, R32(kLen));
    }
    uint64_t Create(const std::u16string& s) {
        PutWide(kSrc, s);
        assert(S("WindowsCreateString", {kSrc, static_cast<uint64_t>(s.size()), kOut}) == S_OK);
        return R64(kOut);
    }
};

} // namespace

int main() {
    Guest G;

    // ---- WindowsCreateString -------------------------------------------------------------------------------------------
    G.PutWide(kSrc, u"Hello");
    assert(G.S("WindowsCreateString", {kSrc, 5, 0}) == com::kEInvalidArg);              // NULL out
    G.ex.WriteU64(kOut, 0x1234);
    assert(G.S("WindowsCreateString", {kSrc, 0, kOut}) == S_OK && G.R64(kOut) == 0);   // empty is NULL
    G.ex.WriteU64(kOut, 0x1234);
    assert(G.S("WindowsCreateString", {0, 0, kOut}) == S_OK && G.R64(kOut) == 0);      // NULL source with length 0 is fine
    assert(G.S("WindowsCreateString", {0, 3, kOut}) == com::kEPointer);                // NULL source with data
    assert(G.S("WindowsCreateString", {kSrc, 5, kOut}) == S_OK);
    const uint64_t h1 = G.R64(kOut);
    assert(h1 != 0);
    assert(G.Text(h1) == u"Hello" && G.R32(kLen) == 5);
    assert(G.Call(kStr, "WindowsGetStringLen", {h1}) == 5);
    // the buffer is a copy, NUL-terminated, and not the source
    const uint64_t buf1 = G.Call(kStr, "WindowsGetStringRawBuffer", {h1, 0});
    assert(buf1 != kSrc && G.GetWide(buf1 + 10, 1) == std::u16string(1, u'\0'));
    G.PutWide(kSrc, u"XXXXX");
    assert(G.Text(h1) == u"Hello");
    assert(G.Call(kStr, "WindowsIsStringEmpty", {h1}) == 0);
    assert(G.S("WindowsDeleteString", {h1}) == S_OK);

    // ---- NULL string: raw buffer is a non-null L"" --------------------------------------------------------------------
    G.ex.WriteU32(kLen, 99);
    const uint64_t empty = G.Call(kStr, "WindowsGetStringRawBuffer", {0, kLen});
    assert(empty != 0 && G.R32(kLen) == 0 && G.GetWide(empty, 1) == std::u16string(1, u'\0'));
    assert(G.Call(kStr, "WindowsGetStringRawBuffer", {0, 0}) == empty);               // length pointer is optional
    assert(G.Call(kStr, "WindowsGetStringLen", {0}) == 0);
    assert(G.Call(kStr, "WindowsIsStringEmpty", {0}) == 1);
    assert(G.S("WindowsDeleteString", {0}) == S_OK);

    // ---- WindowsCreateStringReference (fast-pass) ---------------------------------------------------------------------
    G.PutWide(kSrc, u"Windows.Foo.Bar");
    assert(G.S("WindowsCreateStringReference", {kSrc, 15, 0, kOut}) == com::kEInvalidArg);   // header required
    assert(G.S("WindowsCreateStringReference", {kSrc, 15, kHdr, 0}) == com::kEInvalidArg);   // out required
    assert(G.S("WindowsCreateStringReference", {0, 15, kHdr, kOut}) == com::kEPointer);
    G.ex.WriteU64(kOut, 0x1234);
    assert(G.S("WindowsCreateStringReference", {0, 0, kHdr, kOut}) == S_OK && G.R64(kOut) == 0); // length 0 -> NULL
    assert(G.S("WindowsCreateStringReference", {kSrc, 14, kHdr, kOut}) == com::kEInvalidArg);  // src[14] is not NUL
    assert(G.S("WindowsCreateStringReference", {kSrc, 15, kHdr, kOut}) == S_OK);
    assert(G.R64(kOut) == kHdr);                                                      // the handle is the header
    assert(G.R32(kHdr) == winrt::kHstringReferenceFlag && G.R32(kHdr + 4) == 15 && G.R32(kHdr + 8) == 1 && G.R64(kHdr + 16) == kSrc);
    assert(G.Text(kHdr) == u"Windows.Foo.Bar");
    assert(G.Call(kStr, "WindowsGetStringRawBuffer", {kHdr, 0}) == kSrc);            // no copy
    assert(G.S("WindowsDeleteString", {kHdr}) == S_OK);                              // no-op for fast-pass
    assert(G.Text(kHdr) == u"Windows.Foo.Bar");

    // ---- WindowsDuplicateString ---------------------------------------------------------------------------------------
    assert(G.S("WindowsDuplicateString", {kHdr, 0}) == com::kEInvalidArg);
    G.ex.WriteU64(kOut2, 0x1234);
    assert(G.S("WindowsDuplicateString", {0, kOut2}) == S_OK && G.R64(kOut2) == 0);
    assert(G.S("WindowsDuplicateString", {kHdr, kOut2}) == S_OK);                    // fast-pass -> heap copy
    const uint64_t dup = G.R64(kOut2);
    assert(dup != 0 && dup != kHdr && G.R32(dup) == 0);
    G.PutWide(kSrc, u"changed.........");
    assert(G.Text(dup) == u"Windows.Foo.Bar");                                       // owns its data
    assert(G.S("WindowsDuplicateString", {dup, kOut2}) == S_OK && G.R64(kOut2) == dup); // heap -> same handle
    assert(G.R32(dup + 8) == 2);                                                     // refcount++
    assert(G.S("WindowsDeleteString", {dup}) == S_OK && G.R32(dup + 8) == 1);
    assert(G.Text(dup) == u"Windows.Foo.Bar");
    assert(G.S("WindowsDeleteString", {dup}) == S_OK);                               // freed

    // ---- HasEmbeddedNull / IsStringEmpty ------------------------------------------------------------------------------
    {
        const char16_t raw[] = {u'a', u'\0', u'b', u'\0'};
        G.ex.WriteMem(kSrc, raw, sizeof raw);
        assert(G.S("WindowsCreateString", {kSrc, 3, kOut}) == S_OK);
        const uint64_t h = G.R64(kOut);
        assert(G.Call(kStr, "WindowsGetStringLen", {h}) == 3);
        assert(G.S("WindowsStringHasEmbeddedNull", {h, 0}) == com::kEInvalidArg);
        assert(G.S("WindowsStringHasEmbeddedNull", {h, kOut2}) == S_OK && G.R32(kOut2) == 1);
        G.S("WindowsDeleteString", {h});
        const uint64_t plain = G.Create(u"plain");
        assert(G.S("WindowsStringHasEmbeddedNull", {plain, kOut2}) == S_OK && G.R32(kOut2) == 0);
        assert(G.S("WindowsStringHasEmbeddedNull", {0, kOut2}) == S_OK && G.R32(kOut2) == 0);
        G.S("WindowsDeleteString", {plain});
    }

    // ---- WindowsCompareStringOrdinal ----------------------------------------------------------------------------------
    {
        const uint64_t a = G.Create(u"abc"), b = G.Create(u"abd"), a2 = G.Create(u"abc"), longer = G.Create(u"abcd");
        auto cmp = [&](uint64_t x, uint64_t y) {
            assert(G.S("WindowsCompareStringOrdinal", {x, y, kOut2}) == S_OK);
            return static_cast<int32_t>(G.R32(kOut2));
        };
        assert(G.S("WindowsCompareStringOrdinal", {a, b, 0}) == com::kEInvalidArg);
        assert(cmp(a, a2) == 0 && cmp(a, b) == -1 && cmp(b, a) == 1);
        assert(cmp(a, longer) == -1 && cmp(longer, a) == 1);
        assert(cmp(0, 0) == 0 && cmp(0, a) == -1 && cmp(a, 0) == 1);
        const uint64_t up = G.Create(u"ABC"); // ordinal: upper case sorts before lower case
        assert(cmp(up, a) == -1);
        for (uint64_t h : {a, b, a2, longer, up}) G.S("WindowsDeleteString", {h});
    }

    // ---- WindowsConcatString ------------------------------------------------------------------------------------------
    {
        const uint64_t a = G.Create(u"Foo."), b = G.Create(u"Bar");
        assert(G.S("WindowsConcatString", {a, b, 0}) == com::kEInvalidArg);
        assert(G.S("WindowsConcatString", {a, b, kOut2}) == S_OK);
        const uint64_t c = G.R64(kOut2);
        assert(c != a && c != b && G.Text(c) == u"Foo.Bar");
        assert(G.S("WindowsConcatString", {0, 0, kOut2}) == S_OK && G.R64(kOut2) == 0);
        assert(G.S("WindowsConcatString", {a, 0, kOut2}) == S_OK && G.R64(kOut2) == a && G.R32(a + 8) == 2); // empty side: same handle
        G.S("WindowsDeleteString", {a});
        assert(G.S("WindowsConcatString", {0, b, kOut2}) == S_OK && G.R64(kOut2) == b);
        G.PutWide(kSrc, u"ref"); // fast-pass operand
        assert(G.S("WindowsCreateStringReference", {kSrc, 3, kHdr, kOut2}) == S_OK);
        assert(G.S("WindowsConcatString", {kHdr, 0, kOut2 + 8}) == S_OK);
        const uint64_t d = G.R64(kOut2 + 8);
        assert(d != kHdr && G.Text(d) == u"ref");                                    // never hands back a reference header
        for (uint64_t h : {a, b, b, c, d}) G.S("WindowsDeleteString", {h});
    }

    // ---- WindowsSubstring / WithSpecifiedLength -----------------------------------------------------------------------
    {
        const uint64_t s = G.Create(u"abcdef");
        assert(G.S("WindowsSubstring", {s, 2, 0}) == com::kEInvalidArg);
        assert(G.S("WindowsSubstring", {s, 7, kOut2}) == winrt::kEBounds);
        assert(G.S("WindowsSubstring", {s, 6, kOut2}) == S_OK && G.R64(kOut2) == 0);  // at the end: empty
        assert(G.S("WindowsSubstring", {s, 2, kOut2}) == S_OK && G.Text(G.R64(kOut2)) == u"cdef");
        G.S("WindowsDeleteString", {G.R64(kOut2)});
        assert(G.S("WindowsSubstring", {s, 0, kOut2}) == S_OK && G.R64(kOut2) == s);  // whole string: refcount++
        G.S("WindowsDeleteString", {s});
        assert(G.S("WindowsSubstringWithSpecifiedLength", {s, 1, 3, kOut2}) == S_OK && G.Text(G.R64(kOut2)) == u"bcd");
        G.S("WindowsDeleteString", {G.R64(kOut2)});
        assert(G.S("WindowsSubstringWithSpecifiedLength", {s, 1, 6, kOut2}) == winrt::kEBounds);
        assert(G.S("WindowsSubstringWithSpecifiedLength", {s, 7, 0, kOut2}) == winrt::kEBounds);
        assert(G.S("WindowsSubstringWithSpecifiedLength", {s, 2, 0, kOut2}) == S_OK && G.R64(kOut2) == 0);
        assert(G.S("WindowsSubstringWithSpecifiedLength", {s, 0, 6, kOut2}) == S_OK && G.R64(kOut2) == s);
        G.S("WindowsDeleteString", {s});
        G.S("WindowsDeleteString", {s});
        assert(G.S("WindowsSubstring", {0, 0, kOut2}) == S_OK && G.R64(kOut2) == 0);   // NULL is the empty string
        assert(G.S("WindowsSubstring", {0, 1, kOut2}) == winrt::kEBounds);
    }

    // ---- Preallocate / Promote / DeleteStringBuffer -------------------------------------------------------------------
    {
        assert(G.S("WindowsPreallocateStringBuffer", {4, 0, kOut2}) == com::kEPointer);
        assert(G.S("WindowsPreallocateStringBuffer", {0, kOut, kOut2}) == S_OK && G.R64(kOut2) == 0 && G.R64(kOut) != 0);
        assert(G.S("WindowsDeleteStringBuffer", {0}) == S_OK);
        assert(G.S("WindowsPromoteStringBuffer", {0, 0, kOut}) == S_OK && G.R64(kOut) == 0);
        assert(G.S("WindowsPreallocateStringBuffer", {5, kOut, kOut2}) == S_OK);
        const uint64_t buf = G.R64(kOut), hb = G.R64(kOut2);
        assert(buf != 0 && hb != 0);
        G.PutWide(buf, u"WinRT");
        assert(G.S("WindowsPromoteStringBuffer", {hb, 6, kOut}) == com::kEInvalidArg);   // longer than allocated
        assert(G.S("WindowsPromoteStringBuffer", {hb, 5, 0}) == com::kEPointer);
        assert(G.S("WindowsPromoteStringBuffer", {hb, 5, kOut}) == S_OK);
        const uint64_t s = G.R64(kOut);
        assert(G.Text(s) == u"WinRT");
        assert(G.S("WindowsDeleteStringBuffer", {s}) == com::kEInvalidArg);               // promoted: no longer a buffer
        assert(G.S("WindowsPromoteStringBuffer", {s, 5, kOut}) == com::kEInvalidArg);
        assert(G.S("WindowsDeleteString", {s}) == S_OK);
        // shorter promote
        assert(G.S("WindowsPreallocateStringBuffer", {8, kOut, kOut2}) == S_OK);
        G.PutWide(G.R64(kOut), u"abc");
        assert(G.S("WindowsPromoteStringBuffer", {G.R64(kOut2), 3, kOut}) == S_OK && G.Text(G.R64(kOut)) == u"abc");
        G.S("WindowsDeleteString", {G.R64(kOut)});
        // delete without promoting
        assert(G.S("WindowsPreallocateStringBuffer", {3, kOut, kOut2}) == S_OK);
        assert(G.S("WindowsDeleteStringBuffer", {G.R64(kOut2)}) == S_OK);
        assert(G.S("WindowsDeleteStringBuffer", {G.R64(kOut2)}) == com::kEInvalidArg);    // already gone
        // promote to length 0 gives the NULL string
        assert(G.S("WindowsPreallocateStringBuffer", {3, kOut, kOut2}) == S_OK);
        assert(G.S("WindowsPromoteStringBuffer", {G.R64(kOut2), 0, kOut}) == S_OK && G.R64(kOut) == 0);
    }

    // ---- the same family under combase.dll ----------------------------------------------------------------------------
    {
        G.PutWide(kSrc, u"cb");
        assert(static_cast<uint32_t>(G.Call("combase.dll", "WindowsCreateString", {kSrc, 2, kOut})) == S_OK);
        assert(G.Text(G.R64(kOut)) == u"cb");
        G.Call("combase.dll", "WindowsDeleteString", {G.R64(kOut)});
    }

    // ---- RoInitialize / RoUninitialize --------------------------------------------------------------------------------
    assert(G.Ro("RoInitialize", {2}) == com::kEInvalidArg);
    assert(G.Ro("RoInitialize", {winrt::kRoInitMultiThreaded}) == S_OK);
    assert(G.Ro("RoInitialize", {winrt::kRoInitMultiThreaded}) == S_FALSE);          // same mode again
    assert(G.Ro("RoInitialize", {winrt::kRoInitSingleThreaded}) == com::kRpcEChangedMode);
    G.Call(kRo, "RoUninitialize", {});
    assert(G.Ro("RoInitialize", {winrt::kRoInitSingleThreaded}) == com::kRpcEChangedMode); // one init still outstanding
    G.Call(kRo, "RoUninitialize", {});
    G.Call(kRo, "RoUninitialize", {});                                                 // extra call: no-op
    assert(G.Ro("RoInitialize", {winrt::kRoInitSingleThreaded}) == S_OK);              // free to change after balance
    G.Call(kRo, "RoUninitialize", {});

    // ---- RoGetActivationFactory / RoActivateInstance ------------------------------------------------------------------
    {
        com::Guid iid{};
        assert(com::ParseGuid(u"{00000035-0000-0000-C000-000000000046}", iid)); // IActivationFactory
        G.ex.WriteMem(kGuid, iid.data(), 16);
        const uint64_t cls = G.Create(u"Windows.System.Profile.AnalyticsInfo");
        G.ex.WriteU64(kOut2, 0x1234);
        assert(G.Ro("RoGetActivationFactory", {cls, kGuid, kOut2}) == com::kRegdbEClassNotReg);
        assert(G.R64(kOut2) == 0);
        assert(G.Ro("RoGetActivationFactory", {cls, kGuid, 0}) == com::kEPointer);
        G.ex.WriteU64(kOut2, 0x1234);
        assert(G.Ro("RoGetActivationFactory", {0, kGuid, kOut2}) == com::kEInvalidArg); // NULL class
        assert(G.R64(kOut2) == 0);
        G.ex.WriteU64(kOut2, 0x1234);
        assert(G.Ro("RoActivateInstance", {cls, kOut2}) == com::kRegdbEClassNotReg);
        assert(G.R64(kOut2) == 0);
        assert(G.Ro("RoActivateInstance", {cls, 0}) == com::kEPointer);
        // fast-pass class ids work the same
        G.PutWide(kSrc, u"Windows.Globalization.Language");
        assert(G.S("WindowsCreateStringReference", {kSrc, 30, kHdr2, kOut}) == S_OK);
        assert(G.Ro("RoGetActivationFactory", {G.R64(kOut), kGuid, kOut2}) == com::kRegdbEClassNotReg);
        G.S("WindowsDeleteString", {cls});
        // siblings
        assert(G.Ro("RoGetAgileReference", {0, kGuid, 0x1000, kOut2}) == winrt::kENotImpl && G.R64(kOut2) == 0);
        assert(G.Ro("RoGetAgileReference", {0, kGuid, 0x1000, 0}) == com::kEPointer);
        const uint64_t msg = G.Create(u"boom");
        assert(G.Ro("RoOriginateError", {0x80004005, msg}) == 1);
        G.PutWide(kSrc, u"wide boom");
        assert(G.Ro("RoOriginateErrorW", {0x80004005, 9, kSrc}) == 1);
        G.S("WindowsDeleteString", {msg});
    }

    // ---- registry level: factories, activators and counters on a bare executor ----------------------------------------
    {
        X64HybridExecutor ex;
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
        auto rg = macky::RegisterX64WinrtShims(ex);
        auto call = [&](const char* fn, std::initializer_list<uint64_t> a) {
            return static_cast<uint32_t>(ex.CallGuest(ex.AddImportTrampoline("combase.dll", fn), a));
        };
        rg->RegisterActivationFactory(u"Test.Factory", [](X64HybridExecutor&, const com::Guid&, uint64_t* obj) -> uint32_t {
            *obj = 0xABCDEF00;
            return S_OK;
        });
        rg->RegisterInstanceActivator(u"Test.Instance", [](X64HybridExecutor&, uint64_t* obj) -> uint32_t {
            *obj = 0x1111;
            return S_OK;
        });
        com::Guid iid{};
        assert(com::ParseGuid(u"{00000035-0000-0000-C000-000000000046}", iid));
        ex.WriteMem(kGuid, iid.data(), 16);
        auto mk = [&](const std::u16string& s, uint64_t hdr) {
            std::u16string z = s;
            z.push_back(u'\0');
            ex.WriteMem(kSrc, z.data(), z.size() * 2);
            assert(call("WindowsCreateStringReference", {kSrc, s.size(), hdr, kOut}) == S_OK);
            return hdr;
        };
        assert(call("RoGetActivationFactory", {mk(u"Test.Factory", kHdr), kGuid, kOut2}) == S_OK);
        uint64_t p = 0;
        ex.ReadU64(kOut2, p);
        assert(p == 0xABCDEF00);
        assert(call("RoActivateInstance", {mk(u"Test.Instance", kHdr), kOut2}) == S_OK);
        ex.ReadU64(kOut2, p);
        assert(p == 0x1111);
        assert(call("RoActivateInstance", {mk(u"Test.Factory", kHdr), kOut2}) == com::kRegdbEClassNotReg); // a factory is not an activator
        assert(call("RoGetActivationFactory", {mk(u"Test.Missing", kHdr), kGuid, kOut2}) == com::kRegdbEClassNotReg);
        assert(call("RoGetActivationFactory", {mk(u"Test.Missing", kHdr), kGuid, kOut2}) == com::kRegdbEClassNotReg);
        const auto un = rg->UnservedClasses();
        assert(un.size() == 2 && un[0] == "Test.Factory" && un[1] == "Test.Missing"); // recorded once each
        // thread bookkeeping and leak counter
        assert(rg->RoApartmentOf(ex.CurrentThreadId()) == -1);
        assert(call("RoInitialize", {1}) == S_OK);
        uint32_t n = 0;
        assert(rg->RoApartmentOf(ex.CurrentThreadId(), &n) == static_cast<int>(winrt::kRoInitMultiThreaded) && n == 1);
        assert(rg->LiveStrings() == 0);
        ex.WriteMem(kSrc, u"abc\0", 8);
        assert(call("WindowsCreateString", {kSrc, 3, kOut}) == S_OK && rg->LiveStrings() == 1);
        uint64_t h = 0;
        ex.ReadU64(kOut, h);
        assert(call("WindowsDuplicateString", {h, kOut2}) == S_OK && rg->LiveStrings() == 1);
        assert(call("WindowsDeleteString", {h}) == S_OK && rg->LiveStrings() == 1);
        assert(call("WindowsDeleteString", {h}) == S_OK && rg->LiveStrings() == 0);
    }

    std::puts("test_x64_winrt OK");
    return 0;
}
