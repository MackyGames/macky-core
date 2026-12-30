#include "macky/x64_recomp/x64_printf.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <vector>

namespace macky {

namespace {

constexpr int kEinval = 22, kErange = 34, kEilseq = 42, kStrunc = 80;
constexpr size_t kMaxOutput = size_t(1) << 28; // units; beyond this the call fails as a huge write would
constexpr size_t kMaxString = size_t(1) << 26;
constexpr uint64_t kTruncate = ~0ull;           // _TRUNCATE

std::string HostFormat(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    const int n = std::vsnprintf(nullptr, 0, fmt, ap);
    va_end(ap);
    std::string s;
    if (n > 0) {
        s.resize(static_cast<size_t>(n) + 1);
        std::vsnprintf(&s[0], s.size(), fmt, ap2);
        s.resize(static_cast<size_t>(n));
    }
    va_end(ap2);
    return s;
}

enum class Len { None, HH, H, L, LL, J, Z, T, BigL, I, I32, I64, W };

struct Spec {
    bool left = false, plus = false, space = false, alt = false, zero = false;
    int width = 0;
    int prec = -1;
    Len len = Len::None;
};

// %a / %A as the UCRT prints it: default precision 13, "p+0" exponent, denormals keep leading 0.
std::string HexFloat(uint64_t bits, bool upper, const Spec& s) {
    const bool neg = (bits >> 63) != 0;
    int exp = static_cast<int>((bits >> 52) & 0x7FF);
    uint64_t man = bits & ((uint64_t(1) << 52) - 1);
    uint64_t lead = 1;
    if (exp == 0) {
        lead = 0;
        exp = man == 0 ? 0 : -1022;
    } else {
        exp -= 1023;
    }
    int prec = s.prec < 0 ? 13 : s.prec;
    std::string digits;
    if (prec < 13) {
        uint64_t full = (lead << 52) | man;
        const int shift = (13 - prec) * 4;
        const uint64_t rem = full & ((uint64_t(1) << shift) - 1);
        const uint64_t half = uint64_t(1) << (shift - 1);
        full >>= shift;
        if (rem > half || (rem == half && (full & 1))) ++full;
        lead = prec == 0 ? full : full >> (prec * 4);
        const uint64_t frac = prec == 0 ? 0 : full & ((uint64_t(1) << (prec * 4)) - 1);
        for (int i = prec - 1; i >= 0; --i) digits.push_back("0123456789abcdef"[(frac >> (4 * i)) & 0xF]);
    } else {
        for (int i = 12; i >= 0; --i) digits.push_back("0123456789abcdef"[(man >> (4 * i)) & 0xF]);
        digits.append(static_cast<size_t>(prec - 13), '0');
    }
    std::string sign = neg ? "-" : (s.plus ? "+" : (s.space ? " " : ""));
    std::string head = "0x";
    std::string body = std::to_string(lead);
    if (!digits.empty() || s.alt) body.push_back('.');
    body += digits;
    body += "p";
    body += exp < 0 ? "-" : "+";
    body += std::to_string(exp < 0 ? -exp : exp);
    if (upper) {
        head = "0X";
        for (char& c : body) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    const size_t total = sign.size() + head.size() + body.size();
    const size_t w = static_cast<size_t>(s.width);
    if (w > total) {
        if (s.left) return sign + head + body + std::string(w - total, ' ');
        if (s.zero) return sign + head + std::string(w - total, '0') + body;
        return std::string(w - total, ' ') + sign + head + body;
    }
    return sign + head + body;
}

// inf / nan as the UCRT prints them: "inf", "nan", "-nan(ind)" (the x86 default NaN), "nan(snan)".
std::string NonFinite(uint64_t bits, bool upper, const Spec& s) {
    const bool neg = (bits >> 63) != 0;
    const uint64_t man = bits & ((uint64_t(1) << 52) - 1);
    std::string t;
    if (man == 0) t = "inf";
    else if (neg && man == (uint64_t(1) << 51)) t = "nan(ind)";
    else if (man & (uint64_t(1) << 51)) t = "nan";
    else t = "nan(snan)";
    if (upper) for (char& c : t) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const std::string sign = neg ? "-" : (s.plus ? "+" : (s.space ? " " : ""));
    t = sign + t;
    const size_t w = static_cast<size_t>(s.width);
    if (w > t.size()) t = s.left ? t + std::string(w - t.size(), ' ') : std::string(w - t.size(), ' ') + t;
    return t;
}

template <class C>
class Formatter {
public:
    Formatter(const X64GuestReader& rd, uint64_t va, uint64_t options, bool positional, std::basic_string<C>& out)
        : rd_(rd), va_(va), options_(options), positional_(positional), out_(out) {}

    int err = 0;

    bool Run(const std::basic_string<C>& f) {
        size_t i = 0;
        const size_t n = f.size();
        while (i < n) {
            if (U(f[i]) != '%') {
                if (!Put(U(f[i++]))) return false;
                continue;
            }
            if (++i >= n) return Fail(kEinval);
            Spec s;
            int pos = 0;
            if (positional_) {
                size_t j = i;
                uint64_t v = 0;
                while (j < n && IsDigit(f[j])) { v = v * 10 + (U(f[j]) - '0'); if (v > 0xFFFF) return Fail(kEinval); ++j; }
                if (j > i && j < n && U(f[j]) == '$') {
                    if (v == 0) return Fail(kEinval);
                    pos = static_cast<int>(v);
                    i = j + 1;
                }
            }
            for (; i < n; ++i) {
                const uint32_t c = U(f[i]);
                if (c == '-') s.left = true;
                else if (c == '+') s.plus = true;
                else if (c == ' ') s.space = true;
                else if (c == '#') s.alt = true;
                else if (c == '0') s.zero = true;
                else break;
            }
            if (i < n && U(f[i]) == '*') {
                ++i;
                int64_t w = 0;
                if (!StarArg(f, i, w)) return false;
                if (w < 0) { s.left = true; w = -w; }
                if (w > 0x1FFFFFFF) return Fail(kEinval);
                s.width = static_cast<int>(w);
            } else {
                uint64_t w = 0;
                while (i < n && IsDigit(f[i])) { w = w * 10 + (U(f[i++]) - '0'); if (w > 0x1FFFFFFF) return Fail(kEinval); }
                s.width = static_cast<int>(w);
            }
            if (i < n && U(f[i]) == '.') {
                ++i;
                if (i < n && U(f[i]) == '*') {
                    ++i;
                    int64_t p = 0;
                    if (!StarArg(f, i, p)) return false;
                    if (p > 0x1FFFFFFF) return Fail(kEinval);
                    s.prec = p < 0 ? -1 : static_cast<int>(p); // negative precision = none
                } else {
                    uint64_t p = 0;
                    while (i < n && IsDigit(f[i])) { p = p * 10 + (U(f[i++]) - '0'); if (p > 0x1FFFFFFF) return Fail(kEinval); }
                    s.prec = static_cast<int>(p);
                }
            }
            if (i < n) {
                switch (U(f[i])) {
                    case 'h': ++i; if (i < n && U(f[i]) == 'h') { ++i; s.len = Len::HH; } else s.len = Len::H; break;
                    case 'l': ++i; if (i < n && U(f[i]) == 'l') { ++i; s.len = Len::LL; } else s.len = Len::L; break;
                    case 'j': ++i; s.len = Len::J; break;
                    case 'z': ++i; s.len = Len::Z; break;
                    case 't': ++i; s.len = Len::T; break;
                    case 'L': ++i; s.len = Len::BigL; break;
                    case 'w': ++i; s.len = Len::W; break;
                    case 'I':
                        ++i;
                        if (i + 1 < n && U(f[i]) == '3' && U(f[i + 1]) == '2') { i += 2; s.len = Len::I32; }
                        else if (i + 1 < n && U(f[i]) == '6' && U(f[i + 1]) == '4') { i += 2; s.len = Len::I64; }
                        else s.len = Len::I;
                        break;
                    default: break;
                }
            }
            if (i >= n) return Fail(kEinval);
            const uint32_t conv = U(f[i++]);
            if (!Conversion(conv, s, pos)) return false;
        }
        return true;
    }

private:
    static uint32_t U(C c) { return static_cast<uint32_t>(static_cast<std::make_unsigned_t<C>>(c)); }
    static bool IsDigit(C c) { return U(c) >= '0' && U(c) <= '9'; }

    bool Fail(int e) { if (!err) err = e; return false; }

    bool Slot(int pos, uint64_t& v) {
        const uint32_t idx = pos > 0 ? static_cast<uint32_t>(pos - 1) : seq_++;
        if (!rd_(va_ + 8ull * idx, &v, 8)) return Fail(kEinval);
        return true;
    }

    // `*` or `*n$` (positional); the value is an int.
    bool StarArg(const std::basic_string<C>& f, size_t& i, int64_t& out) {
        int pos = 0;
        if (positional_) {
            size_t j = i;
            uint64_t v = 0;
            while (j < f.size() && IsDigit(f[j])) { v = v * 10 + (U(f[j]) - '0'); if (v > 0xFFFF) return Fail(kEinval); ++j; }
            if (j > i && j < f.size() && U(f[j]) == '$') { if (v == 0) return Fail(kEinval); pos = static_cast<int>(v); i = j + 1; }
        }
        uint64_t raw = 0;
        if (!Slot(pos, raw)) return false;
        out = static_cast<int32_t>(static_cast<uint32_t>(raw));
        return true;
    }

    bool Put(uint32_t u) {
        if (sizeof(C) == 1 && u > 0xFF) return Fail(kEilseq); // wide char with no byte in the "C" locale
        if (out_.size() >= kMaxOutput) return Fail(kEinval);
        out_.push_back(static_cast<C>(u));
        return true;
    }
    bool PutAscii(const std::string& s) {
        for (unsigned char c : s) if (!Put(c)) return false;
        return true;
    }
    bool Fill(size_t n, uint32_t ch) {
        for (size_t k = 0; k < n; ++k) if (!Put(ch)) return false;
        return true;
    }

    // Text field with width: spaces, or zeros with the 0 flag (MSVC pads %s / %c with zeros).
    bool Field(const std::vector<uint32_t>& body, const Spec& s) {
        const size_t w = static_cast<size_t>(s.width);
        const size_t pad = w > body.size() ? w - body.size() : 0;
        if (!s.left && !Fill(pad, s.zero ? '0' : ' ')) return false;
        for (uint32_t u : body) if (!Put(u)) return false;
        return !s.left || Fill(pad, ' ');
    }

    std::string Flags(const Spec& s) const {
        std::string f = "%";
        if (s.left) f += '-';
        if (s.plus) f += '+';
        if (s.space) f += ' ';
        if (s.alt) f += '#';
        if (s.zero) f += '0';
        if (s.width > 0) f += std::to_string(s.width);
        if (s.prec >= 0) f += "." + std::to_string(s.prec);
        return f;
    }

    static int IntBits(Len l) {
        switch (l) {
            case Len::HH: return 8;
            case Len::H: return 16;
            case Len::LL: case Len::J: case Len::Z: case Len::T: case Len::I: case Len::I64: return 64;
            default: return 32; // none, l (long is 32 bits on Windows), L, I32, w
        }
    }

    bool ReadString(uint64_t ptr, bool wide_arg, int prec, std::vector<uint32_t>& body) {
        if (ptr == 0) {
            for (char c : std::string("(null)")) body.push_back(static_cast<unsigned char>(c));
            if (prec >= 0 && body.size() > static_cast<size_t>(prec)) body.resize(static_cast<size_t>(prec));
            return true;
        }
        const size_t unit = wide_arg ? 2 : 1;
        for (size_t k = 0; prec < 0 || k < static_cast<size_t>(prec); ++k) {
            uint16_t u = 0;
            if (k >= kMaxString || !rd_(ptr + k * unit, &u, unit)) return Fail(kEinval);
            if (!wide_arg) u &= 0xFF;
            if (u == 0) break;
            body.push_back(u);
        }
        return true;
    }

    bool Conversion(uint32_t conv, const Spec& s, int pos) {
        const bool fn_wide = sizeof(C) == 2;
        // Standard C (no LEGACY_WIDE flag): %s/%c are narrow in the wide functions too; with it (the
        // headers' default) they are wide there. %S/%C are always the other width.
        const bool plain_wide = fn_wide && (options_ & kCrtPrintfLegacyWide) != 0;
        uint64_t raw = 0;
        switch (conv) {
            case '%':
                return Put('%');
            case 'n':
                // The UCRT rejects %n unless _set_printf_count_output(1) was called: invalid parameter.
                return Fail(kEinval);
            case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': {
                if (!Slot(pos, raw)) return false;
                const int bits = IntBits(s.len);
                std::string f = Flags(s) + "ll";
                f += conv == 'i' ? 'd' : static_cast<char>(conv);
                if (conv == 'd' || conv == 'i') {
                    long long v = bits == 8 ? static_cast<int8_t>(raw) : bits == 16 ? static_cast<int16_t>(raw)
                                : bits == 32 ? static_cast<int32_t>(raw) : static_cast<int64_t>(raw);
                    return PutAscii(HostFormat(f.c_str(), v));
                }
                unsigned long long v = bits == 8 ? static_cast<uint8_t>(raw) : bits == 16 ? static_cast<uint16_t>(raw)
                                     : bits == 32 ? static_cast<uint32_t>(raw) : raw;
                return PutAscii(HostFormat(f.c_str(), v));
            }
            case 'p': {
                if (!Slot(pos, raw)) return false;
                std::vector<uint32_t> body;
                for (int k = 15; k >= 0; --k) body.push_back(static_cast<uint32_t>("0123456789ABCDEF"[(raw >> (4 * k)) & 0xF]));
                return Field(body, s);
            }
            case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': {
                if (!Slot(pos, raw)) return false;
                const bool upper = conv == 'E' || conv == 'F' || conv == 'G';
                if (((raw >> 52) & 0x7FF) == 0x7FF) return PutAscii(NonFinite(raw, upper, s));
                double d;
                std::memcpy(&d, &raw, 8);
                return PutAscii(HostFormat((Flags(s) + static_cast<char>(conv)).c_str(), d));
            }
            case 'a': case 'A': {
                if (!Slot(pos, raw)) return false;
                if (((raw >> 52) & 0x7FF) == 0x7FF) return PutAscii(NonFinite(raw, conv == 'A', s));
                return PutAscii(HexFloat(raw, conv == 'A', s));
            }
            case 'c': case 'C': {
                if (!Slot(pos, raw)) return false;
                bool wide_arg = conv == 'c' ? plain_wide : !plain_wide;
                if (s.len == Len::L || s.len == Len::W) wide_arg = true;
                else if (s.len == Len::H) wide_arg = false;
                return Field({static_cast<uint32_t>(wide_arg ? (raw & 0xFFFF) : (raw & 0xFF))}, s);
            }
            case 's': case 'S': {
                if (!Slot(pos, raw)) return false;
                bool wide_arg = conv == 's' ? plain_wide : !plain_wide;
                if (s.len == Len::L || s.len == Len::W) wide_arg = true;
                else if (s.len == Len::H) wide_arg = false;
                std::vector<uint32_t> body;
                if (!ReadString(raw, wide_arg, s.prec, body)) return false;
                return Field(body, s);
            }
            case 'Z': {
                // %Z: pointer to ANSI_STRING (default, %hZ) or UNICODE_STRING (%wZ / %lZ):
                // { USHORT Length (bytes); USHORT MaximumLength; PVOID Buffer }.
                if (!Slot(pos, raw)) return false;
                const bool wide_arg = s.len == Len::W || s.len == Len::L;
                uint16_t length = 0;
                uint64_t buffer = 0;
                if (raw == 0 || !rd_(raw, &length, 2) || !rd_(raw + 8, &buffer, 8) || buffer == 0) {
                    std::vector<uint32_t> body;
                    ReadString(0, false, s.prec, body);
                    return Field(body, s);
                }
                size_t count = wide_arg ? length / 2u : length;
                if (s.prec >= 0) count = std::min(count, static_cast<size_t>(s.prec));
                std::vector<uint32_t> body;
                for (size_t k = 0; k < count; ++k) {
                    uint16_t u = 0;
                    if (!rd_(buffer + k * (wide_arg ? 2 : 1), &u, wide_arg ? 2 : 1)) return Fail(kEinval);
                    body.push_back(wide_arg ? u : (u & 0xFF));
                }
                return Field(body, s);
            }
            default:
                return Fail(kEinval); // unknown conversion: invalid parameter
        }
    }

