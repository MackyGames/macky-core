// oleaut32.dll BSTR / VARIANT shims for PE32+ guests (see the header).

#include "macky/x64_recomp/x64_shims_oleaut32.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace macky {

namespace {

using R = X64CpuState;
using namespace oleaut32;
void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

constexpr uint64_t kMaxBstrBytes = 0x7FFFFFF0ull; // Windows refuses lengths that overflow the prefix + terminator

// ---- BSTR ---------------------------------------------------------------------------------------------------------

// Allocates prefix + data + NUL. `src` (guest VA) may be 0 (zero-filled). Returns the BSTR (block + 4) or 0.
uint64_t BstrAlloc(X64HybridExecutor& e, uint64_t src, uint64_t byte_len) {
    if (byte_len > kMaxBstrBytes) return 0;
    const uint64_t blk = e.HeapAlloc(4 + byte_len + 2, true);
    if (!blk) return 0;
    if (!e.WriteU32(blk, static_cast<uint32_t>(byte_len))) { e.HeapFree(blk); return 0; }
    if (src && byte_len) {
        std::vector<uint8_t> tmp(byte_len);
        if (!e.ReadMem(src, tmp.data(), tmp.size()) || !e.WriteMem(blk + 4, tmp.data(), tmp.size())) { e.HeapFree(blk); return 0; }
    }
    return blk + 4;
}

uint64_t BstrByteLen(X64HybridExecutor& e, uint64_t bstr) {
    uint32_t n = 0;
    if (!bstr || !e.ReadU32(bstr - 4, n)) return 0;
    return n;
}

void BstrFree(X64HybridExecutor& e, uint64_t bstr) {
    if (bstr && bstr >= 4) e.HeapFree(bstr - 4); // not a live block -> ignored (false)
}

uint64_t WcsLen(X64HybridExecutor& e, uint64_t p) { // UTF-16 code units before the NUL
    uint64_t n = 0;
    for (;;) {
        uint16_t c = 0;
        if (!e.ReadMem(p + 2 * n, &c, 2) || c == 0) return n;
        ++n;
    }
}

std::u16string BstrToString(X64HybridExecutor& e, uint64_t bstr) {
    const uint64_t n = BstrByteLen(e, bstr) / 2;
    std::u16string s(n, u'\0');
    if (n) e.ReadMem(bstr, s.data(), n * 2);
    return s;
}

uint64_t BstrFromString(X64HybridExecutor& e, const std::u16string& s) {
    const uint64_t b = BstrAlloc(e, 0, s.size() * 2);
    if (b && !s.empty()) e.WriteMem(b, s.data(), s.size() * 2);
    return b;
}

// BOOL SysReAllocStringLen(BSTR* pbstr, const OLECHAR* psz, UINT len [, bytes]): allocates the new string before freeing the
// old one, so `psz` may point into it. A NULL psz keeps the old contents up to the new length.
uint32_t ReAlloc(X64HybridExecutor& e, uint64_t pp, uint64_t psz, uint64_t byte_len) {
    uint64_t old = 0;
    if (!pp || !e.ReadU64(pp, old)) return 0;
    uint64_t nb = 0;
    if (psz) nb = BstrAlloc(e, psz, byte_len);
    else {
        nb = BstrAlloc(e, 0, byte_len);
        const uint64_t keep = std::min<uint64_t>(byte_len, BstrByteLen(e, old));
        if (nb && keep) { std::vector<uint8_t> t(keep); if (e.ReadMem(old, t.data(), keep)) e.WriteMem(nb, t.data(), keep); }
    }
    if (!nb) return 0;
    e.WriteU64(pp, nb);
    BstrFree(e, old);
    return 1;
}

// ---- VARIANT ------------------------------------------------------------------------------------------------------

uint16_t VtOf(X64HybridExecutor& e, uint64_t v) { uint16_t vt = 0; e.ReadMem(v, &vt, 2); return vt; }
void SetVt(X64HybridExecutor& e, uint64_t v, uint16_t vt) { e.WriteMem(v, &vt, 2); }

bool ScalarBase(uint16_t b) { return (b >= kVtI2 && b <= kVtBool && b != kVtVariant) || b == kVtUnknown || b == kVtDecimal || (b >= kVtI1 && b <= kVtUint); }

bool ValidVt(uint16_t vt) {
    if (vt & kVtVector) return false;
    const uint16_t base = vt & 0x0FFF;
    if (vt & (kVtByref | kVtArray)) return ScalarBase(base) || base == kVtVariant;
    return base == kVtEmpty || base == kVtNull || base == kVtRecord || ScalarBase(base);
}

// vt is a variant by reference or array: the union holds a pointer the variant does not own.
bool Owns(uint16_t vt) { return !(vt & (kVtByref | kVtArray)); }

// IUnknown slots: 0 QueryInterface, 1 AddRef, 2 Release.
void CallComSlot(X64HybridExecutor& e, uint64_t obj, int slot) {
    uint64_t vtbl = 0, fn = 0;
    if (!obj || !e.ReadU64(obj, vtbl) || !e.ReadU64(vtbl + 8ull * slot, fn) || !fn) return;
    e.CallGuest(fn, {obj});
}

uint32_t VariantClearImpl(X64HybridExecutor& e, uint64_t v) {
    if (!v) return kEInvalidArg;
    const uint16_t vt = VtOf(e, v);
    if (!ValidVt(vt)) return kDispEBadVarType;
    if (Owns(vt)) {
        uint64_t p = 0;
        e.ReadU64(v + kVariantDataOffset, p);
        if (vt == kVtBstr) BstrFree(e, p);
        else if (vt == kVtUnknown || vt == kVtDispatch) CallComSlot(e, p, 2);
    }
    SetVt(e, v, kVtEmpty);
    return kSOk;
}

uint32_t VariantCopyImpl(X64HybridExecutor& e, uint64_t dst, uint64_t src) {
    if (!dst || !src) return kEInvalidArg;
    const uint16_t vt = VtOf(e, src);
    if (!ValidVt(vt)) return kDispEBadVarType;
    if (dst == src) return kSOk;
    std::vector<uint8_t> raw(kSizeofVariant);
    if (!e.ReadMem(src, raw.data(), raw.size())) return kEInvalidArg;
    uint64_t p = 0;
    std::memcpy(&p, raw.data() + kVariantDataOffset, 8);
    uint64_t dup = p;
    if (Owns(vt) && vt == kVtBstr && p) { // an independent string, never shared with the source
        dup = BstrAlloc(e, p, BstrByteLen(e, p));
        if (!dup) return kEOutOfMemory;
    }
    const uint32_t hr = VariantClearImpl(e, dst);
    if (hr != kSOk) { if (dup != p) BstrFree(e, dup); return hr; }
    std::memcpy(raw.data() + kVariantDataOffset, &dup, 8);
    if (Owns(vt) && (vt == kVtUnknown || vt == kVtDispatch)) CallComSlot(e, p, 1);
    e.WriteMem(dst, raw.data(), raw.size());
    return kSOk;
}

// Scalar value pulled out of a VARIANT for VariantChangeType.
struct Num {
    enum Kind { Int, Uint, Real, Str } kind = Int;
    int64_t i = 0;
    uint64_t u = 0;
    double d = 0;
    std::u16string s;
};

bool Load(X64HybridExecutor& e, uint64_t v, Num& n) {
    const uint16_t vt = VtOf(e, v);
    if (vt & (kVtByref | kVtArray)) return false;
    uint64_t raw = 0;
    e.ReadU64(v + kVariantDataOffset, raw);
    switch (vt) {
        case kVtEmpty: n.kind = Num::Int; n.i = 0; return true;
        case kVtI1: n.i = static_cast<int8_t>(raw); return true;
        case kVtUi1: n.i = static_cast<uint8_t>(raw); return true;
        case kVtI2: n.i = static_cast<int16_t>(raw); return true;
        case kVtBool: n.i = static_cast<int16_t>(raw) ? -1 : 0; return true;
        case kVtUi2: n.i = static_cast<uint16_t>(raw); return true;
        case kVtI4: case kVtInt: n.i = static_cast<int32_t>(raw); return true;
        case kVtUi4: case kVtUint: n.i = static_cast<uint32_t>(raw); return true;
        case kVtI8: n.i = static_cast<int64_t>(raw); return true;
        case kVtUi8: n.kind = Num::Uint; n.u = raw; return true;
        case kVtR4: { float f; uint32_t b = static_cast<uint32_t>(raw); std::memcpy(&f, &b, 4); n.kind = Num::Real; n.d = f; return true; }
        case kVtR8: n.kind = Num::Real; std::memcpy(&n.d, &raw, 8); return true;
        case kVtBstr: n.kind = Num::Str; n.s = BstrToString(e, raw); return true;
        default: return false;
    }
}

std::string Narrow(const std::u16string& s) { std::string o; for (char16_t c : s) o.push_back(c < 0x80 ? static_cast<char>(c) : '?'); return o; }

// Converts a loaded string to a number (real when it has a fraction / exponent).
bool Parse(const std::u16string& w, Num& out) {
    std::string s = Narrow(w);
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    if (a == std::string::npos) return false;
    s = s.substr(a, b - a + 1);
    std::string lower;
    for (char c : s) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (lower == "true") { out.kind = Num::Int; out.i = -1; return true; }
    if (lower == "false") { out.kind = Num::Int; out.i = 0; return true; }
    char* end = nullptr;
    const double d = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || *end) return false;
    out.kind = Num::Real; out.d = d;
    return true;
}

