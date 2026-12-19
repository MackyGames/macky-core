// x64 shims: the msvcp140 std::locale family (_Init, _Getgloballocale, _Locimp, locale::id, _Lockit, facets) against the
// exact MSVC x64 object layouts, driven through CallGuest like the game's own calls.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"
#include "macky/x64_recomp/x64_shims_msvcp140_locale.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

using macky::X64HybridExecutor;
using macky::X64StopReason;
namespace L = macky::msvcp140_locale;

namespace {

constexpr uint64_t kCode = 0x10000, kData = 0x20000;

uint64_t U64(X64HybridExecutor& e, uint64_t va) { uint64_t v = 0; assert(e.ReadU64(va, v)); return v; }
uint32_t U32(X64HybridExecutor& e, uint64_t va) { uint32_t v = 0; assert(e.ReadU32(va, v)); return v; }
uint32_t U16(X64HybridExecutor& e, uint64_t va) { uint16_t v = 0; assert(e.ReadMem(va, &v, 2)); return v; }
uint32_t U8(X64HybridExecutor& e, uint64_t va) { uint8_t v = 0; assert(e.ReadMem(va, &v, 1)); return v; }

} // namespace

int main() {
    using E = X64HybridExecutor;
    E ex;
    assert(ex.Reset());
    assert(ex.MapRegion(kCode, 0x1000, "code") && ex.MapRegion(kData, 0x10000, "data"));
    const uint8_t ret = 0xC3;
    assert(ex.WriteMem(kCode, &ret, 1));
    macky::X64CrtShimConfig cfg;
    cfg.module_path = "C:\\Game\\game.exe";
    macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
    assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);

    auto call = [&](const char* fn, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("msvcp140.dll", fn), args);
        assert(!ex.GuestCallFailed());
        return r;
    };
    auto cell = [](uint64_t off) { return L::kDataBase + off; };

    // locale::id: 0 until used, then unique monotonic ids from _Id_cnt, stable on reuse.
    const uint64_t id_a = kData + 0x100, id_b = kData + 0x108;
    assert(U64(ex, id_a) == 0);
    assert(call("??Bid@locale@std@@QEAA_KXZ", {id_a}) == 1);
    assert(call("??Bid@locale@std@@QEAA_KXZ", {id_b}) == 2);
    assert(call("??Bid@locale@std@@QEAA_KXZ", {id_a}) == 1);
    assert(U32(ex, cell(L::kIdCnt)) == 2 && U64(ex, id_a) == 1 && U64(ex, id_b) == 2);

    // _Lockit: ctor stores the kind, locks recursively; dtor unlocks.
    const uint64_t lk = kData + 0x200;
    assert(call("??0_Lockit@std@@QEAA@H@Z", {lk, 0}) == lk && U32(ex, lk) == 0);
    assert(call("??0_Lockit@std@@QEAA@H@Z", {lk + 8, 0}) == lk + 8); // recursive on the same thread
    call("??1_Lockit@std@@QEAA@XZ", {lk + 8});
    call("??1_Lockit@std@@QEAA@XZ", {lk});
    assert(call("??0_Lockit@std@@QEAA@H@Z", {lk, 7}) == lk && U32(ex, lk) == 7); // kinds >= 4 take no lock
    call("??1_Lockit@std@@QEAA@XZ", {lk});

    // _Getgloballocale before any _Init builds the classic locale lazily; _Init(false) then returns the same object.
    const uint64_t g = call("?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ", {});
    assert(g != 0 && U64(ex, cell(L::kGlobalLocimp)) == g && U64(ex, cell(L::kClocptr)) == g);
    assert(call("?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z", {0}) == g);
    // _Locimp layout: vptr, refs (1 from the ctor + 1 _Clocptr), facetvec/count, catmask 0x3F, not transparent, name "C".
    assert(U32(ex, g + L::kFacetRefs) == 2);
    assert(call("?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z", {1}) == g && U32(ex, g + L::kFacetRefs) == 3);
    assert(U32(ex, g + L::kLocimpCatmask) == 0x3F && U8(ex, g + L::kLocimpXparent) == 0);
    assert(ex.ReadCString(U64(ex, g + L::kLocimpName)) == "C");
    const uint64_t vec = U64(ex, g + L::kLocimpFacetvec), cnt = U64(ex, g + L::kLocimpFacetcount);
    assert(vec != 0 && cnt >= 40);
    // classic() returns a 16-byte locale object (+0x00 pad, +0x08 _Locimp* _Ptr) that is the same Locimp.
    const uint64_t classic = call("?classic@locale@std@@SAAEBV12@XZ", {});
    assert(classic == cell(L::kClassicLocale) && U64(ex, classic + L::kLocalePtrOff) == g);

    // The facets sit at the ids the game's locale::id objects hold (assigned by _Init in creation order).
    const uint64_t id_ctype = U64(ex, cell(L::kIdCtypeChar)), id_ctypew = U64(ex, cell(L::kIdCtypeWchar));
    assert(id_ctype != 0 && id_ctypew != 0 && id_ctype != id_ctypew);
    const uint64_t ct = U64(ex, vec + 8 * id_ctype), ctw = U64(ex, vec + 8 * id_ctypew);
    assert(ct != 0 && ctw != 0 && U32(ex, ct + L::kFacetRefs) == 1);
    for (uint64_t off : {L::kIdCodecvtChar, L::kIdCodecvtWchar, L::kIdCollateChar, L::kIdCollateWchar, L::kIdTimeGetChar})
        assert(U64(ex, cell(off)) != 0 && U64(ex, vec + 8 * U64(ex, cell(off))) != 0);

    // Virtual _Incref / _Decref through the vtable (slots 1 and 2), and the vector-deleting dtor in slot 0.
    const uint64_t vt = U64(ex, ct);
    auto vcall = [&](uint64_t obj, unsigned slot, std::initializer_list<uint64_t> args) {
        const uint64_t r = ex.CallGuest(U64(ex, U64(ex, obj) + 8 * slot), args);
        assert(!ex.GuestCallFailed());
        return r;
    };
    (void)vt;
    vcall(ct, 1, {ct});
    assert(U32(ex, ct + L::kFacetRefs) == 2);
    assert(vcall(ct, 2, {ct}) == 0 && U32(ex, ct + L::kFacetRefs) == 1); // still referenced: nothing to delete
    assert(vcall(ct, 2, {ct}) == ct && U32(ex, ct + L::kFacetRefs) == 0); // last reference: asks for deletion
    vcall(ct, 1, {ct});                                                   // restore for the rest of the test

    // ctype<char>: table (is() inlined by the game reads _Ctype._Table at +0x18), tolower/toupper through the vtable.
    const uint64_t table = U64(ex, ct + 0x18);
    assert(table != 0);
    assert((U16(ex, table + 2 * 'a') & 0x103) && (U16(ex, table + 2 * 'A') & 0x1) && (U16(ex, table + 2 * '7') & 0x4));
    assert((U16(ex, table + 2 * ' ') & 0x8) && (U16(ex, table + 2 * '!') & 0x10) && (U16(ex, table + 2 * 0x80) == 0));
    assert(call("?tolower@?$ctype@D@std@@QEBADD@Z", {ct, 'Q'}) == 'q');
    assert(call("?toupper@?$ctype@D@std@@QEBADD@Z", {ct, 'q'}) == 'Q');
    assert(call("?tolower@?$ctype@D@std@@QEBADD@Z", {ct, '3'}) == '3');
    const uint64_t str = kData + 0x300;
    assert(ex.WriteMem(str, "HeLLo-9", 8));
    assert(call("?tolower@?$ctype@D@std@@QEBAPEBDPEADPEBD@Z", {ct, str, str + 7}) == str + 7);
    assert(ex.ReadCString(str) == "hello-9");

    // ctype<wchar_t>: is / tolower / toupper / widen.
    assert(call("?is@?$ctype@_W@std@@QEBA_NF_W@Z", {ctw, 0x2, 'x'}) == 1);   // lower
    assert(call("?is@?$ctype@_W@std@@QEBA_NF_W@Z", {ctw, 0x1, 'x'}) == 0);   // upper
    assert(call("?is@?$ctype@_W@std@@QEBA_NF_W@Z", {ctw, 0x103, 0x4E2D}) == 0);
    assert(call("?tolower@?$ctype@_W@std@@QEBA_W_W@Z", {ctw, 'Z'}) == 'z');
    assert(call("?toupper@?$ctype@_W@std@@QEBA_W_W@Z", {ctw, 'z'}) == 'Z');
    assert(call("?toupper@?$ctype@_W@std@@QEBA_W_W@Z", {ctw, 0x4E2D}) == 0x4E2D);
    assert(call("?widen@?$ctype@_W@std@@QEBA_WD@Z", {ctw, 'k'}) == 'k');

    // _Getcat creates the facet when *ppf is NULL, keeps an existing one, and returns the LC_* category.
    const uint64_t slot = kData + 0x400;
    assert(call("?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", {slot, 0}) == 2);
    const uint64_t made = U64(ex, slot);
    assert(made != 0 && made != ct && U64(ex, made) == vt);
    assert(call("?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", {slot, 0}) == 2 && U64(ex, slot) == made);
    assert(call("?_Getcat@?$time_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z",
                {slot + 8, 0}) == 5 && U64(ex, slot + 8) != 0);
    assert(call("?_Getcat@facet@locale@std@@SA_KPEAPEBV123@PEBV23@@Z", {slot + 16, 0}) == ~0ull);

    // codecvt<char,char>: no conversion. codecvt<wchar_t,char> "C": byte <-> wchar_t, > 0xFF is an error.
    const uint64_t cv = U64(ex, vec + 8 * U64(ex, cell(L::kIdCodecvtChar))), cvw = U64(ex, vec + 8 * U64(ex, cell(L::kIdCodecvtWchar)));
    assert(call("?always_noconv@codecvt_base@std@@QEBA_NXZ", {cv}) == 1);
    assert(call("?always_noconv@codecvt_base@std@@QEBA_NXZ", {cvw}) == 0);
    const uint64_t src = kData + 0x500, dst = kData + 0x600, p1 = kData + 0x700, p2 = kData + 0x708, state = kData + 0x710;
    assert(ex.WriteMem(src, "abc", 4));
    assert(call("?in@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z",
                {cv, state, src, src + 3, p1, dst, dst + 8, p2}) == 3 && U64(ex, p1) == src && U64(ex, p2) == dst);
    assert(call("?in@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEA_W3AEAPEA_W@Z",
                {cvw, state, src, src + 3, p1, dst, dst + 12, p2}) == 0);
    assert(U64(ex, p1) == src + 3 && U64(ex, p2) == dst + 6 && U16(ex, dst) == 'a' && U16(ex, dst + 4) == 'c');
    assert(call("?in@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEA_W3AEAPEA_W@Z",
                {cvw, state, src, src + 3, p1, dst, dst + 4, p2}) == 1 && U64(ex, p1) == src + 2); // partial
    const uint64_t wsrc = kData + 0x800;
    const uint16_t w[3] = {'x', 0x141, 'z'};
    assert(ex.WriteMem(wsrc, w, 6));
    assert(call("?out@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEB_W1AEAPEB_WPEAD3AEAPEAD@Z",
                {cvw, state, wsrc, wsrc + 6, p1, dst, dst + 8, p2}) == 2 && U64(ex, p1) == wsrc + 2 && U8(ex, dst) == 'x');
    assert(call("?out@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEB_W1AEAPEB_WPEAD3AEAPEAD@Z",
                {cvw, state, wsrc, wsrc + 2, p1, dst, dst + 8, p2}) == 0 && U64(ex, p2) == dst + 1);
    assert(call("?unshift@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEAD1AEAPEAD@Z", {cv, state, dst, dst + 4, p2}) == 3);

    // The guest-constructed codecvt<wchar_t> (a facet the game allocates): vptr, refs, first _Cvtvec fields only.
    const uint64_t obj = kData + 0x900;
    assert(call("??0?$codecvt@_WDU_Mbstatet@@@std@@QEAA@_K@Z", {obj, 1}) == obj);
    assert(U64(ex, obj) == U64(ex, cvw) && U32(ex, obj + 8) == 1 && U32(ex, obj + 0x14) == 1 && U32(ex, obj + 0x20) == 0);

    // facet base ctor / _Incref / _Decref on a guest object, then _Locimp add/replace/copy/destroy.
    const uint64_t fac = kData + 0xA00;
    assert(call("??0facet@locale@std@@IEAA@_K@Z", {fac, 0}) == fac && U32(ex, fac + 8) == 0);
    call("?_Incref@facet@locale@std@@UEAAXXZ", {fac});
    assert(U32(ex, fac + 8) == 1);
    assert(call("?_Decref@facet@locale@std@@UEAAPEAV_Facet_base@3@XZ", {fac}) == fac && U32(ex, fac + 8) == 0);

    const uint64_t li = call("?_New_Locimp@_Locimp@locale@std@@CAPEAV123@_N@Z", {1});
    assert(li != 0 && U32(ex, li + 8) == 1 && U8(ex, li + L::kLocimpXparent) == 1 && U64(ex, li + L::kLocimpFacetvec) == 0);
    const uint64_t f1 = call("?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", {slot + 24, 0}) ? U64(ex, slot + 24) : 0;
    call("?_Locimp_Addfac@_Locimp@locale@std@@CAXPEAV123@PEAVfacet@23@_K@Z", {li, f1, 3});
    assert(U64(ex, li + L::kLocimpFacetcount) == 40 && U64(ex, U64(ex, li + L::kLocimpFacetvec) + 24) == f1 && U32(ex, f1 + 8) == 1);
    call("?_Addfac@_Locimp@locale@std@@AEAAXPEAVfacet@23@_K@Z", {li, f1, 50}); // grows the vector, keeps the old entries
    assert(U64(ex, li + L::kLocimpFacetcount) == 51 && U64(ex, U64(ex, li + L::kLocimpFacetvec) + 24) == f1 && U32(ex, f1 + 8) == 2);
    const uint64_t cp = call("?_New_Locimp@_Locimp@locale@std@@CAPEAV123@AEBV123@@Z", {g});
    assert(cp != g && U64(ex, cp) == U64(ex, g) && U32(ex, cp + L::kLocimpCatmask) == 0x3F && U32(ex, ct + 8) == 2 &&
           ex.ReadCString(U64(ex, cp + L::kLocimpName)) == "C");
    // Destroying through the vtable (slot 0, flags 1) releases the facets and frees the object.
    vcall(cp, 0, {cp, 1});
    assert(U32(ex, ct + 8) == 1);
    vcall(li, 0, {li, 1});
    assert(U32(ex, f1 + 8) == 0 || ex.HeapSize(f1) == ~0ull); // released (and deleted: it dropped to zero)

    // _Setgloballocale swaps the global; _Getgloballocale returns it.
    const uint64_t other = call("?_New_Locimp@_Locimp@locale@std@@CAPEAV123@_N@Z", {0});
    call("?_Setgloballocale@locale@std@@CAXPEAX@Z", {other});
    assert(call("?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ", {}) == other);
    call("?_Setgloballocale@locale@std@@CAXPEAX@Z", {g});

    // std::locale ctor/copy/dtor over the global locale.
    const uint64_t loc = kData + 0xB00, loc2 = kData + 0xB10;
    const uint32_t before = U32(ex, g + 8);
    call("??0locale@std@@QEAA@XZ", {loc});
    assert(U64(ex, loc + L::kLocalePtrOff) == g && U32(ex, g + 8) == before + 1);
    call("??0locale@std@@QEAA@AEBV01@@Z", {loc2, loc});
    assert(U64(ex, loc2 + L::kLocalePtrOff) == g && U32(ex, g + 8) == before + 2);
    call("??1locale@std@@QEAA@XZ", {loc2});
    call("??1locale@std@@QEAA@XZ", {loc});
    assert(U32(ex, g + 8) == before);

    // _Locinfo, _Yarn, struct returns (hidden pointer in RDX).
    const uint64_t li2 = kData + 0xC00, ret_buf = kData + 0xD00, nm = kData + 0xE00;
    assert(ex.WriteMem(nm, "en_US", 6));
    assert(call("??0_Locinfo@std@@QEAA@PEBD@Z", {li2, nm}) == li2);
    assert(ex.ReadCString(U64(ex, li2 + 0x58)) == "en_US");
    assert(call("?_Getcoll@_Locinfo@std@@QEBA?AU_Collvec@@XZ", {li2, ret_buf}) == ret_buf && U64(ex, ret_buf) == 0);
    assert(call("?_Getctype@_Locinfo@std@@QEBA?AU_Ctypevec@@XZ", {li2, ret_buf}) == ret_buf && U64(ex, ret_buf + 8) == table);
    call("??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z", {li2 + 0x8, nm});
    assert(ex.ReadCString(U64(ex, li2 + 0x8)) == "en_US");
    call("??1_Locinfo@std@@QEAA@XZ", {li2});
    assert(U64(ex, li2 + 0x8) == 0 && U64(ex, li2 + 0x58) == 0);

    // Collation helpers (ordinal in the "C" locale).
    const uint64_t a = kData + 0xF00, b = kData + 0xF20, out = kData + 0xF40;
    assert(ex.WriteMem(a, "abc", 3) && ex.WriteMem(b, "abd", 3));
    assert(static_cast<int32_t>(call("_Strcoll", {a, a + 3, b, b + 3, 0})) == -1);
    assert(call("_Strcoll", {a, a + 3, a, a + 3, 0}) == 0);
    assert(static_cast<int32_t>(call("_Strcoll", {b, b + 3, a, a + 2, 0})) == 1);
    assert(call("_Strxfrm", {out, out + 8, a, a + 3, 0}) == 3 && U8(ex, out) == 'a' && U8(ex, out + 2) == 'c');
    assert(call("_Strxfrm", {out, out + 2, a, a + 3, 0}) == 3); // reports the needed length
    // collate virtual hash is FNV-1a over the bytes.
    const uint64_t col = U64(ex, vec + 8 * U64(ex, cell(L::kIdCollateChar)));
    uint64_t h = 14695981039346656037ull;
    for (char c : std::string("abc")) h = (h ^ static_cast<uint8_t>(c)) * 1099511628211ull;
    assert(vcall(col, 5, {col, a, a + 3}) == h);
    assert(static_cast<int32_t>(vcall(col, 3, {col, a, a + 3, b, b + 3})) == -1);

    // _Facet_Register is accepted.
    call("?_Facet_Register@std@@YAXPEAV_Facet_base@1@@Z", {fac});

    // ---- time_get<char, istreambuf_iterator<char>>::get(first, last, ios, state, tm, fmt, fmtend) (std::get_time) ----
    // AoMRT_s.exe 0x1403355a0 parses ISO 8601 timestamps of a downloaded JSON this way: istringstream >> get_time(&tm,
    // "%Y-%m-%dT%H:%M:%S"), then _mkgmtime64. Expected results follow MSVC STL xloctime (do_get resets the state per field,
    // eofbit when the input runs out, the returned iterator stays on the first unread character).
    {
        const char* const kGet = "?get@?$time_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@QEBA?AV?$"
                                 "istreambuf_iterator@DU?$char_traits@D@std@@@2@V32@0AEAVios_base@2@AEAHPEAUtm@@PEBD4@Z";
        const uint64_t tg = U64(ex, vec + 8 * U64(ex, cell(L::kIdTimeGetChar)));
        assert(tg != 0);
        const uint64_t base = kData + 0x2000;
        const uint64_t sb = base, sb_vt = base + 0x100, gnext = base + 0x180, gcount = base + 0x188, text = base + 0x200,
                       fmt = base + 0x300, it_first = base + 0x400, it_last = base + 0x410, ret_it = base + 0x420,
                       state = base + 0x430, tm = base + 0x440, ios = base + 0x500, iosloc = base + 0x580;
        // A buffered streambuf: _IGnext -> gnext (char*), _IGcount -> gcount (int); underflow / uflow report eof.
        ex.RegisterImport("test_sb_eof", [](macky::X64CpuState& cpu, E&) { cpu.gpr[macky::X64CpuState::RAX] = 0xFFFFFFFFu; return true; });
        const uint64_t eof_fn = ex.AddImportTrampoline("test.dll", "test_sb_eof");
        for (int i = 0; i < 16; ++i) assert(ex.WriteU64(sb_vt + 8 * i, eof_fn));
        // An unbuffered one reading a host string through underflow (slot 6, peek) and uflow (slot 7, consume).
        auto unbuf = std::make_shared<std::pair<std::string, size_t>>();
        ex.RegisterImport("test_sb_underflow", [unbuf](macky::X64CpuState& cpu, E&) {
            cpu.gpr[macky::X64CpuState::RAX] = unbuf->second < unbuf->first.size() ? static_cast<uint8_t>(unbuf->first[unbuf->second]) : 0xFFFFFFFFu;
            return true;
        });
        ex.RegisterImport("test_sb_uflow", [unbuf](macky::X64CpuState& cpu, E&) {
            cpu.gpr[macky::X64CpuState::RAX] = unbuf->second < unbuf->first.size() ? static_cast<uint8_t>(unbuf->first[unbuf->second++]) : 0xFFFFFFFFu;
            return true;
        });
        const uint64_t ub = base + 0x600, ub_vt = base + 0x680;
        for (int i = 0; i < 16; ++i) assert(ex.WriteU64(ub_vt + 8 * i, eof_fn));
        assert(ex.WriteU64(ub_vt + 6 * 8, ex.AddImportTrampoline("test.dll", "test_sb_underflow")));
        assert(ex.WriteU64(ub_vt + 7 * 8, ex.AddImportTrampoline("test.dll", "test_sb_uflow")));
        assert(ex.WriteU64(ub, ub_vt));
        // ios_base whose _Ploc (+0x40) is a locale holding the global _Locimp.
        assert(ex.WriteU64(iosloc, 0) && ex.WriteU64(iosloc + L::kLocalePtrOff, g) && ex.WriteU64(ios + 0x40, iosloc));
        auto run = [&](uint64_t buf, const std::string& in, const std::string& f, uint32_t& st_out, uint32_t& next) {
            assert(ex.WriteU64(sb, sb_vt) && ex.WriteU64(sb + 0x38, gnext) && ex.WriteU64(sb + 0x50, gcount));
            assert(ex.WriteMem(text, in.data(), in.size()) && ex.WriteU64(gnext, text) && ex.WriteU32(gcount, static_cast<uint32_t>(in.size())));
            if (buf == ub) { unbuf->first = in; unbuf->second = 0; }
            assert(ex.WriteMem(fmt, f.data(), f.size()));
            const uint8_t first[16] = {}, last[16] = {0, 0, 0, 0, 0, 0, 0, 0, 1};
            assert(ex.WriteMem(it_first, first, 16) && ex.WriteU64(it_first, buf) && ex.WriteMem(it_last, last, 16));
            assert(ex.WriteU32(state, 0x55));
            assert(call(kGet, {tg, ret_it, it_first, it_last, ios, state, tm, fmt, fmt + f.size()}) == ret_it);
            st_out = U32(ex, state);
            // next: the character the returned iterator points at, or ~0 at end of stream.
            if (U64(ex, ret_it) == 0) { next = ~0u; return; }
            next = U8(ex, ret_it + 8) ? U8(ex, ret_it + 9) : (buf == ub ? static_cast<uint8_t>(unbuf->first[unbuf->second]) : U8(ex, U64(ex, gnext)));
        };
        auto tmf = [&](int i) { return static_cast<int32_t>(U32(ex, tm + 4 * i)); }; // sec min hour mday mon year wday yday
        auto clear_tm = [&] { const uint8_t z[36] = {}; assert(ex.WriteMem(tm, z, 36)); };
        uint32_t s = 0, next = 0;
        const std::string iso = "%Y-%m-%dT%H:%M:%S";

        clear_tm();
        run(sb, "2026-12-19T14:05:09", iso, s, next);
        assert(s == 1 && next == ~0u); // eofbit only
        assert(tmf(5) == 126 && tmf(4) == 11 && tmf(3) == 19 && tmf(2) == 14 && tmf(1) == 5 && tmf(0) == 9);

        clear_tm();
        run(ub, "2026-12-19T14:05:09", iso, s, next); // same through underflow / uflow
        assert(s == 1 && next == ~0u && tmf(5) == 126 && tmf(4) == 11 && tmf(0) == 9);

        clear_tm();
        run(sb, "2025-01-31T23:59:60Z", iso, s, next); // trailing text: goodbit, iterator on 'Z'; second 60 is accepted
        assert(s == 0 && next == 'Z' && tmf(5) == 125 && tmf(4) == 0 && tmf(3) == 31 && tmf(2) == 23 && tmf(1) == 59 && tmf(0) == 60);

        clear_tm();
        run(sb, "2026-13-01T00:00:00", iso, s, next); // month out of range: failbit, tm_mon untouched, stops there
        assert((s & 2) && tmf(4) == 0 && tmf(3) == 0 && tmf(5) == 126);

        clear_tm();
        run(sb, "2026/12/19", iso, s, next); // literal mismatch
        assert(s == 2 && next == '/');

        clear_tm();
        run(sb, "", iso, s, next); // nothing to read: eofbit | failbit
        assert(s == 3 && next == ~0u);

        clear_tm();
        run(sb, "2026-12-19t01:02:03", iso, s, next); // literals compare through ctype::tolower
        assert(s == 1 && tmf(2) == 1 && tmf(1) == 2 && tmf(0) == 3);

        clear_tm();
        run(sb, "Dec 5 2026 07:30 PM", "%b %e %Y %I:%M %p", s, next); // names, spaces, %I/%p
        assert(s == 1 && tmf(4) == 11 && tmf(3) == 5 && tmf(5) == 126 && tmf(2) == 19 && tmf(1) == 30);

        clear_tm();
        run(sb, " Dec", "%b", s, next); // a name field does not skip leading spaces (only a space in the format does)
        assert(s == 2 && next == ' ');

        clear_tm();
        run(sb, "Wednesday, September 9", "%A, %B %d", s, next); // longest match of full names
        assert(s == 1 && tmf(6) == 3 && tmf(4) == 8 && tmf(3) == 9);

        clear_tm();
        run(sb, "69 68", "%y %Ey", s, next); // two-digit years: 69 -> 1969, 68 -> 2068 (E modifier ignored)
        assert(s == 1 && tmf(5) == 168);

        clear_tm();
        run(sb, "10:20", "%H:%M:", s, next); // a field that reaches the end sets eofbit, which ends the loop
        assert(s == 1 && tmf(2) == 10 && tmf(1) == 20);

        clear_tm();
        run(sb, "10:20 ", "%H:%M %S", s, next); // input runs out between fields: eofbit | failbit
        assert(s == 3 && tmf(1) == 20 && tmf(0) == 0);

        clear_tm();
        run(sb, "12", "%", s, next); // a lone '%' is an incomplete specifier
        assert(s == 2);

        // The facet's virtuals: do_date_order (slot 3) is mdy; do_get_date (slot 5) and do_get (slot 9) by vtable.
        assert(vcall(tg, 3, {tg}) == 2);
        clear_tm();
        assert(ex.WriteMem(text, "12/19/2026", 10) && ex.WriteU64(gnext, text) && ex.WriteU32(gcount, 10));
        const uint8_t z16[16] = {}, end16[16] = {0, 0, 0, 0, 0, 0, 0, 0, 1};
        assert(ex.WriteMem(it_first, z16, 16) && ex.WriteU64(it_first, sb) && ex.WriteMem(it_last, end16, 16) && ex.WriteU32(state, 0));
        assert(vcall(tg, 5, {tg, ret_it, it_first, it_last, ios, state, tm}) == ret_it);
        assert(U32(ex, state) == 1 && tmf(4) == 11 && tmf(3) == 19 && tmf(5) == 126);
        clear_tm();
        assert(ex.WriteMem(text, "7", 1) && ex.WriteU64(gnext, text) && ex.WriteU32(gcount, 1));
        assert(ex.WriteMem(it_first, z16, 16) && ex.WriteU64(it_first, sb) && ex.WriteMem(it_last, end16, 16) && ex.WriteU32(state, 0));
        assert(vcall(tg, 9, {tg, ret_it, it_first, it_last, ios, state, tm, 'm', 0}) == ret_it);
        assert(U32(ex, state) == 1 && tmf(4) == 6);
    }

    std::printf("[x64_msvcp140_locale] ok\n");
    return 0;
}
