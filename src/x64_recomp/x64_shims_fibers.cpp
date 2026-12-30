#include "macky/x64_recomp/x64_shims_fibers.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace macky {
namespace {

using R = X64CpuState;
using E = X64HybridExecutor;

constexpr uint64_t kTebStackBase = 0x08;
constexpr uint64_t kTebStackLimit = 0x10;
constexpr uint64_t kTebFiberData = 0x20;
constexpr uint64_t kTebLastError = 0x68;

constexpr uint32_t kErrorSuccess = 0;
constexpr uint32_t kErrorNotEnoughMemory = 8;
constexpr uint32_t kErrorInvalidParameter = 87;
constexpr uint32_t kErrorNoMoreItems = 259;
constexpr uint32_t kErrorAlreadyFiber = 1280; // winerror.h
constexpr uint32_t kFiberFlagFloatSwitch = 0x1;
constexpr uint64_t kMinFiberStack = 0x00040000ull; // 256 KiB
constexpr uint32_t kFlsOutOfIndexes = 0xFFFFFFFFu;
constexpr uint32_t kFlsMaxSlots = 128;

constexpr const char* kFiberReturnImport = "MackyFiberReturn";

void SetLastError(E& e, uint32_t code) { e.WriteU32(e.Teb() + kTebLastError, code); }
// FLS is per fiber when the current thread has been converted, per thread otherwise.
uint64_t FlsOwner(E& e) {
    uint64_t fiber = 0;
    e.ReadU64(e.Teb() + kTebFiberData, fiber);
    return fiber != 0 ? fiber : e.Teb();
}
uint64_t Ret(X64CpuState& cpu, uint64_t v) {
    cpu.gpr[R::RAX] = v;
    return v;
}

struct Fiber {
    uint64_t handle = 0;       // guest block: [handle + 0] = lpParameter (GetFiberData reads it)
    uint64_t param = 0;
    uint64_t stack_va = 0;     // guest heap block backing the stack (0 for a converted thread)
    uint64_t stack_size = 0;
    uint64_t stack_base = 0;   // TEB+0x08 (highest stack byte)
    uint64_t stack_limit = 0;  // TEB+0x10 (lowest stack byte)
    X64CpuState saved{};       // state at the instruction after the fiber's last SwitchToFiber call
    bool started = false;      // has ever run
    bool is_thread = false;    // created by ConvertThreadToFiber: stack belongs to the thread
    bool owns_stack = false;   // created by CreateFiber[Ex]
};

struct FlsSlot {
    bool used = false;
    uint64_t callback = 0;
    std::unordered_map<uint64_t, uint64_t> values; // TEB -> value
};

struct State {
    std::unordered_map<uint64_t, Fiber> fibers; // by handle (guest block VA)
    uint64_t fiber_return = 0;                  // trampoline for a fiber start routine that just returns
    std::vector<FlsSlot> fls = std::vector<FlsSlot>(kFlsMaxSlots);
};

// Captures the CPU as it will be when the current import returns to the caller: DispatchImport will not pop
// the return address for us after ResumeGuest, so RIP = [RSP] and RSP += 8 here.
bool CaptureReturning(E& e, const X64CpuState& cpu, X64CpuState& out) {
    uint64_t ret = 0;
    if (!e.ReadU64(cpu.gpr[R::RSP], ret)) return false;
    out = cpu;
    out.rip = ret;
    out.gpr[R::RSP] = cpu.gpr[R::RSP] + 8;
    out.gpr[R::RAX] = 0;
    return true;
}

// Creates a fiber record (CreateFiber / CreateFiberEx). Returns the guest handle or 0 on failure.
uint64_t CreateFiberImpl(E& e, X64CpuState& cpu, State& st, uint64_t commit, uint64_t reserve, uint64_t flags,
                         uint64_t start, uint64_t param) {
    if (start == 0 || (flags & ~static_cast<uint64_t>(kFiberFlagFloatSwitch)) != 0) {
        SetLastError(e, kErrorInvalidParameter);
        return 0;
    }
    uint64_t stack_size = std::max({commit, reserve, kMinFiberStack});
    stack_size = (stack_size + 0xFull) & ~0xFull;
    if (stack_size < kMinFiberStack) stack_size = kMinFiberStack;
    const uint64_t stack_va = e.HeapAlloc(stack_size, true);
    if (!stack_va) {
        SetLastError(e, kErrorNotEnoughMemory);
        return 0;
    }
    const uint64_t handle = e.HeapAlloc(16, true);
    if (!handle) {
        e.HeapFree(stack_va);
        SetLastError(e, kErrorNotEnoughMemory);
        return 0;
    }
    const uint64_t stack_base = stack_va + stack_size;
    const uint64_t rsp = (stack_base & ~0xFull) - 8;
    if (!e.WriteU64(handle, param) || !e.WriteU64(rsp, st.fiber_return)) {
        e.HeapFree(handle);
        e.HeapFree(stack_va);
        SetLastError(e, kErrorNotEnoughMemory);
        return 0;
    }
    Fiber f;
    f.handle = handle;
    f.param = param;
    f.stack_va = stack_va;
    f.stack_size = stack_size;
    f.stack_base = stack_base;
    f.stack_limit = stack_va;
    f.started = false;
    f.is_thread = false;
    f.owns_stack = true;
    f.saved = X64CpuState{};
    f.saved.gs_base = e.Teb();
    f.saved.fs_base = cpu.fs_base;
    f.saved.rip = start;
    f.saved.gpr[R::RCX] = param;
    f.saved.gpr[R::RSP] = rsp;
    st.fibers[handle] = std::move(f);
    SetLastError(e, kErrorSuccess);
    return handle;
}

} // namespace

