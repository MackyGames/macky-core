// UCRT api-ms-win-crt-stdio-l1-1-0 for PE32+ guests (see the header).
//
// Layout: `Stream` is one open file (host FILE* + CRT state); `Impl` owns the guest-visible tables (FILE* block address ->
// Stream, descriptor -> Stream) and implements every entry point; RegisterX64CrtStdioShims wires the names to it. Streams
// are closed in ~Impl (when the executor drops its import handlers) or by fclose / _close.

#include "macky/x64_recomp/x64_shims_crt_stdio.hpp"

#include "macky/x64_recomp/x64_printf.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>

namespace macky {

namespace crt_stdio {

std::string LowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool ParseFopenMode(const std::string& mode, OpenMode& out) {
    out = OpenMode{};
    size_t i = 0;
    while (i < mode.size() && mode[i] == ' ') ++i;
    if (i >= mode.size()) return false;
    switch (mode[i]) {
        case 'r': out.read = true; break;
        case 'w': out.write = true; out.create = true; out.trunc = true; break;
        case 'a': out.write = true; out.create = true; out.append = true; break;
        default: return false;
    }
    ++i;
    bool seen_b = false, seen_t = false, seen_plus = false, seen_ccs = false;
    for (; i < mode.size(); ++i) {
        const char c = mode[i];
        if (c == ' ') continue;
        if (c == '+') {
            if (seen_plus) return false;
            seen_plus = true;
            out.read = true;
            out.write = true;
        } else if (c == 'b') {
            if (seen_b || seen_t) return false;
            seen_b = true;
            out.text = false;
        } else if (c == 't') {
            if (seen_b || seen_t) return false;
            seen_t = true;
            out.text = true;
        } else if (c == 'x') {
            if (!out.trunc) return false; // C11 exclusive creation only goes with 'w'
            out.excl = true;
        } else if (c == 'c' && LowerAscii(mode.substr(i, 4)) == "ccs=") {
            if (seen_ccs || seen_b) return false; // ccs= means text mode; "b" contradicts it
            seen_ccs = true;
            std::string enc = LowerAscii(mode.substr(i + 4));
            while (!enc.empty() && enc.back() == ' ') enc.pop_back();
            if (enc == "utf-8") out.enc = Enc::Utf8;
            else if (enc == "utf-16le" || enc == "unicode") out.enc = Enc::Utf16;
            else return false;
            out.enc_explicit = true;
            out.text = true;
            break; // ccs= ends the mode string
        } else if (c == 'c' || c == 'n' || c == 'N' || c == 'S' || c == 'R' || c == 'T' || c == 'D') {
            // commit / no-commit / no-inherit / access hints / temporary: nothing to do on the host
        } else {
            return false;
        }
    }
    if (out.excl && !out.create) return false;
    return true;
}

bool ParseOflag(int oflag, OpenMode& out) {
    out = OpenMode{};
    const int acc = oflag & 3;
    if (acc == 3) return false;
    out.read = acc != kOWrOnly;
    out.write = acc != 0;
    out.append = (oflag & kOAppend) != 0;
    out.create = (oflag & kOCreat) != 0;
    out.trunc = (oflag & kOTrunc) != 0 && out.write; // never truncate through a read-only open
    out.excl = (oflag & kOExcl) != 0;
    out.text = (oflag & kOBinary) == 0;
    if (oflag & kOU8Text) { out.enc = Enc::Utf8; out.enc_explicit = true; out.text = true; }
    else if (oflag & (kOU16Text | kOWText)) { out.enc = Enc::Utf16; out.enc_explicit = true; out.text = true; }
    return true;
}

const char* HostFdopenMode(const OpenMode& m) {
    if (m.read && m.write) return m.append ? "a+" : "r+";
    if (m.write) return m.append ? "a" : "w";
    return "r";
}

} // namespace crt_stdio

namespace {

using R = X64CpuState;
using crt_stdio::Enc;
using crt_stdio::OpenMode;
namespace cs = crt_stdio;

constexpr int kEof = -1;
constexpr int kWeof = 0xFFFF;
constexpr int kOText = cs::kOText, kOBinary = cs::kOBinary, kOWText = cs::kOWText, kOU16Text = cs::kOU16Text, kOU8Text = cs::kOU8Text;
constexpr size_t kChunk = 1u << 20;

template <class S>
S ReadRaw(const X64HybridExecutor& e, uint64_t va, size_t max_units = 0x8000) {
    using C = typename S::value_type;
    S s;
    for (size_t i = 0; i < max_units; ++i) {
        C c = 0;
        if (!e.ReadMem(va + i * sizeof(C), &c, sizeof(C)) || c == 0) break;
        s.push_back(c);
    }
    return s;
}

std::string ReadPath(const X64HybridExecutor& e, uint64_t va, bool wide) {
    return wide ? Utf16ToUtf8(ReadRaw<std::u16string>(e, va)) : ReadRaw<std::string>(e, va);
}

bool HasWildcardOrBadChar(const std::string& s) { return s.find_first_of("*?\"<>|") != std::string::npos; }

int HostErrnoToCrt(int host) {
    switch (host) {
        case ENOENT: case ENOTDIR: return cs::kENoEnt;
        case EACCES: case EPERM: case EROFS: case ELOOP: case EISDIR: case ETXTBSY: return cs::kEAcces;
        case EEXIST: return cs::kEExist;
        case ENOSPC: case EFBIG: return cs::kENoSpc;
        case EMFILE: case ENFILE: return cs::kEMFile;
        case ENOMEM: return cs::kENoMem;
        case EBADF: return cs::kEBadF;
        case EINVAL: return cs::kEInval;
        default: return cs::kEAcces;
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// One open file.

struct Stream {
    FILE* host = nullptr;
    bool owns_host = true;
    int fd = -1;
    uint64_t va = 0;            // guest FILE* block (0: none, an _open descriptor)
    bool read = false, write = false, append = false;
    bool text = true;
    Enc enc = Enc::Ansi;
    bool is_std = false;
    bool eof_text = false;      // Ctrl-Z seen in text mode: logical end of file
    std::vector<int> wq;        // wide pushback / surrogate leftovers: next unit last
    int hi_surrogate = 0;       // high surrogate waiting for its pair (UTF-8 output)
    std::string win_name;       // as the guest named it (freopen with a NULL path)
    OpenMode mode;
    ~Stream() {
        if (host && owns_host) std::fclose(host);
    }
};

// ---- byte level (narrow) ----
int GetByte(Stream& s) {
    if (s.eof_text) return kEof;
    int c = std::fgetc(s.host);
    if (c == EOF) return kEof;
    if (!s.text) return c;
    if (c == 0x1A) { s.eof_text = true; return kEof; }
    if (c == '\r') {
        const int n = std::fgetc(s.host);
        if (n == '\n') return '\n';
        if (n != EOF) std::ungetc(n, s.host);
        return '\r';
    }
    return c;
}

bool PutByte(Stream& s, int c) {
    if (s.text && c == '\n' && !s.is_std && std::fputc('\r', s.host) == EOF) return false;
    return std::fputc(c & 0xFF, s.host) != EOF;
}

// ---- unit level (wide) ----
int GetWide(Stream& s) {
    if (!s.wq.empty()) { const int u = s.wq.back(); s.wq.pop_back(); return u; }
    if (s.enc == Enc::Ansi) {
        const int b = GetByte(s);
        return b < 0 ? kWeof : b;
    }
    if (s.enc == Enc::Utf16) {
        if (s.eof_text) return kWeof;
        auto unit = [&]() -> int {
            const int lo = std::fgetc(s.host);
            if (lo == EOF) return -1;
            const int hi = std::fgetc(s.host);
            if (hi == EOF) return -1;
            return lo | (hi << 8);
        };
        const int u = unit();
        if (u < 0) return kWeof;
        if (s.text && u == 0x1A) { s.eof_text = true; return kWeof; }
        if (s.text && u == 0x0D) {
            const int n = unit();
            if (n == 0x0A) return 0x0A;
            if (n >= 0) s.wq.push_back(n);
        }
        return u;
    }
    // UTF-8
    const int b0 = GetByte(s);
    if (b0 < 0) return kWeof;
    if (b0 < 0x80) return b0;
    int extra = (b0 >= 0xF0) ? 3 : (b0 >= 0xE0) ? 2 : (b0 >= 0xC0) ? 1 : -1;
    if (extra < 0) return kWeof;
    uint32_t cp = static_cast<uint32_t>(b0) & (0x3Fu >> extra);
    for (int i = 0; i < extra; ++i) {
        const int b = GetByte(s);
        if (b < 0 || (b & 0xC0) != 0x80) return kWeof;
        cp = (cp << 6) | static_cast<uint32_t>(b & 0x3F);
    }
    if (cp >= 0x10000) {
        cp -= 0x10000;
        s.wq.push_back(0xDC00 + static_cast<int>(cp & 0x3FF));
        return 0xD800 + static_cast<int>(cp >> 10);
    }
    return static_cast<int>(cp);
}

// GetWide with a real end-of-file answer (-1) instead of WEOF (U+FFFF is also a valid unit).
int GetWideEx(Stream& s) {
    const int u = GetWide(s);
    if (u == kWeof && s.wq.empty() && (std::feof(s.host) || s.eof_text || std::ferror(s.host))) return -1;
    return u;
}

bool PutWide(Stream& s, int u) {
    u &= 0xFFFF;
    if (s.enc == Enc::Ansi) return PutByte(s, u > 0xFF ? '?' : u);
    if (s.enc == Enc::Utf16) {
        if (s.text && u == '\n' && (std::fputc(0x0D, s.host) == EOF || std::fputc(0, s.host) == EOF)) return false;
        return std::fputc(u & 0xFF, s.host) != EOF && std::fputc(u >> 8, s.host) != EOF;
    }
    uint32_t cp = static_cast<uint32_t>(u);
    if (u >= 0xD800 && u < 0xDC00) { s.hi_surrogate = u; return true; }
    if (u >= 0xDC00 && u < 0xE000 && s.hi_surrogate) {
        cp = 0x10000 + ((static_cast<uint32_t>(s.hi_surrogate) - 0xD800) << 10) + (static_cast<uint32_t>(u) - 0xDC00);
        s.hi_surrogate = 0;
    }
    if (cp < 0x80) return PutByte(s, static_cast<int>(cp));
    char buf[4];
    int n;
    if (cp < 0x800) { buf[0] = static_cast<char>(0xC0 | (cp >> 6)); buf[1] = static_cast<char>(0x80 | (cp & 0x3F)); n = 2; }
    else if (cp < 0x10000) { buf[0] = static_cast<char>(0xE0 | (cp >> 12)); buf[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); buf[2] = static_cast<char>(0x80 | (cp & 0x3F)); n = 3; }
    else { buf[0] = static_cast<char>(0xF0 | (cp >> 18)); buf[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); buf[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); buf[3] = static_cast<char>(0x80 | (cp & 0x3F)); n = 4; }
    return std::fwrite(buf, 1, static_cast<size_t>(n), s.host) == static_cast<size_t>(n);
}

// ---------------------------------------------------------------------------------------------------------------------
// scanf engine over a character source (narrow C = char, wide C = char16_t).

struct ScanSource {
    std::function<int()> get;        // next unit or -1
    std::function<void(int)> unget;  // push one unit back
};

bool IsSpaceUnit(int c) { return c == ' ' || (c >= 9 && c <= 13); }

template <class C>
int RunScanf(X64HybridExecutor& e, ScanSource& in, const std::basic_string<C>& fmt, uint64_t args, uint64_t options,
             const std::function<void(int)>& set_errno) {
    constexpr bool kWide = std::is_same_v<C, char16_t>;
    const bool secure = (options & 1) != 0;
    int pos = 0;
    auto Get = [&]() { const int c = in.get(); if (c >= 0) ++pos; return c; };
    auto Unget = [&](int c) { if (c >= 0) { in.unget(c); --pos; } };
    size_t argi = 0;
    auto NextArg = [&]() -> uint64_t { uint64_t v = 0; e.ReadU64(args + 8 * argi++, v); return v; };

    int assigned = 0;
    bool input_failure = false;
    auto skip_ws = [&]() { int c; while (IsSpaceUnit(c = Get())) {} Unget(c); };

    for (size_t i = 0; i < fmt.size(); ++i) {
        const int f = static_cast<int>(fmt[i]);
        if (IsSpaceUnit(f)) { skip_ws(); continue; }
        if (f != '%') {
            const int c = Get();
            if (c != f) { if (c < 0) input_failure = true; Unget(c); break; }
            continue;
        }
        if (++i >= fmt.size()) break;
        if (fmt[i] == '%') {
            skip_ws();
            const int c = Get();
            if (c != '%') { if (c < 0) input_failure = true; Unget(c); break; }
            continue;
        }
        bool suppress = false;
        if (fmt[i] == '*') { suppress = true; ++i; }
        long width = 0;
        bool has_width = false;
        while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9') { width = width * 10 + (fmt[i] - '0'); has_width = true; ++i; }
        if (!has_width) width = INT_MAX;
        // length modifiers
        int size = 4;           // bytes of an integer destination
        bool dest_narrow = false, dest_wide = false, long_double_or_l = false;
        for (;; ++i) {
            if (i >= fmt.size()) break;
            const C m = fmt[i];
            if (m == 'h') { if (size == 2) size = 1; else size = 2; dest_narrow = true; }
            else if (m == 'l') { if (long_double_or_l) size = 8; long_double_or_l = true; dest_wide = true; if (size == 4) size = 4; }
            else if (m == 'L' || m == 'j' || m == 'z' || m == 't') { size = 8; }
            else if (m == 'w') dest_wide = true;
            else if (m == 'I') {
                if (i + 2 < fmt.size() && fmt[i + 1] == '6' && fmt[i + 2] == '4') { size = 8; i += 2; }
                else if (i + 2 < fmt.size() && fmt[i + 1] == '3' && fmt[i + 2] == '2') { size = 4; i += 2; }
                else size = 8;
            } else break;
        }
        if (i >= fmt.size()) break;
        const int conv = static_cast<int>(fmt[i]);
        const bool float_double = long_double_or_l || (size == 8 && conv != 'd'); // %lf / %Lf are doubles on Windows
        (void)float_double;

        auto store_int = [&](uint64_t v) {
            if (suppress) return;
            const uint64_t dst = NextArg();
            e.WriteMem(dst, &v, static_cast<size_t>(size));
            ++assigned;
        };

        if (conv == 'n') {
            if (!suppress) { const uint64_t dst = NextArg(); const int32_t v = pos; e.WriteMem(dst, &v, 4); }
            continue;
        }
        bool matched = false, hit_eof = false;
        switch (conv) {
            case 'd': case 'i': case 'u': case 'o': case 'x': case 'X': case 'p': {
                skip_ws();
                int base = conv == 'o' ? 8 : (conv == 'x' || conv == 'X' || conv == 'p') ? 16 : (conv == 'i' ? 0 : 10);
                std::string num;
                long left = width;
                int c = Get();
                if (c < 0) { hit_eof = true; break; }
                bool neg = false;
                if ((c == '+' || c == '-') && left > 0) { neg = c == '-'; --left; c = Get(); }
                if (left > 0 && c == '0' && (base == 0 || base == 16)) {
                    num.push_back('0'); --left;
                    const int n = Get();
                    if ((n == 'x' || n == 'X') && left > 0) { base = 16; num.clear(); --left; c = Get(); }
                    else { if (base == 0) base = 8; c = n; matched = true; }
                } else if (base == 0) base = 10;
                auto digit_ok = [&](int ch) {
                    if (ch < 0) return false;
                    int d = std::isdigit(ch) ? ch - '0' : std::isalpha(ch) ? std::tolower(ch) - 'a' + 10 : 99;
                    return d < base;
                };
                while (left > 0 && digit_ok(c)) { num.push_back(static_cast<char>(c)); --left; matched = true; c = Get(); }
                Unget(c);
                if (!matched) break;
                if (num.empty()) num = "0";
                uint64_t v = std::strtoull(num.c_str(), nullptr, base);
                if (neg) v = 0 - v;
                if (conv == 'p') size = 8;
                store_int(v);
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
                skip_ws();
                std::string num;
                long left = width;
                int c = Get();
                if (c < 0) { hit_eof = true; break; }
                if ((c == '+' || c == '-') && left > 0) { num.push_back(static_cast<char>(c)); --left; c = Get(); }
                auto lower = [](int ch) { return ch < 0 ? ch : std::tolower(ch); };
                if (left > 0 && (lower(c) == 'i' || lower(c) == 'n')) {
                    const std::string want = lower(c) == 'i' ? "inf" : "nan";
                    size_t k = 0;
                    while (left > 0 && k < want.size() && lower(c) == want[k]) { num.push_back(static_cast<char>(c)); ++k; --left; c = Get(); }
                    matched = k == want.size();
                } else {
                    bool digits = false, dot = false;
                    while (left > 0 && ((c >= '0' && c <= '9') || (c == '.' && !dot))) {
                        if (c == '.') dot = true; else digits = true;
                        num.push_back(static_cast<char>(c)); --left; c = Get();
                    }
                    if (digits && left > 0 && (c == 'e' || c == 'E')) {
                        std::string ex = "e";
                        int n = Get();
                        long l2 = left - 1;
                        if ((n == '+' || n == '-') && l2 > 0) { ex.push_back(static_cast<char>(n)); --l2; n = Get(); }
                        bool ed = false;
                        while (l2 > 0 && n >= '0' && n <= '9') { ex.push_back(static_cast<char>(n)); --l2; n = Get(); ed = true; }
                        if (ed) { num += ex; left = l2; c = n; }
                        else { Unget(n); }
                    }
                    matched = digits;
                }
                Unget(c);
                if (!matched) break;
                const double d = std::strtod(num.c_str(), nullptr);
                if (!suppress) {
                    const uint64_t dst = NextArg();
                    if (long_double_or_l || size == 8) e.WriteMem(dst, &d, 8);
                    else { const float fl = static_cast<float>(d); e.WriteMem(dst, &fl, 4); }
                    ++assigned;
                }
                break;
            }
            case 's': case 'c': case '[': {
                // Destination unit: a narrow format defaults to char, a wide one to wchar_t; h / l / w flip it.
                const bool wide_dest = kWide ? !dest_narrow : dest_wide;
                std::vector<bool> set(256, false);
                bool negate = false;
                bool set_wide_all = false;
                std::u16string set_extra;
                if (conv == '[') {
                    ++i;
                    if (i < fmt.size() && fmt[i] == '^') { negate = true; ++i; }
                    std::basic_string<C> body;
                    if (i < fmt.size() && fmt[i] == ']') { body.push_back(']'); ++i; }
                    while (i < fmt.size() && fmt[i] != ']') body.push_back(fmt[i++]);
                    for (size_t k = 0; k < body.size(); ++k) {
                        const int a = static_cast<int>(body[k]);
                        if (k + 2 < body.size() && body[k + 1] == '-') {
                            const int b = static_cast<int>(body[k + 2]);
                            for (int ch = a; ch <= b; ++ch) { if (ch < 256) set[static_cast<size_t>(ch)] = true; else set_extra.push_back(static_cast<char16_t>(ch)); }
                            k += 2;
                        } else if (a < 256) set[static_cast<size_t>(a)] = true;
                        else set_extra.push_back(static_cast<char16_t>(a));
                    }
                    (void)set_wide_all;
                }
                auto in_set = [&](int ch) {
                    bool hit = ch < 256 ? set[static_cast<size_t>(ch)] : set_extra.find(static_cast<char16_t>(ch)) != std::u16string::npos;
                    return negate ? !hit : hit;
                };
                if (conv == 's') skip_ws();
                const long limit = conv == 'c' ? (has_width ? width : 1) : width;
                std::u16string got;
                long n = 0;
                int c = 0;
                while (n < limit) {
                    c = Get();
                    if (c < 0) { break; }
                    if (conv == 's' && IsSpaceUnit(c)) { Unget(c); c = 0; break; }
                    if (conv == '[' && !in_set(c)) { Unget(c); c = 0; break; }
                    got.push_back(static_cast<char16_t>(c));
                    ++n;
                    c = 0;
                }
                if (n == 0) { hit_eof = c < 0; break; }
                if (conv == 'c' && n < limit) { matched = false; break; } // a short %c is a matching failure
                matched = true;
                if (suppress) break;
                const uint64_t dst = NextArg();
                const size_t unit = wide_dest ? 2 : 1;
                uint64_t cap = ~0ull;
                if (secure) cap = NextArg() & 0xFFFFFFFFull; // size in units (a size_t, widened by the va_list slot)
                const size_t need = got.size() + (conv == 'c' ? 0 : 1);
                if (secure && need > cap) {
                    if (cap > 0) { const uint16_t z = 0; e.WriteMem(dst, &z, unit); }
                    set_errno(cs::kERange);
                    return assigned ? assigned : -1;
                }
                std::vector<uint8_t> out;
                for (char16_t u : got) {
                    if (wide_dest) { out.push_back(static_cast<uint8_t>(u & 0xFF)); out.push_back(static_cast<uint8_t>(u >> 8)); }
                    else out.push_back(u > 0xFF ? '?' : static_cast<uint8_t>(u));
                }
                if (conv != 'c') out.insert(out.end(), unit, 0);
                e.WriteMem(dst, out.data(), out.size());
                ++assigned;
                break;
            }
            default:
                // Unknown conversion: the UCRT treats it as a format error; stop here.
                set_errno(cs::kEInval);
                return assigned ? assigned : -1;
        }
        if (!matched && conv != 's' && conv != 'c' && conv != '[') { if (hit_eof) input_failure = true; break; }
        if ((conv == 's' || conv == 'c' || conv == '[') && !matched) { if (hit_eof) input_failure = true; break; }
        if (hit_eof) { input_failure = true; break; }
    }
    if (assigned == 0 && input_failure) return -1;
    return assigned;
}

// ---------------------------------------------------------------------------------------------------------------------

struct Impl {
    X64CrtStdioEnv env;
    std::unordered_map<uint64_t, std::shared_ptr<Stream>> by_va;
    std::map<int, std::shared_ptr<Stream>> by_fd;
    std::shared_ptr<Stream> std_stream[3];
    unsigned tmp_counter = 0;
    static constexpr int kMaxFds = 8192;

    void Trace(const char* api, const std::string& what, const char* result) const {
        if (env.trace_files) std::fprintf(stderr, "[x64 files] %s \"%s\" -> %s\n", api, what.c_str(), result);
    }
    int64_t Fail(X64HybridExecutor& e, int err, int64_t ret) { env.set_errno(e, err); return ret; }
    int64_t Invalid(X64HybridExecutor& e, int err, int64_t ret) {
        env.set_errno(e, err);
        if (env.invalid_parameter) env.invalid_parameter(e);
        return ret;
    }

    // ---- tables ----
    int NextFd() const {
        for (int fd = 3; fd < kMaxFds; ++fd)
            if (!by_fd.count(fd)) return fd;
        return -1;
    }
    bool Register(Stream& s, std::shared_ptr<Stream> sp) {
        const int fd = NextFd();
        if (fd < 0) return false;
        s.fd = fd;
        by_fd[fd] = std::move(sp);
        return true;
    }
    // A guest-visible FILE* for the stream: a 64-byte zeroed block whose first slot holds its own address (the CRT's FILE is
    // opaque); +8 / +16 / +24 are the (empty) buffer base / pointer / count _get_stream_buffer_pointers reports.
    uint64_t Attach(X64HybridExecutor& e, const std::shared_ptr<Stream>& s) {
        const uint64_t va = e.HeapAlloc(64, true);
        if (!va) return 0;
        e.WriteU64(va, va);
        s->va = va;
        by_va[va] = s;
        return va;
    }
    Stream* Std(X64HybridExecutor& e, int idx, uint64_t* va_out = nullptr) {
        if (!std_stream[idx]) {
            auto s = std::make_shared<Stream>();
            s->is_std = true;
            s->fd = idx;
            s->text = false;
            if (idx == 0) { s->host = std::fopen("/dev/null", "r"); s->read = true; }
            else { s->host = stderr; s->owns_host = false; s->write = true; }
            std_stream[idx] = s;
            by_fd[idx] = s;
            Attach(e, s);
        }
        if (va_out) *va_out = std_stream[idx]->va;
        return std_stream[idx].get();
    }
    Stream* Lookup(uint64_t va) {
        auto it = by_va.find(va);
        return it == by_va.end() ? nullptr : it->second.get();
    }
    Stream* ByFd(int fd) {
        auto it = by_fd.find(fd);
        return it == by_fd.end() ? nullptr : it->second.get();
    }
    // The stream behind a FILE* argument, or the invalid-parameter path (EINVAL).
    Stream* Need(X64HybridExecutor& e, uint64_t va, int64_t& ret, int64_t bad = kEof) {
        if (Stream* s = Lookup(va)) return s;
        ret = Invalid(e, cs::kEInval, bad);
        return nullptr;
    }

    // ---- opening ----
    // Resolves `name` and opens the host file as `m` asks, enforcing the writable prefixes. nullptr + err on failure.
    std::shared_ptr<Stream> Open(X64HybridExecutor&, const std::string& name, const OpenMode& m, int& err) {
        err = 0;
        if (name.empty() || HasWildcardOrBadChar(name.size() > 2 && name[1] == ':' ? name.substr(2) : name)) { err = cs::kENoEnt; return nullptr; }
        std::string host_path;
        bool creating = false, nul = false;
        if (cs::LowerAscii(name) == "nul") {
            nul = true;
            host_path = "/dev/null";
        } else {
            GuestFileLookup f = env.paths().FromWin32(env.cwd(), name);
            switch (f.status) {
                case GuestFileLookup::Found:
                    if (f.ads) { Trace("fopen", name, "alternate data stream not modelled"); err = cs::kENoEnt; return nullptr; }
                    if (f.IsDirectory()) { err = cs::kEAcces; return nullptr; }
                    if (f.trailing_separator) { err = cs::kENoEnt; return nullptr; }
                    if (m.create && m.excl) { err = cs::kEExist; return nullptr; }
                    if (m.write) {
                        if (!IsGuestWritable(env.paths(), env.writable(), f) || (f.Attributes() & 0x1)) { err = cs::kEAcces; return nullptr; }
                        struct stat l {};
                        if (::lstat(f.host.c_str(), &l) != 0 || S_ISLNK(l.st_mode)) { err = cs::kEAcces; return nullptr; }
                    }
                    host_path = f.host;
                    break;
                case GuestFileLookup::NameNotFound:
                    if (f.absent_device || !m.create) { err = cs::kENoEnt; return nullptr; }
                    if (f.ads || f.trailing_separator) { err = cs::kEInval; return nullptr; }
                    if (!IsGuestWritable(env.paths(), env.writable(), f)) {
                        Trace("fopen", name, "not inside writable_prefixes -> EACCES");
                        err = cs::kEAcces;
                        return nullptr;
                    }
                    host_path = f.host;
                    creating = true;
                    break;
                case GuestFileLookup::PathNotFound: err = cs::kENoEnt; return nullptr;
                case GuestFileLookup::NameInvalid:
                case GuestFileLookup::PathSyntaxBad: err = cs::kEInval; return nullptr;
                case GuestFileLookup::VolumeDevice:
                case GuestFileLookup::NotModelled:
                    std::fprintf(stderr, "[x64 files] fopen \"%s\": %s not modelled\n", name.c_str(),
                                 f.status == GuestFileLookup::VolumeDevice ? "volume device" : f.why.c_str());
                    err = cs::kENoEnt;
                    return nullptr;
            }
        }
        int fl = (m.read && m.write) ? O_RDWR : m.write ? O_WRONLY : O_RDONLY;
        if (m.write && !nul) {
            fl |= O_NOFOLLOW;
            if (m.append) fl |= O_APPEND;
            if (m.trunc) fl |= O_TRUNC;
        }
        if (creating) fl |= O_CREAT | O_EXCL | O_NOFOLLOW;
        const int hfd = ::open(host_path.c_str(), fl | O_CLOEXEC, 0644);
        if (hfd < 0) { err = HostErrnoToCrt(errno); return nullptr; }
        FILE* fp = ::fdopen(hfd, cs::HostFdopenMode(m));
        if (!fp) { ::close(hfd); err = cs::kENoMem; return nullptr; }
        auto s = std::make_shared<Stream>();
        s->host = fp;
        s->read = m.read;
        s->write = m.write;
        s->append = m.append;
        s->text = m.text;
        s->enc = m.enc;
        s->mode = m;
        s->win_name = name;
        if (m.enc_explicit) PrepareBom(*s);
        Trace("fopen", name, "ok");
        return s;
    }

    // ccs= streams: a new / empty file the stream may write gets a BOM; an existing one is sniffed (the BOM wins over the
    // requested encoding and is skipped when reading).
    static void PrepareBom(Stream& s) {
        const int hfd = ::fileno(s.host);
        struct stat st {};
        if (::fstat(hfd, &st) != 0) return;
        if (st.st_size == 0) {
            if (s.write) {
                if (s.enc == Enc::Utf8) { const unsigned char b[3] = {0xEF, 0xBB, 0xBF}; std::fwrite(b, 1, 3, s.host); }
                else if (s.enc == Enc::Utf16) { const unsigned char b[2] = {0xFF, 0xFE}; std::fwrite(b, 1, 2, s.host); }
            }
            return;
        }
        if (!s.read) return;
        unsigned char b[3] = {0, 0, 0};
        ssize_t n = ::pread(hfd, b, 3, 0);
        if (n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) { s.enc = Enc::Utf8; if (!s.append) std::fseek(s.host, 3, SEEK_SET); }
        else if (n >= 2 && b[0] == 0xFF && b[1] == 0xFE) { s.enc = Enc::Utf16; if (!s.append) std::fseek(s.host, 2, SEEK_SET); }
    }

    // fopen family core: returns the FILE* (0 + errno on failure).
    uint64_t Fopen(X64HybridExecutor& e, uint64_t name_va, uint64_t mode_va, bool wide, int& err) {
        err = 0;
        if (!name_va || !mode_va) { err = cs::kEInval; Invalid(e, err, 0); return 0; }
        OpenMode m;
        if (!cs::ParseFopenMode(ReadPath(e, mode_va, wide), m)) { err = cs::kEInval; Invalid(e, err, 0); return 0; }
        const std::string win_name = ReadPath(e, name_va, wide);
        auto s = Open(e, win_name, m, err);
        if (!s) {
            if (env.trace_files) std::fprintf(stderr, "[x64 files] fopen \"%s\" mode \"%s\" -> errno %d\n", win_name.c_str(), ReadPath(e, mode_va, wide).c_str(), err);
            env.set_errno(e, err);
            return 0;
        }
        if (!Register(*s, s)) { err = cs::kEMFile; env.set_errno(e, err); return 0; }
        const uint64_t va = Attach(e, s);
        if (!va) { by_fd.erase(s->fd); err = cs::kENoMem; env.set_errno(e, err); return 0; }
        return va;
    }

    void Release(X64HybridExecutor& e, Stream& s) {
        const uint64_t va = s.va;
        const int fd = s.fd;
        if (va) { by_va.erase(va); }
        if (fd >= 0) by_fd.erase(fd);
        if (va) e.HeapFree(va);
    }

    int Close(X64HybridExecutor& e, Stream& s) {
        if (s.is_std) { std::fflush(s.host); return 0; }
        int r = 0;
        if (s.host) {
            r = std::fflush(s.host) == 0 ? 0 : kEof;
            r |= std::fclose(s.host) == 0 ? 0 : kEof;
            s.host = nullptr;
        }
        Release(e, s); // drops the last reference (the caller holds a raw pointer: Release only erases the table entries)
        return r == 0 ? 0 : kEof;
    }

    // freopen core. `s` is replaced in place (the FILE* address survives).
    uint64_t Freopen(X64HybridExecutor& e, uint64_t name_va, uint64_t mode_va, uint64_t stream_va, bool wide, int& err) {
        err = 0;
        Stream* s = Lookup(stream_va);
        if (!mode_va || !s) { err = cs::kEInval; Invalid(e, err, 0); return 0; }
        OpenMode m;
        if (!cs::ParseFopenMode(ReadPath(e, mode_va, wide), m)) { err = cs::kEInval; Invalid(e, err, 0); return 0; }
        const std::string name = name_va ? ReadPath(e, name_va, wide) : s->win_name;
        if (name.empty()) { err = cs::kEInval; Invalid(e, err, 0); return 0; }
        auto ns = Open(e, name, m, err);
        // The original stream is closed whatever happens (C11 7.21.5.4).
        if (s->host) { std::fflush(s->host); if (s->owns_host) std::fclose(s->host); }
        s->host = nullptr;
        if (!ns) {
            if (s->is_std) { s->host = s->fd == 0 ? std::fopen("/dev/null", "r") : stderr; s->owns_host = s->fd == 0; s->read = s->fd == 0; s->write = s->fd != 0; }
            else {
                const uint64_t va = s->va;
                std::shared_ptr<Stream> keep = by_va[va];
                by_fd.erase(s->fd);
                by_va.erase(va);
                e.HeapFree(va);
            }
            env.set_errno(e, err);
            return 0;
        }
        s->host = ns->host;
        s->owns_host = true;
        ns->host = nullptr;
        s->is_std = false;
        s->read = ns->read; s->write = ns->write; s->append = ns->append;
        s->text = ns->text; s->enc = ns->enc; s->mode = ns->mode; s->win_name = ns->win_name;
        s->eof_text = false; s->wq.clear(); s->hi_surrogate = 0;
        return s->va;
    }

    // ---- output / input helpers ----
    int64_t WriteBytes(X64HybridExecutor& e, Stream& s, uint64_t buf, uint64_t total, bool& ok) {
        ok = true;
        uint64_t done = 0;
        std::vector<uint8_t> tmp;
        while (done < total) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(total - done, kChunk));
            tmp.resize(n);
            if (!e.ReadMem(buf + done, tmp.data(), n)) { ok = false; break; }
            if (!s.text) {
                const size_t w = std::fwrite(tmp.data(), 1, n, s.host);
                done += w;
                if (w != n) { ok = false; break; }
            } else {
                size_t k = 0;
                for (; k < n; ++k) if (!PutByte(s, tmp[k])) break;
                done += k;
                if (k != n) { ok = false; break; }
            }
        }
        return static_cast<int64_t>(done);
    }
    int64_t ReadBytes(X64HybridExecutor& e, Stream& s, uint64_t buf, uint64_t total) {
        uint64_t done = 0;
        std::vector<uint8_t> tmp;
        while (done < total) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(total - done, kChunk));
            tmp.resize(n);
            size_t got = 0;
            if (!s.text) got = std::fread(tmp.data(), 1, n, s.host);
            else { int c; while (got < n && (c = GetByte(s)) >= 0) tmp[got++] = static_cast<uint8_t>(c); }
            if (got) e.WriteMem(buf + done, tmp.data(), got);
            done += got;
            if (got != n) break;
        }
        return static_cast<int64_t>(done);
    }

