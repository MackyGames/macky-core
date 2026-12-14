// steam_api64.dll adapter for PE32+ guests over macky::steam_bridge (see the header).

#include "macky/x64_recomp/x64_shims_steam_api.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace macky {

namespace sb = steam_bridge;

// A guest CCallbackBase seen by the bridge. `target` must stay the first member (the bridge only ever sees &target).
struct GuestCallback {
    sb::CallbackTarget target;
    SteamApiAdapter* adapter = nullptr;
    uint64_t guest = 0;
};

// Host mirror of a guest CSteamAPIContextInitData {fn, counter, ctx}. The bridge calls fn(ctx) with ctx = &adapter.
struct ContextMirror {
    void (*fn)(void*);
    uintptr_t counter;
    SteamApiAdapter* adapter;  // ctx starts here (+0x10, as in the guest layout)
    uint64_t guest;
};
static_assert(offsetof(ContextMirror, adapter) == 0x10, "ctx offset");

class SteamApiAdapter {
public:
    X64HybridExecutor* ex = nullptr;
    std::mutex mu;
    bool failed = false;  // a CallGuest made from a host callback stopped: the importing handler returns false
    std::map<uint64_t, std::unique_ptr<GuestCallback>> callbacks;
    std::map<uint64_t, std::unique_ptr<ContextMirror>> contexts;
    struct Proxy { void* native; std::string version; };
    std::map<uint64_t, Proxy> proxy_by_guest;
    std::map<void*, uint64_t> proxy_by_native;
    uint64_t vtable = 0;

    uint64_t Vtable() {
        if (vtable) return vtable;
        const uint64_t va = ex->HeapAlloc(kSteamProxySlots * 8, true);
        if (!va) return 0;
        for (int i = 0; i < kSteamProxySlots; ++i) {
            char name[48];
            std::snprintf(name, sizeof(name), "macky_steam_proxy_slot_%03d", i);
            ex->WriteU64(va + 8 * static_cast<uint64_t>(i), ex->AddImportTrampoline("steam_api64.dll", name));
        }
        return vtable = va;
    }
    uint64_t GuestVtableFn(uint64_t obj, int index) {
        uint64_t vt = 0, fn = 0;
        if (!ex->ReadU64(obj, vt) || !ex->ReadU64(vt + 8 * static_cast<uint64_t>(index), fn)) return 0;
        return fn;
    }
    GuestCallback* Callback(uint64_t guest);
};

namespace {

// --- host callbacks the bridge invokes (vtable of the guest CCallbackBase) ---------------------------------------

int32_t GuestGetSize(void* key) {  // vtable[2]
    auto* c = static_cast<GuestCallback*>(key);
    SteamApiAdapter& a = *c->adapter;
    const uint64_t fn = a.GuestVtableFn(c->guest, 2);
    if (!fn) return 0;
    const uint64_t r = a.ex->CallGuest(fn, {c->guest});
    if (a.ex->GuestCallFailed()) { a.failed = true; return 0; }
    return static_cast<int32_t>(r);
}

// Copies the host Steam message into a fresh guest buffer for the duration of one guest call.
struct GuestParam {
    X64HybridExecutor& ex;
    uint64_t va = 0;
    GuestParam(X64HybridExecutor& e, const void* param, int32_t size) : ex(e) {
        const uint64_t n = static_cast<uint64_t>(std::max<int32_t>(size, 8));
        va = ex.HeapAlloc(n, true);
        if (va && param && size > 0) ex.WriteMem(va, param, static_cast<size_t>(size));
    }
    ~GuestParam() { if (va) ex.HeapFree(va); }
};

void GuestRun(void* key, void* param) {  // vtable[1]: Run(param)
    auto* c = static_cast<GuestCallback*>(key);
    SteamApiAdapter& a = *c->adapter;
    const uint64_t fn = a.GuestVtableFn(c->guest, 1);
    if (!fn) return;
    GuestParam p(*a.ex, param, GuestGetSize(key));
    a.ex->CallGuest(fn, {c->guest, p.va});
    if (a.ex->GuestCallFailed()) a.failed = true;
}

void GuestRunResult(void* key, void* param, bool io_failure, sb::SteamAPICall_t call) {  // vtable[0]
    auto* c = static_cast<GuestCallback*>(key);
    SteamApiAdapter& a = *c->adapter;
    const uint64_t fn = a.GuestVtableFn(c->guest, 0);
    if (!fn) return;
    GuestParam p(*a.ex, param, GuestGetSize(key));
    a.ex->CallGuest(fn, {c->guest, p.va, io_failure ? 1u : 0u, call});
    if (a.ex->GuestCallFailed()) a.failed = true;
}

void ContextInitHost(void* ctx) {
    auto* m = reinterpret_cast<ContextMirror*>(static_cast<char*>(ctx) - 0x10);
    SteamApiAdapter& a = *m->adapter;
    uint64_t fn = 0;
    if (!a.ex->ReadU64(m->guest, fn) || !fn) return;
    a.ex->CallGuest(fn, {m->guest + 0x10});
    if (a.ex->GuestCallFailed()) a.failed = true;
}

} // namespace

