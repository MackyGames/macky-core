// UCRT api-ms-win-crt-runtime-l1-1-0: strerror family, wide error messages and errno accessors (see the header).

#include "macky/x64_recomp/x64_shims_crt_errmsg.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

namespace macky {

namespace {

using R = X64CpuState;
constexpr int kEInval = 22;
constexpr size_t kErrMsgLen = 94; // _ERRMSGLEN_: the size of the _strerror / __wcserror per-thread buffer, NUL included

const char* const kMessages[kX64CrtSysNerr + 1] = {
    "No error", "Operation not permitted", "No such file or directory", "No such process", "Interrupted function call",
    "Input/output error", "No such device or address", "Arg list too long", "Exec format error", "Bad file descriptor",
    "No child processes", "Resource temporarily unavailable", "Not enough space", "Permission denied", "Bad address",
    "Unknown error", "Resource device", "File exists", "Improper link", "No such device",
    "Not a directory", "Is a directory", "Invalid argument", "Too many open files in system", "Too many open files",
    "Inappropriate I/O control operation", "Unknown error", "File too large", "No space left on device", "Invalid seek",
    "Read-only file system", "Too many links", "Broken pipe", "Domain error", "Result too large",
    "Unknown error", "Resource deadlock avoided", "Unknown error", "Filename too long", "No locks available",
    "Function not implemented", "Directory not empty", "Illegal byte sequence", "Unknown error"};

void Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

std::string Msg(int errnum) { return X64CrtErrorMessage(errnum); }

std::u16string Widen(const std::string& s) { return std::u16string(s.begin(), s.end()); }

std::u16string ReadW(const X64HybridExecutor& e, uint64_t va) {
    std::u16string s;
    for (size_t i = 0; va && i < 0x8000; ++i) {
        char16_t c = 0;
        if (!e.ReadMem(va + i * 2, &c, 2) || c == 0) break;
        s.push_back(c);
    }
    return s;
}

// "<prefix>: <msg>\n" (or "<msg>\n" without a prefix), cut to what fits in a `cap`-byte buffer with its NUL.
template <class S>
S Compose(const S& prefix, const std::string& msg, size_t cap) {
    S out;
    if (!prefix.empty()) {
        out = prefix;
        out.push_back(':');
        out.push_back(' ');
    }
    for (char c : msg) out.push_back(static_cast<typename S::value_type>(static_cast<unsigned char>(c)));
    out.push_back('\n');
    if (cap && out.size() > cap - 1) out.resize(cap - 1);
    return out;
}

struct State {
    X64CrtErrEnv env;
    std::map<int, uint64_t> narrow, wide;                    // stable strerror / _wcserror results, one per errnum
    uint64_t strerror_buf = 0, wcserror_buf = 0;             // _strerror / __wcserror result buffers
    uint64_t nerr_va = 0, errlist_va = 0;

    uint64_t Invalid(X64HybridExecutor& e, uint64_t ret) {
        e.WriteU32(env.errno_va(e), kEInval);
        if (env.invalid_parameter) env.invalid_parameter(e);
        return ret;
    }
    static int Clamp(int errnum) { return errnum < 0 || errnum > kX64CrtSysNerr ? kX64CrtSysNerr : errnum; }

    uint64_t StrErrorPtr(X64HybridExecutor& e, int errnum) {
        errnum = Clamp(errnum);
        uint64_t& va = narrow[errnum];
        if (!va) {
            const std::string m = Msg(errnum);
            va = e.HeapAlloc(m.size() + 1, true);
            if (va) e.WriteMem(va, m.c_str(), m.size() + 1);
        }
        return va;
    }
    uint64_t WcsErrorPtr(X64HybridExecutor& e, int errnum) {
        errnum = Clamp(errnum);
        uint64_t& va = wide[errnum];
        if (!va) {
            const std::u16string m = Widen(Msg(errnum));
            va = e.HeapAlloc((m.size() + 1) * 2, true);
            if (va) e.WriteMem(va, m.c_str(), (m.size() + 1) * 2);
        }
        return va;
    }

    // strncpy_s(buf, size, msg, size - 1): the message is silently cut to size-1 characters and NUL-terminated.
    template <class S>
    uint64_t CopyOut(X64HybridExecutor& e, uint64_t buf, uint64_t size, const S& s) {
        using C = typename S::value_type;
        const size_t n = static_cast<size_t>(std::min<uint64_t>(s.size(), size - 1));
        S out = s.substr(0, n);
        e.WriteMem(buf, out.c_str(), (n + 1) * sizeof(C));
        return 0;
    }

    template <class S>
    uint64_t PrefixedBuffer(X64HybridExecutor& e, uint64_t& slot, uint64_t prefix_va) {
        using C = typename S::value_type;
        if (!slot) slot = e.HeapAlloc(kErrMsgLen * sizeof(C), true);
        if (!slot) return 0;
        int err = 0;
        const uint64_t ev = env.errno_va(e);
        uint32_t v = 0;
        if (e.ReadU32(ev, v)) err = static_cast<int>(v);
        S prefix;
        if constexpr (sizeof(C) == 1) {
            if (prefix_va) prefix = e.ReadCString(prefix_va, 0x8000);
        } else {
            prefix = ReadW(e, prefix_va);
        }
        const S out = Compose<S>(prefix, Msg(Clamp(err)), kErrMsgLen);
        e.WriteMem(slot, out.c_str(), (out.size() + 1) * sizeof(C));
        return slot;
    }

