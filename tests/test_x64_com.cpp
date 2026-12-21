// x64 shims: COM family (ole32 / combase / api-ms-win-core-com): apartments per thread, S_FALSE / RPC_E_CHANGED_MODE,
// CoUninitialize balance, CoInitializeSecurity once, CoCreateGuid v4, GUID strings, CoCreateInstance errors and factories,
// CoTaskMem under the api-set names.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_com.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <set>
#include <string>

using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace com = macky::com;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000, kBuf = kData + 0x100, kBuf2 = kData + 0x200, kOut = kData + 0x300;
constexpr const char* kApi0 = "api-ms-win-core-com-l1-1-0.dll";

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
    uint32_t C(const char* fn, std::initializer_list<uint64_t> a) { return static_cast<uint32_t>(Call(kApi0, fn, a)); }
    uint64_t R64(uint64_t va) { uint64_t v = ~0ull; ex.ReadU64(va, v); return v; }
    uint32_t R32(uint64_t va) { uint32_t v = 0; ex.ReadU32(va, v); return v; }
    void PutGuid(uint64_t va, const com::Guid& g) { ex.WriteMem(va, g.data(), 16); }
    void PutWide(uint64_t va, const std::u16string& s) {
        std::u16string z = s;
        z.push_back(u'\0');
        ex.WriteMem(va, z.data(), z.size() * 2);
    }
    std::u16string GetWide(uint64_t va) {
        std::u16string s;
        for (uint16_t c; ex.ReadMem(va, &c, 2) && c; va += 2) s.push_back(static_cast<char16_t>(c));
        return s;
    }
};

constexpr uint32_t S_OK = 0, S_FALSE = 1;

} // namespace

