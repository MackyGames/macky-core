// Kernel synchronization objects for the cooperative guest scheduler: events, semaphores,
// mutexes and waits on them (and on thread handles).
//
// Guest threads are preempted every few thousand instructions, so these must really block:
// a wait that is not satisfied undoes the call (BlockAndRetryImport) and is retried when the
// thread runs again. Timeouts are measured on the executor's virtual clock.

#include <mutex>
#include "x86_shims_sync.hpp"

#include "macky/win32_vfs.hpp"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace macky {

namespace {

constexpr uint32_t kWaitObject0 = 0x00000000u;
constexpr uint32_t kWaitAbandoned0 = 0x00000080u;
constexpr uint32_t kWaitTimeout = 0x00000102u;
constexpr uint32_t kWaitIoCompletion = 0x000000C0u;
constexpr uint32_t kWaitFailed = 0xFFFFFFFFu;
constexpr uint32_t kInfinite = 0xFFFFFFFFu;
constexpr uint32_t kErrorAlreadyExists = 183u;
constexpr uint32_t kErrorFileNotFound = 2u;
constexpr uint32_t kErrorNotOwner = 288u;
constexpr uint32_t kErrorTooManyPosts = 298u;
constexpr uint32_t kStillActive = 259u;
// Sync handles live in their own range, apart from file (0x4xx) and thread (0x3xx) handles.
constexpr uint32_t kFirstSyncHandle = 0x00600000u;
// A blocked wait lets the clock move a little so timeouts expire even when every thread waits.

enum class Kind { Event, Semaphore, Mutex };

struct SyncObject {
    Kind kind = Kind::Event;
    bool manual_reset = false;
    bool signaled = false;
    int32_t count = 0;
    int32_t max_count = 0;
    uint32_t owner = 0;
    uint32_t recursion = 0;
};

struct SyncTable {
    std::unordered_map<uint32_t, SyncObject> objects;
    std::unordered_map<std::string, uint32_t> names;
    std::unordered_map<uint32_t, uint64_t> wait_deadline_us; // tid -> deadline of its pending wait
    uint32_t next_handle = kFirstSyncHandle;

    uint32_t Create(const SyncObject& obj, const std::string& name, bool& existed) {
        existed = false;
        if (!name.empty()) {
            auto it = names.find(name);
            if (it != names.end()) {
                existed = true;
                return it->second;
            }
        }
        const uint32_t h = next_handle;
        next_handle += 4u;
        objects[h] = obj;
        if (!name.empty()) names[name] = h;
        return h;
    }

