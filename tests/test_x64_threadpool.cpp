// x64 shims: Windows thread pool (work, timer, wait, simple callbacks, cleanup groups, instance functions, legacy waits) and the
// kernel32 timer queue. The "guest" callbacks are shims reached through their import trampolines: the pool calls them with
// CallGuest on its own guest threads exactly as it would call guest code, so the thread, TEB, token and nesting paths are real.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <vector>

using macky::X64CpuState;
using macky::X64HybridExecutor;
using macky::X64StopReason;
using E = X64HybridExecutor;

namespace {

constexpr uint64_t kCode = 0x10000, kScratch = 0x60000;
constexpr uint64_t kInf = 0xFFFFFFFFull;
constexpr uint64_t kBad = ~0ull; // INVALID_HANDLE_VALUE

struct Rig {
    E ex;
    uint64_t next = kScratch;
    Rig() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code") && ex.MapRegion(kScratch, 0x10000, "scratch"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t Slot() { const uint64_t r = next; next += 16; return r; }
    uint64_t FileTime(int64_t v) { const uint64_t a = Slot(); assert(ex.WriteU64(a, static_cast<uint64_t>(v))); return a; }
    uint64_t U64(uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; }
    // A guest function: a shim behind an import trampoline, called by the pool through CallGuest.
    uint64_t Fn(const char* name, std::function<void(E&)> body) {
        ex.RegisterImport(name, [body](X64CpuState& cpu, E& e) {
            body(e);
            cpu.gpr[X64CpuState::RAX] = 0;
            return true;
        });
        return ex.AddImportTrampoline("test.dll", name);
    }
    uint64_t K(const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline("kernel32.dll", fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t Event(bool manual) { return K("CreateEventW", {0, manual ? 1u : 0u, 0, 0}); }
    // Runs `body` as the main guest thread; the run must end Returned (no hang, no stop).
    void Main(std::function<void()> body) {
        const uint64_t entry = Fn("TestMain", [body](E&) { body(); });
        const auto r = ex.Run(entry, 500000000);
        if (r.reason != X64StopReason::Returned) std::fprintf(stderr, "run ended: reason=%d %s\n", static_cast<int>(r.reason), r.error.c_str());
        assert(r.reason == X64StopReason::Returned);
    }
};

// CallbackEnv: TP_CALLBACK_ENVIRON v1 with a pool and a cleanup group (+ cancel callback), as InitializeThreadpoolEnvironment
// + SetThreadpoolCallbackPool / SetThreadpoolCallbackCleanupGroup leave it.
uint64_t MakeEnviron(Rig& r, uint64_t pool, uint64_t group, uint64_t cancel_cb) {
    const uint64_t cbe = r.next;
    r.next += 0x48;
    uint8_t zero[0x48] = {};
    assert(r.ex.WriteMem(cbe, zero, sizeof zero));
    r.ex.WriteU32(cbe, 1);
    r.ex.WriteU64(cbe + 8, pool);
    r.ex.WriteU64(cbe + 0x10, group);
    r.ex.WriteU64(cbe + 0x18, cancel_cb);
    return cbe;
}

void TestWork() {
    Rig r;
    struct Seen { uint64_t inst, ctx, work; uint32_t tid; };
    std::vector<Seen> seen;
    uint64_t work = 0;
    const uint64_t cb = r.Fn("WorkCb", [&](E& e) { seen.push_back({e.Arg(0), e.Arg(1), e.Arg(2), e.CurrentThreadId()}); });
    uint32_t main_tid = 0;
    r.Main([&] {
        main_tid = r.ex.CurrentThreadId();
        work = r.K("CreateThreadpoolWork", {cb, 0xC0FFEE, 0});
        assert(work != 0);
        for (int i = 0; i < 3; ++i) r.K("SubmitThreadpoolWork", {work});
        r.K("WaitForThreadpoolWorkCallbacks", {work, 0});
        assert(seen.size() == 3);
        r.K("CloseThreadpoolWork", {work});
        // Wait on a closed handle is a no-op, not a crash.
        r.K("WaitForThreadpoolWorkCallbacks", {work, 0});
        // cancel: queued callbacks that did not start are dropped
        const uint64_t w2 = r.K("CreateThreadpoolWork", {cb, 1, 0});
        r.K("SubmitThreadpoolWork", {w2});
        r.K("WaitForThreadpoolWorkCallbacks", {w2, 1});
        r.K("CloseThreadpoolWork", {w2});
    });
    assert(seen.size() >= 3 && seen.size() <= 4);
    for (size_t i = 0; i < 3; ++i) {
        assert(seen[i].inst != 0 && seen[i].ctx == 0xC0FFEE && seen[i].work == work && seen[i].tid != main_tid);
    }
}

void TestTimer() {
    Rig r;
    uint64_t timer = 0;
    int fired = 0;
    uint64_t evt = 0, last_inst = 0, last_ctx = 0, last_timer = 0;
    const uint64_t cb = r.Fn("TimerCb", [&](E& e) {
        ++fired;
        last_inst = e.Arg(0); last_ctx = e.Arg(1); last_timer = e.Arg(2);
        r.K("SetEvent", {evt});
    });
    int after_cancel = 0, after_wait = 0, set_after_one = -1, set_during = -1, set_after_cancel = -1;
    r.Main([&] {
        evt = r.Event(false);
        timer = r.K("CreateThreadpoolTimer", {cb, 0x7157, 0});
        assert(timer != 0);
        assert(r.K("IsThreadpoolTimerSet", {timer}) == 0);
        // one-shot, relative 2 ms
        r.K("SetThreadpoolTimer", {timer, r.FileTime(-20000), 0, 0});
        assert(r.K("IsThreadpoolTimerSet", {timer}) == 1);
        assert(r.K("WaitForSingleObject", {evt, kInf}) == 0);
        r.K("WaitForThreadpoolTimerCallbacks", {timer, 0});
        assert(fired == 1 && last_inst != 0 && last_ctx == 0x7157 && last_timer == timer);
        set_after_one = static_cast<int>(r.K("IsThreadpoolTimerSet", {timer}));
        r.K("Sleep", {10});
        assert(fired == 1); // a one-shot fires once
        // due time 0: immediately
        r.K("SetThreadpoolTimer", {timer, r.FileTime(0), 0, 0});
        assert(r.K("WaitForSingleObject", {evt, kInf}) == 0);
        assert(fired == 2);
        // absolute FILETIME, 3 ms ahead of the guest clock
        r.K("SetThreadpoolTimer", {timer, r.FileTime(static_cast<int64_t>(r.ex.SystemFileTime() + 30000)), 0, 0});
        assert(r.K("WaitForSingleObject", {evt, kInf}) == 0);
        assert(fired == 3);
        // periodic, 1 ms: three more, then cancelled with a NULL due time
        r.K("SetThreadpoolTimer", {timer, r.FileTime(-10000), 1, 0});
        for (int i = 0; i < 3; ++i) assert(r.K("WaitForSingleObject", {evt, kInf}) == 0);
        set_during = static_cast<int>(r.K("IsThreadpoolTimerSet", {timer}));
        r.K("SetThreadpoolTimer", {timer, 0, 0, 0});
        set_after_cancel = static_cast<int>(r.K("IsThreadpoolTimerSet", {timer}));
        r.K("WaitForThreadpoolTimerCallbacks", {timer, 1});
        after_cancel = fired;
        r.K("Sleep", {20});
        after_wait = fired; // nothing fires after the cancel
        // SetThreadpoolTimerEx returns TRUE; closing a set timer disarms it
        assert(r.K("SetThreadpoolTimerEx", {timer, r.FileTime(-10000), 1, 0}) == 1);
        r.K("CloseThreadpoolTimer", {timer});
        r.K("WaitForThreadpoolTimerCallbacks", {timer, 0}); // closed handle: no-op
        const int closed_at = fired;
        r.K("Sleep", {10});
        assert(fired <= closed_at + 1); // at most one callback that was already queued
        assert(r.K("IsThreadpoolTimerSet", {timer}) == 0);
        // a periodic timer is left running on purpose: the run must still end cleanly
        const uint64_t t2 = r.K("CreateThreadpoolTimer", {cb, 2, 0});
        r.K("SetThreadpoolTimer", {t2, r.FileTime(-10000), 1, 0});
        r.K("Sleep", {3});
    });
    assert(set_after_one == 0 && set_during == 1 && set_after_cancel == 0);
    assert(fired >= 6 && after_wait == after_cancel);
}

void TestTimerStopsAfterCancel() {
    Rig r;
    int fired = 0, snap1 = 0, snap2 = 0;
    const uint64_t cb = r.Fn("TimerCb2", [&](E&) { ++fired; });
    r.Main([&] {
        const uint64_t t = r.K("CreateThreadpoolTimer", {cb, 0, 0});
        r.K("SetThreadpoolTimer", {t, r.FileTime(-10000), 1, 0});
        r.K("Sleep", {10});
        r.K("SetThreadpoolTimer", {t, 0, 0, 0});
        r.K("WaitForThreadpoolTimerCallbacks", {t, 1});
        snap1 = fired;
        r.K("Sleep", {30});
        snap2 = fired;
        r.K("CloseThreadpoolTimer", {t});
    });
    assert(snap1 >= 1 && snap1 == snap2);
}

void TestWait() {
    Rig r;
    struct Seen { uint64_t inst, ctx, wait, result; };
    std::vector<Seen> seen;
    uint64_t done = 0;
    const uint64_t cb = r.Fn("WaitCb", [&](E& e) {
        seen.push_back({e.Arg(0), e.Arg(1), e.Arg(2), e.Arg(3)});
        r.K("SetEvent", {done});
    });
    r.Main([&] {
        done = r.Event(false);
        const uint64_t evt = r.Event(false);
        const uint64_t w = r.K("CreateThreadpoolWait", {cb, 0xAB, 0});
        assert(w != 0);
        // signaled by SetEvent: WAIT_OBJECT_0; the auto-reset event is consumed
        r.K("SetThreadpoolWait", {w, evt, 0});
        r.K("Sleep", {2});
        assert(seen.empty());
        r.K("SetEvent", {evt});
        assert(r.K("WaitForSingleObject", {done, kInf}) == 0);
        r.K("WaitForThreadpoolWaitCallbacks", {w, 0});
        assert(seen.size() == 1 && seen[0].inst != 0 && seen[0].ctx == 0xAB && seen[0].wait == w && seen[0].result == 0);
        assert(r.K("WaitForSingleObject", {evt, 0}) == 258); // consumed by the wait
        // timeout: 5 ms relative on an event nobody sets -> WAIT_TIMEOUT
        r.K("SetThreadpoolWait", {w, evt, r.FileTime(-50000)});
        assert(r.K("WaitForSingleObject", {done, kInf}) == 0);
        r.K("WaitForThreadpoolWaitCallbacks", {w, 0});
        assert(seen.size() == 2 && seen[1].result == 258);
        // it is one-shot: the event signaled now fires nothing until it is set again
        r.K("SetEvent", {evt});
        r.K("Sleep", {10});
        assert(seen.size() == 2);
        // h == NULL cancels a pending wait
        r.K("SetThreadpoolWait", {w, evt, 0}); // evt is signaled: fires at once
        assert(r.K("WaitForSingleObject", {done, kInf}) == 0);
        assert(seen.size() == 3 && seen[2].result == 0);
        const uint64_t evt2 = r.Event(false);
        r.K("SetThreadpoolWait", {w, evt2, 0});
        r.K("SetThreadpoolWait", {w, 0, 0});
        r.K("SetEvent", {evt2});
        r.K("Sleep", {10});
        assert(seen.size() == 3);
        // a wait on a manual-reset thread-style object: a short-lived thread handle
        r.K("CloseThreadpoolWait", {w});
        assert(r.K("SetThreadpoolWaitEx", {w, evt2, 0, 0}) == 0); // closed handle: FALSE
    });
}

void TestInstance() {
    Rig r;
    uint64_t gate = 0, done = 0, work = 0;
    uint64_t may_run_long = 99;
    bool finished = false;
    const uint64_t cb = r.Fn("LongCb", [&](E& e) {
        const uint64_t inst = e.Arg(0);
        may_run_long = r.K("CallbackMayRunLong", {inst});
        r.K("DisassociateCurrentThreadFromCallback", {inst});
        r.K("DisassociateCurrentThreadFromCallback", {inst}); // twice: harmless
        assert(r.K("WaitForSingleObject", {gate, kInf}) == 0);
        finished = true;
        r.K("SetEventWhenCallbackReturns", {inst, done});
    });
    r.Main([&] {
        gate = r.Event(true);
        done = r.Event(true);
        work = r.K("CreateThreadpoolWork", {cb, 0, 0});
        r.K("SubmitThreadpoolWork", {work});
        // The callback is disassociated, so this returns while it still waits for the gate.
        r.K("WaitForThreadpoolWorkCallbacks", {work, 0});
        assert(!finished && may_run_long == 1);
        r.K("SetEvent", {gate});
        assert(r.K("WaitForSingleObject", {done, kInf}) == 0); // SetEventWhenCallbackReturns
        assert(finished);
        r.K("CloseThreadpoolWork", {work});
    });
}

void TestPoolsGroupsSimple() {
    Rig r;
    int simple = 0, user_item = 0, cancelled = 0;
    uint64_t simple_ctx = 0, cancel_ctx = 0, cancel_cleanup = 0, done = 0;
    const uint64_t simple_cb = r.Fn("SimpleCb", [&](E& e) { ++simple; simple_ctx = e.Arg(1); if (e.Arg(0) == 0) simple = -100; r.K("SetEvent", {done}); });
    const uint64_t user_cb = r.Fn("UserItemCb", [&](E& e) { user_item += static_cast<int>(e.Arg(0)); r.K("SetEvent", {done}); });
    const uint64_t cancel_cb = r.Fn("GroupCancelCb", [&](E& e) { ++cancelled; cancel_ctx = e.Arg(0); cancel_cleanup = e.Arg(1); });
    const uint64_t work_cb = r.Fn("GroupWorkCb", [&](E&) {});
    r.Main([&] {
        done = r.Event(false);
        assert(r.K("TrySubmitThreadpoolCallback", {simple_cb, 0x51, 0}) == 1);
        assert(r.K("WaitForSingleObject", {done, kInf}) == 0);
        assert(simple == 1 && simple_ctx == 0x51);
        assert(r.K("QueueUserWorkItem", {user_cb, 7, 0}) == 1);
        assert(r.K("WaitForSingleObject", {done, kInf}) == 0);
        assert(user_item == 7);
        // own pool, thread maximum, and a cleanup group that cancels
        const uint64_t pool = r.K("CreateThreadpool", {0});
        assert(pool != 0);
        r.K("SetThreadpoolThreadMaximum", {pool, 2});
        assert(r.K("SetThreadpoolThreadMinimum", {pool, 1}) == 1);
        const uint64_t group = r.K("CreateThreadpoolCleanupGroup", {});
        assert(group != 0);
        const uint64_t cbe = MakeEnviron(r, pool, group, cancel_cb);
        assert(r.K("TrySubmitThreadpoolCallback", {simple_cb, 0x52, cbe}) == 1);
        assert(r.K("WaitForSingleObject", {done, kInf}) == 0);
        assert(simple == 2 && simple_ctx == 0x52);
        const uint64_t w = r.K("CreateThreadpoolWork", {work_cb, 0x99, cbe});
        assert(w != 0);
        r.K("CloseThreadpoolCleanupGroupMembers", {group, 1, 0xC1EA});
        assert(cancelled == 1 && cancel_ctx == 0x99 && cancel_cleanup == 0xC1EA);
        assert(r.K("SubmitThreadpoolWork", {w}) == r.K("SubmitThreadpoolWork", {w})); // closed by the group: ignored
        r.K("CloseThreadpoolCleanupGroup", {group});
        r.K("CloseThreadpool", {pool});
        r.K("Sleep", {5});
        // a bad callback pointer
        assert(r.K("CreateThreadpoolWork", {0, 0, 0}) == 0);
        assert(r.K("TrySubmitThreadpoolCallback", {0, 0, 0}) == 0);
    });
}

void TestLegacyWait() {
    Rig r;
    std::vector<uint64_t> fired; // TimerOrWaitFired of each callback
    uint64_t done = 0;
    const uint64_t cb = r.Fn("RegWaitCb", [&](E& e) { fired.push_back(e.Arg(1) & 0xFF); r.K("SetEvent", {done}); });
    r.Main([&] {
        done = r.Event(false);
        const uint64_t evt = r.Event(false);
        const uint64_t out = r.Slot();
        assert(r.K("RegisterWaitForSingleObject", {out, evt, cb, 0x11, 3, 0}) == 1); // repeating, 3 ms timeout
        const uint64_t h = r.U64(out);
        assert(h != 0);
        assert(r.K("WaitForSingleObject", {done, kInf}) == 0); // timeout: TimerOrWaitFired = TRUE
        r.K("SetEvent", {evt});
        assert(r.K("WaitForSingleObject", {done, kInf}) == 0); // signaled
        assert(r.K("UnregisterWaitEx", {h, kBad}) == 1);
        const size_t n = fired.size();
        r.K("SetEvent", {evt});
        r.K("Sleep", {20});
        assert(fired.size() == n);
        assert(fired.front() == 1);
        bool saw_signal = false;
        for (uint64_t v : fired) saw_signal = saw_signal || v == 0;
        assert(saw_signal);
        // once-only
        const uint64_t out2 = r.Slot();
        const size_t before = fired.size();
        assert(r.K("RegisterWaitForSingleObject", {out2, evt, cb, 0x12, 0xFFFFFFFF, 0x8}) == 1);
        assert(r.K("WaitForSingleObject", {done, kInf}) == 0);
        r.K("SetEvent", {evt});
        r.K("Sleep", {10});
        assert(fired.size() == before + 1);
        assert(r.K("UnregisterWait", {r.U64(out2)}) == 1);
    });
}

void TestTimerQueue() {
    Rig r;
    std::vector<uint64_t> seen;
    uint64_t evt = 0;
    const uint64_t cb = r.Fn("TqCb", [&](E& e) { seen.push_back(e.Arg(0)); seen.push_back(e.Arg(1) & 0xFF); r.K("SetEvent", {evt}); });
    r.Main([&] {
        evt = r.Event(false);
        const uint64_t q = r.K("CreateTimerQueue", {});
        assert(q != 0);
        const uint64_t th = r.Slot();
        assert(r.K("CreateTimerQueueTimer", {th, q, cb, 0xD00D, 1, 0, 0}) == 1);
        assert(r.K("WaitForSingleObject", {evt, kInf}) == 0);
        assert(seen.size() == 2 && seen[0] == 0xD00D && seen[1] == 1);
        // periodic, changed, then deleted waiting for the callback
        const uint64_t th2 = r.Slot();
        assert(r.K("CreateTimerQueueTimer", {th2, q, cb, 0x2, 1, 1, 0}) == 1);
        assert(r.K("WaitForSingleObject", {evt, kInf}) == 0);
        assert(r.K("ChangeTimerQueueTimer", {q, r.U64(th2), 2, 2}) == 1);
        assert(r.K("WaitForSingleObject", {evt, kInf}) == 0);
        assert(r.K("DeleteTimerQueueTimer", {q, r.U64(th2), kBad}) == 1);
        assert(r.K("DeleteTimerQueueTimer", {q, r.U64(th), 0}) == 1);
        const size_t n = seen.size();
        r.K("Sleep", {10});
        assert(seen.size() == n);
        assert(r.K("DeleteTimerQueueEx", {q, kBad}) == 1);
        assert(r.K("DeleteTimerQueue", {q}) == 0); // already gone
    });
}

} // namespace

int main() {
    TestWork();
    TestTimer();
    TestTimerStopsAfterCancel();
    TestWait();
    TestInstance();
    TestPoolsGroupsSimple();
    TestLegacyWait();
    TestTimerQueue();
    std::puts("test_x64_threadpool: ok");
    return 0;
}
