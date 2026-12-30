// UCRT api-ms-win-crt-convert-l1-1-0 for PE32+ guests (see the header).
//
// Windows x64 is LLP64: `long` is 32 bits. strtol/strtoul/atol and the wide twins therefore saturate at the 32-bit limits
// and report ERANGE, instead of using the host's 64-bit long.

#include "macky/x64_recomp/x64_shims_crt_convert.hpp"

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

namespace macky {

namespace {

using R = X64CpuState;
constexpr int kEInval = 22, kERange = 34;
constexpr size_t kMaxChars = 1 << 16; // longest numeric string looked at

void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

// Guest string of C code units (char or char16_t) up to the NUL, read in chunks so a hot strtol stays cheap.
// E: the executor, or X64InlineArgs, whose failed read leaves the whole call to the shim.
template <class C, class E>
std::basic_string<C> ReadStr(const E& e, uint64_t va) {
    std::basic_string<C> s;
    if (!va) return s;
    constexpr size_t kChunk = 64 / sizeof(C);
    C buf[kChunk];
    while (s.size() < kMaxChars) {
        size_t got = 0;
        if (e.ReadMem(va + s.size() * sizeof(C), buf, sizeof(buf))) {
            got = kChunk;
        } else {
            while (got < kChunk && e.ReadMem(va + (s.size() + got) * sizeof(C), &buf[got], sizeof(C))) ++got; // page edge
            if (got == 0) break;
        }
        for (size_t i = 0; i < got; ++i) {
            if (buf[i] == 0) return s;
            s.push_back(buf[i]);
        }
        if (got < kChunk) break;
    }
    return s;
}

bool IsSpace(uint32_t c) { return c == ' ' || (c >= 9 && c <= 13); }

int DigitValue(uint32_t c) {
    if (c >= '0' && c <= '9') return static_cast<int>(c - '0');
    if (c >= 'a' && c <= 'z') return static_cast<int>(c - 'a' + 10);
    if (c >= 'A' && c <= 'Z') return static_cast<int>(c - 'A' + 10);
    return 99;
}

struct IntParse {
    uint64_t value = 0;   // already masked to `bits`
    size_t consumed = 0;  // code units (0 when nothing was read: endptr = nptr)
    int err = 0;          // 0, ERANGE
};

// strtol-family core with the UCRT rules: optional sign, base 0 picks 16 ("0x"), 8 ("0") or 10, "0x" is skipped for base 16,
// no digits -> consumed 0, overflow -> the type's limit + ERANGE. An unsigned parse accepts a '-' and negates modulo 2^bits
// (strtoul("-1") == ULONG_MAX, no error) unless the magnitude itself overflows.
template <class C>
IntParse ParseInt(const std::basic_string<C>& s, int base, bool is_unsigned, int bits) {
    IntParse r;
    const size_t n = s.size();
    size_t i = 0;
    while (i < n && IsSpace(static_cast<uint32_t>(s[i]))) ++i;
    bool neg = false;
    if (i < n && (s[i] == '-' || s[i] == '+')) neg = s[i++] == '-';
    auto is_x = [&](size_t k) { return k < n && (s[k] == 'x' || s[k] == 'X'); };
    if (base == 0) {
        if (i < n && s[i] == '0') base = is_x(i + 1) ? 16 : 8;
        else base = 10;
    }
    if (base == 16 && i < n && s[i] == '0' && is_x(i + 1)) i += 2;

    const uint64_t mask = bits == 64 ? ~0ull : (1ull << bits) - 1;
    const uint64_t limit = is_unsigned ? mask : (neg ? (1ull << (bits - 1)) : (1ull << (bits - 1)) - 1);
    uint64_t acc = 0;
    bool any = false, overflow = false;
    for (; i < n; ++i) {
        const int d = DigitValue(static_cast<uint32_t>(s[i]));
        if (d >= base) break;
        any = true;
        if (!overflow) {
            if (acc > (limit - static_cast<uint64_t>(d)) / static_cast<uint64_t>(base) || static_cast<uint64_t>(d) > limit) overflow = true;
            else acc = acc * static_cast<uint64_t>(base) + static_cast<uint64_t>(d);
        }
    }
    if (!any) return r; // nothing parsed: value 0, endptr = nptr
    r.consumed = i;
    if (overflow) {
        r.err = kERange;
        if (is_unsigned) r.value = mask;
        else r.value = (neg ? (1ull << (bits - 1)) : (1ull << (bits - 1)) - 1) & mask;
    } else {
        r.value = (neg ? 0ull - acc : acc) & mask;
    }
    return r;
}

struct FloatParse {
    double value = 0;
    size_t consumed = 0;
    bool range = false;
};

// Floating parse in the C locale ('.' decimal point). Wide strings are narrowed first: a non-ASCII unit becomes a byte that
// stops every number, so the consumed count is the same in code units.
template <class C>
FloatParse ParseFloat(const std::basic_string<C>& s, bool single) {
    FloatParse r;
    std::string a;
    a.reserve(s.size());
    for (C c : s) a.push_back(static_cast<uint32_t>(c) < 0x80 ? static_cast<char>(c) : '\x01');
    char* end = nullptr;
    errno = 0;
    double d;
    if (single) d = static_cast<double>(std::strtof(a.c_str(), &end));
    else d = std::strtod(a.c_str(), &end);
    const bool range = errno == ERANGE;
    r.consumed = end > a.c_str() ? static_cast<size_t>(end - a.c_str()) : 0;
    r.value = d;
    // Overflow (±HUGE_VAL) and underflow to zero are ERANGE; a denormal result is returned quietly, as UCRT does.
    r.range = range && (std::isinf(d) || d == 0.0);
    return r;
}

void RetDouble(X64CpuState& cpu, double d) {
    std::memset(cpu.ymm[0], 0, 16);
    std::memcpy(cpu.ymm[0], &d, 8);
}
void RetFloat(X64CpuState& cpu, float f) {
    std::memset(cpu.ymm[0], 0, 16);
    std::memcpy(cpu.ymm[0], &f, 4);
}

struct Convert {
    X64CrtConvertEnv env;