    template <class S>
    uint64_t PrefixedBufferS(X64HybridExecutor& e, uint64_t buf, uint64_t size, uint64_t prefix_va) {
        using C = typename S::value_type;
        if (!buf || size == 0) return Invalid(e, kEInval);
        int err = 0;
        uint32_t v = 0;
        if (e.ReadU32(env.errno_va(e), v)) err = static_cast<int>(v);
        S prefix;
        if constexpr (sizeof(C) == 1) {
            if (prefix_va) prefix = e.ReadCString(prefix_va, 0x8000);
        } else {
            prefix = ReadW(e, prefix_va);
        }
        const S out = Compose<S>(prefix, Msg(Clamp(err)), static_cast<size_t>(std::min<uint64_t>(size, 0x10000)));
        e.WriteMem(buf, out.c_str(), (out.size() + 1) * sizeof(C));
        return 0;
    }
};

} // namespace

const char* X64CrtErrorMessage(int errnum) {
    if (errnum < 0 || errnum > kX64CrtSysNerr) errnum = kX64CrtSysNerr;
    return kMessages[errnum];
}

void RegisterX64CrtErrorShims(X64HybridExecutor& ex, X64CrtErrEnv env) {
    auto st = std::make_shared<State>();
    st->env = std::move(env);
    auto reg = [&](const char* name, std::function<uint64_t(State&, X64HybridExecutor&)> fn) {
        ex.RegisterImport(name, [st, fn](X64CpuState& cpu, X64HybridExecutor& e) { Ret(cpu, fn(*st, e)); return true; });
    };

    reg("strerror", [](State& s, X64HybridExecutor& e) { return s.StrErrorPtr(e, static_cast<int>(e.Arg(0))); });
    // errno_t strerror_s(char* buf, size_t size, int errnum)
    reg("strerror_s", [](State& s, X64HybridExecutor& e) -> uint64_t {
        const uint64_t buf = e.Arg(0), size = e.Arg(1);
        if (!buf || size == 0) return s.Invalid(e, kEInval);
        return s.CopyOut<std::string>(e, buf, size, Msg(State::Clamp(static_cast<int>(e.Arg(2)))));
    });
    reg("_strerror", [](State& s, X64HybridExecutor& e) { return s.PrefixedBuffer<std::string>(e, s.strerror_buf, e.Arg(0)); });
    reg("_strerror_s", [](State& s, X64HybridExecutor& e) { return s.PrefixedBufferS<std::string>(e, e.Arg(0), e.Arg(1), e.Arg(2)); });
    reg("_wcserror", [](State& s, X64HybridExecutor& e) { return s.WcsErrorPtr(e, static_cast<int>(e.Arg(0))); });
    // errno_t _wcserror_s(wchar_t* buf, size_t count, int errnum)
    reg("_wcserror_s", [](State& s, X64HybridExecutor& e) -> uint64_t {
        const uint64_t buf = e.Arg(0), size = e.Arg(1);
        if (!buf || size == 0) return s.Invalid(e, kEInval);
        return s.CopyOut<std::u16string>(e, buf, size, Widen(Msg(State::Clamp(static_cast<int>(e.Arg(2))))));
    });
    reg("__wcserror", [](State& s, X64HybridExecutor& e) { return s.PrefixedBuffer<std::u16string>(e, s.wcserror_buf, e.Arg(0)); });
    reg("__wcserror_s", [](State& s, X64HybridExecutor& e) { return s.PrefixedBufferS<std::u16string>(e, e.Arg(0), e.Arg(1), e.Arg(2)); });

    // int* __sys_nerr(void) / char** __sys_errlist(void): behind the _sys_nerr and _sys_errlist macros.
    reg("__sys_nerr", [](State& s, X64HybridExecutor& e) -> uint64_t {
        if (!s.nerr_va) {
            s.nerr_va = e.HeapAlloc(4, true);
            if (s.nerr_va) e.WriteU32(s.nerr_va, kX64CrtSysNerr);
        }
        return s.nerr_va;
    });
    reg("__sys_errlist", [](State& s, X64HybridExecutor& e) -> uint64_t {
        if (!s.errlist_va) {
            s.errlist_va = e.HeapAlloc((kX64CrtSysNerr + 1) * 8, true);
            if (!s.errlist_va) return 0;
            for (int i = 0; i <= kX64CrtSysNerr; ++i) e.WriteU64(s.errlist_va + i * 8, s.StrErrorPtr(e, i));
        }
        return s.errlist_va;
    });

    // errno_t _get_errno(int*) / _get_doserrno(unsigned long*): EINVAL for a NULL out parameter.
    reg("_get_errno", [](State& s, X64HybridExecutor& e) -> uint64_t {
        if (!e.Arg(0)) return s.Invalid(e, kEInval);
        uint32_t v = 0;
        e.ReadU32(s.env.errno_va(e), v);
        e.WriteU32(e.Arg(0), v);
        return 0;
    });
    reg("_get_doserrno", [](State& s, X64HybridExecutor& e) -> uint64_t {
        if (!e.Arg(0)) return s.Invalid(e, kEInval);
        uint32_t v = 0;
        e.ReadU32(s.env.doserrno_va(e), v);
        e.WriteU32(e.Arg(0), v);
        return 0;
    });
    reg("_set_doserrno", [](State& s, X64HybridExecutor& e) -> uint64_t {
        e.WriteU32(s.env.doserrno_va(e), static_cast<uint32_t>(e.Arg(0)));
        return 0;
    });
    reg("__doserrno", [](State& s, X64HybridExecutor& e) -> uint64_t { return s.env.doserrno_va(e); });
}

} // namespace macky
