// steam_api64.dll adapter for PE32+ guests over macky::steam_bridge (see the header).

#include "macky/x64_recomp/x64_shims_steam_api.hpp"
#include "macky/x64_recomp/x64_steam_isolation.hpp"

#include <algorithm>
#include <cstdio>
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
    std::map<std::pair<void*, std::string>, uint64_t> proxy_by_native;  // per version: the slots mean different methods
    std::unique_ptr<SteamIsolation> isolation;               // test isolation (SteamApiOptions::isolation_dir)
    std::map<uint64_t, GuestCallback*> local_results;        // CCallResults waiting for a call the isolation answered
    uint64_t vtable = 0;
    uint64_t warning_hook = 0;                          // guest SteamAPIWarningMessageHook_t, forwarded by a host thunk
    std::map<const void*, std::pair<uint64_t, size_t>> cstr_cache;  // native const char* -> guest copy {va, capacity}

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

// --- callback structs whose layout is not the same in Windows and in the macOS client -------------------------------
// Steam packs its callback structs to 8 bytes on Windows and to 4 on macOS, so a 64-bit field after a 32-bit one sits
// at another offset (LobbyCreated_t: the lobby id at 8 in Windows, at 4 here). A struct missing from the table is the
// same in both.
struct SteamCallbackMove { int win, mac, bytes; };
struct SteamCallbackLayout { int32_t id, win_size, mac_size; SteamCallbackMove moves[4]; };
#include "x64_steam_callback_layouts.inc"

const SteamCallbackLayout* CallbackLayout(int32_t id, int32_t win_size) {  // the guest's size tells the SDK version
    for (const SteamCallbackLayout& l : kSteamCallbackLayouts)
        if (l.id == id && l.win_size == win_size) return &l;
    return nullptr;
}

std::vector<uint8_t> ToWindowsLayout(const SteamCallbackLayout& l, const void* mac) {
    std::vector<uint8_t> out(static_cast<size_t>(l.win_size), 0);
    for (const SteamCallbackMove& m : l.moves)
        std::memcpy(out.data() + m.win, static_cast<const uint8_t*>(mac) + m.mac, static_cast<size_t>(m.bytes));
    return out;
}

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

// What the bridge must read from the client for this object: the client's own size, not the guest's.
int32_t NativeGetSize(void* key) {
    const int32_t size = GuestGetSize(key);
    const SteamCallbackLayout* l = CallbackLayout(static_cast<GuestCallback*>(key)->target.callback_id, size);
    return l ? l->mac_size : size;
}

void GuestRun(void* key, void* param) {  // vtable[1]: Run(param), already in the Windows layout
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

// The same two, for a message that comes from the macOS client.
void NativeRun(void* key, void* param) {
    const SteamCallbackLayout* l = param ? CallbackLayout(static_cast<GuestCallback*>(key)->target.callback_id, GuestGetSize(key)) : nullptr;
    if (!l) return GuestRun(key, param);
    std::vector<uint8_t> win = ToWindowsLayout(*l, param);
    GuestRun(key, win.data());
}

void NativeRunResult(void* key, void* param, bool io_failure, sb::SteamAPICall_t call) {
    const SteamCallbackLayout* l = param ? CallbackLayout(static_cast<GuestCallback*>(key)->target.callback_id, GuestGetSize(key)) : nullptr;
    if (!l) return GuestRunResult(key, param, io_failure, call);
    std::vector<uint8_t> win = ToWindowsLayout(*l, param);
    GuestRunResult(key, win.data(), io_failure, call);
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
        slot->target.run = NativeRun;
        slot->target.run_result = NativeRunResult;
        slot->target.get_size = NativeGetSize;
    }
    return slot.get();
}

uint64_t SteamApiProxyFor(SteamApiAdapter& a, X64HybridExecutor& ex, void* native, const std::string& version) {
    if (!native) return 0;
    std::lock_guard<std::mutex> lk(a.mu);
    if (auto it = a.proxy_by_native.find({native, version}); it != a.proxy_by_native.end()) return it->second;
    const uint64_t vt = a.Vtable();
    const uint64_t obj = vt ? ex.HeapAlloc(16, true) : 0;
    if (!obj) return 0;
    ex.WriteU64(obj, vt);
    a.proxy_by_native[{native, version}] = obj;
    a.proxy_by_guest[obj] = {native, version};
    return obj;
}