    int64_t Ungetc(Stream& s, int c) {
        if (c == kEof || !s.read) return kEof;
        return std::ungetc(c & 0xFF, s.host) == EOF ? kEof : (c & 0xFF);
    }

    // fgets / fgetws
    template <class Unit>
    uint64_t Gets(X64HybridExecutor& e, Stream& s, uint64_t buf, int64_t n) {
        std::vector<uint8_t> out;
        int64_t k = 0;
        while (k < n - 1) {
            const int c = std::is_same_v<Unit, char16_t> ? GetWideEx(s) : GetByte(s);
            if (c < 0) break;
            ++k;
            out.push_back(static_cast<uint8_t>(c & 0xFF));
            if (std::is_same_v<Unit, char16_t>) out.push_back(static_cast<uint8_t>(c >> 8));
            if (c == '\n') break;
        }
        if (k == 0) return 0;
        out.push_back(0);
        if (std::is_same_v<Unit, char16_t>) out.push_back(0);
        e.WriteMem(buf, out.data(), out.size());
        return buf;
    }

    // ---- descriptor layer ----
    // The descriptor, or -1 with `err` = the errno to report (the invalid-parameter path has already run when err == EINVAL
    // came from the oflag).
    int OpenFd(X64HybridExecutor& e, const std::string& name, int oflag, int& err) {
        OpenMode m;
        err = 0;
        if (!cs::ParseOflag(oflag, m)) { err = cs::kEInval; Invalid(e, err, -1); return -1; }
        auto s = Open(e, name, m, err);
        if (!s) return -1;
        if (!Register(*s, s)) { err = cs::kEMFile; return -1; }
        s->va = 0;
        return s->fd;
    }

