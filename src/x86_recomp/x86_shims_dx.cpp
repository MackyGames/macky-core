#include "macky/x86_hybrid.hpp"
#include "macky/win32_system.hpp"
#include "x86_com.hpp"
#include "x86_d3d9_bridge.hpp"
#include "x86_ddraw.hpp"
#include "x86_dinput8.hpp"
#include "macky/d3d9.hpp"
#include "macky/dsound.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

namespace macky {

namespace {

constexpr uint32_t kErrNoInterface = 0x80004002u;
constexpr uint32_t kD3dErrInvalidCall = static_cast<uint32_t>(D3DERR_INVALIDCALL);
constexpr uint32_t kD3dErrNotAvailable = 0x8876086Au;

// MACKY_DUMP_AUDIO also logs the guest's DirectSound traffic (formats, Play, the first Locks).
bool AudioTraceOn() {
    static const bool on = [] { const char* v = std::getenv("MACKY_DUMP_AUDIO"); return v && v[0]; }();
    return on;
}

struct LockedSoundBuffer {
    void* host_p1 = nullptr;
    uint32_t guest_p1 = 0;
    uint32_t bytes1 = 0;
    void* host_p2 = nullptr;
    uint32_t guest_p2 = 0;
    uint32_t bytes2 = 0;
    uint32_t staging_va = 0;
    uint32_t staging_cap = 0;
};

struct DirectXBridgeState {
    uint32_t dsound_vtable_va = 0;
    uint32_t dsb_vtable_va = 0;
    uint32_t dsb3d_vtable_va = 0;
    uint32_t ds3dl_vtable_va = 0;
    uint32_t d3d9_vtable_va = 0;
    uint32_t shader_validator_vtable_va = 0;
    uint32_t ds_create_count = 0;

    std::unordered_map<uint32_t, IDirectSound*> ds_map;
    std::unordered_map<uint32_t, IDirectSoundBuffer*> dsb_map;
    std::unordered_map<uint32_t, IDirectSound3DBuffer*> dsb3d_map;
    std::unordered_map<uint32_t, IDirectSound3DListener*> ds3dl_map;
    std::unordered_map<uint32_t, LockedSoundBuffer> dsb_locks;
    std::unordered_map<uint32_t, WAVEFORMATEX> dsb_formats;
    std::unordered_map<uint32_t, DWORD> dsb_sizes;
    // Audio runs on the executor's virtual clock, so threads that poll GetCurrentPosition behave
    // the same on every run (docs/sintomas.md, "Each run fails in a different place"). Each
    // native IDirectSound is in external-clock mode: before any buffer call, the virtual time
    // elapsed since the last one is mixed into its CoreAudio FIFO, which moves the play cursors.
    // Pure computation on this thread: no lock is shared with the CoreAudio callback.
    struct AudioClock {
        uint64_t origin_us = 0;
        uint64_t mixed_frames = 0;
    };
    std::unordered_map<uint32_t, AudioClock> ds_clocks;

    // Called from DirectSound imports, i.e. on a guest thread's fiber. Deterministic clock: the
    // device paces a guest clock that runs ahead of real time (AdvanceClock waits on the host; the
    // guest state never sees it). Wall sync: the executor already keeps the clock on real time, so
    // waiting on the host here only froze every guest thread (all fibers share one host thread)
    // and fed the catch-up that caused the next wait. There the import never waits: it mixes what
    // the device has room for and leaves the rest (at most kMaxPendingMs) for the next call; the
    // cursors follow the device, as on a real sound card.
    static constexpr uint32_t kMaxPendingMs = 50;
    void PumpAudio(X86HybridExecutor& e) {
        const uint64_t now = e.PeekVirtualMicros(); // Peek: must not bump the guest's clock
        const bool no_wait = e.GetClockPolicy() == X86HybridExecutor::ClockPolicy::kWallSync;
        for (auto& [ds_va, ds] : ds_map) {
            auto ck = ds_clocks.find(ds_va);
            if (!ds || ck == ds_clocks.end() || now <= ck->second.origin_us) continue;
            const uint64_t target = (now - ck->second.origin_us) * ds->OutputSampleRate() / 1000000ull;
            const uint32_t max_pending = ds->OutputSampleRate() * kMaxPendingMs / 1000u;
            while (target > ck->second.mixed_frames) {
                const uint64_t n = std::min<uint64_t>(target - ck->second.mixed_frames, 0x7fffffffu);
                if (!no_wait) {
                    ds->AdvanceClock(static_cast<uint32_t>(n));
                    ck->second.mixed_frames += n;
                    continue;
                }
                const uint32_t done = ds->AdvanceClockNoWait(static_cast<uint32_t>(n), max_pending);
                if (done == 0) break; // device full: the rest waits for the next call
                ck->second.mixed_frames += done;
            }
        }
    }
    std::unordered_map<uint32_t, IDirect3D9*> d3d9_map;

    // CheckDeviceFormat answers D3DERR_NOTAVAILABLE, grouped by (AdapterFmt, Usage, RType,
    // CheckFmt): one compact stderr summary when the state goes away (what a game asked for and
    // did not get, without a log line per call).
    std::map<std::array<uint32_t, 4>, uint32_t> format_rejects;

    ~DirectXBridgeState() {
        if (format_rejects.empty()) return;
        uint64_t total = 0;
        for (const auto& kv : format_rejects) total += kv.second;
        std::fprintf(stderr, "[x86 D3D9] CheckDeviceFormat NOTAVAILABLE: %llu calls, %zu distinct (adapter_fmt/usage/rtype/fmt x n):",
                     static_cast<unsigned long long>(total), format_rejects.size());
        for (const auto& kv : format_rejects)
            std::fprintf(stderr, " %u/0x%x/%u/%u x%u", kv.first[0], kv.first[1], kv.first[2], kv.first[3], kv.second);
        std::fprintf(stderr, "\n");
    }

    uint32_t AllocComObject(X86HybridExecutor& exec, uint32_t vtable_va) {
        const uint32_t obj_va = exec.GuestAlloc(16u);
        if (obj_va) {
            exec.WriteGuestU32(obj_va, vtable_va);
            exec.WriteGuestU32(obj_va + 4u, 1u); // refcount
        }
        return obj_va;
    }
};

float U32ToFloat(uint32_t bits) {
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

uint32_t FloatToU32(float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

uint32_t BuildVtable(X86HybridExecutor& exec,
                     const std::string& prefix,
                     const std::vector<X86HybridExecutor::ImportHandler>& slots) {
    const uint32_t table_va = exec.GuestAlloc(static_cast<uint32_t>(slots.size() * 4u));
    if (!table_va) {
        return 0;
    }
    for (size_t i = 0; i < slots.size(); ++i) {
        const std::string name = prefix + "::slot" + std::to_string(i);
        const uint32_t tramp_va = exec.RegisterSyntheticTrampoline(name, slots[i]);
        exec.WriteGuestU32(table_va + static_cast<uint32_t>(i * 4u), tramp_va);
    }
    return table_va;
}

bool PopArgs(HybridCpuState& cpu, X86HybridExecutor& exec, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        uint32_t tmp = 0;
        if (!exec.Pop32(cpu, tmp)) {
            return false;
        }
    }
    return true;
}

uint32_t EnsureDs3dListenerVtable(X86HybridExecutor& exec, const std::shared_ptr<DirectXBridgeState>& st) {
    if (st->ds3dl_vtable_va) {
        return st->ds3dl_vtable_va;
    }
    std::vector<X86HybridExecutor::ImportHandler> slots(18);
    // 0: QueryInterface(this, riid, ppv)
    slots[0] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, riid = 0, ppv = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, riid) || !e.Pop32(cpu, ppv)) return false;
        (void)self; (void)riid;
        if (ppv) e.WriteGuestU32(ppv, 0u);
        cpu.regs[0] = kErrNoInterface;
        return true;
    };
    // 1: AddRef
    slots[1] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0;
        if (!e.Pop32(cpu, self)) return false;
        (void)self;
        cpu.regs[0] = 2u;
        return true;
    };
    // 2: Release
    slots[2] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0;
        if (!e.Pop32(cpu, self)) return false;
        (void)self;
        cpu.regs[0] = 1u;
        return true;
    };
    // Generic getters: slots 3,4,5,7,8,9 (2 args), slot 6 GetOrientation (3 args)
    for (size_t idx : {size_t{3}, size_t{4}, size_t{5}, size_t{7}, size_t{8}, size_t{9}}) {
        slots[idx] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            if (!PopArgs(cpu, e, 2)) return false;
            cpu.regs[0] = static_cast<uint32_t>(DS_OK);
            return true;
        };
    }
    slots[6] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 3)) return false;
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 10: SetAllParameters (3 args)
    slots[10] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 3)) return false;
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 11: SetDistanceFactor(this, dist, apply)
    slots[11] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, dist_bits = 0, apply = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, dist_bits) || !e.Pop32(cpu, apply)) return false;
        auto it = st->ds3dl_map.find(self);
        cpu.regs[0] = (it != st->ds3dl_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetDistanceFactor(U32ToFloat(dist_bits), apply))
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 12: SetDopplerFactor (3 args)
    slots[12] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 3)) return false;
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 13: SetOrientation(this, xf, yf, zf, xt, yt, zt, apply)
    slots[13] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, xf = 0, yf = 0, zf = 0, xt = 0, yt = 0, zt = 0, apply = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, xf) || !e.Pop32(cpu, yf) || !e.Pop32(cpu, zf) ||
            !e.Pop32(cpu, xt) || !e.Pop32(cpu, yt) || !e.Pop32(cpu, zt) || !e.Pop32(cpu, apply)) return false;
        auto it = st->ds3dl_map.find(self);
        cpu.regs[0] = (it != st->ds3dl_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetOrientation(
                                U32ToFloat(xf), U32ToFloat(yf), U32ToFloat(zf),
                                U32ToFloat(xt), U32ToFloat(yt), U32ToFloat(zt), apply))
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 14: SetPosition(this, x, y, z, apply)
    slots[14] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, x = 0, y = 0, z = 0, apply = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, x) || !e.Pop32(cpu, y) ||
            !e.Pop32(cpu, z) || !e.Pop32(cpu, apply)) return false;
        auto it = st->ds3dl_map.find(self);
        cpu.regs[0] = (it != st->ds3dl_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetPosition(U32ToFloat(x), U32ToFloat(y), U32ToFloat(z), apply))
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 15: SetRolloffFactor(this, rolloff, apply)
    slots[15] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, rf = 0, apply = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, rf) || !e.Pop32(cpu, apply)) return false;
        auto it = st->ds3dl_map.find(self);
        cpu.regs[0] = (it != st->ds3dl_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetRolloffFactor(U32ToFloat(rf), apply))
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 16: SetVelocity(this, x, y, z, apply)
    slots[16] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, x = 0, y = 0, z = 0, apply = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, x) || !e.Pop32(cpu, y) ||
            !e.Pop32(cpu, z) || !e.Pop32(cpu, apply)) return false;
        auto it = st->ds3dl_map.find(self);
        cpu.regs[0] = (it != st->ds3dl_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetVelocity(U32ToFloat(x), U32ToFloat(y), U32ToFloat(z), apply))
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 17: CommitDeferredSettings(this)
    slots[17] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0;
        if (!e.Pop32(cpu, self)) return false;
        auto it = st->ds3dl_map.find(self);
        cpu.regs[0] = (it != st->ds3dl_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->CommitDeferredSettings())
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    st->ds3dl_vtable_va = BuildVtable(exec, "IDirectSound3DListener", slots);
    return st->ds3dl_vtable_va;
}