    const X64GuestReader& rd_;
    uint64_t va_;
    uint64_t options_;
    bool positional_;
    std::basic_string<C>& out_;
    uint32_t seq_ = 0;
};

// ---- guest string helpers ----

template <class C>
bool ReadGuestString(const X64HybridExecutor& e, uint64_t va, std::basic_string<C>& s) {
    for (size_t i = 0; i < (size_t(1) << 22); ++i) {
        C c = 0;
        if (!e.ReadMem(va + i * sizeof(C), &c, sizeof(C))) return false;
        if (c == 0) return true;
        s.push_back(c);
    }
    return false;
}

// Writes the first `n` units of `s` at `buf`, then a NUL unit when `nul`.
template <class C>
bool StoreUnits(X64HybridExecutor& e, uint64_t buf, const std::basic_string<C>& s, size_t n, bool nul) {
    if (n && !e.WriteMem(buf, s.data(), n * sizeof(C))) return false;
    if (nul) {
        const C z = 0;
        if (!e.WriteMem(buf + n * sizeof(C), &z, sizeof(C))) return false;
    }
    return true;
}

enum class Kind {
    Plain,      // __stdio_common_vsprintf / vswprintf (vsprintf, _vsnprintf, snprintf, _vscprintf)
    Secure,     // _s: __stdio_common_vsprintf_s (vsprintf_s, vswprintf_s)
    SecureN,    // __stdio_common_vsnprintf_s / vsnwprintf_s (_vsnprintf_s)
    Positional, // _p: __stdio_common_vsprintf_p (vsprintf_p, positional %n$)
};

template <class C>
void RegisterSprintf(X64HybridExecutor& ex, const char* name, Kind kind,
                     const std::function<void(X64HybridExecutor&, uint32_t)>& set_errno) {
    ex.RegisterImport(name, [kind, set_errno](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t options = e.Arg(0), buf = e.Arg(1), count = e.Arg(2);
        const bool has_max = kind == Kind::SecureN;
        const uint64_t max_count = has_max ? e.Arg(3) : 0;
        const int base = has_max ? 4 : 3;
        const uint64_t fmt_va = e.Arg(base), va_list = e.Arg(base + 2); // base+1 is the _locale_t
        auto ret = [&](int v) { cpu.gpr[X64CpuState::RAX] = static_cast<uint32_t>(v); return true; };
        auto invalid = [&](int errno_value) { set_errno(e, static_cast<uint32_t>(errno_value)); return ret(-1); };
        const bool secure = kind != Kind::Plain;
        // Validation (invalid parameter -> EINVAL, return -1): format present; for the _s / _p
        // forms also a buffer with room for at least the NUL; for the plain form a buffer unless
        // count == 0 (the _vscprintf / snprintf(NULL, 0) query).
        if (fmt_va == 0) return invalid(kEinval);
        if (secure ? (buf == 0 || count == 0) : (count != 0 && buf == 0)) return invalid(kEinval);

        std::basic_string<C> fmt, out;
        if (!ReadGuestString<C>(e, fmt_va, fmt)) return false;
        int err = 0;
        auto reader = [&e](uint64_t va, void* dst, size_t n) { return e.ReadMem(va, dst, n); };
        const bool ok = X64FormatPrintf<C>(reader, fmt, va_list, options, kind == Kind::Positional, out, &err) &&
                        out.size() <= 0x7FFFFFFF;
        static const bool trace = std::getenv("MACKY_X64_PRINTF_TRACE") != nullptr;
        if (trace && (!ok || out.size() >= count)) {
            std::string f8;
            for (C ch : fmt) f8.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
            std::fprintf(stderr, "[x64 printf] %s fmt=\"%s\" options=0x%llx count=%llu len=%zu ok=%d err=%d\n", sizeof(C) == 2 ? "wide" : "narrow",
                         f8.c_str(), static_cast<unsigned long long>(options), static_cast<unsigned long long>(count), out.size(), ok ? 1 : 0, err);
        }
        if (!ok) {
            // Secure forms leave an empty string behind.
            if (secure && !StoreUnits<C>(e, buf, out, 0, true)) return false;
            return invalid(err ? err : kEinval);
        }
        const size_t len = out.size();
        const int ilen = static_cast<int>(len);

        if (kind == Kind::Plain) {
            if (options & kCrtPrintfStandardSnprintf) {
                // C99: store at most count-1 characters + NUL (count > 0) and return the length the
                // full output needs, whatever the buffer size.
                if (count > 0 && !StoreUnits<C>(e, buf, out, static_cast<size_t>(std::min<uint64_t>(len, count - 1)), true)) return false;
                return ret(ilen);
            }
            // UCRT common_vsprintf (stdio/output.cpp): with no buffer the output is only counted
            // (_vsnprintf(NULL, 0) returns the length). LEGACY_VSPRINTF_NULL_TERMINATION is what
            // _vsnprintf / _vsnwprintf pass: fits -> NUL, len; exactly count characters -> no NUL,
            // len; more -> count characters (no NUL), -1. Without it (_vsnprintf_c, vsprintf) a full
            // buffer keeps count-1 characters + NUL and returns -2 (-1 when count is 0).
            if (buf == 0) return ret(ilen);
            if (len < count) return StoreUnits<C>(e, buf, out, len, true) ? ret(ilen) : false;
            if (options & kCrtPrintfLegacyVsprintfNullTermination) {
                if (count == 0) return ret(len == 0 ? 0 : -1);
                if (!StoreUnits<C>(e, buf, out, static_cast<size_t>(count), false)) return false;
                return len == count ? ret(ilen) : ret(-1);
            }
            if (count == 0) return ret(-1);
            if (!StoreUnits<C>(e, buf, out, static_cast<size_t>(count - 1), true)) return false;
            return ret(-2);
        }

        // _s / _p: the whole text plus NUL must fit, otherwise buffer[0] = 0, ERANGE, -1.
        if (kind != Kind::SecureN) {
            if (len >= count) {
                if (!StoreUnits<C>(e, buf, out, 0, true)) return false;
                return invalid(kErange);
            }
            return StoreUnits<C>(e, buf, out, len, true) ? ret(ilen) : false;
        }
        // _vsnprintf_s(buffer, sizeOfBuffer, count): _TRUNCATE stores what fits (sizeOfBuffer-1) and
        // returns -1 with STRUNCATE when cut; a count below the buffer stores at most count characters
        // + NUL and returns -1 when cut; a count that does not fit the buffer behaves like _s.
        if (max_count == kTruncate) {
            if (len < count) return StoreUnits<C>(e, buf, out, len, true) ? ret(ilen) : false;
            if (!StoreUnits<C>(e, buf, out, static_cast<size_t>(count - 1), true)) return false;
            return invalid(kStrunc);
        }
        if (max_count < count) {
            if (len <= max_count) return StoreUnits<C>(e, buf, out, len, true) ? ret(ilen) : false;
            if (!StoreUnits<C>(e, buf, out, static_cast<size_t>(max_count), true)) return false;
            return ret(-1);
        }
        if (len >= count) {
            if (!StoreUnits<C>(e, buf, out, 0, true)) return false;
            return invalid(kErange);
        }
        return StoreUnits<C>(e, buf, out, len, true) ? ret(ilen) : false;
    });
}

// __stdio_common_vfprintf(options, FILE* stream, format, locale, va_list): the executor has no FILE
// objects yet, so any non-null stream (stdout/stderr) is written to the host's stderr.
template <class C>
void RegisterFprintf(X64HybridExecutor& ex, const char* name, bool positional,
                     const std::function<void(X64HybridExecutor&, uint32_t)>& set_errno) {
    ex.RegisterImport(name, [positional, set_errno](X64CpuState& cpu, X64HybridExecutor& e) {
        auto ret = [&](int v) { cpu.gpr[X64CpuState::RAX] = static_cast<uint32_t>(v); return true; };
        const uint64_t options = e.Arg(0), stream = e.Arg(1), fmt_va = e.Arg(2), va_list = e.Arg(4);
        if (stream == 0 || fmt_va == 0) { set_errno(e, kEinval); return ret(-1); }
        std::basic_string<C> fmt, out;
        if (!ReadGuestString<C>(e, fmt_va, fmt)) return false;
        int err = 0;
        auto reader = [&e](uint64_t va, void* dst, size_t n) { return e.ReadMem(va, dst, n); };
        if (!X64FormatPrintf<C>(reader, fmt, va_list, options, positional, out, &err) || out.size() > 0x7FFFFFFF) {
            set_errno(e, static_cast<uint32_t>(err ? err : kEinval));
            return ret(-1);
        }
        std::string bytes;
        for (C c : out) {
            const uint32_t u = static_cast<uint32_t>(static_cast<std::make_unsigned_t<C>>(c));
            bytes.push_back(u > 0xFF ? '?' : static_cast<char>(u));
        }
        std::fwrite(bytes.data(), 1, bytes.size(), stderr);
        return ret(static_cast<int>(out.size()));
    });
}

} // namespace

