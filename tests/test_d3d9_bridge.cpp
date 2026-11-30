// Unit tests of the guest IDirect3DDevice9 bridge (src/x86_recomp/x86_d3d9_bridge.cpp):
// state blocks (CreateStateBlock / Capture / Apply / Begin-EndStateBlock) and the viewport reset
// of SetRenderTarget(0). Everything goes through the guest COM vtables, as a game calls them.
// Also P0.1 / P0.3: CheckDeviceFormat by table, honest D3DCAPS9, and depth-stencil surfaces +
// STENCILENABLE drawn on the Metal GPU path (no fallback), shared between render targets.
//
// Harness: a tiny guest program loops on an imported MackyTestNext(). The host handler hands it
// the next call (function pointer + arguments in .data), the guest pushes the arguments, calls
// it (stdcall) and stores EAX; the following MackyTestNext() checks the result on the host.

#include "macky/pe_loader.hpp"
#include "macky/render_core.hpp"
#include "macky/x86_hybrid.hpp"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace {

constexpr uint32_t kOk = 0u;
constexpr uint32_t kInvalidCall = 0x8876086Cu;
constexpr uint32_t kNotAvailable = 0x8876086Au;

// .data layout used by the guest loop.
constexpr uint32_t kArgCountVa = 0x00402000u; // n, then args[0..n-1] at 0x402004
constexpr uint32_t kResultVa = 0x00402100u;
constexpr uint32_t kIatCreate9 = 0x00403064u; // Direct3DCreate9 (MackyTestNext is 0x403060)

// IDirect3DDevice9 vtable slots (d3d9.h order).
enum : uint32_t {
    kCreateRenderTarget = 28, kSetRenderTarget = 37, kSetTransform = 44, kGetTransform = 45, kSetViewport = 47,
    kGetViewport = 48, kSetRenderState = 57, kGetRenderState = 58, kCreateStateBlock = 59, kBeginStateBlock = 60,
    kEndStateBlock = 61, kGetTextureStageState = 66, kSetTextureStageState = 67, kSetVertexShaderConstantF = 94,
    kGetVertexShaderConstantF = 95, kSetPixelShaderConstantF = 109, kGetPixelShaderConstantF = 110,
};
enum : uint32_t {
    kPresent = 17, kCreateDepthStencilSurface = 29, kSetDepthStencilSurface = 39, kGetDepthStencilSurface = 40,
    kBeginScene = 41, kEndScene = 42, kClear = 43, kDrawPrimitiveUP = 83, kSetFVF = 89,
};
constexpr uint32_t kSbCapture = 4, kSbApply = 5; // IDirect3DStateBlock9
constexpr uint32_t kD3d9CheckDeviceFormat = 10, kD3d9GetDeviceCaps = 14, kD3d9CreateDevice = 16; // IDirect3D9

constexpr uint32_t kSbtAll = 1, kSbtPixelState = 2, kSbtVertexState = 3;
constexpr uint32_t kRsSrcBlend = 19;  // pixel state
constexpr uint32_t kRsDestBlend = 20; // pixel state
constexpr uint32_t kRsLighting = 137; // vertex state
constexpr uint32_t kTsWorld = 256, kTsView = 2;
constexpr uint32_t kTssColorOp = 1;   // pixel texture stage state

void WriteU16(std::vector<uint8_t>& buf, size_t off, uint16_t v) { std::memcpy(buf.data() + off, &v, 2); }
void WriteU32(std::vector<uint8_t>& buf, size_t off, uint32_t v) { std::memcpy(buf.data() + off, &v, 4); }

// PE32 with .text (0x401000), .data (0x402000) and .idata importing `names`; the IAT slot of
// names[i] is at 0x403060 + 4*i (same layout as BuildImportPe32 in test_x86_hybrid.cpp).
std::vector<uint8_t> BuildImportPe32(const std::vector<uint8_t>& code, const std::vector<std::string>& names) {
    std::vector<uint8_t> pe(0xA00, 0);
    WriteU16(pe, 0x00, 0x5A4Du);
    WriteU32(pe, 0x3C, 0x80u);
    WriteU32(pe, 0x80, 0x00004550u);
    WriteU16(pe, 0x84, 0x014Cu);
    WriteU16(pe, 0x86, 3u);
    WriteU16(pe, 0x94, 0xE0u);
    WriteU16(pe, 0x98, 0x010Bu);
    WriteU32(pe, 0x98 + 16, 0x1000u);
    WriteU32(pe, 0x98 + 28, 0x00400000u);
    WriteU32(pe, 0x98 + 56, 0x4000u);
    WriteU32(pe, 0x98 + 92, 16u);
    WriteU32(pe, 0x98 + 104, 0x3000u);
    WriteU32(pe, 0x98 + 108, 40u);
    auto write_sec = [&](size_t idx, const char* name, uint32_t va, uint32_t roff, uint32_t chars) {
        const size_t off = 0x178 + idx * 40;
        std::memcpy(pe.data() + off, name, std::strlen(name));
        WriteU32(pe, off + 8, 0x200u);
        WriteU32(pe, off + 12, va);
        WriteU32(pe, off + 16, 0x200u);
        WriteU32(pe, off + 20, roff);
        WriteU32(pe, off + 36, chars);
    };
    write_sec(0, ".text", 0x1000, 0x400, 0x60000020u);
    write_sec(1, ".data", 0x2000, 0x600, 0xC0000040u);
    write_sec(2, ".idata", 0x3000, 0x800, 0xC0000040u);
    WriteU32(pe, 0x800 + 0, 0x3040u);
    WriteU32(pe, 0x800 + 12, 0x3080u);
    WriteU32(pe, 0x800 + 16, 0x3060u);
    std::memcpy(pe.data() + 0x880, "d3d9.dll", 9);
    uint32_t hint_rva = 0x3090u;
    for (size_t i = 0; i < names.size(); ++i) {
        WriteU32(pe, 0x840 + i * 4, hint_rva);
        WriteU32(pe, 0x860 + i * 4, hint_rva);
        std::memcpy(pe.data() + 0x800 + (hint_rva - 0x3000u) + 2, names[i].c_str(), names[i].size() + 1);
        hint_rva += static_cast<uint32_t>((2 + names[i].size() + 1 + 1) & ~size_t{1});
    }
    std::memcpy(pe.data() + 0x400, code.data(), code.size());
    return pe;
}