double AsReal(const Num& n) { return n.kind == Num::Real ? n.d : n.kind == Num::Uint ? static_cast<double>(n.u) : static_cast<double>(n.i); }

std::u16string Widen(const std::string& s) { return std::u16string(s.begin(), s.end()); }

std::u16string ToText(const Num& n, uint16_t from_vt) {
    char buf[64];
    if (from_vt == kVtBool) return n.i ? u"True" : u"False";
    if (n.kind == Num::Real) { std::snprintf(buf, sizeof buf, from_vt == kVtR4 ? "%.7g" : "%.15g", n.d); return Widen(buf); }
    if (n.kind == Num::Uint) { std::snprintf(buf, sizeof buf, "%llu", static_cast<unsigned long long>(n.u)); return Widen(buf); }
    std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(n.i));
    return Widen(buf);
}

// Rounds half to even (what oleaut32 does) and range-checks into [lo, hi].
bool ToInt(const Num& n, long double lo, long double hi, int64_t& out) {
    if (n.kind == Num::Uint) { if (n.u > static_cast<uint64_t>(hi)) return false; out = static_cast<int64_t>(n.u); return true; }
    if (n.kind == Num::Int) { if (n.i < lo || n.i > hi) return false; out = n.i; return true; }
    if (std::isnan(n.d)) return false;
    const double r = std::nearbyint(n.d); // default rounding mode: to nearest even
    if (r < lo || r > hi) return false;
    out = static_cast<int64_t>(r);
    return true;
}