uint32_t EnsureDs3dBufferVtable(X86HybridExecutor& exec, const std::shared_ptr<DirectXBridgeState>& st) {
    if (st->dsb3d_vtable_va) {
        return st->dsb3d_vtable_va;
    }
    std::vector<X86HybridExecutor::ImportHandler> slots(21);
    slots[0] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, riid = 0, ppv = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, riid) || !e.Pop32(cpu, ppv)) return false;
        (void)self; (void)riid;
        if (ppv) e.WriteGuestU32(ppv, 0u);
        cpu.regs[0] = kErrNoInterface;
        return true;
    };
    slots[1] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 1)) return false;
        cpu.regs[0] = 2u;
        return true;
    };
    slots[2] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 1)) return false;
        cpu.regs[0] = 1u;
        return true;
    };
    for (size_t idx : {size_t{3}, size_t{5}, size_t{6}, size_t{7}, size_t{8}, size_t{9}, size_t{10}, size_t{11}}) {
        slots[idx] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            if (!PopArgs(cpu, e, 2)) return false;
            cpu.regs[0] = static_cast<uint32_t>(DS_OK);
            return true;
        };
    }
    slots[4] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 3)) return false;
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    slots[12] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 3)) return false;
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    slots[13] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 4)) return false;
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    slots[14] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 5)) return false;
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    slots[15] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 3)) return false;
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 16: SetMaxDistance(this, dist, apply)
    slots[16] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, dist = 0, apply = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, dist) || !e.Pop32(cpu, apply)) return false;
        auto it = st->dsb3d_map.find(self);
        cpu.regs[0] = (it != st->dsb3d_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetMaxDistance(U32ToFloat(dist), apply))
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 17: SetMinDistance(this, dist, apply)
    slots[17] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, dist = 0, apply = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, dist) || !e.Pop32(cpu, apply)) return false;
        auto it = st->dsb3d_map.find(self);
        cpu.regs[0] = (it != st->dsb3d_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetMinDistance(U32ToFloat(dist), apply))
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 18: SetMode(this, mode, apply)
    slots[18] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, mode = 0, apply = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, mode) || !e.Pop32(cpu, apply)) return false;
        auto it = st->dsb3d_map.find(self);
        cpu.regs[0] = (it != st->dsb3d_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetMode(mode, apply))
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 19: SetPosition(this, x, y, z, apply)
    slots[19] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, x = 0, y = 0, z = 0, apply = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, x) || !e.Pop32(cpu, y) ||
            !e.Pop32(cpu, z) || !e.Pop32(cpu, apply)) return false;
        auto it = st->dsb3d_map.find(self);
        cpu.regs[0] = (it != st->dsb3d_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetPosition(U32ToFloat(x), U32ToFloat(y), U32ToFloat(z), apply))
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 20: SetVelocity(this, x, y, z, apply)
    slots[20] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, x = 0, y = 0, z = 0, apply = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, x) || !e.Pop32(cpu, y) ||
            !e.Pop32(cpu, z) || !e.Pop32(cpu, apply)) return false;
        auto it = st->dsb3d_map.find(self);
        cpu.regs[0] = (it != st->dsb3d_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetVelocity(U32ToFloat(x), U32ToFloat(y), U32ToFloat(z), apply))
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    st->dsb3d_vtable_va = BuildVtable(exec, "IDirectSound3DBuffer", slots);
    return st->dsb3d_vtable_va;
}