// loop: eax = MackyTestNext(); if (!eax) return; push args[n-1..0]; eax = eax(...); [result] = eax
const std::vector<uint8_t> kGuestLoop = {
    0xFF, 0x15, 0x60, 0x30, 0x40, 0x00,       // 00: call [0x403060]
    0x85, 0xC0,                               // 06: test eax, eax
    0x74, 0x1D,                               // 08: jz 39
    0x8B, 0x0D, 0x00, 0x20, 0x40, 0x00,       // 10: mov ecx, [0x402000]
    0x85, 0xC9,                               // 16: test ecx, ecx
    0x74, 0x0A,                               // 18: jz 30
    0xFF, 0x34, 0x8D, 0x00, 0x20, 0x40, 0x00, // 20: push dword [ecx*4 + 0x402000]
    0x49,                                     // 27: dec ecx
    0x75, 0xF6,                               // 28: jnz 20
    0xFF, 0xD0,                               // 30: call eax
    0xA3, 0x00, 0x21, 0x40, 0x00,             // 32: mov [0x402100], eax
    0xEB, 0xD9,                               // 37: jmp 0
    0xC3,                                     // 39: ret
};

struct Step {
    std::function<uint32_t()> fn;                  // null: host-only step
    std::function<std::vector<uint32_t>()> args;
    std::function<void(uint32_t)> after;           // runs with the call's EAX
};

class Script {
public:
    explicit Script(macky::X86HybridExecutor& e) : e_(e) {}

    // Host-side step (asserts, guest memory setup) between calls.
    void Host(std::function<void()> f) { steps_.push_back({{}, {}, [f](uint32_t) { f(); }}); }

    // obj->vtable[slot](obj, args...), then `after(hr)`. `obj` is read when the step runs.
    void Com(const uint32_t& obj, uint32_t slot, std::function<std::vector<uint32_t>()> args,
             std::function<void(uint32_t)> after = {}) {
        macky::X86HybridExecutor* e = &e_;
        const uint32_t* o = &obj;
        steps_.push_back({[e, o, slot] {
                              uint32_t vt = 0, fn = 0;
                              assert(*o && e->ReadGuestU32(*o, vt) && e->ReadGuestU32(vt + slot * 4u, fn));
                              return fn;
                          },
                          [o, args] {
                              std::vector<uint32_t> a{*o};
                              if (args) for (uint32_t v : args()) a.push_back(v);
                              return a;
                          },
                          std::move(after)});
    }

    // Shorthand: the call must return D3D_OK.
    void ComOk(const uint32_t& obj, uint32_t slot, std::function<std::vector<uint32_t>()> args) {
        Com(obj, slot, std::move(args), [slot](uint32_t hr) {
            if (hr != kOk) std::cerr << "[test_d3d9_bridge] slot " << slot << " -> hr=0x" << std::hex << hr << std::dec << "\n";
            assert(hr == kOk);
        });
    }

    void Call(std::function<uint32_t()> fn, std::function<std::vector<uint32_t>()> args, std::function<void(uint32_t)> after) {
        steps_.push_back({std::move(fn), std::move(args), std::move(after)});
    }

    // MackyTestNext(): checks the previous call, runs host steps, returns the next function (0: done).
    uint32_t Next() {
        if (pending_after_) {
            uint32_t eax = 0;
            e_.ReadGuestU32(kResultVa, eax);
            auto f = std::move(pending_after_);
            pending_after_ = nullptr;
            f(eax);
        }
        while (next_ < steps_.size()) {
            Step& s = steps_[next_++];
            if (!s.fn) { s.after(0); continue; }
            const uint32_t fn = s.fn();
            const std::vector<uint32_t> args = s.args ? s.args() : std::vector<uint32_t>{};
            assert(args.size() <= 60);
            e_.WriteGuestU32(kArgCountVa, static_cast<uint32_t>(args.size()));
            for (size_t i = 0; i < args.size(); ++i) e_.WriteGuestU32(kArgCountVa + 4u + static_cast<uint32_t>(i * 4u), args[i]);
            pending_after_ = s.after ? s.after : [](uint32_t) {};
            return fn;
        }
        done_ = true;
        return 0;
    }

    bool Done() const { return done_; }

private:
    macky::X86HybridExecutor& e_;
    std::vector<Step> steps_;
    size_t next_ = 0;
    std::function<void(uint32_t)> pending_after_;
    bool done_ = false;
};

uint32_t FloatBits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }

struct Env {
    macky::X86HybridExecutor& e;
    uint32_t d3d9 = 0, dev = 0;
    uint32_t out = 0;   // 16 scratch DWORDs for out-parameters
    uint32_t mat = 0;   // 16 floats
    uint32_t vec = 0;   // 4 floats
    uint32_t pp = 0;    // D3DPRESENT_PARAMETERS
    uint32_t caps = 0;  // D3DCAPS9 (304 bytes)
    uint32_t vtx = 0;   // 3 XYZRHW|DIFFUSE vertices
    uint32_t dev_gpu = 0, ds = 0;

