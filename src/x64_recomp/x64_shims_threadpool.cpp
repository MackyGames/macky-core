#include "macky/x64_recomp/x64_shims_threadpool.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <algorithm>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace macky {
namespace {

using R = X64CpuState;
using E = X64HybridExecutor;

constexpr uint32_t kErrorInvalidHandle = 6, kErrorNotEnoughMemory = 8, kErrorInvalidParameter = 87, kErrorIoPending = 997;
constexpr uint64_t kTebLastError = 0x68;
constexpr uint32_t kWaitTimeout = 258;
constexpr uint32_t kWtExecuteOnlyOnce = 0x8;
constexpr uint64_t kInvalidHandleValue = ~0ull;

constexpr const char* kWorkerImport = "MackyThreadpoolWorker";
constexpr const char* kDispatcherImport = "MackyThreadpoolDispatcher";

void SetLastError(E& e, uint32_t code) { e.WriteU32(e.Teb() + kTebLastError, code); }
uint64_t Ret(X64CpuState& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; return v; }

struct Pool;
struct Group;

struct Obj {
    enum Kind { Work, Timer, Wait, Simple } kind = Work;
    uint64_t handle = 0;          // guest-visible pointer (0 for a fire-and-forget Simple)
    std::shared_ptr<Pool> pool;
    std::shared_ptr<Group> group;
    uint64_t cb = 0, ctx = 0;
    uint64_t group_cancel_cb = 0; // TP_CALLBACK_ENVIRON.CleanupGroupCancelCallback
    int queued = 0;               // callbacks in the pool queue
    int running = 0;              // callbacks executing and still associated with their thread
    bool closed = false;          // CloseThreadpoolX / UnregisterWait ran: the handle is invalid, freed once idle
    bool freed = false;
    bool legacy = false;          // QueueUserWorkItem / RegisterWaitForSingleObject: the older callback signatures
    uint64_t completion = 0;      // UnregisterWaitEx event, signaled when the last callback ends
    // Timer
    bool active = false;          // armed (timer: due; wait: waiting)
    uint64_t due_us = 0;          // VirtualNow() units: timer due time / wait deadline
    uint32_t period_ms = 0;
    // Wait
    uint64_t wait_handle = 0;
    bool wait_infinite = true;
    uint32_t timeout_ms = 0;      // legacy repeating waits re-arm with it
    bool repeat = false;
};

struct Item {
    std::shared_ptr<Obj> obj;
    uint32_t result = 0; // wait: WAIT_OBJECT_0 / WAIT_ABANDONED_0 / WAIT_TIMEOUT
};

struct Pool {
    uint64_t handle = 0;      // 0 = the process default pool
    uint32_t max = 500, min = 0;
    std::deque<Item> queue;
    int workers = 0;          // guest threads alive for this pool
    int idle = 0;             // of them, blocked waiting for an item
    bool closing = false;
    uint32_t Cap() const { return std::min<uint32_t>(std::max<uint32_t>(max, 1), kThreadpoolMaxWorkersPerPool); }
};

struct Group {
    uint64_t handle = 0;
    std::vector<std::shared_ptr<Obj>> members;
};

struct Instance {
    std::shared_ptr<Obj> obj;
    bool disassociated = false;
    uint64_t set_event = 0;
};

struct State {
    X64ThreadpoolHooks hooks;
    std::unordered_map<uint64_t, std::shared_ptr<Pool>> pools; // by handle (default pool under 0)
    std::unordered_map<uint64_t, std::shared_ptr<Obj>> objs;   // live (not closed) work / timer / wait objects by handle
    std::unordered_map<uint64_t, std::shared_ptr<Group>> groups;
    std::unordered_map<uint64_t, Instance> instances;          // PTP_CALLBACK_INSTANCE (guest heap block) -> callback in flight
    std::vector<std::shared_ptr<Obj>> timed;                   // timers and waits the dispatcher looks after
    bool dispatcher_alive = false;
    bool dirty = false;                                        // a timer / wait changed: the dispatcher looks again
    State() { auto p = std::make_shared<Pool>(); pools[0] = p; }
};

struct Fire {
    std::shared_ptr<Obj> obj;
    uint32_t result = 0;
};

std::shared_ptr<Pool> FindPool(State& st, uint64_t h) {
    auto it = st.pools.find(h);
    return it == st.pools.end() ? nullptr : it->second;
}

std::shared_ptr<Obj> FindObj(State& st, uint64_t h, Obj::Kind kind) {
    auto it = st.objs.find(h);
    return it == st.objs.end() || it->second->kind != kind ? nullptr : it->second;
}

// The last reference-ish step of an object: freed once closed and nothing of it is queued or running.
void Release(E& e, State& st, const std::shared_ptr<Obj>& o) {
    if (!o->closed || o->queued != 0 || o->running != 0 || o->freed) return;
    o->freed = true;
    if (o->handle) e.HeapFree(o->handle);
    if (o->group) {
        auto& m = o->group->members;
        m.erase(std::remove(m.begin(), m.end(), o), m.end());
    }
    (void)st;
}

void Retire(E& e, State& st, const std::shared_ptr<Obj>& o) {
    o->closed = true;
    o->active = false;
    st.objs.erase(o->handle);
    st.dirty = true;
    Release(e, st, o);
}

bool SpawnWorker(E& e, State& st, const std::shared_ptr<Pool>& pool) {
    (void)st;
    X64Thread* t = e.CreateGuestThread(e.AddImportTrampoline("kernel32.dll", kWorkerImport), pool->handle, {});
    if (!t) return false;
    ++pool->workers;
    return true;
}

// Puts one callback of `o` on its pool's queue, making a worker when every existing one is busy.
bool Enqueue(E& e, State& st, const std::shared_ptr<Obj>& o, uint32_t result) {
    const auto& pool = o->pool;
    pool->queue.push_back({o, result});
    ++o->queued;
    if (static_cast<int>(pool->queue.size()) > pool->idle && static_cast<uint32_t>(pool->workers) < pool->Cap()) SpawnWorker(e, st, pool);
    return pool->workers > 0;
}

void EnsureDispatcher(E& e, State& st) {
    st.dirty = true;
    if (st.dispatcher_alive) return;
    if (e.CreateGuestThread(e.AddImportTrampoline("kernel32.dll", kDispatcherImport), 0, {})) st.dispatcher_alive = true;
}

// FILETIME at `p` -> a VirtualNow() deadline. Negative: relative, 100 ns units; zero: now; positive: absolute FILETIME.
uint64_t DeadlineFromFileTime(E& e, int64_t ft) {
    const uint64_t now = e.VirtualNow();
    if (ft == 0) return now;
    if (ft < 0) return now + (static_cast<uint64_t>(-(ft + 1)) + 1) / 10;
    const uint64_t cur = e.SystemFileTime();
    return static_cast<uint64_t>(ft) <= cur ? now : now + (static_cast<uint64_t>(ft) - cur) / 10;
}

// TP_CALLBACK_ENVIRON (x64): +0 Version, +8 Pool, +0x10 CleanupGroup, +0x18 CleanupGroupCancelCallback.
bool ReadEnviron(E& e, State& st, uint64_t cbe, std::shared_ptr<Pool>& pool, std::shared_ptr<Group>& group, uint64_t& cancel_cb) {
    pool = st.pools[0];
    group = nullptr;
    cancel_cb = 0;
    if (!cbe) return true;
    uint64_t p = 0, g = 0, c = 0;
    if (!e.ReadU64(cbe + 8, p) || !e.ReadU64(cbe + 0x10, g) || !e.ReadU64(cbe + 0x18, c)) return false;
    if (p) {
        auto it = st.pools.find(p);
        if (it == st.pools.end()) return false;
        pool = it->second;
    }
    if (g) {
        auto it = st.groups.find(g);
        if (it != st.groups.end()) group = it->second;
    }
    cancel_cb = c;
    return true;
}

std::shared_ptr<Obj> MakeObj(E& e, State& st, Obj::Kind kind, uint64_t cb, uint64_t ctx, uint64_t cbe, bool with_handle) {
    std::shared_ptr<Pool> pool;
    std::shared_ptr<Group> group;
    uint64_t cancel_cb = 0;
    if (!ReadEnviron(e, st, cbe, pool, group, cancel_cb) || pool->closing) { SetLastError(e, kErrorInvalidParameter); return nullptr; }
    auto o = std::make_shared<Obj>();
    o->kind = kind;
    o->cb = cb;
    o->ctx = ctx;
    o->pool = pool;
    o->group = group;
    o->group_cancel_cb = cancel_cb;
    if (with_handle) {
        o->handle = e.HeapAlloc(16, true); // an opaque guest pointer, as the heap block Windows hands out
        if (!o->handle) { SetLastError(e, kErrorNotEnoughMemory); return nullptr; }
        st.objs[o->handle] = o;
    }
    if (group) group->members.push_back(o);
    return o;
}

// Runs one queued callback on the current (worker) guest thread. False: the guest call stopped, the thread must end.
bool RunItem(E& e, State& st, const Item& item) {
    const std::shared_ptr<Obj>& o = item.obj;
    --o->queued;
    ++o->running;
    const uint64_t inst = e.HeapAlloc(16, true);
    st.instances[inst] = Instance{o, false, 0};
    switch (o->kind) {
        case Obj::Work:
        case Obj::Timer:
            e.CallGuest(o->cb, {inst, o->ctx, o->handle});
            break;
        case Obj::Wait:
            if (o->legacy) e.CallGuest(o->cb, {o->ctx, item.result == kWaitTimeout ? 1u : 0u}); // WAITORTIMERCALLBACK
            else e.CallGuest(o->cb, {inst, o->ctx, o->handle, item.result});                    // PTP_WAIT_CALLBACK
            break;
        case Obj::Simple:
            if (o->legacy) e.CallGuest(o->cb, {o->ctx});       // LPTHREAD_START_ROUTINE (QueueUserWorkItem)
            else e.CallGuest(o->cb, {inst, o->ctx});           // PTP_SIMPLE_CALLBACK
            break;
    }
    const bool failed = e.GuestCallFailed();
    Instance in = st.instances[inst];
    st.instances.erase(inst);
    e.HeapFree(inst);
    if (!in.disassociated) --o->running;
    if (in.set_event && st.hooks.set_event) st.hooks.set_event(in.set_event);
    if (o->running == 0 && o->queued == 0 && o->completion) {
        if (st.hooks.set_event) st.hooks.set_event(o->completion);
        o->completion = 0;
    }
    Release(e, st, o);
    return !failed;
}

// Waits (blocking, token released) until every callback of `o` that is queued or running has ended.
void WaitIdle(E& e, const std::shared_ptr<Obj>& o, const char* what) {
    if (o->queued == 0 && o->running == 0) return;
    e.BlockCurrentThread([o] { return o->queued == 0 && o->running == 0; }, true, 0, what);
}

void CancelQueued(const std::shared_ptr<Obj>& o) {
    auto& q = o->pool->queue;
    const size_t before = q.size();
    q.erase(std::remove_if(q.begin(), q.end(), [&](const Item& it) { return it.obj == o; }), q.end());
    o->queued -= static_cast<int>(before - q.size());
}

} // namespace