GuestCallback* SteamApiAdapter::Callback(uint64_t guest) {
    std::lock_guard<std::mutex> lk(mu);
    auto& slot = callbacks[guest];
    if (!slot) {
        slot = std::make_unique<GuestCallback>();
        slot->adapter = this;
        slot->guest = guest;
        slot->target.key = slot.get();
        slot->target.run = GuestRun;
        slot->target.run_result = GuestRunResult;
        slot->target.get_size = GuestGetSize;
    }
    return slot.get();
}

uint64_t SteamApiProxyFor(SteamApiAdapter& a, X64HybridExecutor& ex, void* native, const std::string& version) {
    if (!native) return 0;
    std::lock_guard<std::mutex> lk(a.mu);
    if (auto it = a.proxy_by_native.find(native); it != a.proxy_by_native.end()) return it->second;
    const uint64_t vt = a.Vtable();
    const uint64_t obj = vt ? ex.HeapAlloc(16, true) : 0;
    if (!obj) return 0;
    ex.WriteU64(obj, vt);
    a.proxy_by_native[native] = obj;
    a.proxy_by_guest[obj] = {native, version};
    return obj;
}

size_t SteamApiProxyCount(const SteamApiAdapter& a) { return a.proxy_by_guest.size(); }

namespace {

std::string ReadGuestVersion(X64HybridExecutor& e, uint64_t va) { return va ? e.ReadCString(va, 128) : std::string(); }

// Forwards proxy slot `slot` to the native vtable (integer arguments only; guest pointers are bounced).
uint64_t CallNative(SteamApiAdapter& a, X64HybridExecutor& e, int slot, bool& ok) {
    ok = false;
    const uint64_t self = e.Arg(0);
    void* native = nullptr;
    {
        std::lock_guard<std::mutex> lk(a.mu);
        auto it = a.proxy_by_guest.find(self);
        if (it == a.proxy_by_guest.end()) return 0;
        native = it->second.native;
    }
    struct Bounce { uint64_t va; std::vector<uint8_t> data, original; };
    std::vector<Bounce> bounces;
    uint64_t args[7];
    for (int i = 0; i < 7; ++i) {
        uint64_t v = e.Arg(i + 1);
        if (v >= 0x10000 && e.Memory().IsMapped(v, 1)) {
            size_t n = 0;
            for (size_t cand : {4096u, 1024u, 256u, 64u, 16u, 8u, 1u}) if (e.Memory().IsMapped(v, cand)) { n = cand; break; }
            Bounce b{v, std::vector<uint8_t>(n + 1, 0), {}};
            e.ReadMem(v, b.data.data(), n);
            b.original = b.data;
            bounces.push_back(std::move(b));
            v = reinterpret_cast<uint64_t>(bounces.back().data.data());  // the byte buffer moves with its Bounce, never reallocates
        }
        args[i] = v;
    }
    void** vt = *reinterpret_cast<void***>(native);
    using Fn = uint64_t (*)(void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    const uint64_t r = reinterpret_cast<Fn>(vt[slot])(native, args[0], args[1], args[2], args[3], args[4], args[5], args[6]);
    for (Bounce& b : bounces) {
        if (b.data != b.original) e.WriteMem(b.va, b.data.data(), b.data.size() - 1);
    }
    ok = true;
    return r;
}

} // namespace

std::shared_ptr<SteamApiAdapter> RegisterX64SteamApiShims(X64HybridExecutor& ex, const SteamApiOptions& options) {
    using H = X64HybridExecutor::ImportHandler;
    auto A = std::make_shared<SteamApiAdapter>();
    A->ex = &ex;
    sb::Configure(options.config);
    auto reg = [&](const char* name, H h) { ex.RegisterImport(name, std::move(h)); };
    auto ret = [](X64CpuState& cpu, uint64_t v) { cpu.gpr[X64CpuState::RAX] = v; };
    auto finish = [A](bool ok) { const bool f = A->failed; A->failed = false; return ok && !f; };

    reg("SteamAPI_RestartAppIfNecessary", [A, ret, finish](X64CpuState& cpu, X64HybridExecutor& e) {
        ret(cpu, sb::SteamAPI_RestartAppIfNecessary(static_cast<uint32_t>(e.Arg(0))) ? 1 : 0);
        return finish(true);
    });

    auto init = [A, ret, finish](X64CpuState& cpu, X64HybridExecutor& e, uint64_t versions_va, uint64_t err_va) {
        std::vector<char> versions;
        if (versions_va) {  // strings separated by NUL, ended by an empty one
            for (uint64_t p = versions_va; versions.size() < 4096;) {
                std::string s = e.ReadCString(p, 128);
                versions.insert(versions.end(), s.begin(), s.end());
                versions.push_back('\0');
                p += s.size() + 1;
                if (s.empty()) break;
            }
            if (versions.empty() || versions.back() != '\0') versions.push_back('\0');
            versions.push_back('\0');
        }
        sb::SteamErrMsg err{};
        const sb::InitResult r = sb::SteamInternal_SteamAPI_Init(versions_va ? versions.data() : nullptr, &err);
        if (err_va) e.WriteMem(err_va, err, sizeof(err));
        ret(cpu, static_cast<uint32_t>(r));
        return finish(true);
    };
    reg("SteamInternal_SteamAPI_Init", [init](X64CpuState& cpu, X64HybridExecutor& e) { return init(cpu, e, e.Arg(0), e.Arg(1)); });
    // SteamAPI_Init() -> bool (the error text is not reported by this older entry point).
    reg("SteamAPI_Init", [init](X64CpuState& cpu, X64HybridExecutor& e) {
        const bool ok = init(cpu, e, 0, 0);
        cpu.gpr[X64CpuState::RAX] = cpu.gpr[X64CpuState::RAX] == 0 ? 1 : 0;
        return ok;
    });

    reg("SteamInternal_ContextInit", [A, ret, finish](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t data = e.Arg(0);
        if (!data) { ret(cpu, 0); return true; }
        ContextMirror* m;
        {
            std::lock_guard<std::mutex> lk(A->mu);
            auto& slot = A->contexts[data];
            if (!slot) {
                slot = std::make_unique<ContextMirror>();
                slot->fn = ContextInitHost;
                slot->adapter = A.get();
                slot->guest = data;
            }
            m = slot.get();
        }
        uint64_t counter = 0;
        e.ReadU64(data + 8, counter);
        m->counter = static_cast<uintptr_t>(counter);
        sb::SteamInternal_ContextInit(m);  // runs ContextInitHost (guest fn) when the counter differs
        e.WriteU64(data + 8, m->counter);
        ret(cpu, data + 0x10);
        return finish(true);
    });

    reg("SteamAPI_GetHSteamUser", [ret](X64CpuState& cpu, X64HybridExecutor&) {
        ret(cpu, static_cast<uint32_t>(sb::SteamAPI_GetHSteamUser()));
        return true;
    });
    reg("SteamAPI_Shutdown", [](X64CpuState&, X64HybridExecutor&) { sb::SteamAPI_Shutdown(); return true; });
    reg("SteamAPI_RunCallbacks", [A, finish](X64CpuState&, X64HybridExecutor&) {
        sb::SteamAPI_RunCallbacks();
        return finish(true);
    });

    // Mirrors the bridge's writes (flags, id) into the guest object: +0x08 flags (1 byte), +0x0C callback id.
    auto sync = [](X64HybridExecutor& e, uint64_t guest, const sb::CallbackTarget& t) {
        e.WriteMem(guest + 8, &t.flags, 1);
        e.WriteU32(guest + 0xC, static_cast<uint32_t>(t.callback_id));
    };
    auto load = [](X64HybridExecutor& e, uint64_t guest, GuestCallback* c) {  // guest state -> target
        uint8_t flags = 0;
        uint32_t id = 0;
        e.ReadMem(guest + 8, &flags, 1);
        e.ReadU32(guest + 0xC, id);
        c->target.flags = flags;
        c->target.callback_id = static_cast<int32_t>(id);
    };
    reg("SteamAPI_RegisterCallback", [A, sync, load, finish](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t g = e.Arg(0);
        if (!g) return true;
        GuestCallback* c = A->Callback(g);
        load(e, g, c);
        sb::SteamAPI_RegisterCallback(&c->target, static_cast<int32_t>(e.Arg(1)));
        sync(e, g, c->target);
        return finish(true);
    });
    reg("SteamAPI_UnregisterCallback", [A, sync, load, finish](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t g = e.Arg(0);
        if (!g) return true;
        GuestCallback* c = A->Callback(g);
        load(e, g, c);
        sb::SteamAPI_UnregisterCallback(&c->target);
        sync(e, g, c->target);
        return finish(true);
    });
    reg("SteamAPI_RegisterCallResult", [A, load, finish](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t g = e.Arg(0);
        if (!g) return true;
        GuestCallback* c = A->Callback(g);
        load(e, g, c);  // the guest CCallResult sets its own expected id and size
        sb::SteamAPI_RegisterCallResult(&c->target, e.Arg(1));
        return finish(true);
    });
    reg("SteamAPI_UnregisterCallResult", [A, finish](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t g = e.Arg(0);
        if (!g) return true;
        sb::SteamAPI_UnregisterCallResult(&A->Callback(g)->target, e.Arg(1));
        return finish(true);
    });

    reg("SteamInternal_CreateInterface", [A, ret](X64CpuState& cpu, X64HybridExecutor& e) {
        const std::string version = ReadGuestVersion(e, e.Arg(0));
        ret(cpu, SteamApiProxyFor(*A, e, sb::SteamInternal_CreateInterface(version.c_str()), version));
        return true;
    });
    reg("SteamInternal_FindOrCreateUserInterface", [A, ret](X64CpuState& cpu, X64HybridExecutor& e) {
        const uint64_t vva = e.Arg(1);
        if (!vva) { ret(cpu, 0); return true; }
        const std::string version = ReadGuestVersion(e, vva);
        ret(cpu, SteamApiProxyFor(*A, e, sb::SteamInternal_FindOrCreateUserInterface(static_cast<int32_t>(e.Arg(0)), version.c_str()), version));
        return true;
    });

    for (int slot = 0; slot < kSteamProxySlots; ++slot) {
        char name[48];
        std::snprintf(name, sizeof(name), "macky_steam_proxy_slot_%03d", slot);
        reg(name, [A, slot, ret](X64CpuState& cpu, X64HybridExecutor& e) {
            bool ok = false;
            const uint64_t r = CallNative(*A, e, slot, ok);
            ret(cpu, r);
            return ok;
        });
    }
    return A;
}

} // namespace macky