    uint32_t U32(uint32_t va) const { uint32_t v = 0; assert(e.ReadGuestU32(va, v)); return v; }
    void WriteMatrix(float base) {
        float m[16];
        for (int i = 0; i < 16; ++i) m[i] = base + static_cast<float>(i);
        e.WriteGuestBytes(mat, m, sizeof(m));
    }
    float OutF(uint32_t i) const { float f; uint32_t u = U32(out + i * 4u); std::memcpy(&f, &u, 4); return f; }
};

// --- script helpers (each queues calls; the checks run when the calls have returned)

void SetRs(Script& s, Env& env, uint32_t state, uint32_t value) {
    s.ComOk(env.dev, kSetRenderState, [state, value] { return std::vector<uint32_t>{state, value}; });
}

void ExpectRs(Script& s, Env& env, uint32_t state, uint32_t expected, const char* what) {
    s.ComOk(env.dev, kGetRenderState, [&env, state] { return std::vector<uint32_t>{state, env.out}; });
    s.Host([&env, state, expected, what] {
        const uint32_t got = env.U32(env.out);
        if (got != expected) std::cerr << "[test_d3d9_bridge] " << what << ": RS " << state << " = " << got << ", expected " << expected << "\n";
        assert(got == expected);
    });
}

void SetWorld(Script& s, Env& env, uint32_t state, float base) {
    s.Host([&env, base] { env.WriteMatrix(base); });
    s.ComOk(env.dev, kSetTransform, [&env, state] { return std::vector<uint32_t>{state, env.mat}; });
}

void ExpectTransform(Script& s, Env& env, uint32_t state, float base, const char* what) {
    s.ComOk(env.dev, kGetTransform, [&env, state] { return std::vector<uint32_t>{state, env.out}; });
    s.Host([&env, state, base, what] {
        for (uint32_t i = 0; i < 16; ++i) {
            if (env.OutF(i) != base + static_cast<float>(i))
                std::cerr << "[test_d3d9_bridge] " << what << ": transform " << state << "[" << i << "] = " << env.OutF(i) << "\n";
            assert(env.OutF(i) == base + static_cast<float>(i));
        }
    });
}

void SetConstF(Script& s, Env& env, bool vs, float v) {
    s.Host([&env, v] { const float f[4] = {v, v + 1, v + 2, v + 3}; env.e.WriteGuestBytes(env.vec, f, 16); });
    s.ComOk(env.dev, vs ? kSetVertexShaderConstantF : kSetPixelShaderConstantF, [&env] { return std::vector<uint32_t>{5u, env.vec, 1u}; });
}

void ExpectConstF(Script& s, Env& env, bool vs, float v, const char* what) {
    s.ComOk(env.dev, vs ? kGetVertexShaderConstantF : kGetPixelShaderConstantF, [&env] { return std::vector<uint32_t>{5u, env.out, 1u}; });
    s.Host([&env, vs, v, what] {
        for (uint32_t i = 0; i < 4; ++i) {
            if (env.OutF(i) != v + static_cast<float>(i))
                std::cerr << "[test_d3d9_bridge] " << what << ": " << (vs ? "VS" : "PS") << " c5[" << i << "] = " << env.OutF(i) << "\n";
            assert(env.OutF(i) == v + static_cast<float>(i));
        }
    });
}

void SetTss(Script& s, Env& env, uint32_t value) {
    s.ComOk(env.dev, kSetTextureStageState, [value] { return std::vector<uint32_t>{1u, kTssColorOp, value}; });
}

void ExpectTss(Script& s, Env& env, uint32_t expected, const char* what) {
    s.ComOk(env.dev, kGetTextureStageState, [&env] { return std::vector<uint32_t>{1u, kTssColorOp, env.out}; });
    s.Host([&env, expected, what] {
        const uint32_t got = env.U32(env.out);
        if (got != expected) std::cerr << "[test_d3d9_bridge] " << what << ": TSS1 COLOROP = " << got << "\n";
        assert(got == expected);
    });
}

void SetViewport(Script& s, Env& env, uint32_t x, uint32_t y, uint32_t w, uint32_t h, float mn, float mx) {
    s.Host([&env, x, y, w, h, mn, mx] {
        const uint32_t vp[6] = {x, y, w, h, FloatBits(mn), FloatBits(mx)};
        env.e.WriteGuestBytes(env.vec, vp, sizeof(vp));
    });
    s.ComOk(env.dev, kSetViewport, [&env] { return std::vector<uint32_t>{env.vec}; });
}

void ExpectViewport(Script& s, Env& env, uint32_t x, uint32_t y, uint32_t w, uint32_t h, float mn, float mx, const char* what) {
    s.ComOk(env.dev, kGetViewport, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env, x, y, w, h, mn, mx, what] {
        const bool ok = env.U32(env.out) == x && env.U32(env.out + 4) == y && env.U32(env.out + 8) == w &&
                        env.U32(env.out + 12) == h && env.OutF(4) == mn && env.OutF(5) == mx;
        if (!ok) std::cerr << "[test_d3d9_bridge] " << what << ": viewport " << env.U32(env.out) << "," << env.U32(env.out + 4) << " "
                           << env.U32(env.out + 8) << "x" << env.U32(env.out + 12) << " z " << env.OutF(4) << ".." << env.OutF(5) << "\n";
        assert(ok);
    });
}

void CreateSb(Script& s, Env& env, uint32_t type, uint32_t& sb) {
    s.ComOk(env.dev, kCreateStateBlock, [&env, type] { return std::vector<uint32_t>{type, env.out}; });
    s.Host([&env, &sb] { sb = env.U32(env.out); assert(sb != 0); });
}

