// MACKY_THREADS=concurrent: guest threads in parallel (docs/hilos-invitados-estudio.md, section 12).
//
// Translated code runs without any lock. Everything else (interpreter, shims, syscalls, waits) runs under the executor lock,
// which plays the part of serial mode's token: the shims keep the guarantee that nobody else touches their state. Two rules
// make the unlocked part sound:
//   - in_native is set only with the lock held. The holder that asks the others to leave (StopNative) and sees it clear knows
//     that nobody touches guest memory, verification state or windows until it releases the lock.
//   - a thread out of translated code is at a safe point: its registers are in X64Thread::cpu.

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <os/os_sync_wait_on_address.h>
#include <sched.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <unordered_set>
#include <utility>

namespace macky {

namespace {

constexpr uint64_t kTickNs = 500000;            // KUSER_SHARED_DATA refresh, requested stop
constexpr uint64_t kHostWaitSliceNs = 500000;   // a wait a host event ends without telling anybody (AddHostWakeSource)
constexpr uint64_t kSelfCheckNs = 100000000;    // any other wait looks again on its own this often (LockStats::late_wakes)
constexpr uint64_t kGiveWayNs = 100000;         // the most GiveWay waits for the thread it gives way to
constexpr uint64_t kStarveNs = 1000000;          // a thread that has waited this long is given the lock before those that are awake
constexpr uint64_t kStarveCriticalNs = 10000000; // ... before a time-critical thread, too
constexpr uint64_t kCriticalSpinNs = 200000;     // such a thread stays awake this long: waking up costs it more than most holds
constexpr int kSpins = 200;                     // tries before sleeping on the lock: most holds last under a microsecond

// Time between two points of this file, read several times per lock: the counter itself, without the barrier and the call of
// mach_absolute_time. Not the clock the guest sees.
uint64_t NowNs() {
#if defined(__aarch64__)
    static const uint64_t freq = __builtin_arm_rsr64("cntfrq_el0");
    const uint64_t t = __builtin_arm_rsr64("cntvct_el0");
    if (freq == 1000000000) return t;
    return t / freq * 1000000000 + t % freq * 1000000000 / freq;
#else
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#endif
}

void Pause() {
#if defined(__aarch64__)
    __asm__ volatile("isb");
#endif
}

} // namespace

void X64HybridExecutor::SetThreadMode(X64ThreadMode mode) {
    if (threads_.size() > 1 || in_run_) return;
    if (concurrent_ == (mode == X64ThreadMode::Concurrent)) return;
    const uint64_t now = VirtualNow();
    thread_mode_ = mode;
    concurrent_ = mode == X64ThreadMode::Concurrent;
    static const bool inline_off = [] { // Diagnostic: MACKY_X64_INLINE_IMPORTS=0 makes every import take the lock
        const char* v = std::getenv("MACKY_X64_INLINE_IMPORTS");
        return v && *v == '0';
    }();
    if (concurrent_ && !inline_table_ && !inline_off) inline_table_ = std::make_unique<std::atomic<const InlineImport*>[]>(kInlineSlots);
    ++handlers_gen_;
    exec_lock_.store(concurrent_ ? 1 : 0, std::memory_order_relaxed); // the host holds it outside Run
    if (concurrent_) {
        clock_bump_ = now;
        real_anchor_ns_ = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); // RealNanos
    } else {
        clock_bump_ = now - StepsExecuted() / steps_per_us_;
    }
}

// ---------------------------------------------------------------------------------------------
// The lock

// Bit 0: taken. Bit 1: threads sleep in the queue. The queue (exec_first_ .. exec_last_) and bit 1 change under exec_queue_.
// A release wakes one thread: the oldest. It has to win the lock against those that are awake, which costs them nothing,
// until it has waited kStarveNs: then the release gives it the lock directly.
// A time-critical thread (an audio mixer: a block every 10 ms, a few hundred locks in each) goes before all of them, as Windows
// runs it before any other: while one waits, the threads that are awake do not try, and in the queue it is the first.
struct X64HybridExecutor::LockWaiter {
    std::atomic<uint32_t> go{0}; // 1: try again, 2: the lock is yours
    uint64_t since = 0;
    bool critical = false;
    LockWaiter* next = nullptr;
};

bool X64HybridExecutor::TryLockExec() {
    uint32_t c = exec_lock_.load(std::memory_order_relaxed);
    return !(c & 1) && exec_lock_.compare_exchange_strong(c, c | 1, std::memory_order_acquire);
}