uint32_t EnsureDsbVtable(X86HybridExecutor& exec, const std::shared_ptr<DirectXBridgeState>& st) {
    if (st->dsb_vtable_va) {
        return st->dsb_vtable_va;
    }
    std::vector<X86HybridExecutor::ImportHandler> slots(21);
    // 0: QueryInterface(this, riid, ppv)
    slots[0] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, riid = 0, ppv = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, riid) || !e.Pop32(cpu, ppv)) return false;
        uint32_t d1 = 0;
        if (riid) e.ReadGuestU32(riid, d1);
        auto it = st->dsb_map.find(self);
        if (it != st->dsb_map.end() && it->second && ppv) {
            if (d1 == 0x279AFA86u) { // IID_IDirectSound3DBuffer
                IDirectSound3DBuffer* b3d = it->second->As3DBuffer();
                const uint32_t vt = EnsureDs3dBufferVtable(e, st);
                const uint32_t obj = st->AllocComObject(e, vt);
                if (b3d && obj) {
                    st->dsb3d_map[obj] = b3d;
                    e.WriteGuestU32(ppv, obj);
                    cpu.regs[0] = static_cast<uint32_t>(DS_OK);
                    return true;
                }
            } else if (d1 == 0x279AFA84u) { // IID_IDirectSound3DListener
                IDirectSound3DListener* l3d = it->second->As3DListener();
                const uint32_t vt = EnsureDs3dListenerVtable(e, st);
                const uint32_t obj = st->AllocComObject(e, vt);
                if (l3d && obj) {
                    st->ds3dl_map[obj] = l3d;
                    e.WriteGuestU32(ppv, obj);
                    cpu.regs[0] = static_cast<uint32_t>(DS_OK);
                    return true;
                }
            } else if (d1 == 0x00000000u || d1 == 0x279AFA85u) {
                e.WriteGuestU32(ppv, self);
                cpu.regs[0] = static_cast<uint32_t>(DS_OK);
                return true;
            }
        }
        if (ppv) e.WriteGuestU32(ppv, 0u);
        cpu.regs[0] = kErrNoInterface;
        return true;
    };
    // 1: AddRef
    slots[1] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0;
        if (!e.Pop32(cpu, self)) return false;
        uint32_t rc = 1;
        e.ReadGuestU32(self + 4u, rc);
        ++rc;
        e.WriteGuestU32(self + 4u, rc);
        cpu.regs[0] = rc;
        return true;
    };
    // 2: Release
    slots[2] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0;
        if (!e.Pop32(cpu, self)) return false;
        uint32_t rc = 1;
        e.ReadGuestU32(self + 4u, rc);
        rc = (rc > 0) ? (rc - 1u) : 0u;
        e.WriteGuestU32(self + 4u, rc);
        if (rc == 0) {
            auto it = st->dsb_map.find(self);
            if (it != st->dsb_map.end() && it->second) {
                it->second->Release();
                st->dsb_map.erase(it);
            }
            st->dsb_locks.erase(self);
            st->dsb_formats.erase(self);
            st->dsb_sizes.erase(self);
        }
        cpu.regs[0] = rc;
        return true;
    };
    // 3: GetCaps(this, pDSBCaps)
    slots[3] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, caps_va = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, caps_va)) return false;
        if (caps_va) {
            uint32_t sz = 0;
            e.ReadGuestU32(caps_va, sz);
            if (sz >= 20u) {
                e.WriteGuestU32(caps_va + 4u, DSBCAPS_CTRLVOLUME | DSBCAPS_CTRLPAN | DSBCAPS_CTRLFREQUENCY);
                auto sit = st->dsb_sizes.find(self);
                e.WriteGuestU32(caps_va + 8u, (sit != st->dsb_sizes.end()) ? sit->second : 0u);
                e.WriteGuestU32(caps_va + 12u, 0u);
                e.WriteGuestU32(caps_va + 16u, 0u);
            }
        }
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 4: GetCurrentPosition(this, pPlay, pWrite)
    slots[4] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, pplay = 0, pwrite = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, pplay) || !e.Pop32(cpu, pwrite)) return false;
        DWORD play_c = 0, write_c = 0;
        HRESULT hr = DSERR_INVALIDPARAM;
        st->PumpAudio(e);
        auto it = st->dsb_map.find(self);
        if (it != st->dsb_map.end() && it->second) {
            hr = it->second->GetCurrentPosition(&play_c, &write_c);
        }
        if (pplay) e.WriteGuestU32(pplay, play_c);
        if (pwrite) e.WriteGuestU32(pwrite, write_c);
        cpu.regs[0] = static_cast<uint32_t>(hr);
        return true;
    };
    // 5: GetFormat(this, pwfx, sizeAlloc, pSizeWritten)
    slots[5] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, pwfx = 0, alloc_sz = 0, pwritten = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, pwfx) || !e.Pop32(cpu, alloc_sz) || !e.Pop32(cpu, pwritten)) {
            return false;
        }
        WAVEFORMATEX fmt{};
        fmt.wFormatTag = 1;
        fmt.nChannels = 2;
        fmt.nSamplesPerSec = 44100;
        fmt.wBitsPerSample = 16;
        fmt.nBlockAlign = 4;
        fmt.nAvgBytesPerSec = 176400;
        auto it = st->dsb_formats.find(self);
        if (it != st->dsb_formats.end()) {
            fmt = it->second;
        }
        const uint32_t kWfxSize = 18u;
        if (pwfx && alloc_sz > 0) {
            e.WriteGuestBytes(pwfx, &fmt, std::min<uint32_t>(alloc_sz, kWfxSize));
        }
        if (pwritten) e.WriteGuestU32(pwritten, kWfxSize);
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 6..8: GetVolume / GetPan / GetFrequency
    for (size_t idx : {size_t{6}, size_t{7}, size_t{8}}) {
        slots[idx] = [st, idx](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            uint32_t self = 0, out_va = 0;
            if (!e.Pop32(cpu, self) || !e.Pop32(cpu, out_va)) return false;
            auto it = st->dsb_map.find(self);
            if (it == st->dsb_map.end() || !it->second || !out_va) {
                cpu.regs[0] = static_cast<uint32_t>(DSERR_INVALIDPARAM);
                return true;
            }
            HRESULT hr = DS_OK;
            uint32_t value = 0;
            if (idx == 6) {
                LONG v = 0;
                hr = it->second->GetVolume(&v);
                value = static_cast<uint32_t>(v);
            } else if (idx == 7) {
                LONG v = 0;
                hr = it->second->GetPan(&v);
                value = static_cast<uint32_t>(v);
            } else {
                DWORD v = 0;
                hr = it->second->GetFrequency(&v);
                value = v;
            }
            e.WriteGuestU32(out_va, value);
            cpu.regs[0] = static_cast<uint32_t>(hr);
            return true;
        };
    }
    // 9: GetStatus(this, pStatus)
    slots[9] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, pstatus = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, pstatus)) return false;
        DWORD status = 0;
        HRESULT hr = DSERR_INVALIDPARAM;
        st->PumpAudio(e);
        auto it = st->dsb_map.find(self);
        if (it != st->dsb_map.end() && it->second) {
            hr = it->second->GetStatus(&status);
        }
        if (pstatus) e.WriteGuestU32(pstatus, status);
        cpu.regs[0] = static_cast<uint32_t>(hr);
        return true;
    };
    // 10: Initialize(this, pDS, pDesc)
    slots[10] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 3)) return false;
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 11: Lock(this, offset, bytes, pp1, pb1, pp2, pb2, flags)
    slots[11] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, offset = 0, bytes = 0, pp1 = 0, pb1 = 0, pp2 = 0, pb2 = 0, flags = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, offset) || !e.Pop32(cpu, bytes) ||
            !e.Pop32(cpu, pp1) || !e.Pop32(cpu, pb1) || !e.Pop32(cpu, pp2) ||
            !e.Pop32(cpu, pb2) || !e.Pop32(cpu, flags)) {
            return false;
        }
        st->PumpAudio(e);
        auto it = st->dsb_map.find(self);
        if (it == st->dsb_map.end() || !it->second) {
            cpu.regs[0] = static_cast<uint32_t>(DSERR_INVALIDPARAM);
            return true;
        }
        void* hp1 = nullptr;
        void* hp2 = nullptr;
        DWORD hb1 = 0, hb2 = 0;
        const HRESULT hr = it->second->Lock(offset, bytes, &hp1, &hb1, pp2 ? &hp2 : nullptr, pb2 ? &hb2 : nullptr, flags);
        if (hr != DS_OK) {
            cpu.regs[0] = static_cast<uint32_t>(hr);
            return true;
        }
        if (AudioTraceOn()) {
            static std::unordered_map<uint32_t, uint32_t> n_locks;
            if (++n_locks[self] <= 40u) {
                DWORD pc = 0, wc = 0;
                it->second->GetCurrentPosition(&pc, &wc);
                std::fprintf(stderr, "[audio-trace] Lock dsb=0x%08x off=%u bytes=%u flags=%u -> %u+%u play=%u write=%u vt=%.3fs\n",
                             self, offset, bytes, flags, hb1, hb2, pc, wc, e.PeekVirtualMicros() / 1e6);
            }
        }
        auto& lk = st->dsb_locks[self];
        const uint32_t total = hb1 + hb2;
        if (total > lk.staging_cap) {
            lk.staging_va = e.GuestAlloc(std::max(total, 64u));
            lk.staging_cap = lk.staging_va ? std::max(total, 64u) : 0u;
        }
        if (!lk.staging_va) {
            cpu.regs[0] = static_cast<uint32_t>(DSERR_GENERIC);
            return true;
        }
        lk.host_p1 = hp1;
        lk.bytes1 = hb1;
        lk.guest_p1 = lk.staging_va;
        if (hp1 && hb1 > 0) {
            e.WriteGuestBytes(lk.guest_p1, hp1, hb1);
        }
        lk.host_p2 = hp2;
        lk.bytes2 = hb2;
        lk.guest_p2 = (hp2 && hb2 > 0) ? (lk.staging_va + hb1) : 0u;
        if (hp2 && hb2 > 0) {
            e.WriteGuestBytes(lk.guest_p2, hp2, hb2);
        }
        if (pp1) e.WriteGuestU32(pp1, lk.guest_p1);
        if (pb1) e.WriteGuestU32(pb1, hb1);
        if (pp2) e.WriteGuestU32(pp2, lk.guest_p2);
        if (pb2) e.WriteGuestU32(pb2, hb2);
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 12: Play(this, res1, priority, flags)
    slots[12] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, res1 = 0, prio = 0, flags = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, res1) || !e.Pop32(cpu, prio) || !e.Pop32(cpu, flags)) return false;
        st->PumpAudio(e);
        auto it = st->dsb_map.find(self);
        const HRESULT hr = (it != st->dsb_map.end() && it->second)
                               ? it->second->Play(res1, prio, flags)
                               : DSERR_INVALIDPARAM;
        if (AudioTraceOn())
            std::fprintf(stderr, "[audio-trace] Play dsb=0x%08x flags=%u vt=%.3fs\n", self, flags, e.PeekVirtualMicros() / 1e6);
        cpu.regs[0] = static_cast<uint32_t>(hr);
        return true;
    };
    // 13: SetCurrentPosition(this, pos)
    slots[13] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, pos = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, pos)) return false;
        st->PumpAudio(e);
        auto it = st->dsb_map.find(self);
        cpu.regs[0] = (it != st->dsb_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetCurrentPosition(pos))
                          : static_cast<uint32_t>(DSERR_INVALIDPARAM);
        return true;
    };
    // 14: SetFormat(this, pWfx)
    slots[14] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, pwfx = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, pwfx)) return false;
        if (pwfx) {
            WAVEFORMATEX fmt{};
            e.ReadGuestBytes(pwfx, &fmt, 18u);
            st->dsb_formats[self] = fmt;
            if (AudioTraceOn())
                std::fprintf(stderr, "[audio-trace] SetFormat dsb=0x%08x tag=%u ch=%u rate=%u bits=%u align=%u\n", self,
                             fmt.wFormatTag, fmt.nChannels, fmt.nSamplesPerSec, fmt.wBitsPerSample, fmt.nBlockAlign);
        }
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 15: SetVolume(this, vol)
    slots[15] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, vol = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, vol)) return false;
        st->PumpAudio(e);
        auto it = st->dsb_map.find(self);
        cpu.regs[0] = (it != st->dsb_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetVolume(static_cast<int32_t>(vol)))
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 16: SetPan(this, pan)
    slots[16] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, pan = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, pan)) return false;
        st->PumpAudio(e);
        auto it = st->dsb_map.find(self);
        cpu.regs[0] = (it != st->dsb_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetPan(static_cast<int32_t>(pan)))
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 17: SetFrequency(this, freq)
    slots[17] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, freq = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, freq)) return false;
        st->PumpAudio(e);
        auto it = st->dsb_map.find(self);
        cpu.regs[0] = (it != st->dsb_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetFrequency(freq))
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 18: Stop(this)
    slots[18] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0;
        if (!e.Pop32(cpu, self)) return false;
        st->PumpAudio(e);
        auto it = st->dsb_map.find(self);
        cpu.regs[0] = (it != st->dsb_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->Stop())
                          : static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 19: Unlock(this, p1, b1, p2, b2)
    slots[19] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, gp1 = 0, gb1 = 0, gp2 = 0, gb2 = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, gp1) || !e.Pop32(cpu, gb1) ||
            !e.Pop32(cpu, gp2) || !e.Pop32(cpu, gb2)) return false;
        auto it = st->dsb_map.find(self);
        if (it == st->dsb_map.end() || !it->second) {
            cpu.regs[0] = static_cast<uint32_t>(DSERR_INVALIDPARAM);
            return true;
        }
        auto lkit = st->dsb_locks.find(self);
        void* hp1 = nullptr;
        void* hp2 = nullptr;
        if (lkit != st->dsb_locks.end()) {
            const auto& lk = lkit->second;
            if (gp1 == lk.guest_p1 && lk.host_p1 && gb1 > 0) {
                const uint32_t n1 = std::min(gb1, lk.bytes1);
                e.ReadGuestBytes(gp1, lk.host_p1, n1);
                hp1 = lk.host_p1;
            }
            if (gp2 == lk.guest_p2 && lk.host_p2 && gb2 > 0) {
                const uint32_t n2 = std::min(gb2, lk.bytes2);
                e.ReadGuestBytes(gp2, lk.host_p2, n2);
                hp2 = lk.host_p2;
            }
        }
        cpu.regs[0] = static_cast<uint32_t>(it->second->Unlock(hp1, gb1, hp2, gb2));
        return true;
    };
    // 20: Restore(this)
    slots[20] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 1)) return false;
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };

    st->dsb_vtable_va = BuildVtable(exec, "IDirectSoundBuffer", slots);
    return st->dsb_vtable_va;
}