    std::string NewTempName(const std::string& dir, const std::string& prefix) {
        char buf[64];
        const unsigned n = tmp_counter++;
        std::snprintf(buf, sizeof buf, "%s%x%x.%u", prefix.c_str(), static_cast<unsigned>(::getpid()), (n * 0x9E37u) & 0xFFFFu, n);
        std::string d = dir;
        if (!d.empty() && d.back() != '\\' && d.back() != '/') d += '\\';
        return d + buf;
    }
    std::string DefaultTempDir() const {
        const auto& w = env.writable();
        return w.empty() ? std::string("\\") : w.front();
    }
};

// __stdio_common_vf[w]printf[_s|_p]: write to the guest's FILE* (a stream this module does not know goes to stderr, as the
// printf module did on its own).
template <class C>
void RegisterStreamPrintf(X64HybridExecutor& ex, const std::shared_ptr<Impl>& impl, const char* name, bool positional) {
    ex.RegisterImport(name, [impl, positional](X64CpuState& cpu, X64HybridExecutor& e) {
        auto ret = [&](int v) { cpu.gpr[R::RAX] = static_cast<uint64_t>(static_cast<int64_t>(v)); return true; };
        const uint64_t options = e.Arg(0), stream = e.Arg(1), fmt_va = e.Arg(2), va_list = e.Arg(4);
        if (stream == 0 || fmt_va == 0) { impl->env.set_errno(e, cs::kEInval); return ret(-1); }
        std::basic_string<C> fmt, out;
        for (size_t i = 0; i < (size_t(1) << 22); ++i) {
            C c = 0;
            if (!e.ReadMem(fmt_va + i * sizeof(C), &c, sizeof(C))) return false;
            if (c == 0) break;
            fmt.push_back(c);
        }
        int err = 0;
        auto reader = [&e](uint64_t va, void* dst, size_t n) { return e.ReadMem(va, dst, n); };
        if (!X64FormatPrintf<C>(reader, fmt, va_list, options, positional, out, &err) || out.size() > 0x7FFFFFFF) {
            impl->env.set_errno(e, err ? err : cs::kEInval);
            return ret(-1);
        }
        Stream* s = impl->Lookup(stream);
        if (s) {
            if (!s->write) { impl->env.set_errno(e, cs::kEBadF); return ret(-1); }
            for (C c : out) {
                const bool ok = std::is_same_v<C, char> ? PutByte(*s, static_cast<unsigned char>(c)) : PutWide(*s, static_cast<int>(c));
                if (!ok) { impl->env.set_errno(e, cs::kENoSpc); return ret(-1); }
            }
            return ret(static_cast<int>(out.size()));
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

template <class C>
void RegisterScanf(X64HybridExecutor& ex, const std::shared_ptr<Impl>& impl, const char* name, int kind) {
    // kind 0: stream (options, stream, fmt, locale, args); kind 1: string (options, buf, count, fmt, locale, args)
    ex.RegisterImport(name, [impl, kind](X64CpuState& cpu, X64HybridExecutor& e) {
        auto ret = [&](int v) { cpu.gpr[R::RAX] = static_cast<uint64_t>(static_cast<int64_t>(v)); return true; };
        const uint64_t options = e.Arg(0);
        const uint64_t fmt_va = kind == 0 ? e.Arg(2) : e.Arg(3);
        const uint64_t args = kind == 0 ? e.Arg(4) : e.Arg(5);
        if (!fmt_va) { impl->Invalid(e, cs::kEInval, -1); return ret(-1); }
        const std::basic_string<C> fmt = ReadRaw<std::basic_string<C>>(e, fmt_va, size_t(1) << 20);
        auto set_err = [&](int v) { impl->env.set_errno(e, v); };
        ScanSource src;
        std::basic_string<C> text;
        size_t idx = 0;
        Stream* stream = nullptr;
        if (kind == 0) {
            stream = impl->Lookup(e.Arg(1));
            if (!stream) { impl->Invalid(e, cs::kEInval, -1); return ret(-1); }
            if (!stream->read) { set_err(cs::kEBadF); return ret(-1); }
            if (std::is_same_v<C, char16_t>) {
                src.get = [stream]() { return GetWideEx(*stream); };
                src.unget = [stream](int c) { stream->wq.push_back(c); };
            } else {
                src.get = [stream]() { return GetByte(*stream); };
                src.unget = [stream](int c) { std::ungetc(c, stream->host); };
            }
        } else {
            const uint64_t buf = e.Arg(1), count = e.Arg(2);
            if (!buf) { impl->Invalid(e, cs::kEInval, -1); return ret(-1); }
            const size_t limit = count == ~0ull ? (size_t(1) << 22) : static_cast<size_t>(std::min<uint64_t>(count, size_t(1) << 22));
            text = ReadRaw<std::basic_string<C>>(e, buf, limit);
            src.get = [&text, &idx]() -> int { return idx < text.size() ? static_cast<int>(text[idx++]) : -1; };
            src.unget = [&idx](int) { if (idx) --idx; };
        }
        return ret(RunScanf<C>(e, src, fmt, args, options, set_err));
    });
}

} // namespace

void RegisterX64CrtStdioShims(X64HybridExecutor& ex, X64CrtStdioEnv env) {
    auto impl = std::make_shared<Impl>();
    impl->env = std::move(env);
    using Fn = std::function<int64_t(Impl&, X64HybridExecutor&)>;
    auto reg = [&](const char* name, Fn fn) {
        ex.RegisterImport(name, [impl, fn](X64CpuState& cpu, X64HybridExecutor& e) {
            cpu.gpr[R::RAX] = static_cast<uint64_t>(fn(*impl, e));
            return true;
        });
    };
    // FILE* argument helper: `s` is bound or the lambda returns the invalid-parameter result.
#define STREAM_OR_RETURN(idx, bad)                              \
    int64_t _r = 0;                                             \
    Stream* s = m.Need(e, e.Arg(idx), _r, bad);                 \
    if (!s) return _r;

    // ---- opening ----
    reg("fopen", [](Impl& m, X64HybridExecutor& e) { int err; return static_cast<int64_t>(m.Fopen(e, e.Arg(0), e.Arg(1), false, err)); });
    reg("_wfopen", [](Impl& m, X64HybridExecutor& e) { int err; return static_cast<int64_t>(m.Fopen(e, e.Arg(0), e.Arg(1), true, err)); });
    reg("_fsopen", [](Impl& m, X64HybridExecutor& e) { int err; return static_cast<int64_t>(m.Fopen(e, e.Arg(0), e.Arg(1), false, err)); });
    reg("_wfsopen", [](Impl& m, X64HybridExecutor& e) { int err; return static_cast<int64_t>(m.Fopen(e, e.Arg(0), e.Arg(1), true, err)); });
    auto fopen_s = [](bool wide) {
        return [wide](Impl& m, X64HybridExecutor& e) -> int64_t {
            const uint64_t pfile = e.Arg(0);
            if (!pfile) return m.Invalid(e, cs::kEInval, cs::kEInval);
            e.WriteU64(pfile, 0);
            int err = 0;
            const uint64_t va = m.Fopen(e, e.Arg(1), e.Arg(2), wide, err);
            if (!va) return err ? err : cs::kEInval;
            e.WriteU64(pfile, va);
            return 0;
        };
    };
    reg("fopen_s", fopen_s(false));
    reg("_wfopen_s", fopen_s(true));
    reg("freopen", [](Impl& m, X64HybridExecutor& e) { int err; return static_cast<int64_t>(m.Freopen(e, e.Arg(0), e.Arg(1), e.Arg(2), false, err)); });
    reg("_wfreopen", [](Impl& m, X64HybridExecutor& e) { int err; return static_cast<int64_t>(m.Freopen(e, e.Arg(0), e.Arg(1), e.Arg(2), true, err)); });
    auto freopen_s = [](bool wide) {
        return [wide](Impl& m, X64HybridExecutor& e) -> int64_t {
            const uint64_t pfile = e.Arg(0);
            if (!pfile) return m.Invalid(e, cs::kEInval, cs::kEInval);
            int err = 0;
            const uint64_t va = m.Freopen(e, e.Arg(1), e.Arg(2), e.Arg(3), wide, err);
            e.WriteU64(pfile, va);
            return va ? 0 : (err ? err : cs::kEInval);
        };
    };
    reg("freopen_s", freopen_s(false));
    reg("_wfreopen_s", freopen_s(true));

    // ---- close / flush ----
    reg("fclose", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, kEof)
        // Keep the Stream alive until the host FILE* is closed and the tables are cleared.
        std::shared_ptr<Stream> keep = m.by_va[s->va];
        return m.Close(e, *keep);
    });
    reg("_fcloseall", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        std::vector<std::shared_ptr<Stream>> all;
        for (auto& kv : m.by_fd) if (!kv.second->is_std) all.push_back(kv.second);
        for (auto& s : all) m.Close(e, *s);
        return static_cast<int64_t>(all.size());
    });
    reg("fflush", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const uint64_t va = e.Arg(0);
        if (!va) { std::fflush(nullptr); return 0; }
        int64_t r = 0;
        Stream* s = m.Need(e, va, r, kEof);
        if (!s) return r;
        return std::fflush(s->host) == 0 ? 0 : kEof;
    });

    // ---- block I/O ----
    auto fread_impl = [](Impl& m, X64HybridExecutor& e, uint64_t buf, uint64_t size, uint64_t count, uint64_t stream_va) -> int64_t {
        int64_t r = 0;
        Stream* s = m.Need(e, stream_va, r, 0);
        if (!s) return r;
        if (size == 0 || count == 0) return 0;
        if (!buf) return m.Invalid(e, cs::kEInval, 0);
        if (!s->read) return m.Fail(e, cs::kEBadF, 0);
        if (count > ~0ull / size) return m.Invalid(e, cs::kEInval, 0);
        const int64_t got = m.ReadBytes(e, *s, buf, size * count);
        return got / static_cast<int64_t>(size);
    };
    reg("fread", [fread_impl](Impl& m, X64HybridExecutor& e) { return fread_impl(m, e, e.Arg(0), e.Arg(1), e.Arg(2), e.Arg(3)); });
    // size_t fread_s(void* buf, size_t bufsize, size_t size, size_t count, FILE*)
    reg("fread_s", [fread_impl](Impl& m, X64HybridExecutor& e) -> int64_t {
        const uint64_t bufsize = e.Arg(1), size = e.Arg(2), count = e.Arg(3);
        if (size == 0 || count == 0) return 0;
        if (!e.Arg(0) || (count <= ~0ull / size ? size * count > bufsize : true)) return m.Invalid(e, cs::kERange, 0);
        return fread_impl(m, e, e.Arg(0), size, count, e.Arg(4));
    });
    reg("fwrite", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const uint64_t buf = e.Arg(0), size = e.Arg(1), count = e.Arg(2);
        int64_t r = 0;
        Stream* s = m.Need(e, e.Arg(3), r, 0);
        if (!s) return r;
        if (size == 0 || count == 0) return 0;
        if (!buf) return m.Invalid(e, cs::kEInval, 0);
        if (!s->write) return m.Fail(e, cs::kEBadF, 0);
        if (count > ~0ull / size) return m.Invalid(e, cs::kEInval, 0);
        bool ok = true;
        const int64_t done = m.WriteBytes(e, *s, buf, size * count, ok);
        if (!ok) m.env.set_errno(e, cs::kENoSpc);
        return done / static_cast<int64_t>(size);
    });

    // ---- character I/O ----
    auto getc_impl = [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, kEof)
        if (!s->read) return m.Fail(e, cs::kEBadF, kEof);
        return GetByte(*s);
    };
    reg("fgetc", getc_impl);
    reg("getc", getc_impl);
    reg("_fgetc_nolock", getc_impl);
    reg("_getc_nolock", getc_impl);
    auto putc_impl = [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const int c = static_cast<int>(e.Arg(0));
        int64_t r = 0;
        Stream* s = m.Need(e, e.Arg(1), r, kEof);
        if (!s) return r;
        if (!s->write) return m.Fail(e, cs::kEBadF, kEof);
        return PutByte(*s, c) ? (c & 0xFF) : kEof;
    };
    reg("fputc", putc_impl);
    reg("putc", putc_impl);
    reg("_fputc_nolock", putc_impl);
    reg("_putc_nolock", putc_impl);
    auto ungetc_impl = [](Impl& m, X64HybridExecutor& e) -> int64_t {
        int64_t r = 0;
        Stream* s = m.Need(e, e.Arg(1), r, kEof);
        if (!s) return r;
        return m.Ungetc(*s, static_cast<int>(e.Arg(0)));
    };
    reg("ungetc", ungetc_impl);
    reg("_ungetc_nolock", ungetc_impl);
    reg("getchar", [](Impl& m, X64HybridExecutor& e) -> int64_t { return GetByte(*m.Std(e, 0)); });
    reg("putchar", [](Impl& m, X64HybridExecutor& e) -> int64_t { const int c = static_cast<int>(e.Arg(0)); return PutByte(*m.Std(e, 1), c) ? (c & 0xFF) : kEof; });
    reg("fgets", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const uint64_t buf = e.Arg(0);
        const int64_t n = static_cast<int32_t>(e.Arg(1));
        int64_t r = 0;
        Stream* s = m.Need(e, e.Arg(2), r, 0);
        if (!s) return r;
        if (!buf || n <= 0) return m.Invalid(e, cs::kEInval, 0);
        if (!s->read) return m.Fail(e, cs::kEBadF, 0);
        return static_cast<int64_t>(m.Gets<char>(e, *s, buf, n));
    });
    reg("fgetws", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const uint64_t buf = e.Arg(0);
        const int64_t n = static_cast<int32_t>(e.Arg(1));
        int64_t r = 0;
        Stream* s = m.Need(e, e.Arg(2), r, 0);
        if (!s) return r;
        if (!buf || n <= 0) return m.Invalid(e, cs::kEInval, 0);
        if (!s->read) return m.Fail(e, cs::kEBadF, 0);
        return static_cast<int64_t>(m.Gets<char16_t>(e, *s, buf, n));
    });
    reg("fputs", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const uint64_t str = e.Arg(0);
        int64_t r = 0;
        Stream* s = m.Need(e, e.Arg(1), r, kEof);
        if (!s) return r;
        if (!str) return m.Invalid(e, cs::kEInval, kEof);
        if (!s->write) return m.Fail(e, cs::kEBadF, kEof);
        for (unsigned char c : ReadRaw<std::string>(e, str, size_t(1) << 24))
            if (!PutByte(*s, c)) return m.Fail(e, cs::kENoSpc, kEof);
        return 0;
    });
    reg("puts", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const uint64_t str = e.Arg(0);
        if (!str) return m.Invalid(e, cs::kEInval, kEof);
        Stream* s = m.Std(e, 1);
        for (unsigned char c : ReadRaw<std::string>(e, str, size_t(1) << 24)) PutByte(*s, c);
        PutByte(*s, '\n');
        return 0;
    });
    reg("fputws", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const uint64_t str = e.Arg(0);
        int64_t r = 0;
        Stream* s = m.Need(e, e.Arg(1), r, kWeof);
        if (!s) return r;
        if (!str) return m.Invalid(e, cs::kEInval, kWeof);
        if (!s->write) return m.Fail(e, cs::kEBadF, kWeof);
        for (char16_t c : ReadRaw<std::u16string>(e, str, size_t(1) << 23))
            if (!PutWide(*s, c)) return m.Fail(e, cs::kENoSpc, kWeof);
        return 0;
    });
    auto getwc_impl = [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, kWeof)
        if (!s->read) return m.Fail(e, cs::kEBadF, kWeof);
        return GetWide(*s);
    };
    reg("fgetwc", getwc_impl);
    reg("getwc", getwc_impl);
    auto putwc_impl = [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const int c = static_cast<int>(e.Arg(0)) & 0xFFFF;
        int64_t r = 0;
        Stream* s = m.Need(e, e.Arg(1), r, kWeof);
        if (!s) return r;
        if (!s->write) return m.Fail(e, cs::kEBadF, kWeof);
        return PutWide(*s, c) ? c : kWeof;
    };
    reg("fputwc", putwc_impl);
    reg("putwc", putwc_impl);
    reg("ungetwc", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const int c = static_cast<int>(e.Arg(0)) & 0xFFFF;
        int64_t r = 0;
        Stream* s = m.Need(e, e.Arg(1), r, kWeof);
        if (!s) return r;
        if (c == kWeof || !s->read) return kWeof;
        s->wq.push_back(c);
        return c;
    });

    // ---- positioning / state ----
    auto fseek_impl = [](Impl& m, X64HybridExecutor& e, int64_t off) -> int64_t {
        const int origin = static_cast<int>(e.Arg(2));
        int64_t r = 0;
        Stream* s = m.Need(e, e.Arg(0), r, -1);
        if (!s) return r;
        if (origin < 0 || origin > 2) return m.Invalid(e, cs::kEInval, -1);
        s->wq.clear(); s->eof_text = false; s->hi_surrogate = 0;
        if (::fseeko(s->host, static_cast<off_t>(off), origin == 0 ? SEEK_SET : origin == 1 ? SEEK_CUR : SEEK_END) != 0)
            return m.Fail(e, cs::kEInval, -1);
        return 0;
    };
    reg("fseek", [fseek_impl](Impl& m, X64HybridExecutor& e) { return fseek_impl(m, e, static_cast<int32_t>(e.Arg(1))); });
    reg("_fseeki64", [fseek_impl](Impl& m, X64HybridExecutor& e) { return fseek_impl(m, e, static_cast<int64_t>(e.Arg(1))); });
    reg("_fseek_nolock", [fseek_impl](Impl& m, X64HybridExecutor& e) { return fseek_impl(m, e, static_cast<int32_t>(e.Arg(1))); });
    reg("_fseeki64_nolock", [fseek_impl](Impl& m, X64HybridExecutor& e) { return fseek_impl(m, e, static_cast<int64_t>(e.Arg(1))); });
    reg("ftell", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, -1)
        const off_t p = ::ftello(s->host);
        if (p < 0 || p > 0x7FFFFFFF) return m.Fail(e, p < 0 ? cs::kEInval : 132 /*EOVERFLOW*/, -1);
        return static_cast<int32_t>(p);
    });
    auto ftelli64 = [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, -1)
        const off_t p = ::ftello(s->host);
        return p < 0 ? m.Fail(e, cs::kEInval, -1) : static_cast<int64_t>(p);
    };
    reg("_ftelli64", ftelli64);
    reg("_ftelli64_nolock", ftelli64);
    reg("fgetpos", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, cs::kEInval)
        const uint64_t out = e.Arg(1);
        if (!out) return m.Invalid(e, cs::kEInval, cs::kEInval);
        const off_t p = ::ftello(s->host);
        if (p < 0) return m.Fail(e, cs::kEInval, cs::kEInval);
        e.WriteU64(out, static_cast<uint64_t>(p));
        return 0;
    });
    reg("fsetpos", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, cs::kEInval)
        uint64_t p = 0;
        if (!e.Arg(1) || !e.ReadU64(e.Arg(1), p)) return m.Invalid(e, cs::kEInval, cs::kEInval);
        s->wq.clear(); s->eof_text = false;
        return ::fseeko(s->host, static_cast<off_t>(p), SEEK_SET) == 0 ? 0 : m.Fail(e, cs::kEInval, cs::kEInval);
    });
    reg("rewind", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        int64_t r = 0;
        Stream* s = m.Need(e, e.Arg(0), r, 0);
        if (!s) return r;
        s->wq.clear(); s->eof_text = false;
        std::fseek(s->host, 0, SEEK_SET);
        std::clearerr(s->host);
        return 0;
    });
    reg("feof", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, 0)
        return (std::feof(s->host) || s->eof_text) ? 1 : 0;
    });
    reg("ferror", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, 0)
        return std::ferror(s->host) ? 1 : 0;
    });
    reg("clearerr", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, 0)
        std::clearerr(s->host);
        s->eof_text = false;
        return 0;
    });
    reg("clearerr_s", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, cs::kEInval)
        std::clearerr(s->host);
        s->eof_text = false;
        return 0;
    });
    // int setvbuf(FILE*, char* buf, int mode, size_t size): the host does the buffering, the guest buffer is never used.
    reg("setvbuf", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, -1)
        const int mode = static_cast<int>(e.Arg(2));
        const uint64_t size = e.Arg(3);
        if (mode != 0 && mode != 0x40 && mode != 4) return m.Invalid(e, cs::kEInval, -1);
        if (mode != 4 && (size < 2 || size > 0x7FFFFFFF)) return m.Invalid(e, cs::kEInval, -1);
        std::setvbuf(s->host, nullptr, mode == 4 ? _IONBF : _IOFBF, mode == 4 ? 0 : static_cast<size_t>(size));
        return 0;
    });
    reg("setbuf", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        int64_t r = 0;
        Stream* s = m.Need(e, e.Arg(0), r, 0);
        if (!s) return r;
        if (e.Arg(1)) std::setvbuf(s->host, nullptr, _IOFBF, BUFSIZ);
        else std::setvbuf(s->host, nullptr, _IONBF, 0);
        return 0;
    });
    // errno_t _get_stream_buffer_pointers(FILE*, char*** base, char*** ptr, int** cnt): the (always empty) buffer fields of
    // the FILE block, so an inlined getc / putc falls back to the real function.
    reg("_get_stream_buffer_pointers", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, cs::kEInval)
        if (!s->va) return m.Invalid(e, cs::kEInval, cs::kEInval);
        if (e.Arg(1)) e.WriteU64(e.Arg(1), s->va + 8);
        if (e.Arg(2)) e.WriteU64(e.Arg(2), s->va + 16);
        if (e.Arg(3)) e.WriteU64(e.Arg(3), s->va + 24);
        return 0;
    });

    // ---- standard streams / descriptors ----
    reg("__acrt_iob_func", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const uint32_t idx = static_cast<uint32_t>(e.Arg(0));
        if (idx > 2) return m.Invalid(e, cs::kEInval, 0);
        uint64_t va = 0;
        m.Std(e, static_cast<int>(idx), &va);
        return static_cast<int64_t>(va);
    });
    reg("_fileno", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        STREAM_OR_RETURN(0, -1)
        return s->fd;
    });
    reg("_get_osfhandle", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const int fd = static_cast<int>(e.Arg(0));
        if (fd < 0 || !m.ByFd(fd)) return m.Invalid(e, cs::kEBadF, -1);
        if (fd <= 2) return -2; // _NO_CONSOLE_FILENO: the process has no console, as the UCRT reports it
        // The CRT file descriptors are host files without a kernel32 handle (see the header).
        std::fprintf(stderr, "[x64 files] _get_osfhandle(%d): CRT descriptors have no kernel32 handle\n", fd);
        return m.Fail(e, cs::kEBadF, -1);
    });
    reg("_open_osfhandle", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const uint64_t handle = e.Arg(0);
        const int oflag = static_cast<int>(e.Arg(1));
        bool writable = false;
        const int hfd = m.env.dup_handle_fd ? m.env.dup_handle_fd(handle, writable) : -1;
        if (hfd < 0) return m.Fail(e, cs::kEBadF, -1);
        OpenMode om;
        cs::ParseOflag(oflag, om);
        om.read = true;
        om.write = writable;
        om.create = om.trunc = om.excl = false;
        FILE* fp = ::fdopen(hfd, writable ? "r+" : "r");
        if (!fp) { ::close(hfd); return m.Fail(e, cs::kENoMem, -1); }
        auto s = std::make_shared<Stream>();
        s->host = fp; s->read = true; s->write = writable; s->text = om.text; s->enc = om.enc; s->mode = om;
        if (!m.Register(*s, s)) return m.Fail(e, cs::kEMFile, -1);
        return s->fd;
    });
    reg("_isatty", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const int fd = static_cast<int>(e.Arg(0));
        if (fd < 0 || !m.ByFd(fd)) return m.Invalid(e, cs::kEBadF, 0);
        return 0; // no console in this process
    });
    reg("_setmode", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const int fd = static_cast<int>(e.Arg(0));
        const int mode = static_cast<int>(e.Arg(1));
        Stream* s = m.ByFd(fd);
        if (!s) return m.Invalid(e, cs::kEBadF, -1);
        if (mode != kOText && mode != kOBinary && mode != kOWText && mode != kOU16Text && mode != kOU8Text) return m.Invalid(e, cs::kEInval, -1);
        const int prev = !s->text ? kOBinary : s->enc == Enc::Utf16 ? kOU16Text : s->enc == Enc::Utf8 ? kOU8Text : kOText;
        s->text = mode != kOBinary;
        s->enc = mode == kOU8Text ? Enc::Utf8 : (mode == kOU16Text || mode == kOWText) ? Enc::Utf16 : Enc::Ansi;
        return prev;
    });
    reg("_commit", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        Stream* s = m.ByFd(static_cast<int>(e.Arg(0)));
        if (!s) return m.Invalid(e, cs::kEBadF, -1);
        if (s->is_std) return 0;
        std::fflush(s->host);
        return ::fsync(::fileno(s->host)) == 0 || !s->write ? 0 : m.Fail(e, cs::kEBadF, -1);
    });
    // errno_t _chsize_s(int fd, __int64 size): only a stream that was opened for writing (so inside the writable prefixes).
    reg("_chsize_s", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        Stream* s = m.ByFd(static_cast<int>(e.Arg(0)));
        const int64_t size = static_cast<int64_t>(e.Arg(1));
        if (!s || s->is_std) return m.Invalid(e, cs::kEBadF, cs::kEBadF);
        if (size < 0) return m.Invalid(e, cs::kEInval, cs::kEInval);
        if (!s->write) return m.Fail(e, cs::kEAcces, cs::kEAcces);
        std::fflush(s->host);
        return ::ftruncate(::fileno(s->host), static_cast<off_t>(size)) == 0 ? 0 : m.Fail(e, cs::kENoSpc, cs::kENoSpc);
    });

    // ---- low-level descriptors ----
    auto open_impl = [](bool wide) {
        return [wide](Impl& m, X64HybridExecutor& e) -> int64_t {
            const uint64_t name = e.Arg(0);
            if (!name) return m.Invalid(e, cs::kEInval, -1);
            int err = 0;
            const int fd = m.OpenFd(e, ReadPath(e, name, wide), static_cast<int>(e.Arg(1)), err);
            if (fd >= 0) return fd;
            m.env.set_errno(e, err);
            return -1;
        };
    };
    reg("_open", open_impl(false));
    reg("_wopen", open_impl(true));
    auto sopen_s = [](bool wide) {
        return [wide](Impl& m, X64HybridExecutor& e) -> int64_t {
            const uint64_t pfh = e.Arg(0), name = e.Arg(1);
            if (!pfh) return m.Invalid(e, cs::kEInval, cs::kEInval);
            e.WriteU32(pfh, 0xFFFFFFFFu);
            if (!name) return m.Invalid(e, cs::kEInval, cs::kEInval);
            int err = 0;
            const int fd = m.OpenFd(e, ReadPath(e, name, wide), static_cast<int>(e.Arg(2)), err);
            if (fd >= 0) { e.WriteU32(pfh, static_cast<uint32_t>(fd)); return 0; }
            m.env.set_errno(e, err);
            return err;
        };
    };
    reg("_sopen_s", sopen_s(false));
    reg("_wsopen_s", sopen_s(true));
    reg("_close", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const int fd = static_cast<int>(e.Arg(0));
        auto it = m.by_fd.find(fd);
        if (it == m.by_fd.end()) return m.Invalid(e, cs::kEBadF, -1);
        std::shared_ptr<Stream> keep = it->second;
        return m.Close(e, *keep) == 0 ? 0 : -1;
    });
    reg("_read", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const int fd = static_cast<int>(e.Arg(0));
        const uint64_t buf = e.Arg(1);
        const uint32_t count = static_cast<uint32_t>(e.Arg(2));
        Stream* s = m.ByFd(fd);
        if (!s) return m.Invalid(e, cs::kEBadF, -1);
        if (!buf) return m.Invalid(e, cs::kEInval, -1);
        if (count > 0x7FFFFFFFu) return m.Invalid(e, cs::kEInval, -1);
        if (!s->read) return m.Fail(e, cs::kEBadF, -1);
        return m.ReadBytes(e, *s, buf, count);
    });
    reg("_write", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const int fd = static_cast<int>(e.Arg(0));
        const uint64_t buf = e.Arg(1);
        const uint32_t count = static_cast<uint32_t>(e.Arg(2));
        Stream* s = m.ByFd(fd);
        if (!s) return m.Invalid(e, cs::kEBadF, -1);
        if (!buf && count) return m.Invalid(e, cs::kEInval, -1);
        if (count > 0x7FFFFFFFu) return m.Invalid(e, cs::kEInval, -1);
        if (!s->write) return m.Fail(e, cs::kEBadF, -1);
        bool ok = true;
        const int64_t done = m.WriteBytes(e, *s, buf, count, ok);
        if (!ok) return m.Fail(e, cs::kENoSpc, -1);
        std::fflush(s->host); // _write is unbuffered
        return done;
    });

    // ---- temporary names ----
    reg("tmpnam_s", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const uint64_t buf = e.Arg(0), size = e.Arg(1);
        if (!buf || size == 0) return m.Invalid(e, cs::kEInval, cs::kEInval);
        const std::string name = m.NewTempName(m.DefaultTempDir(), "s");
        if (name.size() + 1 > size) { const char z = 0; e.WriteMem(buf, &z, 1); return m.Fail(e, cs::kERange, cs::kERange); }
        e.WriteMem(buf, name.c_str(), name.size() + 1);
        return 0;
    });
    reg("_tempnam", [](Impl& m, X64HybridExecutor& e) -> int64_t {
        const uint64_t dir = e.Arg(0), prefix = e.Arg(1);
        const std::string d = dir ? ReadRaw<std::string>(e, dir) : std::string();
        const std::string name = m.NewTempName(d.empty() ? m.DefaultTempDir() : d, prefix ? ReadRaw<std::string>(e, prefix) : std::string());
        const uint64_t va = e.HeapAlloc(name.size() + 1, false);
        if (!va) return m.Fail(e, cs::kENoMem, 0);
        e.WriteMem(va, name.c_str(), name.size() + 1);
        return static_cast<int64_t>(va);
    });
#undef STREAM_OR_RETURN

    // ---- printf / scanf engines ----
    RegisterStreamPrintf<char>(ex, impl, "__stdio_common_vfprintf", false);
    RegisterStreamPrintf<char>(ex, impl, "__stdio_common_vfprintf_s", false);
    RegisterStreamPrintf<char>(ex, impl, "__stdio_common_vfprintf_p", true);
    RegisterStreamPrintf<char16_t>(ex, impl, "__stdio_common_vfwprintf", false);
    RegisterStreamPrintf<char16_t>(ex, impl, "__stdio_common_vfwprintf_s", false);
    RegisterStreamPrintf<char16_t>(ex, impl, "__stdio_common_vfwprintf_p", true);
    RegisterScanf<char>(ex, impl, "__stdio_common_vfscanf", 0);
    RegisterScanf<char16_t>(ex, impl, "__stdio_common_vfwscanf", 0);
    RegisterScanf<char>(ex, impl, "__stdio_common_vsscanf", 1);
    RegisterScanf<char16_t>(ex, impl, "__stdio_common_vswscanf", 1);
}

} // namespace macky
