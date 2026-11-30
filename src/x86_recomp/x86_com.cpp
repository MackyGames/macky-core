#include "x86_com.hpp"

#include <cstdio>
#include <cstring>
#include <memory>

namespace macky::com {

Handler Method(size_t nargs_incl_this, Body body) {
    if (nargs_incl_this == 0 || nargs_incl_this > kMaxArgs) {
        return [](HybridCpuState&, X86HybridExecutor&) { return false; };
    }
    return [nargs_incl_this, body = std::move(body)](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t a[kMaxArgs]{};
        for (size_t i = 0; i < nargs_incl_this; ++i) {
            if (!e.Pop32(cpu, a[i])) return false;
        }
        cpu.regs[0] = body(e, a);
        return true;
    };
}

Body Ret(uint32_t hresult) {
    return [hresult](X86HybridExecutor&, const uint32_t*) { return hresult; };
}

uint32_t BuildTable(X86HybridExecutor& exec, const std::string& prefix, const std::vector<Handler>& slots) {
    const uint32_t table = exec.GuestAlloc(static_cast<uint32_t>(slots.size() * 4u));
    if (!table) return 0;
    auto failures = std::make_shared<uint32_t>(0u); // shared by the whole table
    for (size_t i = 0; i < slots.size(); ++i) {
        const std::string name = prefix + "::slot" + std::to_string(i);
        Handler h = slots[i] ? slots[i] : Handler([](HybridCpuState&, X86HybridExecutor&) { return false; });
        Handler logged = [h, name, failures](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            const bool ok = h(cpu, e);
            if (ok && (cpu.regs[0] & 0x80000000u) && *failures < 40u) {
                ++*failures;
                std::fprintf(stderr, "[x86 COM] %s -> hr=0x%08x\n", name.c_str(), cpu.regs[0]);
            }
            return ok;
        };
        const uint32_t tramp = exec.RegisterSyntheticTrampoline(name, std::move(logged));
        exec.WriteGuestU32(table + static_cast<uint32_t>(i * 4u), tramp);
    }
    return table;
}

uint32_t AllocComObject(X86HybridExecutor& exec, uint32_t vtbl, uint32_t host_id, uint32_t iface) {
    const uint32_t va = exec.HeapAllocBlock(sizeof(GuestComObject), true);
    if (!va) return 0;
    const GuestComObject obj{vtbl, 1u, host_id, iface};
    if (!exec.WriteGuestBytes(va, &obj, sizeof(obj))) {
        exec.HeapFreeBlock(va);
        return 0;
    }
    return va;
}

bool ReadComObject(const X86HybridExecutor& exec, uint32_t obj_va, GuestComObject& out) {
    return obj_va != 0 && exec.ReadGuestBytes(obj_va, &out, sizeof(out));
}

void FreeComObject(X86HybridExecutor& exec, uint32_t obj_va) {
    if (!obj_va) return;
    exec.FillGuest(obj_va, 0, sizeof(GuestComObject)); // a stale call then finds vtbl == 0
    exec.HeapFreeBlock(obj_va);
}

bool GuidEquals(const X86HybridExecutor& exec, uint32_t riid_va, const Guid& guid) {
    uint8_t got[16];
    if (!riid_va || !exec.ReadGuestBytes(riid_va, got, sizeof(got))) return false;
    return std::memcmp(got, &guid, sizeof(got)) == 0;
}

uint32_t GuestEnum(X86HybridExecutor& exec, uint32_t cb, size_t n,
                   std::function<std::vector<uint32_t>(X86HybridExecutor&, size_t)> args_for,
                   std::function<void(X86HybridExecutor&)> finish, uint32_t final_eax) {
    if (n == 0 || cb == 0) {
        if (finish) finish(exec);
        return final_eax;
    }
    // Each `done` holds the step strongly; the step holds itself weakly, so the chain frees
    // itself once the last callback returned.
    using Step = std::function<void(X86HybridExecutor&, size_t)>;
    auto step = std::make_shared<Step>();
    std::weak_ptr<Step> weak = step;
    *step = [weak, cb, n, args_for = std::move(args_for), finish = std::move(finish), final_eax](X86HybridExecutor& e, size_t i) {
        auto self = weak.lock();
        e.CallGuest(cb, args_for(e, i), [self, i, n, finish, final_eax](HybridCpuState& cpu, X86HybridExecutor& e2) {
            if (cpu.regs[0] != 0u && i + 1 < n) {
                (*self)(e2, i + 1);
                return;
            }
            if (finish) finish(e2);
            cpu.regs[0] = final_eax;
        });
    };
    (*step)(exec, 0);
    return final_eax;
}

bool WriteOut(X86HybridExecutor& exec, uint32_t out_va, uint32_t value) {
    return out_va != 0 && exec.WriteGuestU32(out_va, value);
}

} // namespace macky::com