uint32_t EnsureDsoundVtable(X86HybridExecutor& exec, const std::shared_ptr<DirectXBridgeState>& st) {
    if (st->dsound_vtable_va) {
        return st->dsound_vtable_va;
    }
    std::vector<X86HybridExecutor::ImportHandler> slots(11);
    // 0: QueryInterface(this, riid, ppv)
    slots[0] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, riid = 0, ppv = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, riid) || !e.Pop32(cpu, ppv)) return false;
        uint32_t d1 = 0;
        if (riid) e.ReadGuestU32(riid, d1);
        (void)d1;
        if (ppv) e.WriteGuestU32(ppv, self);
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 1: AddRef
    slots[1] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0;
        if (!e.Pop32(cpu, self)) return false;
        uint32_t rc = 1;
        e.ReadGuestU32(self + 4u, rc);
        ++rc;
        e.WriteGuestU32(self + 4u, rc);
        cpu.regs[0] = rc;
        return true;
    };
    // 2: Release
    slots[2] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0;
        if (!e.Pop32(cpu, self)) return false;
        uint32_t rc = 1;
        e.ReadGuestU32(self + 4u, rc);
        rc = (rc > 0) ? (rc - 1u) : 0u;
        e.WriteGuestU32(self + 4u, rc);
        if (rc == 0) {
            auto it = st->ds_map.find(self);
            if (it != st->ds_map.end() && it->second) {
                it->second->Release();
                st->ds_map.erase(it);
            }
            st->ds_clocks.erase(self);
        }
        cpu.regs[0] = rc;
        return true;
    };
    // 3: CreateSoundBuffer(this, pcDSBufferDesc, ppDSBuffer, pUnkOuter)
    slots[3] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, desc_va = 0, pp_dsb = 0, unk = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, desc_va) || !e.Pop32(cpu, pp_dsb) || !e.Pop32(cpu, unk)) {
            return false;
        }
        (void)unk;
        auto it = st->ds_map.find(self);
        if (it == st->ds_map.end() || !it->second || !desc_va || !pp_dsb) {
            if (pp_dsb) e.WriteGuestU32(pp_dsb, 0u);
            cpu.regs[0] = static_cast<uint32_t>(DSERR_INVALIDPARAM);
            return true;
        }
        DSBUFFERDESC desc{};
        // Always a full extensible struct on the host: the native side reads dwChannelMask past
        // Format when the tag is WAVE_FORMAT_EXTENSIBLE (Sims 2's 5.1 stream, 0x10a7eef).
        WAVEFORMATEXTENSIBLE wfxe{};
        WAVEFORMATEX& wfx = wfxe.Format;
        uint32_t wfx_va = 0;
        e.ReadGuestU32(desc_va + 0u, desc.dwSize);
        e.ReadGuestU32(desc_va + 4u, desc.dwFlags);
        e.ReadGuestU32(desc_va + 8u, desc.dwBufferBytes);
        e.ReadGuestU32(desc_va + 12u, desc.dwReserved);
        e.ReadGuestU32(desc_va + 16u, wfx_va);
        if (wfx_va) {
            e.ReadGuestBytes(wfx_va, &wfx, 18u);
            if (wfx.wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx.cbSize >= 22u) {
                // Guest layout (packed): wValidBitsPerSample at +18, dwChannelMask at +20, SubFormat at +24.
                e.ReadGuestBytes(wfx_va + 18u, &wfxe.wValidBitsPerSample, 2u);
                e.ReadGuestU32(wfx_va + 20u, wfxe.dwChannelMask);
                e.ReadGuestBytes(wfx_va + 24u, wfxe.SubFormat, 16u);
            } else if (wfx.wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
                wfx.cbSize = 0; // no extension to read: the channel count's default speakers
            }
            desc.lpwfxFormat = &wfx;
        }
        IDirectSoundBuffer* native_dsb = nullptr;
        const HRESULT hr = it->second->CreateSoundBuffer(&desc, &native_dsb, nullptr);
        if (AudioTraceOn())
            std::fprintf(stderr, "[audio-trace] CreateSoundBuffer flags=0x%x bytes=%u fmt=%s tag=%u ch=%u rate=%u bits=%u align=%u avg=%u cb=%u mask=0x%x\n",
                         desc.dwFlags, desc.dwBufferBytes, wfx_va ? "yes" : "no", wfx.wFormatTag, wfx.nChannels,
                         wfx.nSamplesPerSec, wfx.wBitsPerSample, wfx.nBlockAlign, wfx.nAvgBytesPerSec, wfx.cbSize,
                         wfxe.dwChannelMask);
        if (hr != DS_OK || !native_dsb) {
            e.WriteGuestU32(pp_dsb, 0u);
            cpu.regs[0] = static_cast<uint32_t>(hr);
            return true;
        }
        const uint32_t vt = EnsureDsbVtable(e, st);
        const uint32_t obj_va = st->AllocComObject(e, vt);
        st->dsb_map[obj_va] = native_dsb;
        st->dsb_sizes[obj_va] = desc.dwBufferBytes;
        if (wfx_va) {
            st->dsb_formats[obj_va] = wfx;
        }
        e.WriteGuestU32(pp_dsb, obj_va);
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 4: GetCaps(this, pDSCaps)
    slots[4] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, caps_va = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, caps_va)) return false;
        auto it = st->ds_map.find(self);
        if (it == st->ds_map.end() || !it->second || !caps_va) {
            cpu.regs[0] = static_cast<uint32_t>(DSERR_INVALIDPARAM);
            return true;
        }
        DSCAPS caps{};
        caps.dwSize = sizeof(DSCAPS);
        const HRESULT hr = it->second->GetCaps(&caps);
        if (hr == DS_OK) {
            uint32_t guest_sz = 0;
            e.ReadGuestU32(caps_va, guest_sz);
            if (guest_sz >= 28u) {
                e.WriteGuestU32(caps_va + 4u, caps.dwFlags);
                e.WriteGuestU32(caps_va + 8u, caps.dwMinSecondarySampleRate);
                e.WriteGuestU32(caps_va + 12u, caps.dwMaxSecondarySampleRate);
                e.WriteGuestU32(caps_va + 16u, caps.dwPrimaryBuffers);
                e.WriteGuestU32(caps_va + 20u, caps.dwMaxHwMixingAllBuffers);
                e.WriteGuestU32(caps_va + 24u, caps.dwFreeHwMixingAllBuffers);
            }
        }
        cpu.regs[0] = static_cast<uint32_t>(hr);
        return true;
    };
    // 5: DuplicateSoundBuffer(this, orig, dup)
    slots[5] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, orig = 0, dup = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, orig) || !e.Pop32(cpu, dup)) return false;
        (void)self;
        if (dup) e.WriteGuestU32(dup, orig);
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 6: SetCooperativeLevel(this, hwnd, level)
    slots[6] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, hwnd = 0, level = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, hwnd) || !e.Pop32(cpu, level)) return false;
        (void)hwnd;
        auto it = st->ds_map.find(self);
        const HRESULT hr = (it != st->ds_map.end() && it->second)
                               ? it->second->SetCooperativeLevel(nullptr, level)
                               : DSERR_INVALIDPARAM;
        cpu.regs[0] = static_cast<uint32_t>(hr);
        return true;
    };
    // 7: Compact(this)
    slots[7] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 1)) return false;
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    // 8: GetSpeakerConfig(this, pdwConfig)
    slots[8] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, out_va = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, out_va)) return false;
        auto it = st->ds_map.find(self);
        DWORD cfg = DSSPEAKER_STEREO;
        const HRESULT hr = (it != st->ds_map.end() && it->second)
                               ? it->second->GetSpeakerConfig(&cfg)
                               : DSERR_INVALIDPARAM;
        if (out_va) e.WriteGuestU32(out_va, cfg);
        cpu.regs[0] = static_cast<uint32_t>(hr);
        return true;
    };
    // 9: SetSpeakerConfig(this, dwConfig)
    slots[9] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, cfg = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, cfg)) return false;
        auto it = st->ds_map.find(self);
        cpu.regs[0] = (it != st->ds_map.end() && it->second)
                          ? static_cast<uint32_t>(it->second->SetSpeakerConfig(cfg))
                          : static_cast<uint32_t>(DSERR_INVALIDPARAM);
        return true;
    };
    // 10: Initialize(this, guid)
    slots[10] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 2)) return false;
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    };
    st->dsound_vtable_va = BuildVtable(exec, "IDirectSound", slots);
    return st->dsound_vtable_va;
}

struct DisplayModeEntry {
    uint32_t width;
    uint32_t height;
    uint32_t refresh;
    uint32_t format;
};

constexpr std::array<DisplayModeEntry, 9> kFallbackDisplayModes{{
    {800, 600, 60, D3DFMT_X8R8G8B8},
    {1024, 768, 60, D3DFMT_X8R8G8B8},
    {1280, 720, 60, D3DFMT_X8R8G8B8},
    {1280, 800, 60, D3DFMT_X8R8G8B8},
    {1280, 1024, 60, D3DFMT_X8R8G8B8},
    {1440, 900, 60, D3DFMT_X8R8G8B8},
    {1600, 900, 60, D3DFMT_X8R8G8B8},
    {1920, 1080, 60, D3DFMT_X8R8G8B8},
    {1920, 1200, 60, D3DFMT_X8R8G8B8},
}};

// Adapter 0 modes: the host desktop (Mac primary display, same aspect ratio) first, so a game
// that takes mode 0 or matches GetAdapterDisplayMode gets it, then the fixed list without it.
std::vector<DisplayModeEntry> SupportedDisplayModes() {
    uint32_t w = 0, h = 0;
    GetHostPrimaryDisplaySize(w, h);
    std::vector<DisplayModeEntry> modes{{w, h, 60, D3DFMT_X8R8G8B8}};
    for (const auto& m : kFallbackDisplayModes) {
        if (m.width != w || m.height != h) modes.push_back(m);
    }
    return modes;
}