    uint32_t Open(const std::string& name) const {
        auto it = names.find(name);
        return it == names.end() ? 0u : it->second;
    }
};

std::string ReadWide(X86HybridExecutor& exec, uint32_t va) {
    std::string out;
    for (uint32_t i = 0; va && i < 520; ++i) {
        uint16_t ch = 0;
        if (!exec.ReadGuestBytes(va + i * 2u, &ch, 2) || ch == 0) break;
        out.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
    }
    return out;
}

std::string ReadName(X86HybridExecutor& exec, uint32_t va, bool wide) {
    if (!va) return {};
    return wide ? ReadWide(exec, va) : exec.ReadGuestCString(va, 260);
}

// Whether a wait on `h` by thread `tid` is satisfied right now. Unknown handles (files,
// pseudo handles) count as signaled, as before this table existed.
bool Ready(X86HybridExecutor& exec, SyncTable& t, uint32_t h, uint32_t tid) {
    auto it = t.objects.find(h);
    if (it == t.objects.end()) {
        const int th = exec.ThreadHandleState(h);
        return th != 0; // running thread: not signaled; finished or unknown: signaled
    }
    const SyncObject& o = it->second;
    switch (o.kind) {
        case Kind::Event: return o.signaled;
        case Kind::Semaphore: return o.count > 0;
        case Kind::Mutex: return o.owner == 0 || o.owner == tid;
    }
    return true;
}

// Applies the side effect of a satisfied wait.
void Consume(SyncTable& t, uint32_t h, uint32_t tid) {
    auto it = t.objects.find(h);
    if (it == t.objects.end()) return;
    SyncObject& o = it->second;
    switch (o.kind) {
        case Kind::Event: if (!o.manual_reset) o.signaled = false; break;
        case Kind::Semaphore: --o.count; break;
        case Kind::Mutex: o.owner = tid; ++o.recursion; break;
    }
}

// Shared tail of every wait: block (and retry later), time out, or report the result.
// Returns true when the call finished (cpu.regs[0] holds the result).
bool FinishOrBlock(HybridCpuState& cpu, X86HybridExecutor& exec, SyncTable& t, bool satisfied, uint32_t result,
                   uint32_t timeout_ms) {
    const uint32_t tid = exec.CurrentThreadId();
    if (satisfied) {
        t.wait_deadline_us.erase(tid);
        cpu.regs[0] = result;
        return true;
    }
    if (timeout_ms == 0) {
        t.wait_deadline_us.erase(tid);
        cpu.regs[0] = kWaitTimeout;
        return true;
    }
    const uint64_t now = exec.VirtualMicros();
    auto dl = t.wait_deadline_us.find(tid);
    if (dl == t.wait_deadline_us.end()) {
        const uint64_t deadline = (timeout_ms == kInfinite) ? UINT64_MAX : now + static_cast<uint64_t>(timeout_ms) * 1000u;
        dl = t.wait_deadline_us.emplace(tid, deadline).first;
    }
    if (now >= dl->second) {
        t.wait_deadline_us.erase(dl);
        cpu.regs[0] = kWaitTimeout;
        return true;
    }
    exec.BlockAndRetryImport(dl->second); // the clock reaches the deadline when everyone idles
    return true;
}

// Alertable wait with a user APC pending: the wait ends at once, the APCs run in this
// thread and the call returns WAIT_IO_COMPLETION. False when there is nothing to deliver.
bool TryDeliverApcs(HybridCpuState& cpu, X86HybridExecutor& exec, SyncTable& t) {
    if (!exec.HasPendingApc()) return false;
    t.wait_deadline_us.erase(exec.CurrentThreadId());
    exec.DeliverPendingApcs();
    cpu.regs[0] = kWaitIoCompletion;
    return true;
}

bool WaitSingle(HybridCpuState& cpu, X86HybridExecutor& exec, SyncTable& t, uint32_t h, uint32_t ms) {
    const uint32_t tid = exec.CurrentThreadId();
    const bool ready = Ready(exec, t, h, tid);
    if (ready) Consume(t, h, tid);
    return FinishOrBlock(cpu, exec, t, ready, kWaitObject0, ms);
}

bool WaitMultiple(HybridCpuState& cpu, X86HybridExecutor& exec, SyncTable& t, uint32_t count, uint32_t handles_va,
                  uint32_t wait_all, uint32_t ms) {
    if (count == 0 || count > 64 || !handles_va) {
        cpu.regs[0] = kWaitFailed;
        return true;
    }
    std::vector<uint32_t> hs(count, 0);
    exec.ReadGuestBytes(handles_va, hs.data(), count * 4u);
    const uint32_t tid = exec.CurrentThreadId();
    if (wait_all) {
        bool all = true;
        for (uint32_t h : hs) all = all && Ready(exec, t, h, tid);
        if (all) for (uint32_t h : hs) Consume(t, h, tid);
        return FinishOrBlock(cpu, exec, t, all, kWaitObject0, ms);
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (Ready(exec, t, hs[i], tid)) {
            Consume(t, hs[i], tid);
            return FinishOrBlock(cpu, exec, t, true, kWaitObject0 + i, ms);
        }
    }
    return FinishOrBlock(cpu, exec, t, false, 0, ms);
}

bool PopN(HybridCpuState& cpu, X86HybridExecutor& exec, uint32_t* out, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (!exec.Pop32(cpu, out[i])) return false;
    }
    return true;
}

} // namespace