void BuildScript(Script& s, Env& env, uint32_t& sb_all, uint32_t& sb_pixel, uint32_t& sb_vertex, uint32_t& sb_cap,
                 uint32_t& sb_rec, uint32_t& rt) {
    macky::X86HybridExecutor& e = env.e;

    // ---- Direct3DCreate9(D3D_SDK_VERSION) and CreateDevice(0, HAL, 0, SOFTWARE_VP, &pp, &dev)
    s.Call([&e] { uint32_t fn = 0; assert(e.ReadGuestU32(kIatCreate9, fn)); return fn; },
           [] { return std::vector<uint32_t>{32u}; },
           [&env](uint32_t obj) { assert(obj != 0); env.d3d9 = obj; });
    s.Host([&env] {
        env.out = env.e.GuestAlloc(64u);
        env.mat = env.e.GuestAlloc(64u);
        env.vec = env.e.GuestAlloc(32u);
        assert(env.out && env.mat && env.vec);
    });
    s.Host([&env] {
        env.pp = env.e.GuestAlloc(56u);
        const uint32_t p[14] = {640u, 480u, 0u, 1u, 0u, 0u, 1u, 0u, 1u, 0u, 0u, 0u, 0u, 0u}; // windowed, no auto depth
        env.e.WriteGuestBytes(env.pp, p, sizeof(p));
    });
    s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, 0x20u, env.pp, env.out}; });
    s.Host([&env] { env.dev = env.U32(env.out); assert(env.dev != 0); });

    // ---- D3DSBT_ALL: every state comes back after Apply.
    SetRs(s, env, kRsSrcBlend, 5u);
    SetRs(s, env, kRsLighting, 0u);
    SetRs(s, env, 300u, 0xABCDu); // index >= 256 round-trips too
    SetWorld(s, env, kTsWorld, 10.0f);
    SetViewport(s, env, 1, 2, 300, 200, 0.25f, 0.75f);
    SetConstF(s, env, true, 1.0f);
    SetConstF(s, env, false, 2.0f);
    SetTss(s, env, 7u);
    CreateSb(s, env, kSbtAll, sb_all);
    SetRs(s, env, kRsSrcBlend, 6u);
    SetRs(s, env, kRsLighting, 1u);
    SetRs(s, env, 300u, 0x1u);
    SetWorld(s, env, kTsWorld, 50.0f);
    SetWorld(s, env, kTsView, 70.0f); // set after creation: ALL still restores it (identity was captured)
    SetViewport(s, env, 9, 9, 10, 10, 0.0f, 1.0f);
    SetConstF(s, env, true, 11.0f);
    SetConstF(s, env, false, 12.0f);
    SetTss(s, env, 3u);
    s.ComOk(sb_all, kSbApply, {});
    ExpectRs(s, env, kRsSrcBlend, 5u, "ALL apply");
    ExpectRs(s, env, kRsLighting, 0u, "ALL apply");
    ExpectRs(s, env, 300u, 0xABCDu, "ALL apply (high index)");
    ExpectTransform(s, env, kTsWorld, 10.0f, "ALL apply");
    s.ComOk(env.dev, kGetTransform, [&env] { return std::vector<uint32_t>{kTsView, env.out}; });
    s.Host([&env] { for (uint32_t i = 0; i < 16; ++i) assert(env.OutF(i) == ((i % 5) == 0 ? 1.0f : 0.0f)); });
    ExpectViewport(s, env, 1, 2, 300, 200, 0.25f, 0.75f, "ALL apply");
    ExpectConstF(s, env, true, 1.0f, "ALL apply");
    ExpectConstF(s, env, false, 2.0f, "ALL apply");
    ExpectTss(s, env, 7u, "ALL apply");

    // ---- D3DSBT_PIXELSTATE: pixel states come back, vertex states and transforms are left alone.
    CreateSb(s, env, kSbtPixelState, sb_pixel);
    SetRs(s, env, kRsSrcBlend, 8u);
    SetRs(s, env, kRsLighting, 1u);
    SetWorld(s, env, kTsWorld, 90.0f);
    SetConstF(s, env, true, 21.0f);
    SetConstF(s, env, false, 22.0f);
    SetTss(s, env, 4u);
    SetViewport(s, env, 3, 3, 30, 30, 0.0f, 1.0f);
    s.ComOk(sb_pixel, kSbApply, {});
    ExpectRs(s, env, kRsSrcBlend, 5u, "PIXEL apply restores pixel RS");
    ExpectConstF(s, env, false, 2.0f, "PIXEL apply restores PS constants");
    ExpectTss(s, env, 7u, "PIXEL apply restores pixel TSS");
    ExpectRs(s, env, kRsLighting, 1u, "PIXEL apply keeps vertex RS");
    ExpectConstF(s, env, true, 21.0f, "PIXEL apply keeps VS constants");
    ExpectTransform(s, env, kTsWorld, 90.0f, "PIXEL apply keeps transforms");
    ExpectViewport(s, env, 3, 3, 30, 30, 0.0f, 1.0f, "PIXEL apply keeps viewport");

    // ---- D3DSBT_VERTEXSTATE: vertex states come back, pixel states are left alone.
    CreateSb(s, env, kSbtVertexState, sb_vertex); // LIGHTING=1, VS c5=21
    SetRs(s, env, kRsSrcBlend, 9u);
    SetRs(s, env, kRsLighting, 0u);
    SetConstF(s, env, true, 31.0f);
    SetConstF(s, env, false, 32.0f);
    SetTss(s, env, 2u);
    s.ComOk(sb_vertex, kSbApply, {});
    ExpectRs(s, env, kRsLighting, 1u, "VERTEX apply restores vertex RS");
    ExpectConstF(s, env, true, 21.0f, "VERTEX apply restores VS constants");
    ExpectRs(s, env, kRsSrcBlend, 9u, "VERTEX apply keeps pixel RS");
    ExpectConstF(s, env, false, 32.0f, "VERTEX apply keeps PS constants");
    ExpectTss(s, env, 2u, "VERTEX apply keeps pixel TSS");
    ExpectTransform(s, env, kTsWorld, 90.0f, "VERTEX apply keeps transforms");

    // ---- Capture refreshes the block with the current state.
    SetRs(s, env, kRsDestBlend, 2u);
    CreateSb(s, env, kSbtAll, sb_cap);
    SetRs(s, env, kRsDestBlend, 3u);
    SetWorld(s, env, kTsWorld, 110.0f);
    s.ComOk(sb_cap, kSbCapture, {});
    SetRs(s, env, kRsDestBlend, 4u);
    SetWorld(s, env, kTsWorld, 130.0f);
    s.ComOk(sb_cap, kSbApply, {});
    ExpectRs(s, env, kRsDestBlend, 3u, "Capture then Apply");
    ExpectTransform(s, env, kTsWorld, 110.0f, "Capture then Apply");

    // ---- BeginStateBlock / EndStateBlock: recording does not touch the device, Apply does.
    SetRs(s, env, kRsSrcBlend, 1u);
    SetRs(s, env, kRsDestBlend, 1u);
    s.ComOk(env.dev, kBeginStateBlock, {});
    s.Com(env.dev, kBeginStateBlock, {}, [](uint32_t hr) { assert(hr == kInvalidCall); }); // nested
    s.Com(sb_cap, kSbCapture, {}, [](uint32_t hr) { assert(hr == kInvalidCall); });        // Capture while recording
    SetRs(s, env, kRsSrcBlend, 10u);
    SetWorld(s, env, kTsWorld, 150.0f);
    SetViewport(s, env, 4, 5, 60, 70, 0.0f, 0.5f);
    ExpectRs(s, env, kRsSrcBlend, 1u, "recording leaves the device");
    ExpectTransform(s, env, kTsWorld, 110.0f, "recording leaves the device"); // sb_cap Apply above
    ExpectViewport(s, env, 3, 3, 30, 30, 0.0f, 1.0f, "recording leaves the device");
    s.ComOk(env.dev, kEndStateBlock, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env, &sb_rec] { sb_rec = env.U32(env.out); assert(sb_rec != 0); });
    ExpectRs(s, env, kRsSrcBlend, 1u, "after EndStateBlock");
    SetRs(s, env, kRsDestBlend, 6u); // not recorded: Apply must not touch it
    s.ComOk(sb_rec, kSbApply, {});
    ExpectRs(s, env, kRsSrcBlend, 10u, "recorded Apply");
    ExpectTransform(s, env, kTsWorld, 150.0f, "recorded Apply");
    ExpectViewport(s, env, 4, 5, 60, 70, 0.0f, 0.5f, "recorded Apply");
    ExpectRs(s, env, kRsDestBlend, 6u, "recorded Apply leaves unrecorded states");
    s.Com(env.dev, kEndStateBlock, [&env] { return std::vector<uint32_t>{env.out}; },
          [](uint32_t hr) { assert(hr == kInvalidCall); }); // not recording

    // ---- SetRenderTarget(0, rt) resets the viewport to the whole target.
    s.ComOk(env.dev, kCreateRenderTarget, [&env] { return std::vector<uint32_t>{256u, 128u, 21u, 0u, 0u, 0u, env.out, 0u}; });
    s.Host([&env, &rt] { rt = env.U32(env.out); assert(rt != 0); });
    SetViewport(s, env, 7, 8, 9, 10, 0.3f, 0.6f);
    s.ComOk(env.dev, kSetRenderTarget, [&rt] { return std::vector<uint32_t>{0u, rt}; });
    ExpectViewport(s, env, 0, 0, 256, 128, 0.0f, 1.0f, "SetRenderTarget(0)");
    SetViewport(s, env, 7, 8, 9, 10, 0.3f, 0.6f);
    s.ComOk(env.dev, kSetRenderTarget, [&rt] { return std::vector<uint32_t>{1u, rt}; });
    ExpectViewport(s, env, 7, 8, 9, 10, 0.3f, 0.6f, "SetRenderTarget(1) keeps the viewport");
}