    void Errno(X64HybridExecutor& e, int v) { if (env.set_errno) env.set_errno(e, v); }
    void Invalid(X64HybridExecutor& e) { if (env.invalid_parameter) env.invalid_parameter(e); }

    // strtol(const C* nptr, C** endptr, int base)  [_l forms: + _locale_t, ignored]
    template <class C>
    bool StrToInt(X64CpuState& cpu, X64HybridExecutor& e, bool is_unsigned, int bits) {
        const uint64_t sp = e.Arg(0), endp = e.Arg(1);
        const int base = static_cast<int32_t>(e.Arg(2));
        if (!sp || base == 1 || base < 0 || base > 36) {
            Errno(e, kEInval);
            Invalid(e);
            if (endp) e.WriteU64(endp, sp);
            Ret(cpu, 0);
            return true;
        }
        const IntParse p = ParseInt<C>(ReadStr<C>(e, sp), base, is_unsigned, bits);
        if (p.err) Errno(e, p.err);
        if (endp) e.WriteU64(endp, sp + p.consumed * sizeof(C));
        Ret(cpu, p.value);
        return true;
    }

    // atoi / atol / atoll / _atoi64 / _wtoi ... (const C*): base 10, leaves errno at ERANGE on overflow like the strtol it wraps.
    template <class C>
    bool AToI(X64CpuState& cpu, X64HybridExecutor& e, int bits) {
        const uint64_t sp = e.Arg(0);
        if (!sp) {
            Errno(e, kEInval);
            Invalid(e);
            Ret(cpu, 0);
            return true;
        }
        const IntParse p = ParseInt<C>(ReadStr<C>(e, sp), 10, false, bits);
        if (p.err) Errno(e, p.err);
        Ret(cpu, p.value);
        return true;
    }

    // strtod-like returning in XMM0: double (strtold is a double on MSVC) or float.
    template <class C>
    bool StrToFloat(X64CpuState& cpu, X64HybridExecutor& e, bool single) {
        const uint64_t sp = e.Arg(0), endp = e.Arg(1);
        if (!sp) {
            Errno(e, kEInval);
            Invalid(e);
            if (endp) e.WriteU64(endp, 0);
            single ? RetFloat(cpu, 0.f) : RetDouble(cpu, 0.0);
            return true;
        }
        const FloatParse p = ParseFloat<C>(ReadStr<C>(e, sp), single);
        if (p.range) Errno(e, kERange);
        if (endp) e.WriteU64(endp, sp + p.consumed * sizeof(C));
        single ? RetFloat(cpu, static_cast<float>(p.value)) : RetDouble(cpu, p.value);
        return true;
    }

    template <class C>
    bool AToF(X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t sp = e.Arg(0);
        if (!sp) {
            Errno(e, kEInval);
            Invalid(e);
            RetDouble(cpu, 0.0);
            return true;
        }
        const FloatParse p = ParseFloat<C>(ReadStr<C>(e, sp), false);
        if (p.range) Errno(e, kERange);
        RetDouble(cpu, p.value);
        return true;
    }