uint32_t ChangeType(X64HybridExecutor& e, uint64_t dst, uint64_t src, uint16_t vt) {
    if (!dst || !src) return kEInvalidArg;
    const uint16_t from = VtOf(e, src);
    if (!ValidVt(from) || !ValidVt(vt) || (vt & (kVtByref | kVtArray))) return kDispEBadVarType;
    if (from == vt) return dst == src ? kSOk : VariantCopyImpl(e, dst, src);
    Num n;
    if (!Load(e, src, n)) return kDispETypeMismatch;
    uint64_t out = 0; // union contents for the target type
    if (vt == kVtBstr) {
        const uint64_t b = from == kVtEmpty ? BstrAlloc(e, 0, 0) : BstrFromString(e, ToText(n, from));
        if (!b) return kEOutOfMemory;
        out = b;
    } else {
        if (n.kind == Num::Str) { Num p; if (!Parse(n.s, p)) return kDispETypeMismatch; n = p; }
        int64_t v = 0;
        switch (vt) {
            case kVtR8: { const double d = AsReal(n); std::memcpy(&out, &d, 8); break; }
            case kVtR4: { const float f = static_cast<float>(AsReal(n)); uint32_t b; std::memcpy(&b, &f, 4); out = b; break; }
            case kVtBool: out = static_cast<uint16_t>(AsReal(n) != 0 ? 0xFFFF : 0); break;
            case kVtI1: if (!ToInt(n, -128, 127, v)) return kDispEOverflow; out = static_cast<uint64_t>(v) & 0xFF; break;
            case kVtUi1: if (!ToInt(n, 0, 255, v)) return kDispEOverflow; out = static_cast<uint64_t>(v); break;
            case kVtI2: if (!ToInt(n, -32768, 32767, v)) return kDispEOverflow; out = static_cast<uint64_t>(v) & 0xFFFF; break;
            case kVtUi2: if (!ToInt(n, 0, 65535, v)) return kDispEOverflow; out = static_cast<uint64_t>(v); break;
            case kVtI4: case kVtInt: if (!ToInt(n, -2147483648.0L, 2147483647.0L, v)) return kDispEOverflow; out = static_cast<uint64_t>(v) & 0xFFFFFFFFull; break;
            case kVtUi4: case kVtUint: if (!ToInt(n, 0, 4294967295.0L, v)) return kDispEOverflow; out = static_cast<uint64_t>(v); break;
            case kVtI8: if (n.kind == Num::Uint ? n.u > INT64_MAX : (n.kind == Num::Real && !(n.d >= -9.2233720368547758e18 && n.d < 9.2233720368547758e18))) return kDispEOverflow;
                        out = static_cast<uint64_t>(n.kind == Num::Uint ? static_cast<int64_t>(n.u) : n.kind == Num::Real ? static_cast<int64_t>(std::nearbyint(n.d)) : n.i); break;
            case kVtUi8: if (n.kind == Num::Uint) out = n.u;
                         else if (n.kind == Num::Int) { if (n.i < 0) return kDispEOverflow; out = static_cast<uint64_t>(n.i); }
                         else { if (!(n.d > -0.5 && n.d < 1.8446744073709552e19)) return kDispEOverflow; out = static_cast<uint64_t>(std::nearbyint(n.d)); }
                         break;
            default: return kDispETypeMismatch;
        }
    }
    if (dst != src) { const uint32_t hr = VariantClearImpl(e, dst); if (hr != kSOk) { if (vt == kVtBstr) BstrFree(e, out); return hr; } }
    else if (from == kVtBstr) { uint64_t old = 0; e.ReadU64(src + kVariantDataOffset, old); BstrFree(e, old); }
    uint8_t blk[kSizeofVariant] = {};
    std::memcpy(blk + kVariantDataOffset, &out, 8);
    std::memcpy(blk, &vt, 2);
    e.WriteMem(dst, blk, sizeof blk);
    return kSOk;
}

} // namespace

