#include "x86_shims_crt_printf.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

namespace macky {

namespace {

constexpr size_t kMaxString = size_t(1) << 24; // a guest string longer than this is treated as unreadable

// cp1252 bytes 0x80..0x9F as UTF-16 (0 = unassigned); everything else in cp1252 is Latin-1.
constexpr uint16_t kCp1252High[32] = {
    0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0,
    0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178,
};

char NarrowUnit(uint16_t u) {
    if (u < 0x80u || (u >= 0xA0u && u <= 0xFFu)) return static_cast<char>(u);
    for (int i = 0; i < 32; ++i)
        if (kCp1252High[i] == u) return static_cast<char>(0x80 + i);
    return '?';
}

enum class Len { None, HH, H, L, LL, BigL, W };

struct Spec {
    bool left = false, plus = false, space = false, alt = false, zero = false;
    int width = 0;
    int prec = -1;
    Len len = Len::None;
};

void Pad(std::string& out, const std::string& body, const Spec& s) {
    const size_t w = s.width > 0 ? static_cast<size_t>(s.width) : 0;
    if (body.size() >= w) { out += body; return; }
    if (s.left) { out += body; out.append(w - body.size(), ' '); }
    else { out.append(w - body.size(), ' '); out += body; }
}

// Host snprintf with the same flags/width/precision: integer and float conversions behave the
// same in msvcrt and the C library for finite values.
std::string HostSpec(const Spec& s, const char* length, char conv) {
    std::string f = "%";
    if (s.left) f += '-';
    if (s.plus) f += '+';
    if (s.space) f += ' ';
    if (s.alt) f += '#';
    if (s.zero) f += '0';
    if (s.width > 0) f += std::to_string(s.width);
    if (s.prec >= 0) f += "." + std::to_string(s.prec);
    f += length;
    f += conv;
    return f;
}

template <class T>
std::string HostFormat(const std::string& spec, T value) {
    const int n = std::snprintf(nullptr, 0, spec.c_str(), value);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n) + 1, '\0');
    std::snprintf(&s[0], s.size(), spec.c_str(), value);
    s.resize(static_cast<size_t>(n));
    return s;
}

} // namespace