    // Integer -> string. `value` is already the width of the C type, `is_signed`: the type is signed (a '-' is printed only
    // for radix 10, as in UCRT; other radixes print the two's-complement bits). `size` = SIZE_MAX for the unchecked forms.
    template <class C>
    int ToStr(X64HybridExecutor& e, uint64_t value, bool is_signed, int bits, uint64_t buf, uint64_t size, int radix) {
        auto put0 = [&] { const C z = 0; if (buf && size) e.WriteMem(buf, &z, sizeof(C)); };
        if (!buf || size == 0) { Errno(e, kEInval); Invalid(e); return kEInval; }
        if (radix < 2 || radix > 36) { put0(); Errno(e, kEInval); Invalid(e); return kEInval; }
        const uint64_t mask = bits == 64 ? ~0ull : (1ull << bits) - 1;
        value &= mask;
        bool neg = false;
        if (is_signed && radix == 10 && (value >> (bits - 1)) & 1) {
            neg = true;
            value = (0ull - value) & mask;
        }
        std::basic_string<C> digits;
        do {
            const unsigned d = static_cast<unsigned>(value % static_cast<uint64_t>(radix));
            digits.push_back(static_cast<C>(d < 10 ? '0' + d : 'a' + d - 10));
            value /= static_cast<uint64_t>(radix);
        } while (value);
        if (neg) digits.push_back('-');
        std::basic_string<C> out(digits.rbegin(), digits.rend());
        if (out.size() + 1 > size) { put0(); Errno(e, kERange); Invalid(e); return kERange; }
        e.WriteMem(buf, out.c_str(), (out.size() + 1) * sizeof(C));
        return 0;
    }
};

// StrToInt (`strto`) and AToI without the executor lock; what touches errno or the invalid parameter handler is the shim's.
// A game's interface may parse the same labels thousands of times a frame.
template <class C>
bool IntInline(X64InlineCall& c, bool strto, bool is_unsigned, int bits) {
    try {
        const X64InlineArgs e{c};
        const uint64_t sp = e.Arg(0), endp = strto ? e.Arg(1) : 0;
        const int base = strto ? static_cast<int32_t>(e.Arg(2)) : 10;
        if (!sp || base == 1 || base < 0 || base > 36) return false;
        const IntParse p = ParseInt<C>(ReadStr<C>(e, sp), base, is_unsigned, bits);
        if (p.err) return false;
        if (endp) e.WriteU64(endp, sp + p.consumed * sizeof(C));
        c.Ret(p.value);
        return true;
    } catch (const X64InlineMiss&) {
        return false;
    }
}

} // namespace

void RegisterX64CrtConvertShims(X64HybridExecutor& ex, X64CrtConvertEnv env) {
    auto st = std::make_shared<Convert>();
    st->env = std::move(env);
    using A = char;
    using W = char16_t;
    using Fn = std::function<bool(Convert&, X64CpuState&, X64HybridExecutor&)>;
    auto reg = [&](const char* name, Fn fn) {
        ex.RegisterImport(name, [st, fn](X64CpuState& cpu, X64HybridExecutor& e) { return fn(*st, cpu, e); });
    };

    // ---- string -> integer (long = 32 bits, long long / __int64 = 64) ----
    struct IntSpec { const char* name; bool wide; bool is_unsigned; int bits; };
    static const IntSpec kInts[] = {
        {"strtol", false, false, 32},    {"_strtol_l", false, false, 32},
        {"strtoul", false, true, 32},    {"_strtoul_l", false, true, 32},
        {"strtoll", false, false, 64},   {"_strtoll_l", false, false, 64},
        {"strtoull", false, true, 64},   {"_strtoull_l", false, true, 64},
        {"_strtoi64", false, false, 64},
        {"_strtoui64", false, true, 64},
        {"wcstol", true, false, 32},     {"_wcstol_l", true, false, 32},
        {"wcstoul", true, true, 32},     {"_wcstoul_l", true, true, 32},
        {"wcstoll", true, false, 64},    {"_wcstoll_l", true, false, 64},
        {"wcstoull", true, true, 64},    {"_wcstoull_l", true, true, 64},
        {"_wcstoi64", true, false, 64},  {"_wcstoi64_l", true, false, 64},
        {"_wcstoui64", true, true, 64},  {"_wcstoui64_l", true, true, 64},
    };
    // _strtoi64_l / _strtoui64_l stay with x64_shims_locale.cpp.
    for (const IntSpec& s : kInts) {
        reg(s.name, [s](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) {
            return s.wide ? c.StrToInt<W>(cpu, e, s.is_unsigned, s.bits) : c.StrToInt<A>(cpu, e, s.is_unsigned, s.bits);
        });
        ex.SetInlineImport(s.name, [s](X64InlineCall& c) { return s.wide ? IntInline<W>(c, true, s.is_unsigned, s.bits) : IntInline<A>(c, true, s.is_unsigned, s.bits); });
    }

    // ---- atoi family: (const C*) [+ _locale_t] ----
    struct AtoiSpec { const char* name; bool wide; int bits; };
    static const AtoiSpec kAtoi[] = {
        {"atoi", false, 32},      {"_atoi_l", false, 32},
        {"atol", false, 32},      {"_atol_l", false, 32},
        {"atoll", false, 64},     {"_atoll_l", false, 64},
        {"_atoi64", false, 64},   {"_atoi64_l", false, 64},
        {"_wtoi", true, 32},      {"_wtoi_l", true, 32},
        {"_wtol", true, 32},      {"_wtol_l", true, 32},
        {"_wtoll", true, 64},     {"_wtoll_l", true, 64},
        {"_wtoi64", true, 64},    {"_wtoi64_l", true, 64},
    };
    for (const AtoiSpec& s : kAtoi) {
        reg(s.name, [s](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) {
            return s.wide ? c.AToI<W>(cpu, e, s.bits) : c.AToI<A>(cpu, e, s.bits);
        });
        ex.SetInlineImport(s.name, [s](X64InlineCall& c) { return s.wide ? IntInline<W>(c, false, false, s.bits) : IntInline<A>(c, false, false, s.bits); });
    }

    // ---- string -> floating point, result in XMM0 ----
    // strtod / atof / _strtod_l / _atof_l (narrow, locale decimal point) are in x64_shims_locale.cpp.
    reg("strtof", [](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) { return c.StrToFloat<A>(cpu, e, true); });
    reg("_strtof_l", [](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) { return c.StrToFloat<A>(cpu, e, true); });
    reg("strtold", [](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) { return c.StrToFloat<A>(cpu, e, false); });
    reg("_strtold_l", [](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) { return c.StrToFloat<A>(cpu, e, false); });
    reg("wcstod", [](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) { return c.StrToFloat<W>(cpu, e, false); });
    reg("_wcstod_l", [](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) { return c.StrToFloat<W>(cpu, e, false); });
    reg("wcstold", [](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) { return c.StrToFloat<W>(cpu, e, false); });
    reg("_wcstold_l", [](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) { return c.StrToFloat<W>(cpu, e, false); });
    reg("wcstof", [](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) { return c.StrToFloat<W>(cpu, e, true); });
    reg("_wcstof_l", [](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) { return c.StrToFloat<W>(cpu, e, true); });
    reg("_wtof", [](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) { return c.AToF<W>(cpu, e); });
    reg("_wtof_l", [](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) { return c.AToF<W>(cpu, e); });

    // ---- integer -> string ----
    struct ItoaSpec { const char* base; bool is_signed; int bits; };
    static const ItoaSpec kItoa[] = {
        {"itoa", true, 32}, {"ltoa", true, 32}, {"ultoa", false, 32}, {"i64toa", true, 64}, {"ui64toa", false, 64},
    };
    for (const ItoaSpec& s : kItoa) {
        const std::string tail = s.base; // "itoa" -> _itoa / _itoa_s / _itow / _itow_s
        std::string wide_tail = tail;
        wide_tail.replace(wide_tail.size() - 3, 3, "tow");
        for (int wide = 0; wide < 2; ++wide) {
            const std::string plain = "_" + (wide ? wide_tail : tail);
            reg(plain.c_str(), [s, wide](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) {
                // char* _itoa(value, buf, radix): the buffer, or NULL when the radix is bad
                const uint64_t buf = e.Arg(1);
                const int radix = static_cast<int32_t>(e.Arg(2));
                const int rc = wide ? c.ToStr<W>(e, e.Arg(0), s.is_signed, s.bits, buf, ~0ull, radix)
                                    : c.ToStr<A>(e, e.Arg(0), s.is_signed, s.bits, buf, ~0ull, radix);
                Ret(cpu, rc ? 0 : buf);
                return true;
            });
            const std::string secure = plain + "_s";
            reg(secure.c_str(), [s, wide](Convert& c, X64CpuState& cpu, X64HybridExecutor& e) {
                // errno_t _itoa_s(value, buf, size, radix)
                const int radix = static_cast<int32_t>(e.Arg(3));
                const int rc = wide ? c.ToStr<W>(e, e.Arg(0), s.is_signed, s.bits, e.Arg(1), e.Arg(2), radix)
                                    : c.ToStr<A>(e, e.Arg(0), s.is_signed, s.bits, e.Arg(1), e.Arg(2), radix);
                Ret(cpu, static_cast<uint32_t>(rc));
                return true;
            });
        }
    }
}

} // namespace macky