// ---- CheckDeviceFormat: only what the D3D9 bridge + Metal backend really do -----------------
//
// Textures: A8R8G8B8 / X8R8G8B8 upload as BGRA8, DXT1-5 as BC1-3, the 16-bit and luminance /
// alpha formats are decoded to BGRA8 (x86_d3d9_bridge.cpp GpuTextureFor). Render targets (P1, up
// to 4 at once): BGRA8, R16F, G16R16F, A16B16G16R16F, R32F and A2R10G10B10 (MetalBackend::
// CreateRenderTarget). Depth-stencil: every listed format maps to Depth32Float_Stencil8. Not yet:
// G32R32F / A32B32G32R32F targets, sampling float formats outside render-to-texture, depth
// textures (INTZ / RAWZ / DF16 / DF24) until P1.3; cube / volume render targets, autogen mipmaps on
// volumes; vertex texture fetch, sRGB, bump-map queries. Cube and volume textures (P0.4) take
// the same formats as 2D textures.
constexpr uint32_t D3dFourCC(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) | (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) | (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

constexpr uint32_t kD3d9TextureFormats[] = {
    21u, 22u, 23u, 24u, 25u, 26u, // A8R8G8B8, X8R8G8B8, R5G6B5, X1R5G5B5, A1R5G5B5, A4R4G4B4
    50u, 51u, 28u,                // L8, A8L8, A8
    20u,                          // R8G8B8 (FMT-04): 3 bytes per pixel in the bridge, decoded to BGRA8 like the 16-bit ones
    60u, 61u, 62u,                // V8U8, L6V5U5, X8L8V8U8 (FMT-05): bump maps, decoded for D3DTOP_BUMPENVMAP
    D3dFourCC('D', 'X', 'T', '1'), D3dFourCC('D', 'X', 'T', '2'), D3dFourCC('D', 'X', 'T', '3'),
    D3dFourCC('D', 'X', 'T', '4'), D3dFourCC('D', 'X', 'T', '5'),
};
// A8R8G8B8, X8R8G8B8, R16F, G16R16F, A16B16G16R16F, R32F, A2R10G10B10.
constexpr uint32_t kD3d9RenderTargetFormats[] = {21u, 22u, 111u, 112u, 113u, 114u, 35u};
constexpr uint32_t kD3d9DepthFormats[] = {75u, 77u, 80u, 71u};    // D24S8, D24X8, D16, D32

template <size_t N>
bool InFormatTable(const uint32_t (&table)[N], uint32_t fmt) {
    for (uint32_t f : table) if (f == fmt) return true;
    return false;
}

bool D3d9FormatSupported(uint32_t usage, uint32_t rtype, uint32_t fmt) {
    // D3DUSAGE_QUERY_LEGACYBUMPMAP (0x8000): only the bump formats the FFP D3DTOP_BUMPENVMAP path samples,
    // as plain 2D textures (FMT-05). Any other format with it is NOTAVAILABLE.
    constexpr uint32_t kQueryLegacyBump = 0x8000u;
    if (usage & kQueryLegacyBump) {
        const bool bump = fmt == 60u || fmt == 61u || fmt == 62u;
        if (!bump || rtype != 3u || (usage & (0x1u | 0x2u))) return false;
        usage &= ~kQueryLegacyBump;
    }
    constexpr uint32_t kUsageRenderTarget = 0x1u, kUsageDepthStencil = 0x2u;
    // DMAP, QUERY_LEGACYBUMPMAP, QUERY_VERTEXTEXTURE. QUERY_SRGBREAD / QUERY_SRGBWRITE are answered below
    // (Lote A / CAP-01): the backend reads sRGB through an sRGB view of BGRA8 / BC1-3 textures
    // (D3DSAMP_SRGBTEXTURE, metal_backend.mm SrgbFormat) and writes it in the pixel shader to BGRA8 targets
    // (D3DRS_SRGBWRITEENABLE, macky_linear_to_srgb); every other format stays NOTAVAILABLE.
    constexpr uint32_t kUnsupportedUsage = 0x4000u | 0x100000u; // 0x8000 (LEGACYBUMPMAP) handled above
    constexpr uint32_t kQuerySrgbRead = 0x10000u, kQuerySrgbWrite = 0x40000u;
    constexpr uint32_t kUsageAutoGenMipmap = 0x400u;
    constexpr uint32_t kRtSurface = 1u, kRtTexture = 3u, kRtVolumeTexture = 4u, kRtCubeTexture = 5u, kRtVertexBuffer = 6u,
                       kRtIndexBuffer = 7u;
    if (usage & kUnsupportedUsage) return false;
    if (usage & (kQuerySrgbRead | kQuerySrgbWrite)) {
        // Textures and surfaces only (not buffers, not depth). READ: A8R8G8B8, X8R8G8B8, DXT1-5.
        // WRITE: A8R8G8B8, X8R8G8B8 as a 2D texture or surface. Then the rest of the query is answered as usual.
        if (rtype != kRtSurface && rtype != kRtTexture && rtype != kRtCubeTexture && rtype != kRtVolumeTexture) return false;
        if (usage & kUsageDepthStencil) return false;
        const bool bgra8 = fmt == 21u || fmt == 22u;
        const bool dxt = fmt == D3dFourCC('D', 'X', 'T', '1') || fmt == D3dFourCC('D', 'X', 'T', '2') || fmt == D3dFourCC('D', 'X', 'T', '3') ||
                         fmt == D3dFourCC('D', 'X', 'T', '4') || fmt == D3dFourCC('D', 'X', 'T', '5');
        if ((usage & kQuerySrgbRead) && !(bgra8 || dxt)) return false;
        if ((usage & kQuerySrgbWrite) && (!bgra8 || rtype == kRtCubeTexture || rtype == kRtVolumeTexture)) return false;
        usage &= ~(kQuerySrgbRead | kQuerySrgbWrite);
    }
    if (rtype == kRtVertexBuffer) return fmt == 100u;                  // D3DFMT_VERTEXDATA
    if (rtype == kRtIndexBuffer) return fmt == 101u || fmt == 102u;    // INDEX16 / INDEX32
    if (rtype == kRtCubeTexture || rtype == kRtVolumeTexture) {
        // Sampled only: no cube / volume render targets or depth, no autogen mipmaps on volumes.
        if (usage & (kUsageRenderTarget | kUsageDepthStencil)) return false;
        if (rtype == kRtVolumeTexture && (usage & kUsageAutoGenMipmap)) return false;
        return InFormatTable(kD3d9TextureFormats, fmt);
    }
    if (rtype != kRtSurface && rtype != kRtTexture) return false;
    if (usage & kUsageDepthStencil) {
        // Depth textures (sampling depth) wait for P1.3: depth-stencil surfaces only.
        return rtype == kRtSurface && !(usage & kUsageRenderTarget) && InFormatTable(kD3d9DepthFormats, fmt);
    }
    if (usage & kUsageRenderTarget) {
        // R32F: no D3DUSAGE_QUERY_FILTER / QUERY_POSTPIXELSHADER_BLENDING (32-bit float filtering
        // and blending are not on every Metal GPU; not claimed until checked per device).
        constexpr uint32_t kUsageQueryFilter = 0x20000u, kUsageQueryPostPsBlending = 0x80000u;
        if (fmt == 114u && (usage & (kUsageQueryFilter | kUsageQueryPostPsBlending))) return false;
        return InFormatTable(kD3d9RenderTargetFormats, fmt);
    }
    return InFormatTable(kD3d9TextureFormats, fmt);
}

// CheckDepthStencilMatch: D3DERR_INVALIDCALL for an adapter that does not exist,
// D3DERR_NOTAVAILABLE when the pair cannot be bound together (IDirect3D9::CheckDepthStencilMatch,
// MSDN). Every depth format the bridge takes maps to one Metal Depth32Float_Stencil8 and every
// render target format to its own Metal texture, and Metal binds any colour attachment with
// any depth attachment of the same size: each render target format of the table matches each
// depth format of the table, nothing else does (a depth format as RT, a colour format as DS).
uint32_t D3d9DepthStencilMatch(uint32_t adapter, uint32_t dev_type, uint32_t rt_fmt, uint32_t ds_fmt) {
    if (adapter != 0) return kD3dErrInvalidCall;
    if (dev_type != 1u) return kD3dErrNotAvailable; // HAL only
    if (!InFormatTable(kD3d9RenderTargetFormats, rt_fmt) || !InFormatTable(kD3d9DepthFormats, ds_fmt)) return kD3dErrNotAvailable;
    return static_cast<uint32_t>(D3D_OK);
}

// CheckDeviceFormatConversion: can StretchRect convert SrcFmt into the render target format
// DstFmt (IDirect3D9::CheckDeviceFormatConversion, MSDN; Wine answers S_OK for equal formats,
// DXVK checks source and target against the formats it draws). What the bridge's StretchRect
// does: the GPU path samples the source and writes the destination's own format, so any render
// target format converts into any other (A8R8G8B8, X8R8G8B8, R16F, G16R16F, A16B16G16R16F, R32F,
// A2R10G10B10: floats included); YUV and other sources are not converted.
uint32_t D3d9FormatConversion(uint32_t adapter, uint32_t dev_type, uint32_t src_fmt, uint32_t dst_fmt) {
    if (adapter != 0) return kD3dErrInvalidCall;
    if (dev_type != 1u) return kD3dErrNotAvailable;
    if (!InFormatTable(kD3d9RenderTargetFormats, dst_fmt)) return kD3dErrNotAvailable;
    return InFormatTable(kD3d9RenderTargetFormats, src_fmt) ? static_cast<uint32_t>(D3D_OK) : kD3dErrNotAvailable;
}

void WriteWin32D3dCaps9(X86HybridExecutor& exec, uint32_t dst_va, const D3DCAPS9& host_caps) {
    std::array<uint32_t, 76> w{};
    w[0] = static_cast<uint32_t>(host_caps.DeviceType);
    w[1] = host_caps.AdapterOrdinal;
    w[2] = 0x00020000u;                                  // Caps: D3DCAPS_READ_SCANLINE
    w[3] = 0x60020000u;                                  // Caps2: FULLSCREENGAMMA | DYNAMICTEXTURES | CANAUTOGENMIPMAP
    w[4] = 0x000003A0u;                                  // Caps3
    w[5] = 0x8000000Fu;                                  // PresentationIntervals
    w[6] = 0x00000001u;                                  // CursorCaps
    w[7] = 0x001BBEF0u;                                  // DevCaps
    // PrimitiveMiscCaps: | INDEPENDENTWRITEMASKS 0x4000 (COLORWRITEENABLE1..3), MRTINDEPENDENTBITDEPTHS
    // 0x40000 (each RT its own format), MRTPOSTPIXELSHADERBLENDING 0x80000 (blend applies to every RT).
    // PERSTAGECONSTANT 0x8000: D3DTA_CONSTANT reads D3DTSS_CONSTANT per stage (basic.metal ff_arg case 6,
    // ST-04). It was off between Lote A / CAP-01 and ST-04 while the argument read white.
    w[8] = 0x000FCEF2u;
    w[9] = 0x07732191u;                                  // RasterCaps (| ANISOTROPY 0x20000: P0.4)
    w[10] = 0x000000FFu;                                 // ZCmpCaps
    w[11] = 0x00003FFFu;                                 // SrcBlendCaps
    w[12] = 0x00003FFFu;                                 // DestBlendCaps
    w[13] = 0x000000FFu;                                 // AlphaCmpCaps
    w[14] = 0x00084208u;                                 // ShadeCaps
    w[15] = 0x0001EC45u;                                 // TextureCaps: PERSPECTIVE|ALPHA|TEXREPEATNOTSCALEDBYSIZE|PROJECTED|MIPMAP|CUBEMAP|VOLUMEMAP|MIPVOLUMEMAP|MIPCUBEMAP (no *_POW2: Metal takes any size)
    w[16] = 0x07030700u;                                 // TextureFilterCaps: MIN/MAG point, linear, anisotropic; MIP point, linear
    w[17] = 0x03030300u;                                 // CubeTextureFilterCaps
    w[18] = 0x03030300u;                                 // VolumeTextureFilterCaps
    w[19] = 0x0000003Fu;                                 // TextureAddressCaps
    w[20] = 0x0000003Fu;                                 // VolumeTextureAddressCaps
    w[21] = 0x0000001Fu;                                 // LineCaps
    w[22] = host_caps.MaxTextureWidth;                   // MaxTextureWidth
    w[23] = host_caps.MaxTextureHeight;                  // MaxTextureHeight
    w[24] = 512u;                                        // MaxVolumeExtent
    w[25] = 8192u;                                       // MaxTextureRepeat
    w[26] = 4096u;                                       // MaxTextureAspectRatio
    w[27] = 16u;                                         // MaxAnisotropy (MTLSamplerDescriptor.maxAnisotropy 1..16)
    w[28] = FloatToU32(1e10f);                           // MaxVertexW
    w[29] = FloatToU32(-8192.0f);                        // GuardBandLeft
    w[30] = FloatToU32(-8192.0f);                        // GuardBandTop
    w[31] = FloatToU32(8192.0f);                         // GuardBandRight
    w[32] = FloatToU32(8192.0f);                         // GuardBandBottom
    w[33] = FloatToU32(0.0f);                            // ExtentsAdjust
    w[34] = 0x000001FFu;                                 // StencilCaps: every D3DSTENCILOP + TWOSIDED (Metal D32F_S8)
    w[35] = 0x00100008u;                                 // FVFCaps
    w[36] = 0x03FFFFFFu;                                 // TextureOpCaps
    w[37] = 8u;                                          // MaxTextureBlendStages
    w[38] = 8u;                                          // MaxSimultaneousTextures
    // VertexProcessingCaps: TEXGEN | MATERIALSOURCE7 | DIRECTIONALLIGHTS | POSITIONALLIGHTS |
    // LOCALVIEWER | TEXGEN_SPHEREMAP, and 8 lights: ff_vertex (basic.metal) lights up to 8 D3DLIGHT9.
    // Sims2EP9.exe 0x6b2980-0x6b29c5 needs DIRECTIONALLIGHTS + POSITIONALLIGHTS to pick HW T&L
    // ("Fixed function:1 Programmable:3.0", flags 0x140) and High in Graphics Rules.sgr.
    w[39] = 0x0000013Bu;                                 // VertexProcessingCaps
    w[40] = 8u;                                          // MaxActiveLights
    w[41] = 6u;                                          // MaxUserClipPlanes: [[clip_distance]] x6 (ff_vertex and translated VS)
    w[42] = host_caps.MaxVertexBlendMatrices;            // MaxVertexBlendMatrices
    w[43] = 255u;                                        // MaxVertexBlendMatrixIndex
    w[44] = FloatToU32(64.0f);                           // MaxPointSize
    w[45] = 0x00555555u;                                 // MaxPrimitiveCount
    w[46] = 0x00FFFFFFu;                                 // MaxVertexIndex
    w[47] = 16u;                                         // MaxStreams
    w[48] = 255u;                                        // MaxStreamStride
    w[49] = host_caps.VertexShaderVersion;               // VertexShaderVersion
    w[50] = host_caps.MaxVertexShaderConst;              // MaxVertexShaderConst
    w[51] = host_caps.PixelShaderVersion;                // PixelShaderVersion
    w[52] = FloatToU32(host_caps.MaxPixelShaderValue);   // PixelShader1xMaxValue
    w[53] = 0x00000051u;                                 // DevCaps2
    w[54] = FloatToU32(1.0f);                            // MaxNpatchTessellationLevel
    w[55] = 0u;                                          // Reserved5
    w[56] = 0u;                                          // MasterAdapterOrdinal
    w[57] = 0u;                                          // AdapterOrdinalInGroup
    w[58] = 1u;                                          // NumberOfAdaptersInGroup
    // DeclTypes (D3DDTCAPS_*): UBYTE4 0x1, UBYTE4N 0x2, SHORT2N 0x4, SHORT4N 0x8, USHORT2N 0x10, USHORT4N 0x20,
    // FLOAT16_2 0x100, FLOAT16_4 0x200, UDEC3 0x40, DEC3N 0x80 (SH-08: Metal 1010102 formats, the translated
    // vertex shader rescales UDEC3 and forces w = 1; the fixed-function path does not read them).
    w[59] = 0x000003FFu;                                 // DeclTypes
    w[60] = 4u;                                          // NumSimultaneousRTs: MRT, 4 colour attachments
    w[61] = 0x03000300u;                                 // StretchRectFilterCaps
    w[62] = 1u;                                          // VS20Caps.Caps
    w[63] = 24u;                                         // VS20Caps.DynamicFlowControlDepth
    w[64] = 32u;                                         // VS20Caps.NumTemps
    w[65] = 4u;                                          // VS20Caps.StaticFlowControlDepth
    w[66] = 1u;                                          // PS20Caps.Caps
    w[67] = 24u;                                         // PS20Caps.DynamicFlowControlDepth
    w[68] = 32u;                                         // PS20Caps.NumTemps
    w[69] = 4u;                                          // PS20Caps.StaticFlowControlDepth
    w[70] = 512u;                                        // PS20Caps.NumInstructionSlots
    w[71] = 0u;                                          // VertexTextureFilterCaps: no vertex texture fetch (CheckDeviceFormat rejects QUERY_VERTEXTEXTURE)
    w[72] = 65535u;                                      // MaxVShaderInstructionsExecuted (vs_2_0+ minimum; kept for vs_3_0)
    w[73] = 65535u;                                      // MaxPShaderInstructionsExecuted
    w[74] = 512u;                                        // MaxVertexShader30InstructionSlots
    w[75] = 512u;                                        // MaxPixelShader30InstructionSlots
    exec.WriteGuestBytes(dst_va, w.data(), w.size() * sizeof(uint32_t));
}

uint32_t EnsureD3d9Vtable(X86HybridExecutor& exec, const std::shared_ptr<DirectXBridgeState>& st) {
    if (st->d3d9_vtable_va) {
        return st->d3d9_vtable_va;
    }
    std::vector<X86HybridExecutor::ImportHandler> slots(17);
    // 0: QueryInterface(this, riid, ppv). IDirect3D9 answers only IID_IUnknown
    // {00000000-0000-0000-C000-000000000046} and IID_IDirect3D9
    // {81BDCBCA-64D4-426D-AE8D-AD0147F4275C} (unknwn.h / d3d9.h). COM contract: success AddRefs
    // (same counter as slot 1) and stores self; any other IID stores NULL and returns
    // E_NOINTERFACE; a NULL ppv returns E_POINTER.
    slots[0] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, riid = 0, ppv = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, riid) || !e.Pop32(cpu, ppv)) return false;
        if (!ppv) { cpu.regs[0] = 0x80004003u; return true; } // E_POINTER
        static constexpr com::Guid kIidUnknown{0x00000000u, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
        static constexpr com::Guid kIidDirect3D9{0x81BDCBCAu, 0x64D4, 0x426D, {0xAE, 0x8D, 0xAD, 0x01, 0x47, 0xF4, 0x27, 0x5C}};
        if (!com::GuidEquals(e, riid, kIidUnknown) && !com::GuidEquals(e, riid, kIidDirect3D9)) {
            e.WriteGuestU32(ppv, 0u);
            cpu.regs[0] = kErrNoInterface;
            return true;
        }
        uint32_t rc = 1;
        e.ReadGuestU32(self + 4u, rc);
        e.WriteGuestU32(self + 4u, rc + 1u);
        e.WriteGuestU32(ppv, self);
        cpu.regs[0] = static_cast<uint32_t>(D3D_OK);
        return true;
    };
    // 1: AddRef
    slots[1] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0;
        if (!e.Pop32(cpu, self)) return false;
        uint32_t rc = 1;
        e.ReadGuestU32(self + 4u, rc);
        ++rc;
        e.WriteGuestU32(self + 4u, rc);
        cpu.regs[0] = rc;
        return true;
    };
    // 2: Release
    slots[2] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0;
        if (!e.Pop32(cpu, self)) return false;
        uint32_t rc = 1;
        e.ReadGuestU32(self + 4u, rc);
        rc = (rc > 0) ? (rc - 1u) : 0u;
        e.WriteGuestU32(self + 4u, rc);
        if (rc == 0) {
            auto it = st->d3d9_map.find(self);
            if (it != st->d3d9_map.end() && it->second) {
                it->second->Release();
                st->d3d9_map.erase(it);
            }
        }
        cpu.regs[0] = rc;
        return true;
    };
    // 3: RegisterSoftwareDevice(this, pInit)
    slots[3] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 2)) return false;
        cpu.regs[0] = kD3dErrInvalidCall;
        return true;
    };
    // 4: GetAdapterCount(this)
    slots[4] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        if (!PopArgs(cpu, e, 1)) return false;
        cpu.regs[0] = 1u;
        return true;
    };
    // 5: GetAdapterIdentifier(this, Adapter, Flags, pIdentifier)
    slots[5] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, adapter = 0, flags = 0, ident_va = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, adapter) || !e.Pop32(cpu, flags) || !e.Pop32(cpu, ident_va)) {
            return false;
        }
        auto it = st->d3d9_map.find(self);
        if (it == st->d3d9_map.end() || !it->second || !ident_va) {
            cpu.regs[0] = kD3dErrInvalidCall;
            return true;
        }
        D3DADAPTER_IDENTIFIER9 ident{};
        const HRESULT hr = it->second->GetAdapterIdentifier(adapter, flags, &ident);
        if (hr == D3D_OK) {
            std::vector<uint8_t> buf(1100u, 0);
            std::memcpy(buf.data() + 0u, ident.Driver, 512u);
            std::memcpy(buf.data() + 512u, ident.Description, 512u);
            std::memcpy(buf.data() + 1024u, ident.DeviceName, 32u);
            std::memcpy(buf.data() + 1056u, &ident.DriverVersion, 8u);
            std::memcpy(buf.data() + 1064u, &ident.VendorId, 4u);
            std::memcpy(buf.data() + 1068u, &ident.DeviceId, 4u);
            std::memcpy(buf.data() + 1072u, &ident.SubSysId, 4u);
            std::memcpy(buf.data() + 1076u, &ident.Revision, 4u);
            std::memcpy(buf.data() + 1080u, ident.DeviceIdentifier, 16u);
            std::memcpy(buf.data() + 1096u, &ident.WHQLLevel, 4u);
            e.WriteGuestBytes(ident_va, buf.data(), buf.size());
        }
        cpu.regs[0] = static_cast<uint32_t>(hr);
        return true;
    };
    // 6: GetAdapterModeCount(this, Adapter, Format)
    slots[6] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, adapter = 0, format = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, adapter) || !e.Pop32(cpu, format)) return false;
        (void)self;
        if (adapter == 0 && (format == D3DFMT_X8R8G8B8 || format == D3DFMT_A8R8G8B8)) {
            cpu.regs[0] = static_cast<uint32_t>(SupportedDisplayModes().size());
        } else {
            cpu.regs[0] = 0u;
        }
        return true;
    };
    // 7: EnumAdapterModes(this, Adapter, Format, Mode, pMode)
    slots[7] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, adapter = 0, format = 0, mode = 0, pmode = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, adapter) || !e.Pop32(cpu, format) ||
            !e.Pop32(cpu, mode) || !e.Pop32(cpu, pmode)) {
            return false;
        }
        (void)self;
        const std::vector<DisplayModeEntry> modes = SupportedDisplayModes();
        if (adapter != 0 || (format != D3DFMT_X8R8G8B8 && format != D3DFMT_A8R8G8B8) ||
            mode >= modes.size() || !pmode) {
            cpu.regs[0] = kD3dErrInvalidCall;
            return true;
        }
        const auto& m = modes[mode];
        e.WriteGuestU32(pmode + 0u, m.width);
        e.WriteGuestU32(pmode + 4u, m.height);
        e.WriteGuestU32(pmode + 8u, m.refresh);
        e.WriteGuestU32(pmode + 12u, format);
        cpu.regs[0] = static_cast<uint32_t>(D3D_OK);
        return true;
    };
    // 8: GetAdapterDisplayMode(this, Adapter, pMode)
    slots[8] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, adapter = 0, pmode = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, adapter) || !e.Pop32(cpu, pmode)) return false;
        (void)self;
        if (adapter != 0 || !pmode) {
            cpu.regs[0] = kD3dErrInvalidCall;
            return true;
        }
        uint32_t w = 0, h = 0;
        GetHostPrimaryDisplaySize(w, h);
        e.WriteGuestU32(pmode + 0u, w);
        e.WriteGuestU32(pmode + 4u, h);
        e.WriteGuestU32(pmode + 8u, 60u);
        e.WriteGuestU32(pmode + 12u, D3DFMT_X8R8G8B8);
        cpu.regs[0] = static_cast<uint32_t>(D3D_OK);
        return true;
    };
    // 9: CheckDeviceType(this, Adapter, DevType, AdapterFmt, BackBufferFmt, Windowed)
    slots[9] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, adapter = 0, dev_type = 0, afmt = 0, bfmt = 0, windowed = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, adapter) || !e.Pop32(cpu, dev_type) ||
            !e.Pop32(cpu, afmt) || !e.Pop32(cpu, bfmt) || !e.Pop32(cpu, windowed)) {
            return false;
        }
        (void)self;
        // FMT-08 (IDirect3D9::CheckDeviceType, MSDN): D3DERR_INVALIDCALL for an adapter that does not exist or a
        // device type outside HAL / REF / SW; D3DERR_NOTAVAILABLE for REF / SW (HAL only) and for a format
        // pair the bridge cannot present. Display formats are the 32-bit ones EnumAdapterModes lists (the
        // Mac desktop has no 16-bit mode); the back buffer is A8R8G8B8 / X8R8G8B8, or D3DFMT_UNKNOWN (0)
        // when windowed ("the back buffer format may be UNKNOWN for windowed", MSDN). 16-bit and
        // A2R10G10B10 back buffers are not offered because CheckDeviceFormat rejects them as render targets.
        if (adapter != 0 || dev_type < 1u || dev_type > 3u) {
            cpu.regs[0] = kD3dErrInvalidCall;
        } else if (dev_type != 1u) {
            cpu.regs[0] = kD3dErrNotAvailable;
        } else {
            const bool display_ok = afmt == D3DFMT_X8R8G8B8 || afmt == D3DFMT_A8R8G8B8;
            const bool back_ok = bfmt == D3DFMT_X8R8G8B8 || bfmt == D3DFMT_A8R8G8B8 || (windowed && bfmt == 0u);
            cpu.regs[0] = (display_ok && back_ok) ? static_cast<uint32_t>(D3D_OK) : kD3dErrNotAvailable;
        }
        return true;
    };
    // 10: CheckDeviceFormat(this, Adapter, DevType, AdapterFmt, Usage, RType, CheckFmt)
    slots[10] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, adapter = 0, dev_type = 0, afmt = 0, usage = 0, rtype = 0, check_fmt = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, adapter) || !e.Pop32(cpu, dev_type) ||
            !e.Pop32(cpu, afmt) || !e.Pop32(cpu, usage) || !e.Pop32(cpu, rtype) || !e.Pop32(cpu, check_fmt)) {
            return false;
        }
        (void)self;
        const bool ok = adapter == 0 && dev_type == 1u && D3d9FormatSupported(usage, rtype, check_fmt);
        cpu.regs[0] = ok ? static_cast<uint32_t>(D3D_OK) : kD3dErrNotAvailable;
        if (!ok) ++st->format_rejects[{afmt, usage, rtype, check_fmt}];
        return true;
    };
    // 11: CheckDeviceMultiSampleType(this, Adapter, DevType, SurfFmt, Windowed, MultiSampleType, pQualityLevels)
    slots[11] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, adapter = 0, dev_type = 0, sfmt = 0, windowed = 0, ms = 0, pqual = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, adapter) || !e.Pop32(cpu, dev_type) ||
            !e.Pop32(cpu, sfmt) || !e.Pop32(cpu, windowed) || !e.Pop32(cpu, ms) || !e.Pop32(cpu, pqual)) {
            return false;
        }
        (void)self; (void)windowed;
        // FMT-01: what MetalBackend renders (D3d9SampleCount): 2 / 4 / 8 samples as the GPU's
        // supportsTextureSampleCount reports them, per colour / depth format, one quality level each;
        // NONMASKABLE one level per supported count. INVALIDCALL: no such adapter or type (MSDN; DXVK
        // d3d9_adapter.cpp CheckDeviceMultiSampleType).
        uint32_t levels = 0;
        if (adapter != 0 || ms > 16u) {
            cpu.regs[0] = kD3dErrInvalidCall;
        } else if (dev_type == 1u && D3d9SampleCount(sfmt, ms, 0u, &levels)) {
            cpu.regs[0] = static_cast<uint32_t>(D3D_OK);
        } else {
            levels = 0;
            cpu.regs[0] = kD3dErrNotAvailable;
        }
        if (pqual) e.WriteGuestU32(pqual, levels);
        return true;
    };
    // 12: CheckDepthStencilMatch(this, Adapter, DevType, AdapterFmt, RTFmt, DSFmt)
    slots[12] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, adapter = 0, dev_type = 0, afmt = 0, rt_fmt = 0, ds_fmt = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, adapter) || !e.Pop32(cpu, dev_type) ||
            !e.Pop32(cpu, afmt) || !e.Pop32(cpu, rt_fmt) || !e.Pop32(cpu, ds_fmt)) {
            return false;
        }
        (void)self; (void)afmt;
        cpu.regs[0] = D3d9DepthStencilMatch(adapter, dev_type, rt_fmt, ds_fmt);
        return true;
    };
    // 13: CheckDeviceFormatConversion(this, Adapter, DevType, SrcFmt, DstFmt)
    slots[13] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, adapter = 0, dev_type = 0, src_fmt = 0, dst_fmt = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, adapter) || !e.Pop32(cpu, dev_type) ||
            !e.Pop32(cpu, src_fmt) || !e.Pop32(cpu, dst_fmt)) {
            return false;
        }
        (void)self;
        cpu.regs[0] = D3d9FormatConversion(adapter, dev_type, src_fmt, dst_fmt);
        return true;
    };
    // 14: GetDeviceCaps(this, Adapter, DevType, pCaps)
    slots[14] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, adapter = 0, dev_type = 0, caps_va = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, adapter) || !e.Pop32(cpu, dev_type) || !e.Pop32(cpu, caps_va)) {
            return false;
        }
        auto it = st->d3d9_map.find(self);
        if (it == st->d3d9_map.end() || !it->second || !caps_va) {
            cpu.regs[0] = kD3dErrInvalidCall;
            return true;
        }
        D3DCAPS9 host_caps{};
        const HRESULT hr = it->second->GetDeviceCaps(adapter, static_cast<D3DDEVTYPE>(dev_type), &host_caps);
        if (hr == D3D_OK) {
            WriteWin32D3dCaps9(e, caps_va, host_caps);
        }
        cpu.regs[0] = static_cast<uint32_t>(hr);
        return true;
    };
    // 15: GetAdapterMonitor(this, Adapter)
    slots[15] = [](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, adapter = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, adapter)) return false;
        (void)self;
        cpu.regs[0] = (adapter == 0) ? 0x00010001u : 0u;
        return true;
    };
    // 16: CreateDevice(this, Adapter, DevType, hFocusWindow, BehaviorFlags, pPresentParams, ppReturnedDevice)
    slots[16] = [st](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0, adapter = 0, dev_type = 0, hwnd = 0, flags = 0, pp_va = 0, out_dev = 0;
        if (!e.Pop32(cpu, self) || !e.Pop32(cpu, adapter) || !e.Pop32(cpu, dev_type) ||
            !e.Pop32(cpu, hwnd) || !e.Pop32(cpu, flags) || !e.Pop32(cpu, pp_va) || !e.Pop32(cpu, out_dev)) {
            return false;
        }
        if (!pp_va || !out_dev) {
            cpu.regs[0] = kD3dErrInvalidCall;
            return true;
        }
        GuestD3d9DeviceInit init;
        init.d3d9_self = self;
        init.adapter = adapter;
        init.dev_type = dev_type;
        init.focus_hwnd = hwnd;
        init.behavior_flags = flags;
        e.ReadGuestBytes(pp_va, init.pp, sizeof(init.pp));
        // d3d9 validates D3DPRESENT_PARAMETERS first: SwapEffect DISCARD / FLIP / COPY only, at most
        // 3 back buffers (1 with COPY), a known PresentationInterval; anything else is
        // D3DERR_INVALIDCALL (Wine dlls/d3d9/device.c:303-340, tests/device.c:12370-12395).
        {
            const bool ok = init.pp[6] >= 1u && init.pp[6] <= 3u && init.pp[3] <= 3u &&
                            !(init.pp[6] == 3u && init.pp[3] > 1u) &&
                            (init.pp[13] == 0u || init.pp[13] == 1u || init.pp[13] == 2u || init.pp[13] == 4u ||
                             init.pp[13] == 8u || init.pp[13] == 0x80000000u);
            if (!ok) {
                std::printf("[x86 IDirect3D9::CreateDevice] rejected: swap=%u bbcount=%u interval=0x%x\n",
                            init.pp[6], init.pp[3], init.pp[13]);
                cpu.regs[0] = kD3dErrInvalidCall;
                return true;
            }
        }
        // D3D9 fills in defaults and writes them back to the caller's struct.
        FillWindowedBackBufferSize(e, init.pp, hwnd);         // windowed 0x0: the window's client area
        if (init.pp[0] == 0) init.pp[0] = 800u;               // BackBufferWidth without a window to ask
        if (init.pp[1] == 0) init.pp[1] = 600u;               // BackBufferHeight
        if (init.pp[2] == 0) init.pp[2] = D3DFMT_X8R8G8B8;    // BackBufferFormat UNKNOWN
        if (init.pp[3] == 0) init.pp[3] = 1u;                 // BackBufferCount
        if (init.pp[7] == 0) init.pp[7] = hwnd;               // hDeviceWindow: the focus window
        e.WriteGuestBytes(pp_va, init.pp, sizeof(init.pp));
        // One line with every field of D3DPRESENT_PARAMETERS (PRES-01), to confirm what the game passes.
        std::printf("[x86 IDirect3D9::CreateDevice] adapter=%u type=%u hwnd=0x%08x behavior=0x%x pp: %ux%u fmt=%u bbcount=%u ms=%u/%u swap=%u hwnd=0x%08x windowed=%u autods=%u dsfmt=%u flags=0x%x hz=%u interval=0x%x\n",
                    adapter, dev_type, hwnd, flags, init.pp[0], init.pp[1], init.pp[2], init.pp[3], init.pp[4], init.pp[5],
                    init.pp[6], init.pp[7], init.pp[8], init.pp[9], init.pp[10], init.pp[11], init.pp[12], init.pp[13]);
        init.write_caps = [st, self, adapter, dev_type](X86HybridExecutor& ex, uint32_t caps_va) {
            auto it = st->d3d9_map.find(self);
            D3DCAPS9 host_caps{};
            if (it != st->d3d9_map.end() && it->second &&
                it->second->GetDeviceCaps(adapter, static_cast<D3DDEVTYPE>(dev_type), &host_caps) == D3D_OK) {
                WriteWin32D3dCaps9(ex, caps_va, host_caps);
            }
        };
        const uint32_t dev = CreateGuestD3d9Device(e, init);
        e.WriteGuestU32(out_dev, dev);
        cpu.regs[0] = dev ? static_cast<uint32_t>(D3D_OK) : 0x8876017Cu; // D3DERR_OUTOFVIDEOMEMORY
        return true;
    };

    st->d3d9_vtable_va = BuildVtable(exec, "IDirect3D9", slots);
    return st->d3d9_vtable_va;
}

} // namespace