int main() {
    // ---- GUID text helpers ----------------------------------------------------------------------------------------
    com::Guid g{};
    assert(com::ParseGuid(u"{00112233-4455-6677-8899-aAbBcCdDeEfF}", g));
    const uint8_t expect[16] = {0x33, 0x22, 0x11, 0x00, 0x55, 0x44, 0x77, 0x66, 0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    assert(std::equal(g.begin(), g.end(), expect));
    assert(com::FormatGuid(g) == u"{00112233-4455-6677-8899-AABBCCDDEEFF}");
    assert(!com::ParseGuid(u"00112233-4455-6677-8899-AABBCCDDEEFF", g));
    assert(!com::ParseGuid(u"{00112233-4455-6677-8899-AABBCCDDEEF}", g));
    assert(!com::ParseGuid(u"{0011223G-4455-6677-8899-AABBCCDDEEFF}", g));
    assert(!com::ParseGuid(u"{00112233_4455-6677-8899-AABBCCDDEEFF}", g));

    Guest g1;
    auto& G = g1;

    // ---- UuidFromStringA (rpcrt4) ----
    G.ex.WriteMem(kBuf, "00112233-4455-6677-8899-aabbccddeeff", 37);
    assert(G.Call("rpcrt4.dll", "UuidFromStringA", {kBuf, kOut}) == 0);
    { uint8_t b[16] = {}; G.ex.ReadMem(kOut, b, 16); assert(std::equal(b, b + 16, expect)); }
    G.ex.WriteMem(kBuf, "nope", 5);
    assert(G.Call("rpcrt4.dll", "UuidFromStringA", {kBuf, kOut}) == 1705);
    assert(G.Call("rpcrt4.dll", "UuidFromStringA", {0, kOut}) == 0 && G.R64(kOut) == 0 && G.R64(kOut + 8) == 0);

    // ---- not initialized yet ----------------------------------------------------------------------------------------
    com::Guid clsid{}, iid{};
    assert(com::ParseGuid(u"{DEADBEEF-1111-2222-3333-444455556666}", clsid)); // unregistered test CLSID
    assert(com::ParseGuid(u"{A95664D2-9614-4F35-A746-DE8DB63617E6}", iid));
    G.PutGuid(kBuf, clsid); G.PutGuid(kBuf2, iid);
    G.ex.WriteU64(kOut, 0x1234);
    assert(G.C("CoCreateInstance", {kBuf, 0, 1, kBuf2, kOut}) == com::kCoENotInitialized);
    assert(G.R64(kOut) == 0); // *ppv cleared even on failure
    assert(G.C("CoCreateInstance", {kBuf, 0, 1, kBuf2, 0}) == com::kEPointer);
    G.ex.WriteU32(kOut, 0xFFFFFFFF);
    assert(G.C("CoGetApartmentType", {kOut, kOut + 8}) == com::kCoENotInitialized && G.R32(kOut) == 0xFFFFFFFF);
    assert(G.C("CoGetApartmentType", {0, kOut + 8}) == com::kEInvalidArg);
    G.Call(kApi0, "CoUninitialize", {}); // safe no-op at zero

    // ---- CoInitializeEx: S_OK, S_FALSE, RPC_E_CHANGED_MODE, balance ------------------------------------------------
    assert(G.C("CoInitializeEx", {1, 0}) == com::kEInvalidArg);        // pvReserved != NULL
    assert(G.C("CoInitializeEx", {0, 2}) == S_OK);                     // STA
    assert(G.C("CoInitializeEx", {0, 2}) == S_FALSE);                  // same model again
    assert(G.C("CoInitializeEx", {0, 0}) == com::kRpcEChangedMode);    // MTA on an STA thread
    assert(G.C("CoInitializeEx", {0, 0x2 | 0x4}) == S_FALSE);          // COINIT_DISABLE_OLE1DDE is irrelevant
    // CoGetApartmentType: first STA of the process is the main STA
    assert(G.C("CoGetApartmentType", {kOut, kOut + 8}) == S_OK && G.R32(kOut) == static_cast<uint32_t>(com::kApttypeMainSta));
    assert(G.R32(kOut + 8) == 0);
    // three successful inits (S_OK, S_FALSE, S_FALSE) -> three CoUninitialize calls, the fourth is a no-op
    G.Call(kApi0, "CoUninitialize", {});
    G.Call(kApi0, "CoUninitialize", {});
    assert(G.C("CoGetApartmentType", {kOut, kOut + 8}) == S_OK); // still initialized after two
    G.Call(kApi0, "CoUninitialize", {});
    assert(G.C("CoGetApartmentType", {kOut, kOut + 8}) == com::kCoENotInitialized);
    G.Call(kApi0, "CoUninitialize", {});

    // After reaching zero the thread may pick the other model.
    assert(G.C("CoInitializeEx", {0, 0}) == S_OK);                     // MTA
    assert(G.C("CoInitializeEx", {0, 0}) == S_FALSE);
    assert(G.C("CoInitializeEx", {0, 2}) == com::kRpcEChangedMode);
    assert(G.C("CoGetApartmentType", {kOut, kOut + 8}) == S_OK && G.R32(kOut) == static_cast<uint32_t>(com::kApttypeMta));
    G.Call(kApi0, "CoUninitialize", {}); G.Call(kApi0, "CoUninitialize", {});
    // ole32!CoInitialize is STA
    assert(G.Call("ole32.dll", "CoInitialize", {1}) == com::kEInvalidArg);
    assert(G.Call("ole32.dll", "CoInitialize", {0}) == S_OK);
    assert(G.C("CoInitializeEx", {0, 0}) == com::kRpcEChangedMode);
    assert(G.C("CoInitializeEx", {0, 2}) == S_FALSE);

    // ---- CoCreateInstance: unknown CLSID, factories ---------------------------------------------------------------------
    assert(G.C("CoCreateInstance", {kBuf, 0, 1, kBuf2, kOut}) == com::kRegdbEClassNotReg);
    assert(G.R64(kOut) == 0);
    assert(G.C("CoCreateInstance", {kBuf, 0, 1, kBuf2, kOut}) == com::kRegdbEClassNotReg); // repeated: recorded once

    // ---- CoInitializeSecurity once per process; CoSetProxyBlanket --------------------------------------------------------
    assert(G.C("CoInitializeSecurity", {0, 0xFFFFFFFF, 0, 0, 0, 3, 0, 0, 0}) == S_OK);
    assert(G.C("CoInitializeSecurity", {0, 0xFFFFFFFF, 0, 0, 0, 3, 0, 0, 0}) == com::kRpcETooLate);
    assert(G.C("CoSetProxyBlanket", {0, 10, 0, 0, 3, 3, 0, 0}) == com::kEInvalidArg);
    assert(G.C("CoSetProxyBlanket", {0x1000, 10, 0, 0, 3, 3, 0, 0}) == S_OK);

    // ---- CoCreateGuid: UUID v4, RFC 4122 variant, distinct ----------------------------------------------------------------
    assert(G.C("CoCreateGuid", {0}) == com::kEInvalidArg);
    std::set<std::u16string> seen;
    for (int i = 0; i < 64; ++i) {
        assert(G.C("CoCreateGuid", {kBuf}) == S_OK);
        com::Guid v{};
        assert(G.ex.ReadMem(kBuf, v.data(), 16));
        const std::u16string s = com::FormatGuid(v);
        assert(s[15] == u'4');                                              // version nibble
        assert(s[20] == u'8' || s[20] == u'9' || s[20] == u'A' || s[20] == u'B'); // variant 10xx
        seen.insert(s);
    }
    assert(seen.size() == 64);

    // ---- StringFromGUID2 / StringFromCLSID / CLSIDFromString / IIDFromString ----------------------------------------------
    G.PutGuid(kBuf, g);
    G.ex.WriteU32(kOut, 0xAAAAAAAA);
    assert(G.C("StringFromGUID2", {kBuf, kOut, 38}) == 0 && G.R32(kOut) == 0xAAAAAAAA); // 38 does not fit the NUL
    assert(G.C("StringFromGUID2", {kBuf, kOut, 39}) == 39);
    assert(G.GetWide(kOut) == u"{00112233-4455-6677-8899-AABBCCDDEEFF}");
    assert(G.C("StringFromGUID2", {0, kOut, 39}) == 0);
    assert(G.C("StringFromCLSID", {kBuf, kOut + 0x100}) == S_OK);
    const uint64_t str = G.R64(kOut + 0x100);
    assert(str && G.GetWide(str) == u"{00112233-4455-6677-8899-AABBCCDDEEFF}");
    G.Call(kApi0, "CoTaskMemFree", {str}); // CoTaskMem is registered under the api-set name too
    G.Call("combase.dll", "CoTaskMemFree", {0});
    const uint64_t blk = G.Call("combase.dll", "CoTaskMemAlloc", {32});
    assert(blk != 0);
    G.Call("ole32.dll", "CoTaskMemFree", {blk});

    G.PutWide(kBuf2, u"{DCB00C01-570F-4A9B-8D69-199FDBA5723B}");
    assert(G.C("CLSIDFromString", {kBuf2, kOut}) == S_OK);
    com::Guid back{};
    G.ex.ReadMem(kOut, back.data(), 16);
    assert(com::FormatGuid(back) == u"{DCB00C01-570F-4A9B-8D69-199FDBA5723B}");
    assert(G.C("IIDFromString", {kBuf2, kOut}) == S_OK);
    G.PutWide(kBuf2, u"not-a-guid");
    assert(G.C("CLSIDFromString", {kBuf2, kOut}) == com::kCoEClassString);
    assert(G.C("IIDFromString", {kBuf2, kOut}) == com::kEInvalidArg);
    assert(G.C("IIDFromString", {0, kOut}) == com::kEInvalidArg);
    G.ex.WriteMem(kOut, "\x11\x11\x11\x11\x11\x11\x11\x11\x11\x11\x11\x11\x11\x11\x11\x11", 16);
    assert(G.C("CLSIDFromString", {0, kOut}) == S_OK); // NULL -> CLSID_NULL
    assert(G.R64(kOut) == 0 && G.R64(kOut + 8) == 0);

    // ---- Registry level: factories and unserved CLSIDs through the crt-registered shims ----------------------------------
    {
        X64HybridExecutor ex;
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code"));
        assert(ex.MapRegion(kData, 0x10000, "data"));
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
        auto reg = macky::RegisterX64ComShims(ex);
        com::Guid known{};
        assert(com::ParseGuid(u"{11111111-2222-3333-4444-555555555555}", known));
        reg->RegisterFactory(known, [&](X64HybridExecutor&, uint64_t outer, const com::Guid& want, uint64_t* obj) -> uint32_t {
            if (outer) return 0x80040110; // CLASS_E_NOAGGREGATION
            if (want != iid) return 0x80004002; // E_NOINTERFACE
            *obj = 0xABCDEF00;
            return S_OK;
        });
        auto call = [&](const char* fn, std::initializer_list<uint64_t> a) {
            return static_cast<uint32_t>(ex.CallGuest(ex.AddImportTrampoline("combase.dll", fn), a));
        };
        ex.WriteMem(kBuf, known.data(), 16); ex.WriteMem(kBuf2, iid.data(), 16);
        assert(call("CoCreateInstance", {kBuf, 0, 1, kBuf2, kOut}) == com::kCoENotInitialized);
        assert(call("CoInitializeEx", {0, 0}) == S_OK);
        assert(reg->ApartmentOf(ex.CurrentThreadId()) == com::Apartment::Mta);
        assert(call("CoCreateInstance", {kBuf, 0, 1, kBuf2, kOut}) == S_OK);
        uint64_t p = 0; ex.ReadU64(kOut, p);
        assert(p == 0xABCDEF00);
        assert(call("CoCreateInstance", {kBuf, 0x5000, 1, kBuf2, kOut}) == 0x80040110);
        ex.ReadU64(kOut, p);
        assert(p == 0);
        assert(call("CoCreateInstance", {kBuf, 0, 1, kBuf, kOut}) == 0x80004002);
        assert(reg->UnservedRequests().empty());
        // unknown class: recorded once with its IID
        ex.WriteMem(kBuf, clsid.data(), 16);
        assert(call("CoCreateInstance", {kBuf, 0, 4, kBuf2, kOut}) == com::kRegdbEClassNotReg);
        assert(call("CoCreateInstance", {kBuf, 0, 4, kBuf2, kOut}) == com::kRegdbEClassNotReg);
        const auto un = reg->UnservedRequests();
        assert(un.size() == 1 && un[0].clsid == clsid && un[0].iid == iid && un[0].context == 4);
        assert(!reg->SecurityInitialized());
        assert(call("CoInitializeSecurity", {0, 0xFFFFFFFF, 0, 0, 0, 3, 0, 0, 0}) == S_OK);
        assert(reg->SecurityInitialized());

        // ---- built-in CLSID_NetworkListManager -> IConnectionPointContainer -> IConnectionPoint ----
        com::Guid clsid_nlm{}, iid_nlm{}, iid_cpc{}, iid_ev{};
        assert(com::ParseGuid(u"{DCB00C01-570F-4A9B-8D69-199FDBA5723B}", clsid_nlm));
        assert(com::ParseGuid(u"{DCB00000-570F-4A9B-8D69-199FDBA5723B}", iid_nlm));
        assert(com::ParseGuid(u"{B196B284-BAB4-101A-B69C-00AA00341D07}", iid_cpc));
        assert(com::ParseGuid(u"{DCB00001-570F-4A9B-8D69-199FDBA5723B}", iid_ev));
        ex.WriteMem(kBuf, clsid_nlm.data(), 16);
        ex.WriteMem(kBuf2, iid_nlm.data(), 16);
        assert(call("CoCreateInstance", {kBuf, 0, 0x17, kBuf2, kOut}) == S_OK);
        uint64_t nlm_obj = 0; ex.ReadU64(kOut, nlm_obj);
        assert(nlm_obj != 0);
        auto vcall = [&](uint64_t obj, size_t slot, std::initializer_list<uint64_t> a) {
            uint64_t vt = 0, fn = 0;
            ex.ReadU64(obj, vt);
            ex.ReadU64(vt + 8 * slot, fn);
            return static_cast<uint32_t>(ex.CallGuest(fn, a));
        };
        // get_IsConnectedToInternet (slot 11) and GetConnectivity (slot 13)
        ex.WriteU32(kOut + 0x20, 0);
        assert(vcall(nlm_obj, 11, {nlm_obj, kOut + 0x20}) == S_OK);
        uint16_t conn = 0; ex.ReadMem(kOut + 0x20, &conn, 2);
        assert(conn == 0xFFFFu);
        assert(vcall(nlm_obj, 13, {nlm_obj, kOut + 0x24}) == S_OK);
        uint32_t flags = 0; ex.ReadU32(kOut + 0x24, flags);
        assert((flags & 0x40u) != 0);
        // QueryInterface(IID_IConnectionPointContainer) -> FindConnectionPoint -> Advise / Unadvise
        ex.WriteMem(kBuf2, iid_cpc.data(), 16);
        assert(vcall(nlm_obj, 0, {nlm_obj, kBuf2, kOut + 0x30}) == S_OK);
        uint64_t cpc_obj = 0; ex.ReadU64(kOut + 0x30, cpc_obj);
        assert(cpc_obj != 0);
        ex.WriteMem(kBuf2, iid_ev.data(), 16);
        assert(vcall(cpc_obj, 4, {cpc_obj, kBuf2, kOut + 0x38}) == S_OK);
        uint64_t cp_obj = 0; ex.ReadU64(kOut + 0x38, cp_obj);
        assert(cp_obj != 0);
        assert(vcall(cp_obj, 5, {cp_obj, 0x12345678, kOut + 0x40}) == S_OK);
        uint32_t cookie = 0; ex.ReadU32(kOut + 0x40, cookie);
        assert(cookie == 1);
        assert(vcall(cp_obj, 6, {cp_obj, cookie}) == S_OK);
        assert(vcall(cp_obj, 2, {cp_obj}) >= 1);
    }

    std::puts("test_x64_com OK");
    return 0;
}
