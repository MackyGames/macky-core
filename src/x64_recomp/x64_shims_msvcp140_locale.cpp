#include "macky/x64_recomp/x64_shims_msvcp140_locale.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <algorithm>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace macky {

namespace {

using E = X64HybridExecutor;
using R = X64CpuState;
namespace L = msvcp140_locale;

constexpr uint64_t kCtypeTable = L::kDataBase + 0x200; // 256 x u16, indexed by unsigned char (C locale)
constexpr uint64_t kCName = L::kDataBase + 0x400;      // "C"
constexpr uint64_t kVtArea = 0x1000;                   // vtables are bump-allocated from here
constexpr int kLcCollate = 1, kLcCtype = 2, kLcTime = 5;
constexpr uint32_t kCatAll = 0x3F;

enum Kind { CtypeChar, CtypeWchar, CodecvtChar, CodecvtWchar, CollateChar, CollateWchar, TimeGetChar, KindCount };
struct KindInfo { uint64_t size, id_off; int getcat; };
constexpr KindInfo kKinds[KindCount] = {
    {0x30, L::kIdCtypeChar, kLcCtype},     {0x60, L::kIdCtypeWchar, kLcCtype},   {0x10, L::kIdCodecvtChar, kLcCtype},
    {0x40, L::kIdCodecvtWchar, kLcCtype},  {0x20, L::kIdCollateChar, kLcCollate}, {0x20, L::kIdCollateWchar, kLcCollate},
    {0x60, L::kIdTimeGetChar, kLcTime}};

const char* const kIncref = "?_Incref@facet@locale@std@@UEAAXXZ";
const char* const kDecref = "?_Decref@facet@locale@std@@UEAAPEAV_Facet_base@3@XZ";

// MSVC ctype_base bits for the "C" locale (UCRT table): _UPPER 1, _LOWER 2, _DIGIT 4, _SPACE 8, _PUNCT 0x10, _CONTROL 0x20,
// _BLANK 0x40, _HEX 0x80, _ALPHA 0x100. Bytes >= 0x80 have no class in the "C" locale.
uint16_t CType(unsigned c) {
    if (c >= 0x80) return 0;
    if (c >= '0' && c <= '9') return 0x84;
    if (c >= 'A' && c <= 'Z') return c <= 'F' ? 0x181 : 0x101;
    if (c >= 'a' && c <= 'z') return c <= 'f' ? 0x182 : 0x102;
    if (c == ' ') return 0x48;
    if (c >= 9 && c <= 13) return 0x28;
    if (c < 0x20 || c == 0x7F) return 0x20;
    return 0x10;
}
uint32_t Lower(uint32_t c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
uint32_t Upper(uint32_t c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }

struct Lock { uint32_t owner = 0, count = 0; };

struct St {
    bool built = false;
    uint64_t vt_next = kVtArea;
    uint64_t vt_facet = 0, vt_locimp = 0, vt_kind[KindCount] = {};
    Lock locks[4];
    std::vector<uint64_t> registered; // _Facet_Register
};

uint64_t Cell(uint64_t off) { return L::kDataBase + off; }

// ---- guest memory helpers ----
bool Rd8(E& e, uint64_t va, uint32_t& v) { uint8_t b = 0; if (!e.ReadMem(va, &b, 1)) return false; v = b; return true; }
bool Rd16(E& e, uint64_t va, uint32_t& v) { uint16_t b = 0; if (!e.ReadMem(va, &b, 2)) return false; v = b; return true; }
bool Wr8(E& e, uint64_t va, uint32_t v) { const uint8_t b = static_cast<uint8_t>(v); return e.WriteMem(va, &b, 1); }
bool Wr16(E& e, uint64_t va, uint32_t v) { const uint16_t b = static_cast<uint16_t>(v); return e.WriteMem(va, &b, 2); }
uint64_t U64(E& e, uint64_t va) { uint64_t v = 0; e.ReadU64(va, v); return v; }
uint32_t U32(E& e, uint64_t va) { uint32_t v = 0; e.ReadU32(va, v); return v; }
uint64_t Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; return v; }

// Width-generic element access (1 = char, 2 = wchar_t).
bool RdU(E& e, uint64_t va, int w, uint32_t& v) { return w == 1 ? Rd8(e, va, v) : Rd16(e, va, v); }
bool WrU(E& e, uint64_t va, int w, uint32_t v) { return w == 1 ? Wr8(e, va, v) : Wr16(e, va, v); }

// Virtual call on a guest object: vtable slot -> CallGuest. False when the callee stopped.
bool CallVirt(E& e, uint64_t obj, unsigned slot, std::initializer_list<uint64_t> args, uint64_t* out = nullptr) {
    uint64_t vp = 0, fn = 0;
    if (!e.ReadU64(obj, vp) || !e.ReadU64(vp + 8ull * slot, fn) || fn == 0) return false;
    const uint64_t r = e.CallGuest(fn, args);
    if (e.GuestCallFailed()) return false;
    if (out) *out = r;
    return true;
}

// Facet refcounting through the vtable (a guest-derived facet has its own _Incref/_Decref).
bool FacetIncref(E& e, uint64_t f) { return CallVirt(e, f, 1, {f}); }
// _Decref then, when it asks for it, the vector-deleting destructor.
bool FacetRelease(E& e, uint64_t f) {
    uint64_t r = 0;
    if (!CallVirt(e, f, 2, {f}, &r)) return false;
    if (r != 0) return CallVirt(e, f, 0, {r, 1});
    return true;
}

uint64_t DupString(E& e, const std::string& s) {
    const uint64_t p = e.HeapAlloc(s.size() + 1, true);
    if (p) e.WriteMem(p, s.c_str(), s.size() + 1);
    return p;
}
// _Yarn<char> at `y`: char* ptr (+0), char nul (+8). Assign a new string, freeing the old one.
void YarnSet(E& e, uint64_t y, const std::string* s) {
    const uint64_t old = U64(e, y);
    if (old) e.HeapFree(old);
    e.WriteU64(y, s ? DupString(e, *s) : 0);
    Wr8(e, y + 8, 0);
}

uint64_t AssignId(E& e, uint64_t cell) {
    uint64_t id = U64(e, cell);
    if (id == 0) {
        id = static_cast<uint64_t>(U32(e, Cell(L::kIdCnt))) + 1;
        e.WriteU32(Cell(L::kIdCnt), static_cast<uint32_t>(id));
        e.WriteU64(cell, id);
    }
    return id;
}

// Maps the static region (zeroed) and fills the ctype table. Returns true when it had to (re)build.
bool EnsureRegion(E& e, St& st) {
    uint32_t probe = 0;
    if (e.ReadU32(L::kDataBase, probe)) return false;
    if (!e.MapRegion(L::kDataBase, L::kDataSize, "msvcp140_locale")) return false;
    for (unsigned c = 0; c < 256; ++c) Wr16(e, kCtypeTable + 2 * c, CType(c));
    e.WriteMem(kCName, "C", 2);
    st.built = false;
    st.vt_next = kVtArea;
    for (Lock& l : st.locks) l = Lock{};
    return true;
}

uint64_t MakeVtable(E& e, St& st, const std::vector<std::string>& names) {
    const uint64_t at = Cell(st.vt_next);
    uint64_t off = 0;
    for (const std::string& n : names) {
        e.WriteU64(at + off, e.AddImportTrampoline("msvcp140.dll", n));
        off += 8;
    }
    st.vt_next += off;
    return at;
}

void Build(E& e, St& st) {
    if (st.built) return;
    st.built = true;
    st.vt_next = kVtArea;
    const std::vector<std::string> base = {"__macky_facet_vdtor", kIncref, kDecref};
    auto with = [&](std::initializer_list<const char*> extra, const char* dtor = "__macky_facet_vdtor") {
        std::vector<std::string> v = base;
        v[0] = dtor;
        for (const char* x : extra) v.push_back(x);
        return v;
    };
    const char* const U = "__macky_unimplemented_virtual";
    st.vt_facet = MakeVtable(e, st, base);
    st.vt_locimp = MakeVtable(e, st, with({}, "__macky_locimp_vdtor"));
    st.vt_kind[CtypeChar] = MakeVtable(e, st, with({"__macky_ctc_tolower_r", "__macky_ctc_tolower_c", "__macky_ctc_toupper_r",
        "__macky_ctc_toupper_c", "__macky_ctc_widen_r", "__macky_ctc_widen_c", "__macky_ctc_narrow_r", "__macky_ctc_narrow_c"}));
    st.vt_kind[CtypeWchar] = MakeVtable(e, st, with({"__macky_ctw_is_r", "__macky_ctw_is_c", "__macky_ctw_scan_is",
        "__macky_ctw_scan_not", "__macky_ctw_tolower_r", "__macky_ctw_tolower_c", "__macky_ctw_toupper_r", "__macky_ctw_toupper_c",
        "__macky_ctw_widen_r", "__macky_ctw_widen_c", "__macky_ctw_narrow_r", "__macky_ctw_narrow_c"}));
    st.vt_kind[CodecvtChar] = MakeVtable(e, st, with({"__macky_cvc_always_noconv", "__macky_cv_max_length", "__macky_cv_encoding",
        "__macky_cvc_in", "__macky_cvc_out", "__macky_cvc_unshift", "__macky_cv_length"}));
    st.vt_kind[CodecvtWchar] = MakeVtable(e, st, with({"__macky_cvw_always_noconv", "__macky_cv_max_length", "__macky_cv_encoding",
        "__macky_cvw_in", "__macky_cvw_out", "__macky_cvw_unshift", "__macky_cv_length"}));
    st.vt_kind[CollateChar] = MakeVtable(e, st, with({"__macky_colc_compare", U, "__macky_colc_hash"}));
    st.vt_kind[CollateWchar] = MakeVtable(e, st, with({"__macky_colw_compare", U, "__macky_colw_hash"}));
    st.vt_kind[TimeGetChar] = MakeVtable(e, st, with({U, U, U, U, U, U, U, U}));
}

// A host-built facet of `kind` (refs 0): the object the msvcp140 _Getcat / the classic locale hand out.
uint64_t NewFacet(E& e, St& st, Kind k, uint64_t refs = 0) {
    Build(e, st);
    const uint64_t f = e.HeapAlloc(kKinds[k].size, true);
    if (!f) return 0;
    e.WriteU64(f, st.vt_kind[k]);
    e.WriteU32(f + L::kFacetRefs, static_cast<uint32_t>(refs));
    switch (k) {
        case CtypeChar: e.WriteU64(f + 0x18, kCtypeTable); break;
        case CtypeWchar: e.WriteU64(f + 0x18, kCtypeTable); e.WriteU32(f + 0x34, 1); e.WriteU32(f + 0x38, 1); break;
        case CodecvtWchar: e.WriteU32(f + 0x14, 1); e.WriteU32(f + 0x18, 1); break;
        default: break;
    }
    return f;
}

// ---- _Locimp ----
void LocimpInit(E& e, St& st, uint64_t p, bool transparent) {
    Build(e, st);
    uint8_t zero[L::kLocimpSize] = {};
    e.WriteMem(p, zero, sizeof(zero));
    e.WriteU64(p, st.vt_locimp);
    e.WriteU32(p + L::kFacetRefs, 1); // _Locimp : facet(1)
    Wr8(e, p + L::kLocimpXparent, transparent ? 1 : 0);
}

bool LocimpAddfac(E& e, uint64_t li, uint64_t facet, uint64_t id) {
    uint64_t vec = U64(e, li + L::kLocimpFacetvec), cnt = U64(e, li + L::kLocimpFacetcount);
    if (id >= cnt) {
        const uint64_t n = std::max<uint64_t>(id + 1, 40);
        const uint64_t nv = e.HeapAlloc(8 * n, true);
        if (!nv) return false;
        for (uint64_t i = 0; i < cnt; ++i) e.WriteU64(nv + 8 * i, U64(e, vec + 8 * i));
        if (vec) e.HeapFree(vec);
        vec = nv;
        cnt = n;
        e.WriteU64(li + L::kLocimpFacetvec, vec);
        e.WriteU64(li + L::kLocimpFacetcount, cnt);
    }
    const uint64_t old = U64(e, vec + 8 * id);
    if (old && !FacetRelease(e, old)) return false;
    e.WriteU64(vec + 8 * id, facet);
    return !facet || FacetIncref(e, facet);
}

// Destructor body: releases every facet and frees the vector and the name (not the object itself).
bool LocimpTidy(E& e, uint64_t li) {
    const uint64_t vec = U64(e, li + L::kLocimpFacetvec), cnt = U64(e, li + L::kLocimpFacetcount);
    for (uint64_t i = 0; i < cnt; ++i) {
        const uint64_t f = U64(e, vec + 8 * i);
        if (f && !FacetRelease(e, f)) return false;
    }
    if (vec) e.HeapFree(vec);
    e.WriteU64(li + L::kLocimpFacetvec, 0);
    e.WriteU64(li + L::kLocimpFacetcount, 0);
    YarnSet(e, li + L::kLocimpName, nullptr);
    return true;
}

bool LocimpCopy(E& e, St& st, uint64_t dst, uint64_t src) {
    LocimpInit(e, st, dst, false);
    e.WriteU32(dst + L::kLocimpCatmask, U32(e, src + L::kLocimpCatmask));
    uint32_t x = 0;
    Rd8(e, src + L::kLocimpXparent, x);
    Wr8(e, dst + L::kLocimpXparent, x);
    const uint64_t cnt = U64(e, src + L::kLocimpFacetcount), svec = U64(e, src + L::kLocimpFacetvec);
    if (cnt) {
        const uint64_t v = e.HeapAlloc(8 * cnt, true);
        if (!v) return false;
        e.WriteU64(dst + L::kLocimpFacetvec, v);
        e.WriteU64(dst + L::kLocimpFacetcount, cnt);
        for (uint64_t i = 0; i < cnt; ++i) {
            const uint64_t f = U64(e, svec + 8 * i);
            e.WriteU64(v + 8 * i, f);
            if (f && !FacetIncref(e, f)) return false;
        }
    }
    const uint64_t name = U64(e, src + L::kLocimpName);
    if (name) {
        const std::string n = e.ReadCString(name, 256);
        YarnSet(e, dst + L::kLocimpName, &n);
    }
    return true;
}

// std::locale::_Init: builds the classic locale on first use; returns the global _Locimp.
bool InitLocale(E& e, St& st, bool incref, uint64_t& out) {
    EnsureRegion(e, st);
    Build(e, st);
    uint64_t g = U64(e, Cell(L::kGlobalLocimp));
    if (!g) {
        g = e.HeapAlloc(L::kLocimpSize, true);
        if (!g) return false;
        LocimpInit(e, st, g, false);
        e.WriteU32(g + L::kLocimpCatmask, kCatAll);
        const std::string c = "C";
        YarnSet(e, g + L::kLocimpName, &c);
        for (int k = 0; k < KindCount; ++k) {
            const uint64_t f = NewFacet(e, st, static_cast<Kind>(k));
            if (!f || !LocimpAddfac(e, g, f, AssignId(e, Cell(kKinds[k].id_off)))) return false;
        }
        e.WriteU64(Cell(L::kGlobalLocimp), g);
        e.WriteU64(Cell(L::kClocptr), g);
        e.WriteU64(Cell(L::kClassicLocale), 0);
        e.WriteU64(Cell(L::kClassicLocale) + L::kLocalePtrOff, g);
        if (!FacetIncref(e, g)) return false; // _Clocptr->_Incref()
    }
    if (incref && !FacetIncref(e, g)) return false;
    out = g;
    return true;
}

bool LockAcquire(E& e, St& st, uint32_t kind) {
    if (kind >= 4) return true;
    Lock* l = &st.locks[kind];
    const uint32_t tid = e.CurrentThreadId();
    auto take = [l, tid] {
        if (l->count != 0 && l->owner != tid) return false;
        l->owner = tid;
        ++l->count;
        return true;
    };
    if (take()) return true;
    return e.BlockCurrentThread(take, true, 0, "std::_Lockit " + std::to_string(kind)) == E::WaitResult::Ready;
}
void LockRelease(St& st, uint32_t kind) {
    if (kind >= 4) return;
    if (st.locks[kind].count > 0 && --st.locks[kind].count == 0) st.locks[kind].owner = 0;
}

} // namespace