void RegisterX64FibersShims(X64HybridExecutor& ex) {
    auto st = std::make_shared<State>();
    auto reg = [&](const char* name, E::ImportHandler h) { ex.RegisterImport(name, std::move(h)); };

    // Import reached by RET when a fiber start routine returns instead of switching away.
    reg(kFiberReturnImport, [](X64CpuState&, E& e) {
        e.StopRun(X64StopReason::ShimFailed, "fiber start routine returned without calling SwitchToFiber");
        return true;
    });
    st->fiber_return = ex.AddImportTrampoline("kernel32.dll", kFiberReturnImport);

    // ---- ConvertThreadToFiber / ConvertThreadToFiberEx ----
    auto convert_thread = [st](X64CpuState& cpu, E& e, uint64_t param, uint64_t flags) -> bool {
        const uint64_t teb = e.Teb();
        uint64_t existing = 0;
        e.ReadU64(teb + kTebFiberData, existing);
        if (existing != 0) {
            SetLastError(e, kErrorAlreadyFiber);
            Ret(cpu, 0);
            return true;
        }
        if ((flags & ~static_cast<uint64_t>(kFiberFlagFloatSwitch)) != 0) {
            SetLastError(e, kErrorInvalidParameter);
            Ret(cpu, 0);
            return true;
        }
        const uint64_t handle = e.HeapAlloc(16, true);
        if (!handle || !e.WriteU64(handle, param)) {
            if (handle) e.HeapFree(handle);
            SetLastError(e, kErrorNotEnoughMemory);
            Ret(cpu, 0);
            return true;
        }
        Fiber f;
        f.handle = handle;
        f.param = param;
        f.is_thread = true;
        f.owns_stack = false;
        f.started = true;
        e.ReadU64(teb + kTebStackBase, f.stack_base);
        e.ReadU64(teb + kTebStackLimit, f.stack_limit);
        CaptureReturning(e, cpu, f.saved);
        st->fibers[handle] = std::move(f);
        // Keep the thread's FLS values reachable after the conversion.
        for (FlsSlot& slot : st->fls) {
            auto it = slot.values.find(teb);
            if (it != slot.values.end()) {
                slot.values[handle] = it->second;
                slot.values.erase(it);
            }
        }
        e.WriteU64(teb + kTebFiberData, handle);
        SetLastError(e, kErrorSuccess);
        Ret(cpu, handle);
        return true;
    };
    reg("ConvertThreadToFiber", [st, convert_thread](X64CpuState& cpu, E& e) {
        return convert_thread(cpu, e, e.Arg(0), 0);
    });
    reg("ConvertThreadToFiberEx", [st, convert_thread](X64CpuState& cpu, E& e) {
        return convert_thread(cpu, e, e.Arg(0), e.Arg(1));
    });

    // ---- ConvertFiberToThread ----
    reg("ConvertFiberToThread", [st](X64CpuState& cpu, E& e) {
        const uint64_t teb = e.Teb();
        uint64_t current = 0;
        e.ReadU64(teb + kTebFiberData, current);
        if (current == 0) {
            SetLastError(e, kErrorInvalidParameter);
            Ret(cpu, 0);
            return true;
        }
        auto it = st->fibers.find(current);
        if (it != st->fibers.end()) {
            Fiber f = it->second;
            if (f.is_thread) {
                e.WriteU64(teb + kTebStackBase, f.stack_base);
                e.WriteU64(teb + kTebStackLimit, f.stack_limit);
                e.CurrentThread().stack_top = f.stack_base;
                e.CurrentThread().stack_limit = f.stack_limit;
                // Back to a plain thread: its FLS values follow the TEB key again.
                for (FlsSlot& slot : st->fls) {
                    auto it = slot.values.find(current);
                    if (it != slot.values.end()) {
                        slot.values[teb] = it->second;
                        slot.values.erase(it);
                    }
                }
            }
            // A created fiber's stack is still in use by the guest until we return; leave it allocated
            // rather than unmapping the stack under the running instruction stream.
            e.HeapFree(f.handle);
            st->fibers.erase(it);
        }
        e.WriteU64(teb + kTebFiberData, 0);
        SetLastError(e, kErrorSuccess);
        Ret(cpu, 1);
        return true;
    });

    // ---- CreateFiber / CreateFiberEx ----
    reg("CreateFiber", [st](X64CpuState& cpu, E& e) {
        const uint64_t size = e.Arg(0);
        const uint64_t start = e.Arg(1);
        const uint64_t param = e.Arg(2);
        Ret(cpu, CreateFiberImpl(e, cpu, *st, size, 0, 0, start, param));
        return true;
    });
    reg("CreateFiberEx", [st](X64CpuState& cpu, E& e) {
        const uint64_t commit = e.Arg(0);
        const uint64_t reserve = e.Arg(1);
        const uint64_t flags = e.Arg(2);
        const uint64_t start = e.Arg(3);
        const uint64_t param = e.Arg(4);
        Ret(cpu, CreateFiberImpl(e, cpu, *st, commit, reserve, flags, start, param));
        return true;
    });

    // ---- SwitchToFiber (pure X64CpuState switch through ResumeGuest) ----
    reg("SwitchToFiber", [st](X64CpuState& cpu, E& e) {
        const uint64_t target = e.Arg(0);
        const uint64_t teb = e.Teb();
        uint64_t current = 0;
        e.ReadU64(teb + kTebFiberData, current);
        auto tit = st->fibers.find(target);
        if (tit == st->fibers.end()) {
            SetLastError(e, kErrorInvalidParameter);
            return true;
        }
        if (target == current) return true;
        auto cit = st->fibers.find(current);
        if (current == 0 || cit == st->fibers.end()) {
            SetLastError(e, kErrorInvalidParameter);
            return true;
        }
        X64CpuState out{};
        if (!CaptureReturning(e, cpu, out)) {
            SetLastError(e, kErrorInvalidParameter);
            return true;
        }
        Fiber& cur = cit->second;
        cur.saved = out;
        cur.started = true;
        e.ReadU64(teb + kTebStackBase, cur.stack_base);
        e.ReadU64(teb + kTebStackLimit, cur.stack_limit);

        Fiber& tgt = tit->second;
        tgt.started = true;
        if (!e.WriteU64(teb + kTebFiberData, target) || !e.WriteU64(teb + kTebStackBase, tgt.stack_base) ||
            !e.WriteU64(teb + kTebStackLimit, tgt.stack_limit)) {
            SetLastError(e, kErrorInvalidParameter);
            return true;
        }
        e.CurrentThread().stack_top = tgt.stack_base;
        e.CurrentThread().stack_limit = tgt.stack_limit;
        SetLastError(e, kErrorSuccess);
        e.ResumeGuest(tgt.saved);
        return true;
    });

    // ---- DeleteFiber ----
    reg("DeleteFiber", [st](X64CpuState&, E& e) {
        const uint64_t handle = e.Arg(0);
        if (handle == 0) return true;
        const uint64_t teb = e.Teb();
        uint64_t current = 0;
        e.ReadU64(teb + kTebFiberData, current);
        auto it = st->fibers.find(handle);
        if (it == st->fibers.end()) return true;
        Fiber f = it->second;
        if (handle == current) {
            // Deleting the running fiber: unlink it and free its descriptor; never free the stack the guest
            // is currently executing on (that would fault the next instruction) nor crash the host.
            e.WriteU64(teb + kTebFiberData, 0);
            if (!f.is_thread && f.owns_stack) {
                // stack stays allocated until the executor is torn down; the fiber is no longer reachable
            }
            e.HeapFree(f.handle);
            st->fibers.erase(it);
            return true;
        }
        if (f.owns_stack) {
            if (f.stack_va) e.HeapFree(f.stack_va);
            e.HeapFree(f.handle);
        } else {
            // Converted thread fiber is not deleted by DeleteFiber on another fiber; just drop the record.
            e.HeapFree(f.handle);
        }
        st->fibers.erase(it);
        return true;
    });

    // ---- Query functions (also imported as real functions) ----
    reg("GetCurrentFiber", [](X64CpuState& cpu, E& e) {
        uint64_t v = 0;
        e.ReadU64(e.Teb() + kTebFiberData, v);
        Ret(cpu, v);
        return true;
    });
    reg("GetFiberData", [](X64CpuState& cpu, E& e) {
        uint64_t fiber = 0, data = 0;
        e.ReadU64(e.Teb() + kTebFiberData, fiber);
        if (fiber != 0) e.ReadU64(fiber, data);
        Ret(cpu, data);
        return true;
    });
    reg("IsThreadAFiber", [](X64CpuState& cpu, E& e) {
        uint64_t fiber = 0;
        e.ReadU64(e.Teb() + kTebFiberData, fiber);
        Ret(cpu, fiber != 0 ? 1u : 0u);
        return true;
    });

    // ---- Fiber Local Storage ----
    auto fls_valid = [st](uint64_t idx) { return idx < st->fls.size() && st->fls[static_cast<size_t>(idx)].used; };
    reg("FlsAlloc", [st, fls_valid](X64CpuState& cpu, E& e) {
        const uint64_t callback = e.Arg(0);
        for (uint32_t i = 0; i < st->fls.size(); ++i) {
            if (st->fls[i].used) continue;
            st->fls[i].used = true;
            st->fls[i].callback = callback;
            st->fls[i].values.clear();
            SetLastError(e, kErrorSuccess);
            Ret(cpu, i);
            return true;
        }
        SetLastError(e, kErrorNoMoreItems);
        Ret(cpu, kFlsOutOfIndexes);
        return true;
    });
    reg("FlsFree", [st, fls_valid](X64CpuState& cpu, E& e) {
        const uint64_t idx = e.Arg(0);
        if (!fls_valid(idx)) {
            SetLastError(e, kErrorInvalidParameter);
            Ret(cpu, 0);
            return true;
        }
        FlsSlot& slot = st->fls[static_cast<size_t>(idx)];
        const uint64_t callback = slot.callback;
        std::vector<uint64_t> values;
        values.reserve(slot.values.size());
        for (const auto& entry : slot.values)
            if (entry.second != 0) values.push_back(entry.second);
        slot.used = false;
        slot.callback = 0;
        slot.values.clear();
        if (callback != 0) {
            for (uint64_t value : values) {
                e.CallGuest(callback, {value});
                if (e.GuestCallFailed()) break;
            }
        }
        SetLastError(e, kErrorSuccess);
        Ret(cpu, 1);
        return true;
    });
    auto fls_get = [st, fls_valid](X64CpuState& cpu, E& e) {
        const uint64_t idx = e.Arg(0);
        if (!fls_valid(idx)) {
            SetLastError(e, kErrorInvalidParameter);
            Ret(cpu, 0);
            return true;
        }
        const FlsSlot& slot = st->fls[static_cast<size_t>(idx)];
        auto it = slot.values.find(FlsOwner(e));
        const uint64_t v = it == slot.values.end() ? 0 : it->second;
        SetLastError(e, kErrorSuccess);
        Ret(cpu, v);
        return true;
    };
    reg("FlsGetValue", fls_get);
    reg("FlsGetValue2", fls_get);
    reg("FlsSetValue", [st, fls_valid](X64CpuState& cpu, E& e) {
        const uint64_t idx = e.Arg(0);
        const uint64_t value = e.Arg(1);
        if (!fls_valid(idx)) {
            SetLastError(e, kErrorInvalidParameter);
            Ret(cpu, 0);
            return true;
        }
        st->fls[static_cast<size_t>(idx)].values[FlsOwner(e)] = value;
        SetLastError(e, kErrorSuccess);
        Ret(cpu, 1);
        return true;
    });
}

} // namespace macky