bool X86FormatPrintf(const X86GuestReader& read, const std::string& fmt, uint32_t va, std::string& out) {
    auto next32 = [&](uint32_t& v) { const bool ok = read(va, &v, 4); va += 4; return ok; };
    auto next64 = [&](uint64_t& v) { const bool ok = read(va, &v, 8); va += 8; return ok; };
    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%') { out.push_back(fmt[i]); continue; }
        if (++i >= fmt.size()) return false;
        if (fmt[i] == '%') { out.push_back('%'); continue; }
        Spec s;
        for (;; ++i) {
            if (i >= fmt.size()) return false;
            const char c = fmt[i];
            if (c == '-') s.left = true;
            else if (c == '+') s.plus = true;
            else if (c == ' ') s.space = true;
            else if (c == '#') s.alt = true;
            else if (c == '0') s.zero = true;
            else break;
        }
        if (fmt[i] == '*') {
            uint32_t w = 0;
            if (!next32(w)) return false;
            int32_t wi = static_cast<int32_t>(w);
            if (wi < 0) { s.left = true; wi = -wi; }
            s.width = wi;
            ++i;
        } else {
            while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') s.width = s.width * 10 + (fmt[i++] - '0');
        }
        if (i < fmt.size() && fmt[i] == '.') {
            ++i;
            s.prec = 0;
            if (i < fmt.size() && fmt[i] == '*') {
                uint32_t p = 0;
                if (!next32(p)) return false;
                s.prec = static_cast<int32_t>(p) < 0 ? -1 : static_cast<int>(p);
                ++i;
            } else {
                while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') s.prec = s.prec * 10 + (fmt[i++] - '0');
            }
        }
        if (i >= fmt.size()) return false;
        // Length modifiers (MSVC: I/I32/I64 too; z/t/j are 32-bit on x86).
        if (fmt.compare(i, 3, "I64") == 0) { s.len = Len::LL; i += 3; }
        else if (fmt.compare(i, 3, "I32") == 0) { i += 3; }
        else if (fmt[i] == 'I') { ++i; }
        else if (fmt.compare(i, 2, "hh") == 0) { s.len = Len::HH; i += 2; }
        else if (fmt.compare(i, 2, "ll") == 0) { s.len = Len::LL; i += 2; }
        else if (fmt[i] == 'h') { s.len = Len::H; ++i; }
        else if (fmt[i] == 'l') { s.len = Len::L; ++i; }
        else if (fmt[i] == 'L') { s.len = Len::BigL; ++i; }
        else if (fmt[i] == 'w') { s.len = Len::W; ++i; }
        else if (fmt[i] == 'z' || fmt[i] == 't' || fmt[i] == 'j') { s.len = fmt[i] == 'j' ? Len::LL : Len::None; ++i; }
        if (i >= fmt.size()) return false;
        const char conv = fmt[i];
        switch (conv) {
        case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': {
            const bool is_signed = conv == 'd' || conv == 'i';
            if (s.len == Len::LL) {
                uint64_t v = 0;
                if (!next64(v)) return false;
                out += is_signed ? HostFormat(HostSpec(s, "ll", conv), static_cast<long long>(v))
                                 : HostFormat(HostSpec(s, "ll", conv), static_cast<unsigned long long>(v));
            } else {
                uint32_t v = 0;
                if (!next32(v)) return false;
                long long sv = static_cast<int32_t>(v);
                unsigned long long uv = v;
                if (s.len == Len::H) { sv = static_cast<int16_t>(v); uv = static_cast<uint16_t>(v); }
                if (s.len == Len::HH) { sv = static_cast<int8_t>(v); uv = static_cast<uint8_t>(v); }
                out += is_signed ? HostFormat(HostSpec(s, "ll", conv), sv) : HostFormat(HostSpec(s, "ll", conv), uv);
            }
            break;
        }
        case 'p': {
            uint32_t v = 0;
            if (!next32(v)) return false;
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%08X", v); // msvcrt x86: always 8 upper-case digits
            Pad(out, buf, s);
            break;
        }
        case 'c': case 'C': {
            uint32_t v = 0;
            if (!next32(v)) return false;
            const bool wide = conv == 'C' ? s.len != Len::H : (s.len == Len::L || s.len == Len::W);
            Pad(out, std::string(1, wide ? NarrowUnit(static_cast<uint16_t>(v)) : static_cast<char>(v & 0xFFu)), s);
            break;
        }
        case 's': case 'S': {
            uint32_t p = 0;
            if (!next32(p)) return false;
            const bool wide = conv == 'S' ? s.len != Len::H : (s.len == Len::L || s.len == Len::W);
            const size_t limit = s.prec >= 0 ? static_cast<size_t>(s.prec) : kMaxString;
            std::string body;
            if (p == 0) {
                body = wide ? "(null)" : "(null)";
                if (body.size() > limit) body.resize(limit);
            } else if (wide) {
                for (size_t k = 0; k < limit; ++k) {
                    uint16_t u = 0;
                    if (!read(p + static_cast<uint32_t>(2 * k), &u, 2)) return false;
                    if (u == 0) break;
                    body.push_back(NarrowUnit(u));
                }
            } else {
                for (size_t k = 0; k < limit; ++k) {
                    char ch = 0;
                    if (!read(p + static_cast<uint32_t>(k), &ch, 1)) return false;
                    if (ch == 0) break;
                    body.push_back(ch);
                }
            }
            Pad(out, body, s);
            break;
        }
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A': {
            uint64_t bits = 0;
            if (!next64(bits)) return false; // MSVC: long double == double, 8 bytes
            double d;
            std::memcpy(&d, &bits, 8);
            out += HostFormat(HostSpec(s, "", conv), d);
            break;
        }
        default:
            return false; // %n (msvcrt can refuse it) or an unknown conversion
        }
    }
    return true;
}