void RegisterX64Msvcp140LocaleShims(X64HybridExecutor& ex) {
    auto st = std::make_shared<St>();
    auto reg = [&ex](const std::string& name, std::function<bool(X64CpuState&, E&)> fn) { ex.RegisterImport(name, std::move(fn)); };
    // The static region, then the data imports of the loaded image point at it.
    EnsureRegion(ex, *st);
    struct Data { const char* name; uint64_t off; };
    const Data data[] = {
        {"?id@?$ctype@D@std@@2V0locale@2@A", L::kIdCtypeChar},
        {"?id@?$ctype@_W@std@@2V0locale@2@A", L::kIdCtypeWchar},
        {"?id@?$codecvt@DDU_Mbstatet@@@std@@2V0locale@2@A", L::kIdCodecvtChar},
        {"?id@?$codecvt@_WDU_Mbstatet@@@std@@2V0locale@2@A", L::kIdCodecvtWchar},
        {"?id@?$collate@D@std@@2V0locale@2@A", L::kIdCollateChar},
        {"?id@?$collate@_W@std@@2V0locale@2@A", L::kIdCollateWchar},
        {"?id@?$time_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@2V0locale@2@A", L::kIdTimeGetChar},
        {"?_Id_cnt@id@locale@std@@0HA", L::kIdCnt}};
    for (const Data& d : data) ex.PatchImportSlots(d.name, Cell(d.off));

    // Every handler starts by making sure the region exists (a Reset drops it) and, where it needs vtables, building them.
    auto prep = [st](E& e) { EnsureRegion(e, *st); };

    // ---- facet ----
    reg("??0facet@locale@std@@IEAA@_K@Z", [st, prep](X64CpuState& cpu, E& e) {
        prep(e);
        Build(e, *st);
        const uint64_t t = e.Arg(0);
        Ret(cpu, t);
        return e.WriteU64(t, st->vt_facet) && e.WriteU32(t + L::kFacetRefs, static_cast<uint32_t>(e.Arg(1)));
    });
    reg("??1facet@locale@std@@MEAA@XZ", [](X64CpuState&, E&) { return true; });
    reg(kIncref, [](X64CpuState&, E& e) { const uint64_t t = e.Arg(0); return e.WriteU32(t + L::kFacetRefs, U32(e, t + L::kFacetRefs) + 1); });
    reg(kDecref, [](X64CpuState& cpu, E& e) {
        const uint64_t t = e.Arg(0);
        const int32_t refs = static_cast<int32_t>(U32(e, t + L::kFacetRefs)) - 1;
        e.WriteU32(t + L::kFacetRefs, static_cast<uint32_t>(refs < 0 ? 0 : refs));
        Ret(cpu, refs == 0 ? t : 0);
        return true;
    });
    reg("?_Getcat@facet@locale@std@@SA_KPEAPEBV123@PEBV23@@Z", [](X64CpuState& cpu, E&) { Ret(cpu, ~0ull); return true; });
    reg("?_Facet_Register@std@@YAXPEAV_Facet_base@1@@Z", [st](X64CpuState&, E& e) { st->registered.push_back(e.Arg(0)); return true; });
    reg("__macky_facet_vdtor", [](X64CpuState& cpu, E& e) {
        const uint64_t t = e.Arg(0);
        Ret(cpu, t);
        if (e.Arg(1) & 1) e.HeapFree(t);
        return true;
    });
    reg("__macky_unimplemented_virtual", [](X64CpuState&, E&) { return false; });

    // ---- _Lockit ----
    reg("??0_Lockit@std@@QEAA@H@Z", [st, prep](X64CpuState& cpu, E& e) {
        prep(e);
        const uint64_t t = e.Arg(0);
        const uint32_t kind = static_cast<uint32_t>(e.Arg(1));
        Ret(cpu, t);
        if (!e.WriteU32(t, kind)) return false;
        return LockAcquire(e, *st, kind);
    });
    reg("??0_Lockit@std@@QEAA@XZ", [st, prep](X64CpuState& cpu, E& e) {
        prep(e);
        const uint64_t t = e.Arg(0);
        Ret(cpu, t);
        return e.WriteU32(t, 0) && LockAcquire(e, *st, 0);
    });
    reg("??1_Lockit@std@@QEAA@XZ", [st](X64CpuState&, E& e) { LockRelease(*st, U32(e, e.Arg(0))); return true; });

    // ---- locale::id ----
    reg("??Bid@locale@std@@QEAA_KXZ", [st, prep](X64CpuState& cpu, E& e) {
        prep(e);
        Ret(cpu, AssignId(e, e.Arg(0)));
        return true;
    });
    reg("??0id@locale@std@@QEAA@_K@Z", [](X64CpuState& cpu, E& e) { Ret(cpu, e.Arg(0)); return e.WriteU64(e.Arg(0), e.Arg(1)); });

    // ---- locale statics ----
    reg("?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z", [st](X64CpuState& cpu, E& e) {
        uint64_t g = 0;
        if (!InitLocale(e, *st, (e.Arg(0) & 0xFF) != 0, g)) return false;
        Ret(cpu, g);
        return true;
    });
    reg("?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ", [st](X64CpuState& cpu, E& e) {
        uint64_t g = 0;
        if (!InitLocale(e, *st, false, g)) return false;
        Ret(cpu, U64(e, Cell(L::kGlobalLocimp)));
        return true;
    });
    reg("?_Setgloballocale@locale@std@@CAXPEAX@Z", [st, prep](X64CpuState&, E& e) {
        prep(e);
        return e.WriteU64(Cell(L::kGlobalLocimp), e.Arg(0));
    });
    reg("?classic@locale@std@@SAAEBV12@XZ", [st](X64CpuState& cpu, E& e) {
        uint64_t g = 0;
        if (!InitLocale(e, *st, false, g)) return false;
        Ret(cpu, Cell(L::kClassicLocale));
        return true;
    });
    // std::locale itself (16 bytes on MSVC x64: +0x00 pad, +0x08 _Locimp* _Ptr): default ctor, copy ctor, dtor.
    reg("??0locale@std@@QEAA@XZ", [st](X64CpuState& cpu, E& e) {
        const uint64_t t = e.Arg(0); // read first: InitLocale may run guest code (CallGuest clobbers the argument registers)
        uint64_t g = 0;
        if (!InitLocale(e, *st, true, g)) return false;
        Ret(cpu, t);
        return e.WriteU64(t, 0) && e.WriteU64(t + L::kLocalePtrOff, g);
    });
    reg("??0locale@std@@QEAA@AEBV01@@Z", [](X64CpuState& cpu, E& e) {
        const uint64_t dst = e.Arg(0);
        const uint64_t p = U64(e, e.Arg(1) + L::kLocalePtrOff);
        Ret(cpu, dst);
        return e.WriteU64(dst, 0) && e.WriteU64(dst + L::kLocalePtrOff, p) && (!p || FacetIncref(e, p));
    });
    reg("??1locale@std@@QEAA@XZ", [](X64CpuState&, E& e) {
        const uint64_t p = U64(e, e.Arg(0) + L::kLocalePtrOff);
        return !p || FacetRelease(e, p);
    });

    // ---- _Locimp ----
    reg("__macky_locimp_vdtor", [](X64CpuState& cpu, E& e) {
        const uint64_t t = e.Arg(0), flags = e.Arg(1);
        if (!LocimpTidy(e, t)) return false;
        if (flags & 1) e.HeapFree(t);
        Ret(cpu, t);
        return true;
    });
    reg("??1_Locimp@locale@std@@MEAA@XZ", [](X64CpuState&, E& e) { return LocimpTidy(e, e.Arg(0)); });
    reg("?_Locimp_dtor@_Locimp@locale@std@@CAXPEAV123@@Z", [](X64CpuState&, E& e) { return LocimpTidy(e, e.Arg(0)); });
    reg("??0_Locimp@locale@std@@AEAA@_N@Z", [st, prep](X64CpuState& cpu, E& e) {
        prep(e);
        LocimpInit(e, *st, e.Arg(0), (e.Arg(1) & 0xFF) != 0);
        Ret(cpu, e.Arg(0));
        return true;
    });
    auto copy_ctor = [st, prep](X64CpuState& cpu, E& e) {
        prep(e);
        const uint64_t t = e.Arg(0);
        if (!LocimpCopy(e, *st, t, e.Arg(1))) return false;
        Ret(cpu, t);
        return true;
    };
    reg("??0_Locimp@locale@std@@AEAA@AEBV012@@Z", copy_ctor);
    reg("?_Locimp_ctor@_Locimp@locale@std@@CAXPEAV123@AEBV123@@Z", copy_ctor);
    reg("?_New_Locimp@_Locimp@locale@std@@CAPEAV123@AEBV123@@Z", [st, prep](X64CpuState& cpu, E& e) {
        prep(e);
        const uint64_t p = e.HeapAlloc(L::kLocimpSize, true);
        if (!p || !LocimpCopy(e, *st, p, e.Arg(0))) return false;
        Ret(cpu, p);
        return true;
    });
    reg("?_New_Locimp@_Locimp@locale@std@@CAPEAV123@_N@Z", [st, prep](X64CpuState& cpu, E& e) {
        prep(e);
        const uint64_t p = e.HeapAlloc(L::kLocimpSize, true);
        if (!p) return false;
        LocimpInit(e, *st, p, (e.Arg(0) & 0xFF) != 0);
        Ret(cpu, p);
        return true;
    });
    reg("?_Locimp_Addfac@_Locimp@locale@std@@CAXPEAV123@PEAVfacet@23@_K@Z",
        [](X64CpuState&, E& e) { return LocimpAddfac(e, e.Arg(0), e.Arg(1), e.Arg(2)); });
    reg("?_Addfac@_Locimp@locale@std@@AEAAXPEAVfacet@23@_K@Z",
        [](X64CpuState&, E& e) { return LocimpAddfac(e, e.Arg(0), e.Arg(1), e.Arg(2)); });

    // ---- _Locinfo (guest object, 0x68 bytes: _Lockit, then six _Yarn) and _Yarn<char> ----
    auto locinfo_ctor = [st, prep](X64CpuState& cpu, E& e, uint64_t name_va) {
        prep(e);
        const uint64_t t = e.Arg(0);
        Ret(cpu, t);
        uint8_t zero[0x68] = {};
        if (!e.WriteMem(t, zero, sizeof(zero)) || !LockAcquire(e, *st, 0)) return false;
        const std::string n = name_va ? e.ReadCString(name_va, 256) : std::string("C");
        YarnSet(e, t + 0x48, &n);
        YarnSet(e, t + 0x58, &n);
        return true;
    };
    reg("??0_Locinfo@std@@QEAA@PEBD@Z", [locinfo_ctor](X64CpuState& cpu, E& e) { return locinfo_ctor(cpu, e, e.Arg(1)); });
    reg("??0_Locinfo@std@@QEAA@HPEBD@Z", [locinfo_ctor](X64CpuState& cpu, E& e) { return locinfo_ctor(cpu, e, e.Arg(2)); });
    reg("??0_Locinfo@std@@QEAA@XZ", [locinfo_ctor](X64CpuState& cpu, E& e) { return locinfo_ctor(cpu, e, 0); });
    reg("??1_Locinfo@std@@QEAA@XZ", [st](X64CpuState&, E& e) {
        const uint64_t t = e.Arg(0);
        for (uint64_t off : {0x8ull, 0x18ull, 0x28ull, 0x38ull, 0x48ull, 0x58ull}) YarnSet(e, t + off, nullptr);
        LockRelease(*st, 0);
        return true;
    });
    // Struct returns: this in RCX, hidden return pointer in RDX (MSVC x64).
    reg("?_Getcoll@_Locinfo@std@@QEBA?AU_Collvec@@XZ", [](X64CpuState& cpu, E& e) {
        Ret(cpu, e.Arg(1));
        const uint64_t z[2] = {0, 0}; // _Page 0, _LocaleName NULL ("C")
        return e.WriteMem(e.Arg(1), z, 16);
    });
    reg("?_Getctype@_Locinfo@std@@QEBA?AU_Ctypevec@@XZ", [](X64CpuState& cpu, E& e) {
        Ret(cpu, e.Arg(1));
        const uint64_t v[4] = {0, kCtypeTable, 0, 0};
        return e.WriteMem(e.Arg(1), v, 32);
    });
    reg("?_Getcvt@_Locinfo@std@@QEBA?AU_Cvtvec@@XZ", [](X64CpuState& cpu, E& e) {
        Ret(cpu, e.Arg(1));
        uint8_t v[44] = {};
        const uint32_t mb = 1, cl = 1;
        std::memcpy(v + 4, &mb, 4);
        std::memcpy(v + 8, &cl, 4);
        return e.WriteMem(e.Arg(1), v, sizeof(v));
    });
    reg("??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z", [](X64CpuState& cpu, E& e) {
        Ret(cpu, e.Arg(0));
        if (e.Arg(1)) { const std::string s = e.ReadCString(e.Arg(1), 4096); YarnSet(e, e.Arg(0), &s); }
        else YarnSet(e, e.Arg(0), nullptr);
        return true;
    });

    // ---- _Getcat (creates the facet when *ppf is NULL) and the facet constructors ----
    auto getcat = [st, prep](Kind k) {
        return [st, prep, k](X64CpuState& cpu, E& e) {
            prep(e);
            const uint64_t ppf = e.Arg(0);
            if (U64(e, ppf) == 0) {
                const uint64_t f = NewFacet(e, *st, k);
                if (!f || !e.WriteU64(ppf, f)) return false;
            }
            Ret(cpu, static_cast<uint64_t>(kKinds[k].getcat));
            return true;
        };
    };
    reg("?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", getcat(CtypeChar));
    reg("?_Getcat@?$ctype@_W@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", getcat(CtypeWchar));
    reg("?_Getcat@?$codecvt@DDU_Mbstatet@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", getcat(CodecvtChar));
    reg("?_Getcat@?$time_get@DV?$istreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z",
        getcat(TimeGetChar));
    reg("??0?$codecvt@_WDU_Mbstatet@@@std@@QEAA@_K@Z", [st, prep](X64CpuState& cpu, E& e) {
        prep(e);
        Build(e, *st);
        const uint64_t t = e.Arg(0);
        Ret(cpu, t);
        // vptr, refs and the first three _Cvtvec fields only (page 0, mbcurmax 1, isclocale 1): the "C" locale.
        return e.WriteU64(t, st->vt_kind[CodecvtWchar]) && e.WriteU32(t + 8, static_cast<uint32_t>(e.Arg(1))) &&
               e.WriteU32(t + 0x10, 0) && e.WriteU32(t + 0x14, 1) && e.WriteU32(t + 0x18, 1);
    });
    reg("??1?$codecvt@_WDU_Mbstatet@@@std@@MEAA@XZ", [](X64CpuState&, E&) { return true; });

    // ---- imported non-virtual wrappers: they call the vtable slot, so a guest-derived facet is honoured ----
    auto virt = [](unsigned slot, int nargs, uint64_t mask) {
        return [slot, nargs, mask](X64CpuState& cpu, E& e) {
            uint64_t a[8] = {};
            for (int i = 0; i < nargs; ++i) a[i] = e.Arg(i);
            uint64_t r = 0;
            bool ok = false;
            switch (nargs) {
                case 2: ok = CallVirt(e, a[0], slot, {a[0], a[1]}, &r); break;
                case 3: ok = CallVirt(e, a[0], slot, {a[0], a[1], a[2]}, &r); break;
                case 5: ok = CallVirt(e, a[0], slot, {a[0], a[1], a[2], a[3], a[4]}, &r); break;
                case 1: ok = CallVirt(e, a[0], slot, {a[0]}, &r); break;
                default: ok = CallVirt(e, a[0], slot, {a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]}, &r); break;
            }
            if (!ok) return false;
            Ret(cpu, r & mask);
            return true;
        };
    };
    reg("?tolower@?$ctype@D@std@@QEBAPEBDPEADPEBD@Z", virt(3, 3, ~0ull));
    reg("?tolower@?$ctype@D@std@@QEBADD@Z", virt(4, 2, 0xFF));
    reg("?toupper@?$ctype@D@std@@QEBADD@Z", virt(6, 2, 0xFF));
    reg("?is@?$ctype@_W@std@@QEBA_NF_W@Z", [](X64CpuState& cpu, E& e) {
        uint64_t r = 0;
        if (!CallVirt(e, e.Arg(0), 4, {e.Arg(0), e.Arg(1) & 0xFFFF, e.Arg(2) & 0xFFFF}, &r)) return false;
        Ret(cpu, r & 0xFF);
        return true;
    });
    reg("?tolower@?$ctype@_W@std@@QEBAPEB_WPEA_WPEB_W@Z", virt(7, 3, ~0ull));
    reg("?tolower@?$ctype@_W@std@@QEBA_W_W@Z", virt(8, 2, 0xFFFF));
    reg("?toupper@?$ctype@_W@std@@QEBA_W_W@Z", virt(10, 2, 0xFFFF));
    reg("?widen@?$ctype@_W@std@@QEBA_WD@Z", [](X64CpuState& cpu, E& e) {
        uint64_t r = 0;
        if (!CallVirt(e, e.Arg(0), 12, {e.Arg(0), e.Arg(1) & 0xFF}, &r)) return false;
        Ret(cpu, r & 0xFFFF);
        return true;
    });
    reg("?always_noconv@codecvt_base@std@@QEBA_NXZ", virt(3, 1, 0xFF));
    const uint64_t kInt = 0xFFFFFFFFull;
    reg("?in@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z", virt(6, 8, kInt));
    reg("?out@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z", virt(7, 8, kInt));
    reg("?unshift@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEAD1AEAPEAD@Z", virt(8, 5, kInt));
    reg("?in@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEA_W3AEAPEA_W@Z", virt(6, 8, kInt));
    reg("?out@?$codecvt@_WDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEB_W1AEAPEB_WPEAD3AEAPEAD@Z", virt(7, 8, kInt));

    // ---- default virtuals of the host facets ("C" locale) ----
    auto case_range = [](int w, bool upper) {
        return [w, upper](X64CpuState& cpu, E& e) {
            for (uint64_t p = e.Arg(1); p < e.Arg(2); p += w) {
                uint32_t c = 0;
                if (!RdU(e, p, w, c) || !WrU(e, p, w, upper ? Upper(c) : Lower(c))) return false;
            }
            Ret(cpu, e.Arg(2));
            return true;
        };
    };
    auto case_ch = [](int w, bool upper) {
        return [w, upper](X64CpuState& cpu, E& e) {
            const uint32_t c = static_cast<uint32_t>(e.Arg(1)) & (w == 1 ? 0xFF : 0xFFFF);
            Ret(cpu, upper ? Upper(c) : Lower(c));
            return true;
        };
    };
    reg("__macky_ctc_tolower_r", case_range(1, false));
    reg("__macky_ctc_tolower_c", case_ch(1, false));
    reg("__macky_ctc_toupper_r", case_range(1, true));
    reg("__macky_ctc_toupper_c", case_ch(1, true));
    reg("__macky_ctw_tolower_r", case_range(2, false));
    reg("__macky_ctw_tolower_c", case_ch(2, false));
    reg("__macky_ctw_toupper_r", case_range(2, true));
    reg("__macky_ctw_toupper_c", case_ch(2, true));
    // widen: (this, first, last, dest) / (this, ch);  narrow: (this, first, last, dflt, dest) / (this, ch, dflt)
    auto widen_r = [](int sw, int dw) {
        return [sw, dw](X64CpuState& cpu, E& e) {
            uint64_t d = e.Arg(3);
            for (uint64_t p = e.Arg(1); p < e.Arg(2); p += sw, d += dw) {
                uint32_t c = 0;
                if (!RdU(e, p, sw, c) || !WrU(e, d, dw, c & 0xFF)) return false;
            }
            Ret(cpu, e.Arg(2));
            return true;
        };
    };
    reg("__macky_ctc_widen_r", widen_r(1, 1));
    reg("__macky_ctw_widen_r", widen_r(1, 2));
    reg("__macky_ctc_widen_c", [](X64CpuState& cpu, E& e) { Ret(cpu, e.Arg(1) & 0xFF); return true; });
    reg("__macky_ctw_widen_c", [](X64CpuState& cpu, E& e) { Ret(cpu, e.Arg(1) & 0xFF); return true; });
    auto narrow_r = [](int sw) {
        return [sw](X64CpuState& cpu, E& e) {
            uint64_t d = e.Arg(4);
            const uint32_t dflt = static_cast<uint32_t>(e.Arg(3)) & 0xFF;
            for (uint64_t p = e.Arg(1); p < e.Arg(2); p += sw, ++d) {
                uint32_t c = 0;
                if (!RdU(e, p, sw, c) || !Wr8(e, d, c < 256 ? c : dflt)) return false;
            }
            Ret(cpu, e.Arg(2));
            return true;
        };
    };
    reg("__macky_ctc_narrow_r", narrow_r(1));
    reg("__macky_ctw_narrow_r", narrow_r(2));
    reg("__macky_ctc_narrow_c", [](X64CpuState& cpu, E& e) { Ret(cpu, e.Arg(1) & 0xFF); return true; });
    reg("__macky_ctw_narrow_c", [](X64CpuState& cpu, E& e) {
        const uint32_t c = static_cast<uint32_t>(e.Arg(1)) & 0xFFFF;
        Ret(cpu, c < 256 ? c : (e.Arg(2) & 0xFF));
        return true;
    });
    auto mask_of = [](uint32_t c) -> uint32_t { return c < 128 ? CType(c) : 0; };
    reg("__macky_ctw_is_c", [mask_of](X64CpuState& cpu, E& e) {
        Ret(cpu, (mask_of(static_cast<uint32_t>(e.Arg(2)) & 0xFFFF) & (e.Arg(1) & 0xFFFF)) != 0);
        return true;
    });
    reg("__macky_ctw_is_r", [mask_of](X64CpuState& cpu, E& e) {
        uint64_t d = e.Arg(3);
        for (uint64_t p = e.Arg(1); p < e.Arg(2); p += 2, d += 2) {
            uint32_t c = 0;
            if (!Rd16(e, p, c) || !Wr16(e, d, mask_of(c))) return false;
        }
        Ret(cpu, e.Arg(2));
        return true;
    });
    auto scan = [mask_of](bool want) {
        return [mask_of, want](X64CpuState& cpu, E& e) {
            const uint64_t m = e.Arg(1) & 0xFFFF, last = e.Arg(3);
            uint64_t p = e.Arg(2);
            for (; p < last; p += 2) {
                uint32_t c = 0;
                if (!Rd16(e, p, c)) return false;
                if (((mask_of(c) & m) != 0) == want) break;
            }
            Ret(cpu, p);
            return true;
        };
    };
    reg("__macky_ctw_scan_is", scan(true));
    reg("__macky_ctw_scan_not", scan(false));

    // codecvt<char,char>: no conversion. codecvt<wchar_t,char> in the "C" locale: byte <-> UCHAR wchar_t, wchar_t > 0xFF is an error.
    // (this, state, first1, last1, mid1&, first2, last2, mid2&); result: ok 0, partial 1, error 2, noconv 3.
    reg("__macky_cvc_always_noconv", [](X64CpuState& cpu, E&) { Ret(cpu, 1); return true; });
    reg("__macky_cvw_always_noconv", [](X64CpuState& cpu, E&) { Ret(cpu, 0); return true; });
    reg("__macky_cv_max_length", [](X64CpuState& cpu, E&) { Ret(cpu, 1); return true; });
    reg("__macky_cv_encoding", [](X64CpuState& cpu, E&) { Ret(cpu, 1); return true; });
    auto noconv = [](X64CpuState& cpu, E& e) {
        Ret(cpu, 3);
        return e.WriteU64(e.Arg(4), e.Arg(2)) && e.WriteU64(e.Arg(7), e.Arg(5));
    };
    reg("__macky_cvc_in", noconv);
    reg("__macky_cvc_out", noconv);
    reg("__macky_cvc_unshift", [](X64CpuState& cpu, E& e) { Ret(cpu, 3); return e.WriteU64(e.Arg(4), e.Arg(2)); });
    reg("__macky_cvw_unshift", [](X64CpuState& cpu, E& e) { Ret(cpu, 0); return e.WriteU64(e.Arg(4), e.Arg(2)); });
    reg("__macky_cv_length", [](X64CpuState& cpu, E& e) {
        // (this, state, first, last, max)
        const uint64_t n = e.Arg(3) > e.Arg(2) ? e.Arg(3) - e.Arg(2) : 0;
        Ret(cpu, std::min<uint64_t>(n, e.Arg(4) & 0xFFFFFFFFull));
        return true;
    });
    auto convert = [](int sw, int dw) {
        return [sw, dw](X64CpuState& cpu, E& e) {
            const uint64_t f1 = e.Arg(2), l1 = e.Arg(3), f2 = e.Arg(5), l2 = e.Arg(6);
            const uint64_t avail = l1 > f1 ? (l1 - f1) / sw : 0, room = l2 > f2 ? (l2 - f2) / dw : 0;
            uint64_t i = 0;
            uint32_t result = 0;
            for (; i < std::min(avail, room); ++i) {
                uint32_t c = 0;
                if (!RdU(e, f1 + i * sw, sw, c)) return false;
                if (dw == 1 && c > 0xFF) { result = 2; break; }
                if (!WrU(e, f2 + i * dw, dw, c)) return false;
            }
            if (result == 0 && i < avail) result = 1;
            Ret(cpu, result);
            return e.WriteU64(e.Arg(4), f1 + i * sw) && e.WriteU64(e.Arg(7), f2 + i * dw);
        };
    };
    reg("__macky_cvw_in", convert(1, 2));
    reg("__macky_cvw_out", convert(2, 1));

    // collate: compare(this, b1, e1, b2, e2), hash(this, b, e) (FNV-1a 64 over the bytes, as _Hash_array_representation).
    auto compare = [](int w) {
        return [w](X64CpuState& cpu, E& e) {
            uint64_t a = e.Arg(1), ae = e.Arg(2), b = e.Arg(3), be = e.Arg(4);
            int r = 0;
            for (; r == 0 && a < ae && b < be; a += w, b += w) {
                uint32_t x = 0, y = 0;
                if (!RdU(e, a, w, x) || !RdU(e, b, w, y)) return false;
                r = x < y ? -1 : x > y ? 1 : 0;
            }
            if (r == 0) r = (a < ae) ? 1 : (b < be) ? -1 : 0;
            Ret(cpu, static_cast<uint32_t>(r));
            return true;
        };
    };
    reg("__macky_colc_compare", compare(1));
    reg("__macky_colw_compare", compare(2));
    auto hash = [](int w) {
        return [w](X64CpuState& cpu, E& e) {
            uint64_t h = 14695981039346656037ull;
            for (uint64_t p = e.Arg(1); p < e.Arg(2); p += w) {
                uint32_t c = 0;
                if (!RdU(e, p, w, c)) return false;
                for (int i = 0; i < w; ++i) h = (h ^ ((c >> (8 * i)) & 0xFF)) * 1099511628211ull;
            }
            Ret(cpu, h);
            return true;
        };
    };
    reg("__macky_colc_hash", hash(1));
    reg("__macky_colw_hash", hash(2));

    // ---- msvcp140 collation helpers (the "C" locale: ordinal order, transform = copy) ----
    auto coll = [](int w) {
        return [w](X64CpuState& cpu, E& e) {
            uint64_t a = e.Arg(0), ae = e.Arg(1), b = e.Arg(2), be = e.Arg(3);
            int r = 0;
            for (; r == 0 && a < ae && b < be; a += w, b += w) {
                uint32_t x = 0, y = 0;
                if (!RdU(e, a, w, x) || !RdU(e, b, w, y)) return false;
                r = x < y ? -1 : x > y ? 1 : 0;
            }
            if (r == 0) r = (a < ae) ? 1 : (b < be) ? -1 : 0;
            Ret(cpu, static_cast<uint32_t>(r));
            return true;
        };
    };
    reg("_Strcoll", coll(1));
    reg("_Wcscoll", coll(2));
    auto xfrm = [](int w) {
        return [w](X64CpuState& cpu, E& e) {
            const uint64_t d = e.Arg(0), de = e.Arg(1), s = e.Arg(2), se = e.Arg(3);
            const uint64_t n = se > s ? (se - s) / w : 0, room = de > d ? (de - d) / w : 0;
            for (uint64_t i = 0; i < std::min(n, room); ++i) {
                uint32_t c = 0;
                if (!RdU(e, s + i * w, w, c) || !WrU(e, d + i * w, w, c)) return false;
            }
            Ret(cpu, n);
            return true;
        };
    };
    reg("_Strxfrm", xfrm(1));
    reg("_Wcsxfrm", xfrm(2));
}

} // namespace macky