void RegisterX64ThreadpoolShims(X64HybridExecutor& ex, X64ThreadpoolHooks hooks) {
    auto st = std::make_shared<State>();
    st->hooks = std::move(hooks);
    auto reg = [&](const char* name, X64HybridExecutor::ImportHandler h) { ex.RegisterImport(name, std::move(h)); };

    // ---- worker: the start routine of every pool thread ----
    reg(kWorkerImport, [st](X64CpuState& cpu, E& e) {
        Ret(cpu, 0);
        auto pit = st->pools.find(e.Arg(0));
        if (pit == st->pools.end()) return true;
        const std::shared_ptr<Pool> pool = pit->second;
        bool ok = true;
        for (;;) {
            Item got;
            bool have = false;
            ++pool->idle;
            const auto r = e.BlockCurrentThread(
                [&] {
                    if (!pool->queue.empty()) {
                        got = std::move(pool->queue.front());
                        pool->queue.pop_front();
                        have = true;
                        --pool->idle;
                        return true;
                    }
                    if (pool->closing) { --pool->idle; return true; }
                    return false;
                },
                true, 0, "threadpool worker");
            if (r != E::WaitResult::Ready) { --pool->idle; break; } // every thread waits forever: leave, the next Submit makes another
            if (!have) break;                                       // the pool is closing and its queue is empty
            if (!RunItem(e, *st, got)) { ok = false; break; }
        }
        --pool->workers;
        if (pool->closing && pool->workers == 0 && pool->handle) {
            st->pools.erase(pool->handle);
            e.HeapFree(pool->handle);
        }
        return ok;
    });

    // ---- dispatcher: timers and waits of every pool ----
    reg(kDispatcherImport, [st](X64CpuState& cpu, E& e) {
        Ret(cpu, 0);
        State& s = *st;
        std::vector<Fire> fired;
        // Takes every armed wait whose object is signaled now (the acquire's side effect included).
        auto poll_waits = [&s, &e, &fired]() {
            const uint32_t tid = e.CurrentThreadId();
            for (auto& o : s.timed) {
                if (o->kind != Obj::Wait || !o->active || o->closed || !s.hooks.try_acquire) continue;
                const int32_t status = s.hooks.try_acquire(o->wait_handle, tid);
                if (status < 0) continue;
                o->active = o->repeat;
                if (o->repeat) o->due_us = e.VirtualNow() + (o->wait_infinite ? 0 : std::max<uint64_t>(uint64_t{o->timeout_ms} * 1000, 1));
                fired.push_back({o, static_cast<uint32_t>(status)});
            }
            return !fired.empty();
        };
        bool ok = true;
        for (;;) {
            // Closed objects leave the list.
            s.timed.erase(std::remove_if(s.timed.begin(), s.timed.end(), [](const std::shared_ptr<Obj>& o) { return o->closed; }), s.timed.end());
            poll_waits();
            const uint64_t now = e.VirtualNow();
            for (auto& o : s.timed) {
                if (!o->active) continue;
                if (o->kind == Obj::Timer && o->due_us <= now) {
                    // A one-shot disarms; a periodic one is due again one period after its previous due time, never in the past.
                    if (o->period_ms) o->due_us = std::max(o->due_us + uint64_t{o->period_ms} * 1000, now + 1);
                    else o->active = false;
                    fired.push_back({o, 0});
                } else if (o->kind == Obj::Wait && !o->wait_infinite && o->due_us <= now) {
                    o->active = o->repeat;
                    if (o->repeat) o->due_us = now + std::max<uint64_t>(uint64_t{o->timeout_ms} * 1000, 1);
                    fired.push_back({o, kWaitTimeout});
                }
            }
            for (auto& f : fired) Enqueue(e, s, f.obj, f.result);
            fired.clear();
            bool have = false;
            uint64_t next = 0;
            for (auto& o : s.timed) {
                if (!o->active || (o->kind == Obj::Wait && o->wait_infinite)) continue;
                if (!have || o->due_us < next) { next = o->due_us; have = true; }
            }
            const uint64_t after = e.VirtualNow();
            const auto r = e.BlockCurrentThread(
                [&] {
                    if (s.dirty) { s.dirty = false; return true; }
                    return poll_waits();
                },
                !have, have ? (next > after ? next - after : 1) : 0, "threadpool dispatcher");
            if (r == E::WaitResult::Deadlock) break; // nothing can ever fire: leave, the next Set call makes a new one
        }
        s.dispatcher_alive = false;
        return ok;
    });

    // ---- pools ----
    reg("CreateThreadpool", [st](X64CpuState& cpu, E& e) {
        auto p = std::make_shared<Pool>();
        p->handle = e.HeapAlloc(16, true);
        if (!p->handle) { SetLastError(e, kErrorNotEnoughMemory); Ret(cpu, 0); return true; }
        st->pools[p->handle] = p;
        Ret(cpu, p->handle);
        return true;
    });
    reg("CloseThreadpool", [st](X64CpuState&, E& e) {
        auto p = e.Arg(0) ? FindPool(*st, e.Arg(0)) : nullptr;
        if (!p) return true;
        p->closing = true;
        st->dirty = true;
        if (p->workers == 0) { st->pools.erase(p->handle); e.HeapFree(p->handle); }
        return true;
    });
    reg("SetThreadpoolThreadMaximum", [st](X64CpuState&, E& e) {
        if (auto p = FindPool(*st, e.Arg(0))) p->max = static_cast<uint32_t>(e.Arg(1));
        return true;
    });
    reg("SetThreadpoolThreadMinimum", [st](X64CpuState& cpu, E& e) {
        auto p = FindPool(*st, e.Arg(0));
        if (!p) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        p->min = static_cast<uint32_t>(e.Arg(1)); // recorded: workers are made on demand
        Ret(cpu, 1);
        return true;
    });

    // ---- cleanup groups ----
    reg("CreateThreadpoolCleanupGroup", [st](X64CpuState& cpu, E& e) {
        auto g = std::make_shared<Group>();
        g->handle = e.HeapAlloc(16, true);
        if (!g->handle) { SetLastError(e, kErrorNotEnoughMemory); Ret(cpu, 0); return true; }
        st->groups[g->handle] = g;
        Ret(cpu, g->handle);
        return true;
    });
    reg("CloseThreadpoolCleanupGroup", [st](X64CpuState&, E& e) {
        auto it = st->groups.find(e.Arg(0));
        if (it == st->groups.end()) return true;
        for (auto& m : it->second->members) m->group = nullptr;
        e.HeapFree(it->second->handle);
        st->groups.erase(it);
        return true;
    });
    // void CloseThreadpoolCleanupGroupMembers(ptpcg, BOOL fCancelPendingCallbacks, PVOID pvCleanupContext): every member not
    // closed yet is released: its timer / wait disarmed, queued callbacks cancelled (fCancel) or run, running ones waited for;
    // with fCancel the group's CleanupGroupCancelCallback(ObjectContext, CleanupContext) is called for it.
    reg("CloseThreadpoolCleanupGroupMembers", [st](X64CpuState&, E& e) {
        auto it = st->groups.find(e.Arg(0));
        if (it == st->groups.end()) return true;
        const bool cancel = (e.Arg(1) & 0xFFFFFFFFull) != 0;
        const uint64_t cleanup_ctx = e.Arg(2);
        const auto members = it->second->members; // Release edits the list
        for (const auto& o : members) {
            if (o->closed) continue;
            o->active = false;
            if (cancel) CancelQueued(o);
            WaitIdle(e, o, "CloseThreadpoolCleanupGroupMembers");
            if (cancel && o->group_cancel_cb) {
                e.CallGuest(o->group_cancel_cb, {o->ctx, cleanup_ctx});
                if (e.GuestCallFailed()) return false;
            }
            Retire(e, *st, o);
        }
        return true;
    });

    // ---- work ----
    reg("CreateThreadpoolWork", [st](X64CpuState& cpu, E& e) {
        if (!e.Arg(0)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        auto o = MakeObj(e, *st, Obj::Work, e.Arg(0), e.Arg(1), e.Arg(2), true);
        Ret(cpu, o ? o->handle : 0);
        return true;
    });
    reg("SubmitThreadpoolWork", [st](X64CpuState&, E& e) {
        if (auto o = FindObj(*st, e.Arg(0), Obj::Work)) Enqueue(e, *st, o, 0);
        return true;
    });
    reg("WaitForThreadpoolWorkCallbacks", [st](X64CpuState&, E& e) {
        if (auto o = FindObj(*st, e.Arg(0), Obj::Work)) {
            if ((e.Arg(1) & 0xFFFFFFFFull) != 0) CancelQueued(o);
            WaitIdle(e, o, "WaitForThreadpoolWorkCallbacks");
        }
        return true;
    });
    reg("CloseThreadpoolWork", [st](X64CpuState&, E& e) {
        if (auto o = FindObj(*st, e.Arg(0), Obj::Work)) Retire(e, *st, o);
        return true;
    });

    // ---- timers ----
    reg("CreateThreadpoolTimer", [st](X64CpuState& cpu, E& e) {
        if (!e.Arg(0)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        auto o = MakeObj(e, *st, Obj::Timer, e.Arg(0), e.Arg(1), e.Arg(2), true);
        if (o) st->timed.push_back(o);
        Ret(cpu, o ? o->handle : 0);
        return true;
    });
    // void SetThreadpoolTimer(PTP_TIMER, PFILETIME pftDueTime, DWORD msPeriod, DWORD msWindowLength): NULL due time cancels
    // (callbacks already queued still run); negative = relative 100 ns, positive = absolute FILETIME, 0 = now; period 0 = one-shot.
    auto set_timer = [st](E& e, uint64_t h, uint64_t pft, uint32_t period) -> bool {
        auto o = FindObj(*st, h, Obj::Timer);
        if (!o) return false;
        if (!pft) {
            o->active = false;
            st->dirty = true;
            return true;
        }
        uint64_t raw = 0;
        if (!e.ReadU64(pft, raw)) return false;
        o->due_us = DeadlineFromFileTime(e, static_cast<int64_t>(raw));
        o->period_ms = period;
        o->active = true;
        EnsureDispatcher(e, *st);
        return true;
    };
    reg("SetThreadpoolTimer", [set_timer](X64CpuState&, E& e) {
        set_timer(e, e.Arg(0), e.Arg(1), static_cast<uint32_t>(e.Arg(2)));
        return true;
    });
    // BOOL SetThreadpoolTimerEx(PTP_TIMER, PFILETIME, DWORD msPeriod, DWORD msWindowLength)
    reg("SetThreadpoolTimerEx", [set_timer](X64CpuState& cpu, E& e) {
        const bool ok = set_timer(e, e.Arg(0), e.Arg(1), static_cast<uint32_t>(e.Arg(2)));
        if (!ok) SetLastError(e, kErrorInvalidParameter);
        Ret(cpu, ok ? 1 : 0);
        return true;
    });
    reg("IsThreadpoolTimerSet", [st](X64CpuState& cpu, E& e) {
        auto o = FindObj(*st, e.Arg(0), Obj::Timer);
        Ret(cpu, o && o->active ? 1 : 0);
        return true;
    });
    reg("WaitForThreadpoolTimerCallbacks", [st](X64CpuState&, E& e) {
        if (auto o = FindObj(*st, e.Arg(0), Obj::Timer)) {
            if ((e.Arg(1) & 0xFFFFFFFFull) != 0) CancelQueued(o);
            WaitIdle(e, o, "WaitForThreadpoolTimerCallbacks");
        }
        return true;
    });
    reg("CloseThreadpoolTimer", [st](X64CpuState&, E& e) {
        if (auto o = FindObj(*st, e.Arg(0), Obj::Timer)) Retire(e, *st, o);
        return true;
    });

    // ---- waits ----
    reg("CreateThreadpoolWait", [st](X64CpuState& cpu, E& e) {
        if (!e.Arg(0)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        auto o = MakeObj(e, *st, Obj::Wait, e.Arg(0), e.Arg(1), e.Arg(2), true);
        if (o) st->timed.push_back(o);
        Ret(cpu, o ? o->handle : 0);
        return true;
    });
    // void SetThreadpoolWait(PTP_WAIT, HANDLE h, PFILETIME pftTimeout): h NULL cancels; timeout NULL = infinite. The wait is
    // one-shot: after its callback it must be set again.
    auto set_wait = [st](E& e, uint64_t wh, uint64_t h, uint64_t pft) -> bool {
        auto o = FindObj(*st, wh, Obj::Wait);
        if (!o) return false;
        if (!h) {
            o->active = false;
            st->dirty = true;
            return true;
        }
        o->wait_handle = h;
        o->wait_infinite = pft == 0;
        o->repeat = false;
        if (pft) {
            uint64_t raw = 0;
            if (!e.ReadU64(pft, raw)) return false;
            o->due_us = DeadlineFromFileTime(e, static_cast<int64_t>(raw));
        }
        o->active = true;
        EnsureDispatcher(e, *st);
        return true;
    };
    reg("SetThreadpoolWait", [set_wait](X64CpuState&, E& e) {
        set_wait(e, e.Arg(0), e.Arg(1), e.Arg(2));
        return true;
    });
    // BOOL SetThreadpoolWaitEx(PTP_WAIT, HANDLE, PFILETIME, PVOID Reserved)
    reg("SetThreadpoolWaitEx", [set_wait](X64CpuState& cpu, E& e) {
        const bool ok = set_wait(e, e.Arg(0), e.Arg(1), e.Arg(2));
        if (!ok) SetLastError(e, kErrorInvalidParameter);
        Ret(cpu, ok ? 1 : 0);
        return true;
    });
    reg("WaitForThreadpoolWaitCallbacks", [st](X64CpuState&, E& e) {
        if (auto o = FindObj(*st, e.Arg(0), Obj::Wait)) {
            if ((e.Arg(1) & 0xFFFFFFFFull) != 0) CancelQueued(o);
            WaitIdle(e, o, "WaitForThreadpoolWaitCallbacks");
        }
        return true;
    });
    reg("CloseThreadpoolWait", [st](X64CpuState&, E& e) {
        if (auto o = FindObj(*st, e.Arg(0), Obj::Wait)) Retire(e, *st, o);
        return true;
    });

    // ---- simple callbacks ----
    // BOOL TrySubmitThreadpoolCallback(PTP_SIMPLE_CALLBACK, PVOID, PTP_CALLBACK_ENVIRON)
    reg("TrySubmitThreadpoolCallback", [st](X64CpuState& cpu, E& e) {
        if (!e.Arg(0)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        auto o = MakeObj(e, *st, Obj::Simple, e.Arg(0), e.Arg(1), e.Arg(2), false);
        if (!o) { Ret(cpu, 0); return true; }
        o->closed = true; // fire and forget: nothing refers to it but its queue entry
        const bool ok = Enqueue(e, *st, o, 0);
        if (!ok) SetLastError(e, kErrorNotEnoughMemory);
        Ret(cpu, ok ? 1 : 0);
        return true;
    });
    // BOOL QueueUserWorkItem(LPTHREAD_START_ROUTINE Function, PVOID Context, ULONG Flags): DWORD Function(PVOID)
    reg("QueueUserWorkItem", [st](X64CpuState& cpu, E& e) {
        if (!e.Arg(0)) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        auto o = MakeObj(e, *st, Obj::Simple, e.Arg(0), e.Arg(1), 0, false);
        if (!o) { Ret(cpu, 0); return true; }
        o->closed = true;
        o->legacy = true;
        const bool ok = Enqueue(e, *st, o, 0);
        if (!ok) SetLastError(e, kErrorNotEnoughMemory);
        Ret(cpu, ok ? 1 : 0);
        return true;
    });

    // ---- legacy waits ----
    // BOOL RegisterWaitForSingleObject(PHANDLE phNewWaitObject, HANDLE hObject, WAITORTIMERCALLBACK Callback, PVOID Context,
    //                                  ULONG dwMilliseconds, ULONG dwFlags): repeats until unregistered unless WT_EXECUTEONLYONCE.
    reg("RegisterWaitForSingleObject", [st](X64CpuState& cpu, E& e) {
        const uint64_t out = e.Arg(0), h = e.Arg(1), cb = e.Arg(2), ctx = e.Arg(3);
        const uint32_t ms = static_cast<uint32_t>(e.Arg(4)), flags = static_cast<uint32_t>(e.Arg(5));
        if (!out || !cb || !h) { SetLastError(e, kErrorInvalidParameter); Ret(cpu, 0); return true; }
        auto o = MakeObj(e, *st, Obj::Wait, cb, ctx, 0, true);
        if (!o) { Ret(cpu, 0); return true; }
        o->legacy = true;
        o->wait_handle = h;
        o->wait_infinite = ms == 0xFFFFFFFFu;
        o->timeout_ms = ms;
        o->due_us = e.VirtualNow() + (o->wait_infinite ? 0 : uint64_t{ms} * 1000);
        o->repeat = (flags & kWtExecuteOnlyOnce) == 0;
        o->active = true;
        if (!e.WriteU64(out, o->handle)) { Retire(e, *st, o); SetLastError(e, 998); Ret(cpu, 0); return true; }
        st->timed.push_back(o);
        EnsureDispatcher(e, *st);
        Ret(cpu, 1);
        return true;
    });
    // BOOL UnregisterWaitEx(HANDLE WaitHandle, HANDLE CompletionEvent): NULL event -> TRUE only when no callback is running
    // (else FALSE + ERROR_IO_PENDING); INVALID_HANDLE_VALUE -> waits for the callbacks, then TRUE; an event -> FALSE +
    // ERROR_IO_PENDING and it is signaled when the last callback ends (at once when none runs).
    auto unregister = [st](X64CpuState& cpu, E& e, uint64_t h, uint64_t evt) {
        auto o = FindObj(*st, h, Obj::Wait);
        if (!o || !o->legacy) { SetLastError(e, kErrorInvalidHandle); Ret(cpu, 0); return true; }
        o->active = false;
        CancelQueued(o);
        Retire(e, *st, o); // a callback in flight keeps the object alive until it ends
        if (o->running == 0) {
            if (evt && evt != kInvalidHandleValue && st->hooks.set_event) st->hooks.set_event(evt);
            Ret(cpu, 1);
            return true;
        }
        if (evt == kInvalidHandleValue) {
            WaitIdle(e, o, "UnregisterWaitEx");
            Ret(cpu, 1);
            return true;
        }
        if (evt) o->completion = evt;
        SetLastError(e, kErrorIoPending);
        Ret(cpu, 0);
        return true;
    };
    reg("UnregisterWait", [unregister](X64CpuState& cpu, E& e) { return unregister(cpu, e, e.Arg(0), 0); });
    reg("UnregisterWaitEx", [unregister](X64CpuState& cpu, E& e) { return unregister(cpu, e, e.Arg(0), e.Arg(1)); });

    // ---- callback instance ----
    // BOOL CallbackMayRunLong(PTP_CALLBACK_INSTANCE): TRUE when the pool has (or can make) another thread for the other callbacks.
    reg("CallbackMayRunLong", [st](X64CpuState& cpu, E& e) {
        auto it = st->instances.find(e.Arg(0));
        if (it == st->instances.end()) { Ret(cpu, 0); return true; }
        const auto& pool = it->second.obj->pool;
        const bool can = static_cast<uint32_t>(pool->workers) < pool->Cap() || pool->idle > 0;
        if (!pool->queue.empty() && static_cast<int>(pool->queue.size()) > pool->idle && static_cast<uint32_t>(pool->workers) < pool->Cap())
            SpawnWorker(e, *st, pool);
        Ret(cpu, can ? 1 : 0);
        return true;
    });
    // void DisassociateCurrentThreadFromCallback(PTP_CALLBACK_INSTANCE): the callback no longer counts for WaitForThreadpool*Callbacks
    // or the object's release, so it may wait for them itself.
    reg("DisassociateCurrentThreadFromCallback", [st](X64CpuState&, E& e) {
        auto it = st->instances.find(e.Arg(0));
        if (it == st->instances.end() || it->second.disassociated) return true;
        it->second.disassociated = true;
        --it->second.obj->running;
        return true;
    });
    reg("SetEventWhenCallbackReturns", [st](X64CpuState&, E& e) {
        auto it = st->instances.find(e.Arg(0));
        if (it != st->instances.end()) it->second.set_event = e.Arg(1);
        return true;
    });
}

} // namespace macky