template <class C>
bool X64FormatPrintf(const X64GuestReader& read, const std::basic_string<C>& format, uint64_t va_list,
                     uint64_t options, bool positional, std::basic_string<C>& out, int* err) {
    Formatter<C> f(read, va_list, options, positional, out);
    const bool ok = f.Run(format);
    if (!ok && err) *err = f.err ? f.err : kEinval;
    return ok;
}

template bool X64FormatPrintf<char>(const X64GuestReader&, const std::string&, uint64_t, uint64_t, bool, std::string&, int*);
template bool X64FormatPrintf<char16_t>(const X64GuestReader&, const std::u16string&, uint64_t, uint64_t, bool,
                                        std::u16string&, int*);

void RegisterX64PrintfShims(X64HybridExecutor& ex, std::function<void(X64HybridExecutor&, uint32_t)> set_errno) {
    RegisterSprintf<char>(ex, "__stdio_common_vsprintf", Kind::Plain, set_errno);
    RegisterSprintf<char>(ex, "__stdio_common_vsprintf_s", Kind::Secure, set_errno);
    RegisterSprintf<char>(ex, "__stdio_common_vsnprintf_s", Kind::SecureN, set_errno);
    RegisterSprintf<char>(ex, "__stdio_common_vsprintf_p", Kind::Positional, set_errno);
    RegisterSprintf<char16_t>(ex, "__stdio_common_vswprintf", Kind::Plain, set_errno);
    RegisterSprintf<char16_t>(ex, "__stdio_common_vswprintf_s", Kind::Secure, set_errno);
    RegisterSprintf<char16_t>(ex, "__stdio_common_vsnwprintf_s", Kind::SecureN, set_errno);
    RegisterSprintf<char16_t>(ex, "__stdio_common_vswprintf_p", Kind::Positional, set_errno);
    RegisterFprintf<char>(ex, "__stdio_common_vfprintf", false, set_errno);
    RegisterFprintf<char>(ex, "__stdio_common_vfprintf_s", false, set_errno);
    RegisterFprintf<char>(ex, "__stdio_common_vfprintf_p", true, set_errno);
    RegisterFprintf<char16_t>(ex, "__stdio_common_vfwprintf", false, set_errno);
    RegisterFprintf<char16_t>(ex, "__stdio_common_vfwprintf_s", false, set_errno);
    RegisterFprintf<char16_t>(ex, "__stdio_common_vfwprintf_p", true, set_errno);
}

} // namespace macky