// ---- P0.1: CheckDeviceFormat by table, honest D3DCAPS9 -------------------------------------

constexpr uint32_t kFmtA8R8G8B8 = 21, kFmtX8R8G8B8 = 22, kFmtD24S8 = 75, kFmtR16F = 111, kFmtA16B16G16R16F = 113;
constexpr uint32_t kFmtDxt1 = 0x31545844u, kFmtDxt5 = 0x35545844u, kFmtIntz = 0x5A544E49u;
constexpr uint32_t kUsageRt = 1, kUsageDs = 2, kUsageQueryVertexTexture = 0x00100000u;
constexpr uint32_t kRtypeSurface = 1, kRtypeTexture = 3, kRtypeCube = 5;

void ExpectFormat(Script& s, Env& env, uint32_t usage, uint32_t rtype, uint32_t fmt, uint32_t expected) {
    s.Com(env.d3d9, kD3d9CheckDeviceFormat, [usage, rtype, fmt] { return std::vector<uint32_t>{0u, 1u, kFmtX8R8G8B8, usage, rtype, fmt}; },
          [usage, rtype, fmt, expected](uint32_t hr) {
              if (hr != expected)
                  std::cerr << "[test_d3d9_bridge] CheckDeviceFormat(usage 0x" << std::hex << usage << ", rtype " << std::dec << rtype
                            << ", fmt 0x" << std::hex << fmt << ") = 0x" << hr << ", expected 0x" << expected << std::dec << "\n";
              assert(hr == expected);
          });
}