size_t SteamApiProxyCount(const SteamApiAdapter& a) { return a.proxy_by_guest.size(); }

namespace {

std::string ReadGuestVersion(X64HybridExecutor& e, uint64_t va) { return va ? e.ReadCString(va, 128) : std::string(); }

// --- typed method tables (generated by tools/gen_steam_iface_table.py) --------------------------------------------------
// Signature of one method: "<ret>:<args>" (see the generator for the letters); tables are in MSVC x64 vtable order and
// carry the Itanium slot of the native object.
struct SteamMethodSig { const char* name; int native; const char* sig; };
struct SteamIfaceTable { const char* version; const SteamMethodSig* methods; int native_count; };
#include "x64_steam_api_methods.inc"

const SteamIfaceTable* FindIfaceTable(const std::string& version) {
    for (const SteamIfaceTable& t : kSteamIfaceTables) if (version == t.version) return &t;
    return nullptr;
}

SteamApiAdapter* g_hook_adapter = nullptr;  // the adapter whose guest receives SteamAPIWarningMessageHook_t
thread_local int t_in_dispatch = 0;         // > 0 while this thread is inside a proxy call (a guest call is allowed)

// Host thunk handed to the native client in place of the guest's warning hook: forwards to the guest, but only on a
// thread that is itself inside a guest->proxy call (anywhere else a guest call would race the guest scheduler).
void WarningThunk(int severity, const char* msg) {
    SteamApiAdapter* a = g_hook_adapter;
    if (!a || !t_in_dispatch || !a->warning_hook || !msg) return;
    const size_t n = std::strlen(msg) + 1;
    const uint64_t va = a->ex->HeapAlloc(n, true);
    if (!va) return;
    a->ex->WriteMem(va, msg, n);
    a->ex->CallGuest(a->warning_hook, {static_cast<uint64_t>(static_cast<uint32_t>(severity)), va});
    if (a->ex->GuestCallFailed()) a->failed = true;
    a->ex->HeapFree(va);
}

// Copies a native (host) C string into guest memory. The same native pointer reuses its guest buffer, so a getter that
// returns a stable internal buffer (GetPersonaName, GetIPCountry...) does not leak a block per call.
uint64_t GuestCopyOfCString(SteamApiAdapter& a, X64HybridExecutor& e, const char* native) {
    if (!native) return 0;
    const size_t n = std::strlen(native) + 1;
    std::lock_guard<std::mutex> lk(a.mu);
    auto& slot = a.cstr_cache[native];
    if (slot.first && slot.second < n) { e.HeapFree(slot.first); slot = {0, 0}; }
    if (!slot.first) {
        slot.first = e.HeapAlloc(std::max<size_t>(n, 64), true);
        slot.second = std::max<size_t>(n, 64);
    }
    if (slot.first) e.WriteMem(slot.first, native, n);
    return slot.first;
}

struct Bounce { uint64_t va; std::vector<uint8_t> data, original; };

// Guest pointer -> host copy (default up to 4 KiB; honors explicit caller buffer size up to 64 MiB for (ptr, len) pairs
// such as ISteamRemoteStorage::FileRead/FileWrite and ISteamUser::GetEncryptedAppTicket).
uint64_t BounceGuestPointer(X64HybridExecutor& e, uint64_t v, std::vector<std::unique_ptr<Bounce>>& bounces,
                            uint64_t size_hint = 0) {
    if (v < 0x10000 || !e.Memory().IsMapped(v, 1)) return v;
    size_t n = 0;
    constexpr uint64_t kMaxBounce = 64ull * 1024 * 1024;
    if (size_hint > 4096 && size_hint <= kMaxBounce && e.Memory().IsMapped(v, static_cast<size_t>(size_hint))) {
        n = static_cast<size_t>(size_hint);
    } else {
        for (size_t cand : {4096u, 1024u, 256u, 64u, 16u, 8u, 1u}) {
            if (e.Memory().IsMapped(v, cand)) { n = cand; break; }
        }
    }
    auto b = std::make_unique<Bounce>(Bounce{v, std::vector<uint8_t>(n + 1, 0), {}});
    e.ReadMem(v, b->data.data(), n);
    b->original = b->data;
    bounces.push_back(std::move(b));
    return reinterpret_cast<uint64_t>(bounces.back()->data.data());
}

struct InDispatch { InDispatch() { ++t_in_dispatch; } ~InDispatch() { --t_in_dispatch; } };

struct R16 { uint64_t lo, hi; };
using FnU = uint64_t (*)(void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                         double, double, double, double, double, double, double, double);
using FnD = double (*)(void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                       double, double, double, double, double, double, double, double);
using FnY = R16 (*)(void*, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                    double, double, double, double, double, double, double, double);

// Typed forwarding of one method: Win64 arguments -> AAPCS64 registers (integers in x1..x7, floats in d0..d7, in the
// order the signature lists them), with the three ABI differences resolved:
//  - an interface return (ISteamClient::GetISteam*) is wrapped in a guest proxy of the version the guest asked for;
//  - a const char* return is copied into guest memory;
//  - CSteamID / CGameID (8-byte classes with constructors) come back through a hidden pointer in MSVC (rdx, returned
//    in rax) and in x0 in Itanium; the 16-byte InputAnalogActionData_t likewise.
bool CallTyped(SteamApiAdapter& a, X64CpuState& cpu, X64HybridExecutor& e, void* native, const SteamMethodSig& m) {
    const char* sig = m.sig;
    const char ret = sig[0];
    const char* args = sig + 2;
    int pos = 1;  // Win64 argument position (0 = this)
    uint64_t sret = 0;
    if (ret == 'C' || ret == 'Y') sret = e.Arg(pos++);
    uint64_t ints[7] = {};
    uint64_t fps[8] = {};
    int ni = 0, nf = 0;
    uint64_t version_va = 0;
    bool unsupported = ret == 'x';
    std::vector<std::unique_ptr<Bounce>> bounces;
    for (const char* k = args; *k && !unsupported; ++k, ++pos) {
        switch (*k) {
            case 'f': case 'd': {
                uint64_t bits = 0;
                if (pos < 4) std::memcpy(&bits, &cpu.ymm[pos], *k == 'f' ? 4 : 8);
                else bits = *k == 'f' ? (e.Arg(pos) & 0xFFFFFFFFull) : e.Arg(pos);
                if (nf >= 8) unsupported = true; else fps[nf++] = bits;
                break;
            }
            case 'h': {  // SteamAPIWarningMessageHook_t: a guest function the native client cannot call
                const uint64_t fn = e.Arg(pos);
                a.warning_hook = fn;
                g_hook_adapter = fn ? &a : nullptr;
                if (ni >= 7) unsupported = true; else ints[ni++] = fn ? reinterpret_cast<uint64_t>(&WarningThunk) : 0;
                break;
            }
            case 'p': case 'V': {
                const uint64_t v = e.Arg(pos);
                if (*k == 'V') version_va = v;
                const uint64_t hint = (*k == 'p' && k[1] == 'q') ? e.Arg(pos + 1) : 0;
                if (ni >= 7) unsupported = true; else ints[ni++] = BounceGuestPointer(e, v, bounces, hint);
                break;
            }
            case 'b': if (ni >= 7) unsupported = true; else ints[ni++] = e.Arg(pos) & 0xFFull; break;
            case 'w': if (ni >= 7) unsupported = true; else ints[ni++] = e.Arg(pos) & 0xFFFFull; break;
            case 'q': if (ni >= 7) unsupported = true; else ints[ni++] = e.Arg(pos); break;
            default: unsupported = true; break;  // struct by value / guest callbacks: no honest translation
        }
    }
    if (unsupported) {
        std::fprintf(stderr, "[steam_api64] unsupported method %s (%s): not forwarded\n", m.name, m.sig);
        cpu.gpr[X64CpuState::RAX] = 0;
        return true;
    }
    double d[8];
    for (int i = 0; i < 8; ++i) std::memcpy(&d[i], &fps[i], 8);
    void** vt = *reinterpret_cast<void***>(native);
    void* fn = vt[m.native];
    InDispatch scope;
    uint64_t r = 0;
    double rd = 0;
    R16 r16{};
    if (ret == 'f' || ret == 'd')
        rd = reinterpret_cast<FnD>(fn)(native, ints[0], ints[1], ints[2], ints[3], ints[4], ints[5], ints[6], d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
    else if (ret == 'Y')
        r16 = reinterpret_cast<FnY>(fn)(native, ints[0], ints[1], ints[2], ints[3], ints[4], ints[5], ints[6], d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
    else
        r = reinterpret_cast<FnU>(fn)(native, ints[0], ints[1], ints[2], ints[3], ints[4], ints[5], ints[6], d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
    for (const auto& b : bounces) {
        if (b->data != b->original) e.WriteMem(b->va, b->data.data(), b->data.size() - 1);
    }
    switch (ret) {
        case 'v': break;
        case 'b': cpu.gpr[X64CpuState::RAX] = r & 0xFF; break;
        case 'i': cpu.gpr[X64CpuState::RAX] = r & 0xFFFFFFFFull; break;
        case 'q': cpu.gpr[X64CpuState::RAX] = r; break;
        case 'f': case 'd': {
            std::memset(&cpu.ymm[0], 0, sizeof(cpu.ymm[0]));
            std::memcpy(&cpu.ymm[0], &rd, ret == 'f' ? 4 : 8);  // s0 is the low half of d0
            break;
        }
        case 's': cpu.gpr[X64CpuState::RAX] = GuestCopyOfCString(a, e, reinterpret_cast<const char*>(r)); break;
        case 'I': {
            const std::string version = ReadGuestVersion(e, version_va);
            cpu.gpr[X64CpuState::RAX] = SteamApiProxyFor(a, e, reinterpret_cast<void*>(r), version);
            break;
        }
        case 'C': e.WriteU64(sret, r); cpu.gpr[X64CpuState::RAX] = sret; break;
        case 'Y': e.WriteU64(sret, r16.lo); e.WriteU64(sret + 8, r16.hi); cpu.gpr[X64CpuState::RAX] = sret; break;
        default: break;
    }
    return true;
}

// ISteamUtils::GetAPICallResult(call, out, size, id, failed), for a guest that polls instead of registering a
// CCallResult: the client fills its own layout and the guest gets the Windows one. False: nothing to convert.
bool CallResultConverted(X64CpuState& cpu, X64HybridExecutor& e, void* native, const SteamMethodSig& m) {
    if (std::strcmp(m.name, "GetAPICallResult") != 0) return false;
    const SteamCallbackLayout* l = CallbackLayout(static_cast<int32_t>(e.Arg(4)), static_cast<int32_t>(e.Arg(3)));
    if (!l || !e.Arg(2)) return false;
    std::vector<uint8_t> mac(static_cast<size_t>(l->mac_size), 0);
    bool failed = false;
    using Fn = bool (*)(void*, uint64_t, void*, int32_t, int32_t, bool*);
    const bool done = reinterpret_cast<Fn>((*reinterpret_cast<void***>(native))[m.native])(native, e.Arg(1), mac.data(), l->mac_size, l->id, &failed);
    if (done) {
        const std::vector<uint8_t> win = ToWindowsLayout(*l, mac.data());
        e.WriteMem(e.Arg(2), win.data(), win.size());
    }
    if (const uint8_t f = failed; e.Arg(5)) e.WriteMem(e.Arg(5), &f, 1);
    cpu.gpr[X64CpuState::RAX] = done;
    return true;
}

// Test isolation: true when the call was answered here and must not reach the native client.
bool AnswerIsolated(SteamApiAdapter& a, X64CpuState& cpu, X64HybridExecutor& e, void* native, const std::string& version,
                    const SteamMethodSig* m) {
    if (!a.isolation) return false;
    const SteamIsolation::Result r = a.isolation->Call(version, m ? m->name : nullptr, m ? m->native : -1, cpu, e, native);
    if (r.forward) return false;
    const char ret = m ? m->sig[0] : 'q';
    uint64_t v = r.text ? GuestCopyOfCString(a, e, r.text) : r.value;
    if (ret == 'f' || ret == 'd') std::memset(&cpu.ymm[0], 0, sizeof(cpu.ymm[0]));
    if (ret == 'C' || ret == 'Y') {  // returned through the hidden pointer
        const uint64_t sret = e.Arg(1);
        e.WriteU64(sret, 0);
        if (ret == 'Y') e.WriteU64(sret + 8, 0);
        v = sret;
    }
    cpu.gpr[X64CpuState::RAX] = v;
    return true;
}

// Delivers what the isolation produced, as SteamAPI_RunCallbacks does with Steam's own messages.
void DeliverIsolated(SteamApiAdapter& a) {
    if (!a.isolation) return;
    auto fit = [](SteamIsolation::Message& msg, GuestCallback* c) {
        msg.data.resize(std::max<size_t>(msg.data.size(), static_cast<size_t>(std::max(GuestGetSize(c), 0))));
        return msg.data.data();
    };
    std::vector<uint64_t> waiting;
    {
        std::lock_guard<std::mutex> lk(a.mu);
        for (const auto& r : a.local_results) waiting.push_back(r.first);
    }
    for (uint64_t call : waiting) {
        GuestCallback* c = nullptr;
        {
            std::lock_guard<std::mutex> lk(a.mu);
            const auto it = a.local_results.find(call);  // an earlier callback may have cancelled it
            if (it == a.local_results.end()) continue;
            c = it->second;
            a.local_results.erase(it);
        }
        if (auto msg = a.isolation->TakeCallResult(call)) GuestRunResult(c, fit(*msg, c), false, call);
        if (a.failed) return;
    }
    for (SteamIsolation::Message& msg : a.isolation->TakeBroadcasts()) {
        std::vector<GuestCallback*> listeners;
        {
            std::lock_guard<std::mutex> lk(a.mu);
            for (const auto& c : a.callbacks)
                if ((c.second->target.flags & sb::kCallbackFlagRegistered) && c.second->target.callback_id == msg.callback_id)
                    listeners.push_back(c.second.get());
        }
        for (GuestCallback* c : listeners) {
            if (c->target.flags & sb::kCallbackFlagRegistered) GuestRun(c, fit(msg, c));
            if (a.failed) return;
        }
    }
}

// Forwards proxy slot `slot` of an interface version with no typed table: integer arguments only, guest pointers bounced.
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
    if (!options.isolation_dir.empty()) A->isolation = std::make_unique<SteamIsolation>(options.isolation_dir, options.isolation_invites);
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
        // A successful Init leaves steamclient64.dll mapped in the process: the original steam_api64.dll
        // loads it (LoadLibraryExA, 0x13b406e17) and only frees it on failure or in SteamAPI_Shutdown. The game
        // checks it right after Init (AoMRT 0x1401587e6: GetModuleHandleA("steamclient64.dll") and
        // GetProcAddress(.., "Steam_FreeLastCallback"), both XOR-obfuscated names; NULL reports -41 to its
        // tamper flag). The module is the loader view of the host steamclient; its exports are the ones
        // steam_api64 resolves from it.
        // DEVIATION (Mac): it stays registered after SteamAPI_Shutdown, like steamclient.dylib stays loaded.
        if (r == sb::InitResult::OK && !e.LoaderModuleBase("steamclient64.dll")) {
            for (const char* fn : {"CreateInterface", "Steam_BGetCallback", "Steam_FreeLastCallback",
                                   "Steam_GetAPICallResult", "Steam_ReleaseThreadLocalMemory"})
                e.AddLoaderExport("steamclient64.dll", fn);
            e.AddLoaderModule("steamclient64.dll");
        }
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
    reg("SteamAPI_RunCallbacks", [A, finish](X64CpuState&, X64HybridExecutor& e) {
        static const bool trace = std::getenv("MACKY_STEAM_TRACE") != nullptr;
        if (trace) { std::fprintf(stderr, "[steam_trace] tid=0x%x SteamAPI_RunCallbacks enter\n", e.CurrentThreadId()); std::fflush(stderr); }
        sb::SteamAPI_RunCallbacks();
        if (!A->failed) DeliverIsolated(*A);
        if (trace) { std::fprintf(stderr, "[steam_trace] tid=0x%x SteamAPI_RunCallbacks exit\n", e.CurrentThreadId()); std::fflush(stderr); }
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
        if (A->isolation && SteamIsolation::IsLocalCall(e.Arg(1))) {
            std::lock_guard<std::mutex> lk(A->mu);
            A->local_results[e.Arg(1)] = c;
            return true;
        }
        sb::SteamAPI_RegisterCallResult(&c->target, e.Arg(1));
        return finish(true);
    });
    reg("SteamAPI_UnregisterCallResult", [A, finish](X64CpuState&, X64HybridExecutor& e) {
        const uint64_t g = e.Arg(0);
        if (!g) return true;
        if (A->isolation && SteamIsolation::IsLocalCall(e.Arg(1))) {
            std::lock_guard<std::mutex> lk(A->mu);
            A->local_results.erase(e.Arg(1));
            return true;
        }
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
        reg(name, [A, slot, ret, finish](X64CpuState& cpu, X64HybridExecutor& e) {
            // Interface versions with a generated table get typed marshaling; any other version keeps the generic
            // integer-only forwarding.
            void* native = nullptr;
            std::string version;
            {
                std::lock_guard<std::mutex> lk(A->mu);
                const auto it = A->proxy_by_guest.find(e.Arg(0));
                if (it != A->proxy_by_guest.end()) { native = it->second.native; version = it->second.version; }
            }
            if (!native) { ret(cpu, 0); return false; }
            if (const SteamIfaceTable* t = FindIfaceTable(version)) {
                if (slot >= t->native_count) { ret(cpu, 0); return false; }  // no such method in this version
                static const bool trace = std::getenv("MACKY_STEAM_TRACE") != nullptr;
                if (trace) {
                    std::fprintf(stderr, "[steam_trace] tid=0x%x %s::%s (slot=%d native=%d sig=%s) args=0x%llx,0x%llx,0x%llx\n",
                                 e.CurrentThreadId(), version.c_str(), t->methods[slot].name, slot, t->methods[slot].native,
                                 t->methods[slot].sig, (unsigned long long)e.Arg(1), (unsigned long long)e.Arg(2),
                                 (unsigned long long)e.Arg(3));
                    std::fflush(stderr);
                }
                const SteamMethodSig& m = t->methods[slot];
                if (AnswerIsolated(*A, cpu, e, native, version, &m)) return finish(true);
                if (CallResultConverted(cpu, e, native, m)) return finish(true);
                const bool done = CallTyped(*A, cpu, e, native, m);
                if (A->isolation && std::strcmp(m.name, "GetQuota") == 0) A->isolation->FixQuota(e);
                return finish(done);
            }
            static const bool trace = std::getenv("MACKY_STEAM_TRACE") != nullptr;
            if (trace) {
                std::fprintf(stderr, "[steam_trace] tid=0x%x %s::slot_%d (untyped CallNative) args=0x%llx,0x%llx,0x%llx\n",
                             e.CurrentThreadId(), version.c_str(), slot, (unsigned long long)e.Arg(1),
                             (unsigned long long)e.Arg(2), (unsigned long long)e.Arg(3));
                std::fflush(stderr);
            }
            if (AnswerIsolated(*A, cpu, e, native, version, nullptr)) return finish(true);
            bool ok = false;
            const uint64_t r = CallNative(*A, e, slot, ok);
            ret(cpu, r);
            return finish(ok);
        });
    }
    return A;
}

} // namespace macky