void X64HybridExecutor::LockExec() {
    const X64Thread* const self = CurrentHostThread();
    const bool critical = self && __atomic_load_n(&self->priority, __ATOMIC_RELAXED) >= kPriorityTimeCritical;
    const auto attempt = [&] { return (critical || exec_critical_.load(std::memory_order_relaxed) == 0) && TryLockExec(); };
    if (!attempt()) {
        LockWaiter w;
        w.since = NowNs();
        w.critical = critical;
        exec_waiters_.fetch_add(1, std::memory_order_relaxed);
        if (critical) exec_critical_.fetch_add(1, std::memory_order_relaxed);
        bool mine = false, slept = false;
        for (int i = 0; !mine && (i < kSpins || (critical && NowNs() - w.since < kCriticalSpinNs)); ++i) {
            Pause();
            mine = attempt();
        }
        while (!mine) {
            QueueLock();
            uint32_t c = exec_lock_.load(std::memory_order_relaxed);
            for (;;) { // take it, or make sure that whoever has it sees the queue
                if (exec_lock_.compare_exchange_weak(c, c & 1 ? 3 : c | 1, std::memory_order_acquire)) break;
            }
            if (!(c & 1)) {
                QueueUnlock();
                break;
            }
            w.go.store(0, std::memory_order_relaxed);
            if (slept || critical) { // it keeps its place, or goes first
                w.next = exec_first_;
                exec_first_ = &w;
                if (!exec_last_) exec_last_ = &w;
            } else {
                w.next = nullptr;
                (exec_last_ ? exec_last_->next : exec_first_) = &w;
                exec_last_ = &w;
            }
            QueueUnlock();
            slept = true;
            uint32_t go;
            while ((go = w.go.load(std::memory_order_acquire)) == 0) os_sync_wait_on_address(&w.go, 0, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_NONE);
            mine = go == 2 || attempt();
            if (go == 2) ++lock_stats_.starved;
        }
        exec_waiters_.fetch_sub(1, std::memory_order_relaxed);
        if (critical) exec_critical_.fetch_sub(1, std::memory_order_relaxed);
        ++lock_stats_.contended;
        const uint64_t waited = NowNs() - w.since;
        lock_stats_.wait_ns += waited;
        lock_stats_.longest_wait_ns = std::max(lock_stats_.longest_wait_ns, waited);
    }
    ++lock_stats_.acquires;
    if (WakeTrace()) held_since_ns_ = NowNs();
    // The Windows primitives behind the shims are full barriers: a guest store before the call is visible before a guest
    // load after it.
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

bool X64HybridExecutor::WakeTrace() {
    static const bool on = [] {
        const char* v = std::getenv("MACKY_X64_WAKE_TRACE");
        return v && *v && *v != '0';
    }();
    return on;
}

void X64HybridExecutor::UnlockExec() {
    if (WakeTrace() && held_since_ns_) {
        wake_stats_.held_ns += NowNs() - held_since_ns_;
        held_since_ns_ = 0;
    }
    uint32_t c = 1;
    if (exec_lock_.compare_exchange_strong(c, 0, std::memory_order_release)) return;
    QueueLock();
    LockWaiter* const w = exec_first_;
    exec_first_ = w->next;
    if (!exec_first_) exec_last_ = nullptr;
    const bool give = w->critical || NowNs() - w->since >= (exec_critical_.load(std::memory_order_relaxed) ? kStarveCriticalNs : kStarveNs);
    exec_lock_.store((exec_first_ ? 2 : 0) | (give ? 1 : 0), std::memory_order_release);
    QueueUnlock();
    // w is gone as soon as it sees `go`: from here on only its address is used (a wake on a dead address is harmless).
    std::atomic<uint32_t>* const go = &w->go;
    go->store(give ? 2 : 1, std::memory_order_release);
    os_sync_wake_by_address_any(go, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_NONE);
}

void X64HybridExecutor::QueueLock() {
    for (int i = 0; exec_queue_.exchange(true, std::memory_order_acquire); ++i) {
        if (i < 1000) Pause();
        else sched_yield(); // its holder lost its core
    }
}

void X64HybridExecutor::QueueUnlock() { exec_queue_.store(false, std::memory_order_release); }

void X64HybridExecutor::ParkOn(X64Thread& t, uint32_t seen, uint64_t max_ns) {
    if (max_ns == ~0ull) os_sync_wait_on_address(&t.park, seen, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_NONE);
    else if (max_ns) os_sync_wait_on_address_with_timeout(&t.park, seen, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, max_ns);
}

void X64HybridExecutor::Unpark(X64Thread& t) {
    t.park.fetch_add(1, std::memory_order_release);
    os_sync_wake_by_address_any(&t.park, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_NONE);
}

void X64HybridExecutor::AcquireExec(X64Thread& t) {
    for (;;) {
        LockExec();
        bool may;
        if (t.index == 0) may = !in_run_ || t.suspend_count == 0;
        else if (shutdown_) may = kill_turn_ == &t;
        else may = in_run_ && t.suspend_count == 0 && t.held_run != run_serial_ && t.state != X64Thread::State::Finished && t.state != X64Thread::State::Halted;
        if (may) return;
        const uint32_t seen = t.park.load(std::memory_order_relaxed); // whoever changes the answer does it with the lock, then unparks
        UnlockExec();
        ParkOn(t, seen, ~0ull);
    }
}

void X64HybridExecutor::CheckUnwind(X64Thread& t) {
    if (t.index != 0) {
        if (shutdown_) throw ThreadUnwind{ThreadUnwind::Kill, 0};
    } else if (run_stop_pending_ && in_run_) {
        throw ThreadUnwind{ThreadUnwind::Abort, 0};
    }
}

// ---------------------------------------------------------------------------------------------
// In and out of translated code

void X64HybridExecutor::EnterGuestCode(X64Thread& t) {
    t.poke.store(false, std::memory_order_relaxed);
    t.in_native.store(true, std::memory_order_relaxed); // published by the unlock
    t.native_since_ns = NowNs();
    UnlockExec();
}

void X64HybridExecutor::LeaveGuestCode(X64Thread& t) {
    const uint64_t ran = NowNs() - t.native_since_ns;
    t.in_native.store(false, std::memory_order_release);
    AcquireExec(t);
    lock_stats_.native_ns += ran;
}

bool X64HybridExecutor::LockInHook(X64Thread& t) {
    for (int i = 0;; ++i) {
        if (t.poke.load(std::memory_order_acquire)) return false; // the holder waits for this thread: sleeping here would hang both
        if (TryLockExec()) break;
        if (i < kSpins) Pause();
        else return false; // a long hold: wait for it at a safe point
    }
    ++lock_stats_.acquires;
    if (WakeTrace()) held_since_ns_ = NowNs();
    if (!t.poke.load(std::memory_order_acquire)) return true;
    UnlockExec();
    return false;
}

void X64HybridExecutor::StopNative(X64Thread* only) {
    X64Thread& cur = T();
    bool any = false;
    auto each = [&](auto&& f) {
        if (only) { if (only != &cur) f(*only); }
        else for (const auto& t : threads_) if (t.get() != &cur) f(*t);
    };
    each([&](X64Thread& t) {
        if (!t.in_native.load(std::memory_order_acquire)) return;
        any = true;
        t.poke.store(true, std::memory_order_release);
        __atomic_store_n(&t.native->budget, uint64_t{0}, __ATOMIC_RELAXED);
    });
    if (!any) return;
    const uint64_t from = NowNs();
    each([&](X64Thread& t) {
        for (int i = 0; t.in_native.load(std::memory_order_acquire); ++i) {
            if (i < 2000) Pause();
            else sched_yield(); // it lost its core
        }
    });
    ++lock_stats_.shootdowns;
    lock_stats_.shootdown_ns += NowNs() - from;
}

void X64HybridExecutor::DropWindows() {
    if (concurrent_) StopNative();
    ++window_epoch_;
}

void X64HybridExecutor::ConcurrentTick(X64Thread& t) {
    const uint64_t now = NowNs();
    if (now - last_refresh_ns_ < kTickNs) return;
    last_refresh_ns_ = now;
    RefreshSharedData();
    MaybeReportPerf();
    MaybeReportWaits();
    PublishProgress(t, t.cpu.rip);
}

void X64HybridExecutor::GiveWay(X64Thread& t) {
    if (exec_waiters_.load(std::memory_order_relaxed) == 0) return;
    UnlockExec();
    // Until a sleeper has it: the kernel takes a few microseconds to wake one, and this core would win it again and again.
    const uint64_t until = NowNs() + kGiveWayNs;
    while (!(exec_lock_.load(std::memory_order_relaxed) & 1) && NowNs() < until) Pause();
    Reacquire(t);
}

// ---------------------------------------------------------------------------------------------
// Waits

void X64HybridExecutor::WakeReady(X64Thread& cur) {
    const size_t n = threads_.size();
    const uint64_t from = WakeTrace() ? NowNs() : 0;
    uint64_t asked = 0, now = 0;
    for (size_t k = 1; k < n; ++k) {
        X64Thread& t = *threads_[(cur.index + k) % n];
        if (t.state != X64Thread::State::Blocked || t.host_wait || t.wait_key) continue; // the host ends that one, and it looks by itself
        ++asked;
        if (!t.wait_infinite && !now) now = VirtualNow(); // one reading for the whole scan
        if (Eligible(t, now)) Unpark(t);
    }
    if (from) {
        ++wake_stats_.scans;
        wake_stats_.asked += asked;
        wake_stats_.scan_ns += NowNs() - from;
    }
}

void X64HybridExecutor::HostEvent(const std::atomic<bool>& quit) {
    for (int i = 0; !TryLockExec(); ++i) {
        if (quit.load(std::memory_order_relaxed)) return;
        if (i < kSpins) Pause();
        else usleep(i < 2 * kSpins ? 20 : 1000); // the second: no run in progress, the host has it
    }
    // Only an unpark: the predicates and the pollers belong to guest threads (guest memory, StopNative).
    host_event_ = true;
    for (const auto& t : threads_) {
        if (t->state != X64Thread::State::Blocked || t->suspend_count > 0 || t->wait_key || t->host_wait) continue;
        Unpark(*t);
        break;
    } // nobody: the threads that run look at the waits before they block, and one in a host_wait looks within its slice
    UnlockExec();
}

// Nobody is running or will be woken by time or by the host.
bool X64HybridExecutor::OnlyWaitersLeft() {
    if (!host_events_pending_.empty()) return false;
    for (const auto& t : threads_) {
        if (t->state == X64Thread::State::Finished || t->state == X64Thread::State::Halted) continue;
        if (t->suspend_count > 0) continue; // only another thread resumes it
        if (t->state != X64Thread::State::Blocked || !t->wait_infinite || HostWakeable(*t)) return false;
    }
    return true;
}

// A wait poller may complete the last pending host event while one thread's wait is being looked at, and signal what a thread
// already looked at (or the one that looks) waits for: they still count as blocked, and nothing is pending any more.
bool X64HybridExecutor::Deadlocked(X64Thread& t) {
    if (!OnlyWaitersLeft()) return false;
    WakeReady(t);
    Eligible(t);
    return OnlyWaitersLeft();
}

void X64HybridExecutor::ReportDeadlock(X64Thread& t) {
    if (run_stop_pending_) { // the first stop is the one reported, and often why the others wait
        Unpark(*threads_[0]);
        return;
    }
    run_stop_ = X64RunResult{};
    run_stop_.reason = X64StopReason::Deadlock;
    run_stop_.error = "every guest thread waits forever:";
    for (const auto& w : threads_) {
        if (w->state != X64Thread::State::Blocked) continue;
        char head[32];
        std::snprintf(head, sizeof(head), " [thread 0x%x] ", w->id);
        run_stop_.error += head + w->wait_what;
    }
    run_stop_.thread_id = t.id;
    run_stop_.rip = t.cpu.rip;
    run_stop_.final_cpu = t.cpu;
    run_stop_pending_ = true;
    Unpark(*threads_[0]);
}

void X64HybridExecutor::WakeKey(uint64_t key) {
    if (!concurrent_) return; // the scheduler looks at every wait
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (key_waiters_[KeySlot(key)].load(std::memory_order_seq_cst) == 0) return;
    const size_t n = threads_.size(), from = T().index;
    for (size_t k = 1; k < n; ++k) {
        X64Thread& t = *threads_[(from + k) % n];
        if (t.state == X64Thread::State::Blocked && t.wait_key == key && Eligible(t)) Unpark(t);
    }
}

X64HybridExecutor::WaitResult X64HybridExecutor::BlockConcurrent(X64Thread& t, const std::function<bool()>& ready, bool infinite,
                                                                 uint64_t micros, const std::string& what, uint64_t key) {
    t.wait_ready = ready;
    t.wait_infinite = infinite;
    t.wait_deadline = micros >= UINT64_MAX - VirtualNow() ? UINT64_MAX : VirtualNow() + micros;
    t.wait_what = what;
    t.wait_key = key;
    t.state = X64Thread::State::Blocked;
    struct Done { // also when the thread unwinds: the predicate holds references into the frames that go away
        X64HybridExecutor& ex;
        X64Thread& t;
        ~Done() {
            t.wait_ready = nullptr;
            t.host_wait = false;
            if (t.wait_key) ex.key_waiters_[KeySlot(t.wait_key)].fetch_sub(1, std::memory_order_relaxed);
            t.wait_key = 0;
            if (t.state == X64Thread::State::Blocked) t.state = X64Thread::State::Runnable;
        }
    } done{*this, t};
    WakeReady(t); // what the calling shim signalled before it waits
    if (key) { // freed without the lock since the caller looked?
        key_waiters_[KeySlot(key)].fetch_add(1, std::memory_order_seq_cst);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        Eligible(t);
    }
    while (t.state == X64Thread::State::Blocked) {
        if (infinite && Deadlocked(t)) {
            if (t.index == 0) return WaitResult::Deadlock; // the caller reports it
            ReportDeadlock(t);
        }
        if (t.state != X64Thread::State::Blocked) break;
        if (t.index == 0 && StopRequested()) { // nobody else may ever look
            if (!run_stop_pending_) {
                run_stop_ = X64RunResult{};
                run_stop_.reason = X64StopReason::HostStop;
                run_stop_.thread_id = t.id;
                run_stop_.rip = t.cpu.rip;
                run_stop_.final_cpu = t.cpu;
                run_stop_pending_ = true;
            }
            CheckUnwind(t);
        }
        const bool host = t.host_wait = !key && HostWakeable(t);
        uint64_t sleep = host ? kHostWaitSliceNs : kSelfCheckNs;
        if (!infinite) {
            const uint64_t now = VirtualNow();
            const uint64_t left = t.wait_deadline > now ? t.wait_deadline - now : 0;
            sleep = std::min(sleep, left < UINT64_MAX / 1000 ? left * 1000 : sleep);
        }
        const uint32_t seen = t.park.load(std::memory_order_relaxed);
        UnlockExec();
        ParkOn(t, seen, sleep);
        Reacquire(t);
        const bool told = std::exchange(host_event_, false);
        if (told) WakeReady(t);
        if (t.state == X64Thread::State::Blocked && Eligible(t) && t.wait_result == WaitResult::Ready && !host && !told) ++lock_stats_.late_wakes;
    }
    ConcurrentTick(t);
    return t.wait_result;
}

void X64HybridExecutor::NoteImportHold(const Trampoline& t, uint64_t ns) {
    auto& h = import_holds_[&t];
    ++h.first;
    h.second += ns;
    static const double every_s = std::atof(std::getenv("MACKY_X64_LOCK_TRACE"));
    static uint64_t last = NowNs();
    const uint64_t now = NowNs();
    if (static_cast<double>(now - last) < every_s * 1e9) return;
    const double s = static_cast<double>(now - last) / 1e9;
    last = now;
    std::vector<std::pair<const Trampoline*, std::pair<uint64_t, uint64_t>>> top(import_holds_.begin(), import_holds_.end());
    import_holds_.clear();
    for (int by = 0; by < 2; ++by) {
        std::sort(top.begin(), top.end(), [by](const auto& a, const auto& b) { return by ? a.second.second > b.second.second : a.second.first > b.second.first; });
        std::string out = by ? "[x64 lock] ms/s held:" : "[x64 lock] calls/s:";
        for (size_t i = 0; i < std::min<size_t>(top.size(), 16); ++i) {
            char n[32];
            std::snprintf(n, sizeof n, by ? " %.1f" : " %.0f", static_cast<double>(by ? top[i].second.second : top[i].second.first) / s / (by ? 1e6 : 1));
            out += " " + top[i].first->function + n;
        }
        std::fprintf(stderr, "%s\n", out.c_str());
    }
}

// Imports that change nothing another guest thread can be waiting for. Whatever is not here counts as a possible wake: a missing
// name costs a look at the waits, a wrong one costs a lost wake.
bool X64NeverWakes(const std::string& function) {
    static const std::unordered_set<std::string> names = {
        "malloc", "free", "calloc", "realloc", "_aligned_malloc", "_aligned_free", "_msize", "_callnewh", "HeapAlloc", "HeapFree", "HeapReAlloc",
        "HeapSize", "GetProcessHeap", "RtlAllocateHeap", "RtlFreeHeap", "memcpy", "memmove", "memset", "memcmp", "memchr", "strlen", "strcmp",
        "strncmp", "strchr", "strrchr", "strstr", "wcslen", "wcscmp", "wcsncmp", "wcschr", "wcsrchr", "wcsstr", "strcpy_s", "strncpy_s", "wcscpy_s",
        "wcsncpy_s", "_stricmp", "_strnicmp", "_wcsicmp", "_wcsnicmp", "tolower", "toupper", "towlower", "towupper", "isalpha", "isdigit", "isspace",
        "isalnum", "strtol", "strtoul", "wcstol", "wcstoul", "_wtoi", "_control87", "_controlfp", "_clearfp", "strtod", "strtof", "atoi", "atof", "qsort", "bsearch", "_errno", "__stdio_common_vsprintf",
        "__stdio_common_vsprintf_s", "__stdio_common_vsnprintf_s", "__stdio_common_vswprintf", "__stdio_common_vswprintf_s", "__stdio_common_vsscanf",
        "sin", "cos", "tan", "asin", "acos", "atan", "atan2", "sinf", "cosf", "tanf", "asinf", "acosf", "atanf", "atan2f", "exp", "expf", "exp2",
        "exp2f", "log", "logf", "log2", "log2f", "log10", "log10f", "pow", "powf", "sqrt", "sqrtf", "floor", "floorf", "ceil", "ceilf", "fmod",
        "fmodf", "round", "roundf", "lroundf", "lround", "trunc", "truncf", "ldexp", "frexp", "modf", "modff", "_fdclass", "_dclass", "_ldclass",
        "_finite", "_isnan", "rand", "srand", "TlsGetValue", "TlsSetValue", "FlsGetValue", "FlsSetValue", "GetLastError", "SetLastError",
        "GetCurrentThread", "GetCurrentThreadId", "GetCurrentProcess", "GetCurrentProcessId", "GetCurrentProcessorNumber", "QueryPerformanceCounter",
        "QueryPerformanceFrequency", "GetTickCount", "GetTickCount64", "timeGetTime", "GetSystemTimeAsFileTime", "GetSystemTimePreciseAsFileTime",
        // These free a lock: WakeKey.
        "LeaveCriticalSection", "ReleaseSRWLockExclusive", "ReleaseSRWLockShared", "_Mtx_unlock", "_Mtx_clear_owner", "_Mtx_reset_owner",
        "_Mtx_current_owns", "EnterCriticalSection", "TryEnterCriticalSection", "InitializeCriticalSectionAndSpinCount", "InitializeCriticalSection",
        "InitializeCriticalSectionEx", "AcquireSRWLockExclusive", "AcquireSRWLockShared", "TryAcquireSRWLockExclusive", "TryAcquireSRWLockShared",
        "_Mtx_lock", "_Mtx_trylock", "_Mtx_init_in_situ", "_Cnd_init_in_situ", "_Query_perf_counter", "_Query_perf_frequency", "_Xtime_get_ticks",
        "InterlockedPushEntrySList", "InterlockedPopEntrySList", "InterlockedFlushSList", "InitializeSListHead", "EncodePointer", "DecodePointer",
        "IsProcessorFeaturePresent", "__CxxFrameHandler3", "__CxxFrameHandler4", "__C_specific_handler", "VirtualQuery", "GetProcAddress",
        "GetModuleHandleW", "GetModuleHandleA", "MultiByteToWideChar", "WideCharToMultiByte", "__RTDynamicCast", "ID3D12Resource::GetGPUVirtualAddress",
    };
    // Recording commands and making objects or views; whatever ends a wait goes through a queue, a fence or a swap chain.
    if (function.rfind("ID3D12GraphicsCommandList", 0) == 0 || function.rfind("ID3D12DescriptorHeap::", 0) == 0) return true;
    if (function.rfind("ID3D12Device", 0) == 0) return function.find("::Create") != std::string::npos || function.find("::Get") != std::string::npos || function.find("::CopyDescriptors") != std::string::npos;
    return names.count(function) != 0;
}

} // namespace macky