void BuildCapsScript(Script& s, Env& env) {
    // What Sims 2 asks for (Graphics Rules / CreateDevice) keeps getting D3D_OK.
    ExpectFormat(s, env, 0, kRtypeTexture, kFmtA8R8G8B8, kOk);
    ExpectFormat(s, env, 0, kRtypeTexture, kFmtX8R8G8B8, kOk);
    ExpectFormat(s, env, 0, kRtypeTexture, kFmtDxt1, kOk);
    ExpectFormat(s, env, 0, kRtypeTexture, kFmtDxt5, kOk);
    ExpectFormat(s, env, kUsageRt, kRtypeTexture, kFmtA8R8G8B8, kOk);
    ExpectFormat(s, env, kUsageRt, kRtypeSurface, kFmtX8R8G8B8, kOk);
    ExpectFormat(s, env, kUsageDs, kRtypeSurface, kFmtD24S8, kOk);
    // Not on the GPU yet: float render targets, depth textures, cube maps, vertex texture fetch.
    ExpectFormat(s, env, kUsageRt, kRtypeTexture, kFmtR16F, kNotAvailable);
    ExpectFormat(s, env, kUsageRt, kRtypeTexture, kFmtA16B16G16R16F, kNotAvailable);
    ExpectFormat(s, env, kUsageDs, kRtypeTexture, kFmtIntz, kNotAvailable);
    ExpectFormat(s, env, kUsageDs, kRtypeTexture, kFmtD24S8, kNotAvailable);
    ExpectFormat(s, env, 0, kRtypeCube, kFmtA8R8G8B8, kNotAvailable);
    ExpectFormat(s, env, kUsageQueryVertexTexture, kRtypeTexture, kFmtA8R8G8B8, kNotAvailable);

    s.Host([&env] { env.caps = env.e.GuestAlloc(304u); assert(env.caps); });
    s.ComOk(env.d3d9, kD3d9GetDeviceCaps, [&env] { return std::vector<uint32_t>{0u, 1u, env.caps}; });
    s.Host([&env] {
        auto cap = [&env](uint32_t dword) { return env.U32(env.caps + dword * 4u); };
        assert(cap(60) == 1u);                       // NumSimultaneousRTs: no MRT yet
        assert(cap(34) != 0u);                       // StencilCaps (P0.3)
        assert((cap(34) & 0x100u) != 0u);            // D3DSTENCILCAPS_TWOSIDED
        assert(cap(40) == 0u && cap(41) == 0u);      // MaxActiveLights, MaxUserClipPlanes
        assert((cap(15) & (0x800u | 0x2000u)) == 0); // no CUBEMAP / VOLUMEMAP
        assert(cap(27) == 1u);                       // MaxAnisotropy
        assert(cap(71) == 0u);                       // VertexTextureFilterCaps
        assert(cap(49) >= 0xFFFE0300u && cap(51) >= 0xFFFF0300u); // vs_3_0 / ps_3_0 stay
    });
}

// ---- P0.3: depth-stencil surface + STENCILENABLE ----------------------------------------------

// stdout + stderr redirected to a file while the GPU device draws: the bridge prints its renderer
// there and logs every fallback.
struct StderrCapture {
    int saved_out = -1, saved_err = -1;
    std::string path;
    void Begin() {
        path = (std::filesystem::temp_directory_path() / ("test_d3d9_bridge_log_" + std::to_string(getpid()) + ".log")).string();
        std::fflush(stdout);
        std::fflush(stderr);
        saved_out = dup(1);
        saved_err = dup(2);
        const int fd = open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
        assert(saved_out >= 0 && saved_err >= 0 && fd >= 0);
        dup2(fd, 1);
        dup2(fd, 2);
        close(fd);
    }
    std::string End() {
        std::fflush(stdout);
        std::fflush(stderr);
        dup2(saved_out, 1);
        dup2(saved_err, 2);
        close(saved_out);
        close(saved_err);
        std::ifstream in(path);
        std::stringstream ss;
        ss << in.rdbuf();
        std::filesystem::remove(path);
        return ss.str();
    }
};

void WriteTriangle(Env& env, float z) {
    struct TVtx { float x, y, z, rhw; uint32_t color; };
    const TVtx v[3] = {{0, 0, z, 1, 0xFFFF0000u}, {200, 0, z, 1, 0xFFFF0000u}, {0, 200, z, 1, 0xFFFF0000u}};
    env.e.WriteGuestBytes(env.vtx, v, sizeof(v));
}