void RegisterX64Oleaut32Shims(X64HybridExecutor& ex) {
    using H = X64HybridExecutor::ImportHandler;
    // Each function is reachable by name and by "oleaut32.dll!#<ordinal>".
    auto reg = [&](const char* name, int ordinal, H h) {
        ex.RegisterImport(std::string("oleaut32.dll!#") + std::to_string(ordinal), h);
        ex.RegisterImport(name, std::move(h));
    };

    // BSTR SysAllocString(const OLECHAR* psz): NULL -> NULL.
    reg("SysAllocString", kOrdSysAllocString, [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(0);
        Ret(cpu, p ? BstrAlloc(e, p, 2 * WcsLen(e, p)) : 0);
        return true;
    });
    // BSTR SysAllocStringLen(const OLECHAR* pch, UINT len): len characters; a NULL pch gives a zero-filled string.
    reg("SysAllocStringLen", kOrdSysAllocStringLen, [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, BstrAlloc(e, e.Arg(0), 2ull * static_cast<uint32_t>(e.Arg(1))));
        return true;
    });
    // BSTR SysAllocStringByteLen(LPCSTR psz, UINT len): len bytes, not characters.
    reg("SysAllocStringByteLen", kOrdSysAllocStringByteLen, [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, BstrAlloc(e, e.Arg(0), static_cast<uint32_t>(e.Arg(1))));
        return true;
    });
    // INT SysReAllocString(BSTR* pbstr, const OLECHAR* psz)
    reg("SysReAllocString", kOrdSysReAllocString, [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t p = e.Arg(1);
        Ret(cpu, p ? ReAlloc(e, e.Arg(0), p, 2 * WcsLen(e, p)) : 0);
        return true;
    });
    // INT SysReAllocStringLen(BSTR* pbstr, const OLECHAR* psz, UINT len)
    reg("SysReAllocStringLen", kOrdSysReAllocStringLen, [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, ReAlloc(e, e.Arg(0), e.Arg(1), 2ull * static_cast<uint32_t>(e.Arg(2))));
        return true;
    });
    // void SysFreeString(BSTR): NULL is a no-op.
    reg("SysFreeString", kOrdSysFreeString, [](X64CpuState&, X64HybridExecutor& e) { BstrFree(e, e.Arg(0)); return true; });
    // UINT SysStringLen(BSTR) in characters; UINT SysStringByteLen(BSTR) in bytes. NULL -> 0.
    reg("SysStringLen", kOrdSysStringLen, [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, BstrByteLen(e, e.Arg(0)) / 2); return true; });
    reg("SysStringByteLen", kOrdSysStringByteLen, [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, BstrByteLen(e, e.Arg(0))); return true; });

    // void VariantInit(VARIANTARG*): vt = VT_EMPTY, nothing else touched; NULL is ignored.
    reg("VariantInit", kOrdVariantInit, [](X64CpuState&, X64HybridExecutor& e) { if (e.Arg(0)) SetVt(e, e.Arg(0), kVtEmpty); return true; });
    // HRESULT VariantClear(VARIANTARG*)
    // HRESULT ole32!PropVariantClear(PROPVARIANT*) (24 bytes on x64: vt at 0, value at 8): frees what the value owns
    // (BSTR, CoTaskMem strings and CLSID, BLOB data, interface references) and zero-fills the PROPVARIANT. FMOD's WASAPI
    // enumeration clears the PKEY_Device_FriendlyName value with it. VT_VECTOR / VT_ARRAY / VT_CF are not modelled yet:
    // pending, DISP_E_BADVARTYPE and the value is left as it is.
    ex.RegisterImport("PropVariantClear", [](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t v = e.Arg(0);
        if (!v) { Ret(cpu, kSOk); return true; } // NULL is accepted (S_OK)
        const uint16_t vt = VtOf(e, v);
        uint64_t p = 0;
        e.ReadU64(v + 8, p);
        if (!(vt & kVtByref)) {
            if (vt & (kVtVector | kVtArray) || vt == 71) { // VT_CF
                std::fprintf(stderr, "[x64 ole32] pending: PropVariantClear vt 0x%x not modelled\n", vt);
                Ret(cpu, kDispEBadVarType);
                return true;
            }
            switch (vt) {
                case 8: BstrFree(e, p); break;                                              // VT_BSTR
                case 9: case 13: case 66: case 67: case 68: case 69: if (p) CallComSlot(e, p, 2); break; // Release
                case 30: case 31: case 72: if (p) e.HeapFree(p); break;                    // LPSTR, LPWSTR, CLSID*
                case 65: case 70: {                                                        // BLOB, BLOB_OBJECT
                    uint64_t data = 0;
                    if (e.ReadU64(v + 16, data) && data) e.HeapFree(data);
                    break;
                }
                default: break;
            }
        }
        const uint8_t zero[24] = {};
        e.WriteMem(v, zero, sizeof(zero));
        Ret(cpu, kSOk);
        return true;
    });
    reg("VariantClear", kOrdVariantClear, [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, VariantClearImpl(e, e.Arg(0))); return true; });
    // HRESULT VariantCopy(VARIANTARG* dst, const VARIANTARG* src)
    reg("VariantCopy", kOrdVariantCopy, [](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, VariantCopyImpl(e, e.Arg(0), e.Arg(1))); return true; });
    // HRESULT VariantChangeType(VARIANTARG* dst, const VARIANTARG* src, USHORT flags, VARTYPE vt)
    reg("VariantChangeType", kOrdVariantChangeType, [](X64CpuState& cpu, X64HybridExecutor& e) {
        Ret(cpu, ChangeType(e, e.Arg(0), e.Arg(1), static_cast<uint16_t>(e.Arg(3))));
        return true;
    });
}

} // namespace macky