void X86HybridExecutor::RegisterDirectXShims() {
    auto state = std::make_shared<DirectXBridgeState>();

    // d3d9.dll!Direct3DShaderValidatorCreate9(): undocumented IDirect3DShaderValidator9 that the
    // static D3DX uses after assembling a shader. Layout per Wine: IUnknown, Begin(cb, ctx, arg),
    // Instruction(file, line, tokens, count), End(). Every shader is accepted (S_OK).
    RegisterImportHandler("Direct3DShaderValidatorCreate9", [state](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        if (!state->shader_validator_vtable_va) {
            std::vector<X86HybridExecutor::ImportHandler> slots(6);
            auto ret_after = [](size_t nargs, uint32_t value) {
                return [nargs, value](HybridCpuState& c, X86HybridExecutor& e) -> bool {
                    if (!PopArgs(c, e, nargs)) return false;
                    c.regs[0] = value;
                    return true;
                };
            };
            slots[0] = [](HybridCpuState& c, X86HybridExecutor& e) -> bool { // QueryInterface(this, riid, ppv)
                uint32_t self = 0, riid = 0, ppv = 0;
                if (!e.Pop32(c, self) || !e.Pop32(c, riid) || !e.Pop32(c, ppv)) return false;
                (void)riid;
                if (ppv) e.WriteGuestU32(ppv, self);
                c.regs[0] = 0u;
                return true;
            };
            slots[1] = ret_after(1, 1u); // AddRef
            slots[2] = ret_after(1, 0u); // Release
            slots[3] = ret_after(4, 0u); // Begin(this, callback, context, arg)
            slots[4] = ret_after(5, 0u); // Instruction(this, file, line, tokens, token_count)
            slots[5] = ret_after(1, 0u); // End(this)
            state->shader_validator_vtable_va = BuildVtable(exec, "IDirect3DShaderValidator9", slots);
        }
        cpu.regs[0] = state->AllocComObject(exec, state->shader_validator_vtable_va);
        return true;
    });

    RegisterImportHandler("DirectSoundCreate", [state](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t guid_va = 0, pp_ds = 0, unk = 0;
        if (!exec.Pop32(cpu, guid_va) || !exec.Pop32(cpu, pp_ds) || !exec.Pop32(cpu, unk)) {
            return false;
        }
        (void)guid_va; (void)unk;
        if (!pp_ds) {
            cpu.regs[0] = static_cast<uint32_t>(DSERR_INVALIDPARAM);
            return true;
        }
        IDirectSound* native_ds = nullptr;
        const HRESULT hr = DirectSoundCreate(nullptr, &native_ds, nullptr);
        if (hr != DS_OK || !native_ds) {
            exec.WriteGuestU32(pp_ds, 0u);
            cpu.regs[0] = static_cast<uint32_t>(hr);
            return true;
        }
        native_ds->UseExternalClock();
        const uint32_t vt = EnsureDsoundVtable(exec, state);
        const uint32_t obj_va = state->AllocComObject(exec, vt);
        state->ds_map[obj_va] = native_ds;
        state->ds_clocks[obj_va] = {exec.PeekVirtualMicros(), 0};
        exec.WriteGuestU32(pp_ds, obj_va);
        ++state->ds_create_count;
        if (state->ds_create_count <= 2) {
            std::printf("[x86 DirectSoundCreate #%u] -> guest=0x%08x\n", state->ds_create_count, obj_va);
        }
        cpu.regs[0] = static_cast<uint32_t>(DS_OK);
        return true;
    });

    // BOOL EnumDisplaySettingsA(device, iModeNum, DEVMODEA*): the modes EnumAdapterModes lists, plus the desktop for
    // ENUM_CURRENT_SETTINGS (-1) / ENUM_REGISTRY_SETTINGS (-2). FALSE past the last mode ends the caller's walk.
    RegisterImportHandler("EnumDisplaySettingsA", [](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t device = 0, mode = 0, out = 0;
        if (!exec.Pop32(cpu, device) || !exec.Pop32(cpu, mode) || !exec.Pop32(cpu, out)) return false;
        const std::vector<DisplayModeEntry> modes = SupportedDisplayModes();
        const bool current = mode >= 0xFFFFFFFEu;
        cpu.regs[0] = 0u;
        if (!out || (!current && mode >= modes.size())) return true;
        const DisplayModeEntry& m = modes[current ? 0u : mode];
        uint8_t dm[156]{}; // DEVMODEA
        auto put16 = [&](size_t o, uint16_t v) { std::memcpy(dm + o, &v, 2); };
        auto put32 = [&](size_t o, uint32_t v) { std::memcpy(dm + o, &v, 4); };
        std::memcpy(dm, "\\\\.\\DISPLAY1", 12);
        put16(32, 0x0401);             // dmSpecVersion
        put16(36, sizeof(dm));         // dmSize
        put32(40, 0x005C0000u);        // DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY
        put32(104, 32u);
        put32(108, m.width);
        put32(112, m.height);
        put32(120, m.refresh);
        cpu.regs[0] = exec.WriteGuestBytes(out, dm, sizeof(dm)) ? 1u : 0u;
        return true;
    });

    RegisterImportHandler("Direct3DCreate9", [state](HybridCpuState& cpu, X86HybridExecutor& exec) -> bool {
        uint32_t sdk_ver = 0;
        if (!exec.Pop32(cpu, sdk_ver)) {
            return false;
        }
        IDirect3D9* native_d3d9 = Direct3DCreate9(sdk_ver);
        if (!native_d3d9) {
            std::printf("[x86 Direct3DCreate9] sdk=%u -> NULL\n", sdk_ver);
            cpu.regs[0] = 0u;
            return true;
        }
        const uint32_t vt = EnsureD3d9Vtable(exec, state);
        const uint32_t obj_va = state->AllocComObject(exec, vt);
        state->d3d9_map[obj_va] = native_d3d9;
        std::printf("[x86 Direct3DCreate9] sdk=%u -> guest=0x%08x\n", sdk_ver, obj_va);
        cpu.regs[0] = obj_va;
        return true;
    });

    RegisterDDrawShims(*this);
    RegisterDInput8Shims(*this);
}

} // namespace macky