// One frame on `dev`: Clear (target | z | stencil), a stencil-writing triangle, a stencil-tested one.
void StencilFrame(Script& s, Env& env, const uint32_t& dev) {
    s.ComOk(dev, kSetDepthStencilSurface, [&env] { return std::vector<uint32_t>{env.ds}; });
    s.ComOk(dev, kGetDepthStencilSurface, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env] { assert(env.U32(env.out) == env.ds); });
    s.ComOk(dev, kSetFVF, [] { return std::vector<uint32_t>{0x44u}; }); // XYZRHW | DIFFUSE
    s.ComOk(dev, kBeginScene, {});
    s.ComOk(dev, kClear, [] { return std::vector<uint32_t>{0u, 0u, 7u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    const std::pair<uint32_t, uint32_t> write_states[] = {
        {52, 1}, {56, 8}, {57, 1}, {55, 3}, {58, 0xFF}, {59, 0xFF}, // ENABLE, FUNC ALWAYS, REF 1, PASS REPLACE, masks
        {185, 1}, {189, 8}, {188, 3},                               // TWOSIDED, CCW FUNC ALWAYS, CCW PASS REPLACE
    };
    for (const auto& st : write_states) {
        const uint32_t k = st.first, v = st.second;
        s.ComOk(dev, kSetRenderState, [k, v] { return std::vector<uint32_t>{k, v}; });
    }
    s.Host([&env] { WriteTriangle(env, 0.5f); });
    s.ComOk(dev, kDrawPrimitiveUP, [&env] { return std::vector<uint32_t>{4u, 1u, env.vtx, 20u}; });
    s.ComOk(dev, kSetRenderState, [] { return std::vector<uint32_t>{56u, 3u}; }); // FUNC EQUAL
    s.ComOk(dev, kSetRenderState, [] { return std::vector<uint32_t>{55u, 1u}; }); // PASS KEEP
    s.Host([&env] { WriteTriangle(env, 0.25f); });
    s.ComOk(dev, kDrawPrimitiveUP, [&env] { return std::vector<uint32_t>{4u, 1u, env.vtx, 20u}; });
    s.ComOk(dev, kEndScene, {});
    s.ComOk(dev, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
}

void BuildStencilScript(Script& s, Env& env, bool gpu, StderrCapture& cap, std::string& gpu_log) {
    s.Host([&env] { env.vtx = env.e.GuestAlloc(64u); assert(env.vtx); });
    // Reference rasterizer device: the calls and the depth-stencil bookkeeping.
    s.ComOk(env.dev, kCreateDepthStencilSurface, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtD24S8, 0u, 0u, 0u, env.out, 0u}; });
    s.Host([&env] { env.ds = env.U32(env.out); assert(env.ds != 0); });
    StencilFrame(s, env, env.dev);
    if (!gpu) return;

    // Metal device (auto D24S8 depth-stencil, then a separate depth-stencil surface): every draw
    // must stay on the GPU, so the bridge logs no fallback.
    s.Host([&env, &cap] {
        unsetenv("MACKY_USE_SOFTRASTER");
        const uint32_t p[14] = {640u, 480u, 0u, 1u, 0u, 0u, 1u, 0u, 1u, 1u, kFmtD24S8, 0u, 0u, 0u}; // windowed, auto D24S8
        env.e.WriteGuestBytes(env.pp, p, sizeof(p));
        cap.Begin();
    });
    s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, 0x20u, env.pp, env.out}; });
    s.Host([&env] { env.dev_gpu = env.U32(env.out); assert(env.dev_gpu != 0); });
    s.ComOk(env.dev_gpu, kCreateDepthStencilSurface, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtD24S8, 0u, 0u, 0u, env.out, 0u}; });
    s.Host([&env] { env.ds = env.U32(env.out); assert(env.ds != 0); });
    StencilFrame(s, env, env.dev_gpu);
    s.Host([&cap, &gpu_log] {
        gpu_log = cap.End();
        setenv("MACKY_USE_SOFTRASTER", "1", 1);
    });
}

// ---- P0.3 on the backend: two render targets sharing one depth-stencil occlude each other,
// stencil test / two-sided ops, stencil clears.

struct BVtx { float x, y, z, rhw; uint32_t color; };

bool DrawQuad(macky::MetalBackend& gpu, uint64_t rt, uint64_t ds, float l, float t, float r, float b, float z, uint32_t c,
              const std::function<void(macky::GpuDrawDesc&)>& state) {
    const BVtx v[6] = {{l, t, z, 1, c}, {r, t, z, 1, c}, {l, b, z, 1, c}, {r, t, z, 1, c}, {r, b, z, 1, c}, {l, b, z, 1, c}};
    macky::GpuDrawDesc g;
    g.target = rt;
    g.depth_stencil = ds;
    g.pretransformed = true;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
    g.attrs[macky::kGpuAttrColor0] = {macky::GpuVertexFormat::ColorBGRA8, 0, 16};
    g.streams[0].data = v;
    g.streams[0].size = sizeof(v);
    g.streams[0].stride = sizeof(BVtx);
    g.stage_count = 1;
    g.stages[0].color_op = 4; g.stages[0].alpha_op = 2; g.stages[0].alpha_arg1 = 0;
    g.count = 6;
    g.cull = 1;
    g.depth_test = g.depth_write = true;
    g.depth_func = 2; // LESS
    if (state) state(g);
    return gpu.Draw(g);
}

