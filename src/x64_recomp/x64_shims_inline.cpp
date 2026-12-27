// Imports that translated code of concurrent guest threads runs without the executor lock (X64InlineCall): pure functions and
// the uncontended path of the user-mode locks. Each is a second implementation of a shim of the same name (x64_shims_crt.cpp)
// and must give the same answer; it returns false, before any side effect, whenever it cannot be sure of doing so, and the
// call then goes the ordinary way. Never used in serial mode.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_native_abi.hpp"
#include "x64_guest_locks.hpp"

namespace macky {

namespace {

constexpr uint64_t kPage = 4096;
constexpr uint64_t kMaxString = 1 << 16; // longer ones go the ordinary way

template <class C> int Lower(C c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

void RetSign(X64InlineCall& c, int r) { c.Ret(static_cast<uint32_t>(r < 0 ? -1 : r > 0 ? 1 : 0)); }

// Characters of a guest string, a page at a time.
template <class C> struct Chars {
    X64InlineCall& call;
    uint64_t va;
    const uint8_t* p = nullptr;
    uint64_t left = 0;
    bool Next(C& out) {
        if (left == 0) {
            left = (kPage - (va & (kPage - 1))) / sizeof(C);
            if (left == 0) return false; // a character across two pages
            p = call.At(va, left * sizeof(C), false);
            if (!p) return false;
        }
        std::memcpy(&out, p, sizeof(C));
        p += sizeof(C);
        va += sizeof(C);
        --left;
        return true;
    }
};

template <class C, bool kFold> bool Compare(X64InlineCall& c, uint64_t n) {
    Chars<C> a{c, c.Arg(0)}, b{c, c.Arg(1)};
    for (uint64_t i = 0; i < n; ++i) {
        C x = 0, y = 0;
        if (i == kMaxString || !a.Next(x) || !b.Next(y)) return false;
        if (kFold && sizeof(C) > 1 && (x >= 0x80 || y >= 0x80)) return false; // the shim's own tables
        const int l = kFold ? Lower(x) : x, r = kFold ? Lower(y) : y;
        if (l != r) {
            RetSign(c, l - r);
            break;
        }
        if (l == 0 || i + 1 == n) {
            c.Ret(0);
            break;
        }
    }
    if (n == 0) c.Ret(0);
    std::atomic_thread_fence(std::memory_order_acquire); // plain loads: before whatever the guest reads next
    return true;
}

// Plain accesses between the guest's ordered ones.
struct Ordered {
    Ordered() { std::atomic_thread_fence(std::memory_order_acq_rel); }
    ~Ordered() { std::atomic_thread_fence(std::memory_order_acq_rel); }
};

bool Move(X64InlineCall& c) {
    const uint64_t d = c.Arg(0), s = c.Arg(1), n = c.Arg(2);
    if (n) {
        uint8_t* const to = c.At(d, n, true);
        const uint8_t* const from = to ? c.At(s, n, false) : nullptr;
        if (!from) return false;
        Ordered o;
        std::memmove(to, from, n);
    }
    c.Ret(d);
    return true;
}

// The host's libm as in x64_shims_locale.cpp: arguments in XMM0 and XMM1, the result in XMM0 with the rest of it cleared.
template <class T> T FArg(X64InlineCall& c, int i) { T v; std::memcpy(&v, c.s.ymm + 32 * i, sizeof v); return v; }
template <class T> bool FRet(X64InlineCall& c, T v) {
    std::memset(c.s.ymm, 0, 16);
    std::memcpy(c.s.ymm, &v, sizeof v);
    return true;
}

uint8_t* Lock(X64InlineCall& c, uint64_t bytes) {
    uint8_t* const p = c.At(c.Arg(0), bytes, true);
    return GuestLockFits(p) ? p : nullptr;
}

} // namespace

void RegisterX64InlineImports(X64HybridExecutor& ex) {
    auto reg = [&](const char* name, bool (*fn)(X64InlineCall&)) { ex.SetInlineImport(name, fn); };
    using C = X64InlineCall;

    reg("GetCurrentThreadId", [](C& c) { c.Ret(c.tid); return true; });
    reg("QueryPerformanceCounter", [](C& c) {
        uint8_t* const p = c.At(c.Arg(0), 8, true);
        if (!p) return false;
        const uint64_t ticks = c.ex.ClockTicks();
        Ordered o;
        std::memcpy(p, &ticks, 8);
        c.Ret(1);
        return true;
    });
    reg("_Query_perf_counter", [](C& c) { c.Ret(c.ex.ClockTicks()); return true; });
    reg("_Query_perf_frequency", [](C& c) { c.Ret(10000000ull); return true; });
    reg("towlower", [](C& c) { c.Ret(static_cast<uint32_t>(Lower(static_cast<int>(c.Arg(0) & 0xFFFF)))); return true; });
    reg("tolower", [](C& c) { c.Ret(static_cast<uint32_t>(Lower(static_cast<int32_t>(c.Arg(0))))); return true; });


    reg("sin", [](C& c) { return FRet<double>(c, ::sin(FArg<double>(c, 0))); });
    reg("cos", [](C& c) { return FRet<double>(c, ::cos(FArg<double>(c, 0))); });
    reg("tan", [](C& c) { return FRet<double>(c, ::tan(FArg<double>(c, 0))); });
    reg("asin", [](C& c) { return FRet<double>(c, ::asin(FArg<double>(c, 0))); });
    reg("acos", [](C& c) { return FRet<double>(c, ::acos(FArg<double>(c, 0))); });
    reg("atan", [](C& c) { return FRet<double>(c, ::atan(FArg<double>(c, 0))); });
    reg("exp", [](C& c) { return FRet<double>(c, ::exp(FArg<double>(c, 0))); });
    reg("log", [](C& c) { return FRet<double>(c, ::log(FArg<double>(c, 0))); });
    reg("log10", [](C& c) { return FRet<double>(c, ::log10(FArg<double>(c, 0))); });
    reg("log2", [](C& c) { return FRet<double>(c, ::log2(FArg<double>(c, 0))); });
    reg("sqrt", [](C& c) { return FRet<double>(c, ::sqrt(FArg<double>(c, 0))); });
    reg("ceil", [](C& c) { return FRet<double>(c, ::ceil(FArg<double>(c, 0))); });
    reg("floor", [](C& c) { return FRet<double>(c, ::floor(FArg<double>(c, 0))); });
    reg("round", [](C& c) { return FRet<double>(c, ::round(FArg<double>(c, 0))); });
    reg("sinf", [](C& c) { return FRet<float>(c, ::sinf(FArg<float>(c, 0))); });
    reg("cosf", [](C& c) { return FRet<float>(c, ::cosf(FArg<float>(c, 0))); });
    reg("tanf", [](C& c) { return FRet<float>(c, ::tanf(FArg<float>(c, 0))); });
    reg("asinf", [](C& c) { return FRet<float>(c, ::asinf(FArg<float>(c, 0))); });
    reg("acosf", [](C& c) { return FRet<float>(c, ::acosf(FArg<float>(c, 0))); });
    reg("atanf", [](C& c) { return FRet<float>(c, ::atanf(FArg<float>(c, 0))); });
    reg("expf", [](C& c) { return FRet<float>(c, ::expf(FArg<float>(c, 0))); });
    reg("exp2f", [](C& c) { return FRet<float>(c, ::exp2f(FArg<float>(c, 0))); });
    reg("logf", [](C& c) { return FRet<float>(c, ::logf(FArg<float>(c, 0))); });
    reg("log2f", [](C& c) { return FRet<float>(c, ::log2f(FArg<float>(c, 0))); });
    reg("sqrtf", [](C& c) { return FRet<float>(c, ::sqrtf(FArg<float>(c, 0))); });
    reg("ceilf", [](C& c) { return FRet<float>(c, ::ceilf(FArg<float>(c, 0))); });
    reg("floorf", [](C& c) { return FRet<float>(c, ::floorf(FArg<float>(c, 0))); });
    reg("roundf", [](C& c) { return FRet<float>(c, ::roundf(FArg<float>(c, 0))); });
    reg("atan2", [](C& c) { return FRet<double>(c, ::atan2(FArg<double>(c, 0), FArg<double>(c, 1))); });
    reg("pow", [](C& c) { return FRet<double>(c, ::pow(FArg<double>(c, 0), FArg<double>(c, 1))); });
    reg("fmod", [](C& c) { return FRet<double>(c, ::fmod(FArg<double>(c, 0), FArg<double>(c, 1))); });
    reg("atan2f", [](C& c) { return FRet<float>(c, ::atan2f(FArg<float>(c, 0), FArg<float>(c, 1))); });
    reg("powf", [](C& c) { return FRet<float>(c, ::powf(FArg<float>(c, 0), FArg<float>(c, 1))); });
    reg("fmodf", [](C& c) { return FRet<float>(c, ::fmodf(FArg<float>(c, 0), FArg<float>(c, 1))); });

    reg("memcpy", Move);
    reg("memmove", Move);
    reg("memset", [](C& c) {
        const uint64_t d = c.Arg(0), n = c.Arg(2);
        if (n) {
            uint8_t* const to = c.At(d, n, true);
            if (!to) return false;
            Ordered o;
            std::memset(to, static_cast<uint8_t>(c.Arg(1)), n);
        }
        c.Ret(d);
        return true;
    });
    reg("memcmp", [](C& c) {
        const uint64_t n = c.Arg(2);
        int r = 0;
        if (n) {
            const uint8_t* const a = c.At(c.Arg(0), n, false);
            const uint8_t* const b = a ? c.At(c.Arg(1), n, false) : nullptr;
            if (!b) return false;
            Ordered o;
            r = std::memcmp(a, b, n);
        }
        RetSign(c, r);
        return true;
    });
    reg("_stricmp", [](C& c) { return Compare<uint8_t, true>(c, ~0ull); });
    reg("_strnicmp", [](C& c) { return Compare<uint8_t, true>(c, c.Arg(2)); });
    reg("wcscmp", [](C& c) { return Compare<uint16_t, false>(c, ~0ull); });
    reg("wcsncmp", [](C& c) { return Compare<uint16_t, false>(c, c.Arg(2)); });
    reg("_wcsicmp", [](C& c) { return Compare<uint16_t, true>(c, ~0ull); });
    reg("_wcsnicmp", [](C& c) { return Compare<uint16_t, true>(c, c.Arg(2)); });

    // The TEB's TlsSlots, and its LastErrorValue, which a success clears.
    reg("TlsGetValue", [](C& c) {
        const uint64_t i = c.Arg(0) & 0xFFFFFFFFull, teb = c.s.gs_base;
        if (i >= 64) return false;
        const uint8_t* const slot = c.At(teb + 0x1480 + 8 * i, 8, false);
        uint8_t* const error = slot ? c.At(teb + 0x68, 4, true) : nullptr;
        if (!error) return false;
        uint64_t v;
        std::memcpy(&v, slot, 8);
        std::memset(error, 0, 4);
        c.Ret(v);
        return true;
    });

    // ASCII text that fits, to CP_ACP or UTF-8 without flags or a default character: the same bytes in both.
    reg("WideCharToMultiByte", [](C& c) {
        try {
            const X64InlineArgs a{c};
            const auto cp = static_cast<uint32_t>(a.Arg(0));
            const uint64_t src = a.Arg(2), dst = a.Arg(4);
            const auto cch = static_cast<int32_t>(a.Arg(3)), cb = static_cast<int32_t>(a.Arg(5));
            if ((cp != 0 && cp != 65001) || static_cast<uint32_t>(a.Arg(1)) || a.Arg(6) || a.Arg(7)) return false;
            if (!src || cch == 0 || cch < -1 || cb < 0 || (cb > 0 && !dst) || dst == src) return false;
            char out[1024];
            size_t n = 0;
            Chars<uint16_t> s{c, src};
            for (uint16_t ch = 1; cch < 0 ? ch != 0 : n < static_cast<size_t>(cch); ++n) {
                if (n == sizeof out || !s.Next(ch) || ch >= 0x80) return false;
                out[n] = static_cast<char>(ch);
            }
            if (cb && n > static_cast<size_t>(cb)) return false; // ERROR_INSUFFICIENT_BUFFER
            if (cb) a.WriteMem(dst, out, n);
            c.Ret(n);
            return true;
        } catch (const X64InlineMiss&) {
            return false;
        }
    });

    // Free locks. A lock somebody waits for is released by the shim, which hands it over; Freed() covers a waiter that arrived
    // between that check and the release.
    reg("EnterCriticalSection", [](C& c) { uint8_t* p = Lock(c, kCsBytes); return p && GuestCsTry(p, c.tid); });
    reg("TryEnterCriticalSection", [](C& c) {
        uint8_t* p = Lock(c, kCsBytes);
        if (!p) return false;
        c.Ret(GuestCsTry(p, c.tid) ? 1 : 0);
        return true;
    });
    reg("LeaveCriticalSection", [](C& c) {
        uint8_t* p = Lock(c, kCsBytes);
        if (!p || c.Waited(c.Arg(0))) return false;
        if (GuestCsLeave(p)) c.Freed(c.Arg(0));
        return true;
    });
    reg("AcquireSRWLockExclusive", [](C& c) { uint8_t* p = Lock(c, 8); return p && GuestSrwTryExclusive(p); });
    reg("AcquireSRWLockShared", [](C& c) { uint8_t* p = Lock(c, 8); return p && GuestSrwTryShared(p); });
    reg("ReleaseSRWLockExclusive", [](C& c) {
        uint8_t* p = Lock(c, 8);
        if (!p || c.Waited(c.Arg(0))) return false;
        GuestSrwReleaseExclusive(p);
        c.Freed(c.Arg(0));
        return true;
    });
    reg("ReleaseSRWLockShared", [](C& c) {
        uint8_t* p = Lock(c, 8);
        if (!p || c.Waited(c.Arg(0))) return false;
        GuestSrwReleaseShared(p);
        c.Freed(c.Arg(0));
        return true;
    });
    reg("_Mtx_lock", [](C& c) {
        uint8_t* p = Lock(c, kMtxBytes);
        if (!p || !GuestMtxTry(p, c.tid, true)) return false;
        c.Ret(0);
        return true;
    });
    reg("_Mtx_unlock", [](C& c) {
        uint8_t* p = Lock(c, kMtxBytes);
        if (!p || c.Waited(c.Arg(0))) return false;
        if (GuestMtxUnlock(p)) c.Freed(c.Arg(0));
        c.Ret(0);
        return true;
    });
}

} // namespace macky