void RegisterCrtPrintfShims(X86HybridExecutor& exec) {
    // All __cdecl: the arguments stay on the stack. Layout at ESP: [ret][arg0][arg1]...
    struct Call {
        uint32_t esp;
        X86HybridExecutor& ex;
        uint32_t Arg(uint32_t i) const { uint32_t v = 0; ex.ReadGuestU32(esp + 4u + 4u * i, v); return v; }
    };
    auto reader = [](X86HybridExecutor& ex) {
        return X86GuestReader([&ex](uint32_t va, void* dst, size_t size) { return ex.ReadGuestBytes(va, dst, size); });
    };
    // Formats; on failure eax = -1 (msvcrt returns a negative value on a format error).
    auto format = [reader](X86HybridExecutor& ex, uint32_t fmt_va, uint32_t va_list, std::string& out) {
        return fmt_va != 0 && X86FormatPrintf(reader(ex), ex.ReadGuestCString(fmt_va, kMaxString), va_list, out);
    };
    // Unbounded writers (sprintf / vsprintf): text + NUL, returns the length.
    auto unbounded = [format](HybridCpuState& cpu, X86HybridExecutor& ex, uint32_t buf, uint32_t fmt, uint32_t va) {
        std::string out;
        if (buf == 0 || !format(ex, fmt, va, out)) { cpu.regs[0] = 0xFFFFFFFFu; return true; }
        out.push_back('\0');
        if (!ex.WriteGuestBytes(buf, out.data(), out.size())) return false;
        cpu.regs[0] = static_cast<uint32_t>(out.size() - 1);
        return true;
    };
    // msvcrt _snprintf / _vsnprintf: fits -> text + NUL, length; exactly `count` -> no NUL, count;
    // longer -> first `count` bytes, no NUL, -1.
    auto bounded = [format](HybridCpuState& cpu, X86HybridExecutor& ex, uint32_t buf, uint32_t count, uint32_t fmt, uint32_t va) {
        std::string out;
        if (!format(ex, fmt, va, out)) { cpu.regs[0] = 0xFFFFFFFFu; return true; }
        if (out.size() < count) {
            out.push_back('\0');
            if (!ex.WriteGuestBytes(buf, out.data(), out.size())) return false;
            cpu.regs[0] = static_cast<uint32_t>(out.size() - 1);
        } else {
            if (count && !ex.WriteGuestBytes(buf, out.data(), count)) return false;
            cpu.regs[0] = out.size() == count ? count : 0xFFFFFFFFu;
        }
        return true;
    };
    // sprintf_s / vsprintf_s: too small -> buffer emptied, -1 (msvcrt's invalid-parameter path
    // would also run the handler; nothing in a game relies on it yet).
    auto secure = [format](HybridCpuState& cpu, X86HybridExecutor& ex, uint32_t buf, uint32_t size, uint32_t fmt, uint32_t va) {
        std::string out;
        if (buf == 0 || size == 0 || !format(ex, fmt, va, out)) { cpu.regs[0] = 0xFFFFFFFFu; return true; }
        if (out.size() + 1 > size) {
            const char nul = '\0';
            ex.WriteGuestBytes(buf, &nul, 1);
            cpu.regs[0] = 0xFFFFFFFFu;
            return true;
        }
        out.push_back('\0');
        if (!ex.WriteGuestBytes(buf, out.data(), out.size())) return false;
        cpu.regs[0] = static_cast<uint32_t>(out.size() - 1);
        return true;
    };

    exec.RegisterImportHandler("sprintf", [unbounded](HybridCpuState& cpu, X86HybridExecutor& ex) {
        const Call c{cpu.regs[4], ex};
        return unbounded(cpu, ex, c.Arg(0), c.Arg(1), cpu.regs[4] + 4u + 8u);
    });
    exec.RegisterImportHandler("vsprintf", [unbounded](HybridCpuState& cpu, X86HybridExecutor& ex) {
        const Call c{cpu.regs[4], ex};
        return unbounded(cpu, ex, c.Arg(0), c.Arg(1), c.Arg(2));
    });
    exec.RegisterImportHandler("_snprintf", [bounded](HybridCpuState& cpu, X86HybridExecutor& ex) {
        const Call c{cpu.regs[4], ex};
        return bounded(cpu, ex, c.Arg(0), c.Arg(1), c.Arg(2), cpu.regs[4] + 4u + 12u);
    });
    exec.RegisterImportHandler("_vsnprintf", [bounded](HybridCpuState& cpu, X86HybridExecutor& ex) {
        const Call c{cpu.regs[4], ex};
        return bounded(cpu, ex, c.Arg(0), c.Arg(1), c.Arg(2), c.Arg(3));
    });
    exec.RegisterImportHandler("sprintf_s", [secure](HybridCpuState& cpu, X86HybridExecutor& ex) {
        const Call c{cpu.regs[4], ex};
        return secure(cpu, ex, c.Arg(0), c.Arg(1), c.Arg(2), cpu.regs[4] + 4u + 12u);
    });
    exec.RegisterImportHandler("vsprintf_s", [secure](HybridCpuState& cpu, X86HybridExecutor& ex) {
        const Call c{cpu.regs[4], ex};
        return secure(cpu, ex, c.Arg(0), c.Arg(1), c.Arg(2), c.Arg(3));
    });
    exec.RegisterImportHandler("_scprintf", [format](HybridCpuState& cpu, X86HybridExecutor& ex) {
        const Call c{cpu.regs[4], ex};
        std::string out;
        cpu.regs[0] = format(ex, c.Arg(0), cpu.regs[4] + 4u + 4u, out) ? static_cast<uint32_t>(out.size()) : 0xFFFFFFFFu;
        return true;
    });
    exec.RegisterImportHandler("_vscprintf", [format](HybridCpuState& cpu, X86HybridExecutor& ex) {
        const Call c{cpu.regs[4], ex};
        std::string out;
        cpu.regs[0] = format(ex, c.Arg(0), c.Arg(1), out) ? static_cast<uint32_t>(out.size()) : 0xFFFFFFFFu;
        return true;
    });
}

} // namespace macky