void TestBackendSharedDepthStencil(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 32, H = 32;
    const uint64_t a = gpu.CreateRenderTarget(W, H), b = gpu.CreateRenderTarget(W, H);
    const uint64_t ds = gpu.CreateDepthStencil(W, H);
    assert(a && b && ds);
    gpu.ClearRenderTarget(a, 7, 0xFF000000u, 1.0f, nullptr, 0, 0u, ds);
    gpu.ClearRenderTarget(b, 1, 0xFF000000u, 1.0f, nullptr, 0, 0u, ds);
    // A: red quad at z 0.3 over the left half, writing stencil 1 (two-sided: CCW set too).
    bool ok = DrawQuad(gpu, a, ds, 0, 0, 16, 32, 0.3f, 0xFFFF0000u, [](macky::GpuDrawDesc& g) {
        g.stencil_enable = true; g.stencil_func = 8; g.stencil_pass = 3; g.stencil_ref = 1;
        g.two_sided_stencil = true; g.ccw_stencil_func = 8; g.ccw_stencil_pass = 3;
    });
    assert(ok);
    // B: green quad at z 0.5 over everything: the left half is behind A's depth (shared surface).
    ok = DrawQuad(gpu, b, ds, 0, 0, 32, 32, 0.5f, 0xFF00FF00u, {});
    assert(ok);
    // B: blue quad at z 0.1 where stencil == 1 only (the left half).
    ok = DrawQuad(gpu, b, ds, 0, 0, 32, 32, 0.1f, 0xFF0000FFu, [](macky::GpuDrawDesc& g) {
        g.depth_write = false; g.stencil_enable = true; g.stencil_func = 3; g.stencil_ref = 1; // EQUAL
    });
    assert(ok);
    std::vector<uint32_t> px(W * H);
    std::vector<float> depth(W * H);
    ok = gpu.ReadRenderTarget(b, px.data(), depth.data(), ds);
    assert(ok);
    if (px[8 * W + 4] != 0xFF0000FFu || px[8 * W + 24] != 0xFF00FF00u)
        std::cerr << "[test_d3d9_bridge] shared depth-stencil: left 0x" << std::hex << px[8 * W + 4] << " right 0x" << px[8 * W + 24] << std::dec << "\n";
    assert(px[8 * W + 4] == 0xFF0000FFu);  // A's depth hid green, A's stencil let blue through
    assert(px[8 * W + 24] == 0xFF00FF00u); // right half: green, stencil 0 kept blue out
    assert(std::abs(depth[8 * W + 4] - 0.3f) < 1e-4f && std::abs(depth[8 * W + 24] - 0.5f) < 1e-4f);
    // A rect stencil clear to 0 on the left top corner: blue no longer passes there.
    const int32_t rect[4] = {0, 0, 8, 8};
    gpu.ClearRenderTarget(b, 4, 0, 1.0f, rect, 1, 0u, ds);
    gpu.ClearRenderTarget(b, 1, 0xFF000000u, 1.0f, nullptr, 0, 0u, ds);
    ok = DrawQuad(gpu, b, ds, 0, 0, 32, 32, 0.1f, 0xFF0000FFu, [](macky::GpuDrawDesc& g) {
        g.depth_test = false; g.stencil_enable = true; g.stencil_func = 3; g.stencil_ref = 1;
    });
    assert(ok);
    ok = gpu.ReadRenderTarget(b, px.data(), nullptr, ds);
    assert(ok);
    assert(px[2 * W + 2] == 0xFF000000u);   // stencil cleared to 0 by the rect
    assert(px[16 * W + 4] == 0xFF0000FFu);  // stencil 1 left
    assert(px[16 * W + 24] == 0xFF000000u); // stencil 0
    gpu.DestroyDepthStencil(ds);
    gpu.DestroyRenderTarget(a);
    gpu.DestroyRenderTarget(b);
    std::cout << "[test_d3d9_bridge] shared depth-stencil + stencil on Metal OK.\n";
}

} // namespace

int main(int argc, char** argv) {
    // Reference rasterizer for the state tests (no Metal device needed); the GPU checks run only
    // when a Metal device and the metallib are there.
    setenv("MACKY_USE_SOFTRASTER", "1", 1);
    setenv("MACKY_NO_VSYNC", "1", 1);
    bool gpu_ok = false;
    {
        const std::string metallib = (std::filesystem::absolute(argc > 0 ? argv[0] : ".").parent_path() / "macky_basic.metallib").string();
        macky::MetalBackend gpu;
        if (gpu.InitializeHeadless(metallib)) {
            gpu_ok = true;
            TestBackendSharedDepthStencil(gpu);
        } else {
            std::cout << "[test_d3d9_bridge] no Metal device or metallib (" << metallib << "): GPU checks skipped\n";
        }
    }

    const std::vector<uint8_t> bytes = BuildImportPe32(kGuestLoop, {"MackyTestNext", "Direct3DCreate9"});
    macky::PeImage pe;
    assert(pe.LoadFromBytes(bytes));
    macky::X86HybridExecutor exec;
    Script script(exec);
    exec.RegisterImportHandler("MackyTestNext", [&script](macky::HybridCpuState& cpu, macky::X86HybridExecutor&) -> bool {
        cpu.regs[0] = script.Next();
        return true;
    });
    assert(exec.LoadPe(pe));

    Env env{exec};
    uint32_t sb_all = 0, sb_pixel = 0, sb_vertex = 0, sb_cap = 0, sb_rec = 0, rt = 0;
    BuildScript(script, env, sb_all, sb_pixel, sb_vertex, sb_cap, sb_rec, rt);
    BuildCapsScript(script, env);
    StderrCapture capture;
    std::string gpu_log;
    BuildStencilScript(script, env, gpu_ok, capture, gpu_log);

    const auto res = exec.RunFromEntry(10000000);
    if (!res.halted_cleanly) std::cerr << "[test_d3d9_bridge] run: " << res.error << "\n";
    assert(res.halted_cleanly);
    assert(script.Done());
    if (gpu_ok) {
        const bool on_metal = gpu_log.find("renderer: Metal GPU") != std::string::npos;
        const bool fell_back = gpu_log.find("fallback to reference rasterizer") != std::string::npos;
        const bool both_on_gpu = gpu_log.find("draws=2 gpu=2 cpu=0 fallbacks=0") != std::string::npos; // first Present
        if (!on_metal || fell_back || !both_on_gpu) std::cerr << "[test_d3d9_bridge] GPU device log:\n" << gpu_log;
        assert(on_metal);
        assert(!fell_back);
        assert(both_on_gpu);
        std::cout << "[test_d3d9_bridge] SetDepthStencilSurface + STENCILENABLE drawn on Metal, no fallback.\n";
    }
    std::cout << "[test_d3d9_bridge] state blocks (ALL / PIXEL / VERTEX, Capture, Begin/End) and SetRenderTarget viewport OK.\n";
    std::cout << "[test_d3d9_bridge] CheckDeviceFormat table and honest D3DCAPS9 OK.\n";
    return 0;
}