namespace {
// One table per executor, found again by SignalGuestEvent. Entries are replaced when an executor
// is registered again at the same address.
std::mutex g_tables_mutex;
std::unordered_map<const X86HybridExecutor*, std::weak_ptr<SyncTable>>& Tables() {
    static std::unordered_map<const X86HybridExecutor*, std::weak_ptr<SyncTable>> m;
    return m;
}
bool SetGuestEvent(X86HybridExecutor& exec, uint32_t handle, bool signaled) {
    std::shared_ptr<SyncTable> t;
    {
        std::lock_guard<std::mutex> lk(g_tables_mutex);
        auto it = Tables().find(&exec);
        if (it != Tables().end()) t = it->second.lock();
    }
    if (!t) return false;
    auto it = t->objects.find(handle);
    if (it == t->objects.end() || it->second.kind != Kind::Event) return false;
    it->second.signaled = signaled;
    if (signaled) exec.RequestYield();
    return true;
}
} // namespace

bool SignalGuestEvent(X86HybridExecutor& exec, uint32_t handle) { return SetGuestEvent(exec, handle, true); }
bool ResetGuestEvent(X86HybridExecutor& exec, uint32_t handle) { return SetGuestEvent(exec, handle, false); }

void RegisterSyncShims(X86HybridExecutor& exec) {
    auto t = std::make_shared<SyncTable>();
    {
        std::lock_guard<std::mutex> lk(g_tables_mutex);
        Tables()[&exec] = t;
    }

    for (bool wide : {false, true}) {
        // CreateEvent(lpEventAttributes, bManualReset, bInitialState, lpName)
        exec.RegisterImportHandler(wide ? "CreateEventW" : "CreateEventA", [t, wide](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[4]{};
            if (!PopN(cpu, e, a, 4)) return false;
            SyncObject o;
            o.kind = Kind::Event;
            o.manual_reset = a[1] != 0;
            o.signaled = a[2] != 0;
            bool existed = false;
            cpu.regs[0] = t->Create(o, ReadName(e, a[3], wide), existed);
            SetLastError(existed ? kErrorAlreadyExists : 0u);
            return true;
        });
        // CreateSemaphore(lpAttributes, lInitialCount, lMaximumCount, lpName)
        exec.RegisterImportHandler(wide ? "CreateSemaphoreW" : "CreateSemaphoreA", [t, wide](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[4]{};
            if (!PopN(cpu, e, a, 4)) return false;
            SyncObject o;
            o.kind = Kind::Semaphore;
            o.count = static_cast<int32_t>(a[1]);
            o.max_count = static_cast<int32_t>(a[2]);
            bool existed = false;
            cpu.regs[0] = t->Create(o, ReadName(e, a[3], wide), existed);
            SetLastError(existed ? kErrorAlreadyExists : 0u);
            return true;
        });
        // CreateMutex(lpAttributes, bInitialOwner, lpName)
        exec.RegisterImportHandler(wide ? "CreateMutexW" : "CreateMutexA", [t, wide](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t a[3]{};
            if (!PopN(cpu, e, a, 3)) return false;
            SyncObject o;
            o.kind = Kind::Mutex;
            bool existed = false;
            const uint32_t h = t->Create(o, ReadName(e, a[2], wide), existed);
            if (!existed && a[1]) {
                t->objects[h].owner = e.CurrentThreadId();
                t->objects[h].recursion = 1;
            }
            cpu.regs[0] = h;
            SetLastError(existed ? kErrorAlreadyExists : 0u);
            return true;
        });
        // Open{Event,Semaphore,Mutex}(dwDesiredAccess, bInheritHandle, lpName)
        for (const char* base : {"OpenEvent", "OpenSemaphore", "OpenMutex"}) {
            exec.RegisterImportHandler(std::string(base) + (wide ? "W" : "A"), [t, wide](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
                uint32_t a[3]{};
                if (!PopN(cpu, e, a, 3)) return false;
                const uint32_t h = t->Open(ReadName(e, a[2], wide));
                if (!h) SetLastError(kErrorFileNotFound);
                cpu.regs[0] = h;
                return true;
            });
        }
    }

    exec.RegisterImportHandler("SetEvent", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        auto it = t->objects.find(h);
        if (it != t->objects.end() && it->second.kind == Kind::Event) it->second.signaled = true;
        e.RequestYield(); // let a waiter run now
        cpu.regs[0] = 1u;
        return true;
    });
    exec.RegisterImportHandler("ResetEvent", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        auto it = t->objects.find(h);
        if (it != t->objects.end() && it->second.kind == Kind::Event) it->second.signaled = false;
        cpu.regs[0] = 1u;
        return true;
    });
    // PulseEvent releases current waiters and leaves the event non-signaled; with retried waits
    // the closest equivalent is "signaled until the next satisfied wait" (auto-reset behavior).
    exec.RegisterImportHandler("PulseEvent", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        auto it = t->objects.find(h);
        if (it != t->objects.end() && it->second.kind == Kind::Event) it->second.signaled = true;
        e.RequestYield();
        cpu.regs[0] = 1u;
        return true;
    });
    // ReleaseSemaphore(hSemaphore, lReleaseCount, lpPreviousCount)
    exec.RegisterImportHandler("ReleaseSemaphore", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        auto it = t->objects.find(a[0]);
        if (it == t->objects.end() || it->second.kind != Kind::Semaphore) { cpu.regs[0] = 0u; return true; }
        SyncObject& o = it->second;
        const int32_t rel = static_cast<int32_t>(a[1]);
        if (rel <= 0 || (o.max_count > 0 && o.count + rel > o.max_count)) {
            SetLastError(kErrorTooManyPosts);
            cpu.regs[0] = 0u;
            return true;
        }
        if (a[2]) e.WriteGuestU32(a[2], static_cast<uint32_t>(o.count));
        o.count += rel;
        e.RequestYield();
        cpu.regs[0] = 1u;
        return true;
    });
    exec.RegisterImportHandler("ReleaseMutex", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t h = 0;
        if (!e.Pop32(cpu, h)) return false;
        auto it = t->objects.find(h);
        if (it == t->objects.end() || it->second.kind != Kind::Mutex || it->second.owner != e.CurrentThreadId()) {
            SetLastError(kErrorNotOwner);
            cpu.regs[0] = 0u;
            return true;
        }
        if (--it->second.recursion == 0) {
            it->second.owner = 0;
            e.RequestYield();
        }
        cpu.regs[0] = 1u;
        return true;
    });

    // SleepEx(dwMilliseconds, bAlertable). Not alertable: same as Sleep.
    // Alertable: a real wait on this thread alone, so the other threads keep running and a
    // QueueUserAPC to it ends the sleep early with WAIT_IO_COMPLETION; otherwise it returns 0.
    exec.RegisterImportHandler("SleepEx", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        if (a[1] && TryDeliverApcs(cpu, e, *t)) return true;
        if (!a[1] || a[0] == 0) {
            e.SleepCurrentThread(a[0] == kInfinite ? UINT64_MAX : static_cast<uint64_t>(a[0]) * 1000ull);
            cpu.regs[0] = 0u;
            return true;
        }
        FinishOrBlock(cpu, e, *t, false, 0u, a[0]);
        cpu.regs[0] = 0u; // a finished alertable sleep that saw no APC returns 0, not WAIT_TIMEOUT
        return true;
    });

    // WaitForSingleObject(hHandle, dwMilliseconds) / WaitForSingleObjectEx(..., bAlertable)
    exec.RegisterImportHandler("WaitForSingleObject", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        return WaitSingle(cpu, e, *t, a[0], a[1]);
    });
    exec.RegisterImportHandler("WaitForSingleObjectEx", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[3]{};
        if (!PopN(cpu, e, a, 3)) return false;
        if (a[2] && TryDeliverApcs(cpu, e, *t)) return true;
        return WaitSingle(cpu, e, *t, a[0], a[1]);
    });
    // WaitForMultipleObjects(nCount, lpHandles, bWaitAll, dwMilliseconds) (+ bAlertable for Ex)
    exec.RegisterImportHandler("WaitForMultipleObjects", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        return WaitMultiple(cpu, e, *t, a[0], a[1], a[2], a[3]);
    });
    exec.RegisterImportHandler("WaitForMultipleObjectsEx", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[5]{};
        if (!PopN(cpu, e, a, 5)) return false;
        if (a[4] && TryDeliverApcs(cpu, e, *t)) return true;
        return WaitMultiple(cpu, e, *t, a[0], a[1], a[2], a[3]);
    });
    // MsgWaitForMultipleObjects(nCount, pHandles, fWaitAll, dwMilliseconds, dwWakeMask): no
    // window messages are queued for the guest, so it is a plain wait.
    exec.RegisterImportHandler("MsgWaitForMultipleObjects", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[5]{};
        if (!PopN(cpu, e, a, 5)) return false;
        if (a[0] == 0) return FinishOrBlock(cpu, e, *t, false, 0, a[3]);
        return WaitMultiple(cpu, e, *t, a[0], a[1], a[2], a[3]);
    });
    // MsgWaitForMultipleObjectsEx(nCount, pHandles, dwMilliseconds, dwWakeMask, dwFlags): MWMO_ALERTABLE
    // (0x2) lets a queued user APC end the wait with WAIT_IO_COMPLETION; MWMO_WAITALL is 0x1.
    exec.RegisterImportHandler("MsgWaitForMultipleObjectsEx", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[5]{};
        if (!PopN(cpu, e, a, 5)) return false;
        if ((a[4] & 0x2u) && TryDeliverApcs(cpu, e, *t)) return true;
        if (a[0] == 0) return FinishOrBlock(cpu, e, *t, false, 0, a[2]);
        return WaitMultiple(cpu, e, *t, a[0], a[1], a[4] & 0x1u, a[2]);
    });
    // SignalObjectAndWait(hObjectToSignal, hObjectToWaitOn, dwMilliseconds, bAlertable).
    // The signal happens once: a blocked retry finds the deadline already registered.
    exec.RegisterImportHandler("SignalObjectAndWait", [t](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[4]{};
        if (!PopN(cpu, e, a, 4)) return false;
        if (t->wait_deadline_us.find(e.CurrentThreadId()) == t->wait_deadline_us.end()) {
            auto it = t->objects.find(a[0]);
            if (it != t->objects.end()) {
                SyncObject& o = it->second;
                if (o.kind == Kind::Event) o.signaled = true;
                else if (o.kind == Kind::Semaphore) ++o.count;
                else if (o.kind == Kind::Mutex && o.owner == e.CurrentThreadId() && --o.recursion == 0) o.owner = 0;
            }
        }
        if (a[3] && TryDeliverApcs(cpu, e, *t)) return true;
        return WaitSingle(cpu, e, *t, a[1], a[2]);
    });
    // GetExitCodeThread(hThread, lpExitCode): STILL_ACTIVE while the guest thread runs.
    exec.RegisterImportHandler("GetExitCodeThread", [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[2]{};
        if (!PopN(cpu, e, a, 2)) return false;
        const int st = e.ThreadHandleState(a[0]);
        if (a[1]) e.WriteGuestU32(a[1], st == 0 ? kStillActive : e.ThreadExitCode(a[0]));
        cpu.regs[0] = 1u;
        return true;
    });
    (void)kWaitAbandoned0;
}

bool IsSyncHandle(uint32_t h) {
    return h >= kFirstSyncHandle && h < kFirstSyncHandle + 0x00100000u;
}

} // namespace macky
