// Unit tests of the guest IDirect3DDevice9 bridge (src/x86_recomp/x86_d3d9_bridge.cpp):
// state blocks (CreateStateBlock / Capture / Apply / Begin-EndStateBlock) and the viewport reset
// of SetRenderTarget(0). Everything goes through the guest COM vtables, as a game calls them.
// Lote 11-B: GetRasterStatus on the virtual 60 Hz clock, SetRenderTarget(0) / Reset resetting
// viewport + scissor + state, GetFrontBufferData, ProcessVertices, CheckDepthStencilMatch.
// Also P0.1 / P0.3: CheckDeviceFormat by table, honest D3DCAPS9, and depth-stencil surfaces +
// STENCILENABLE drawn on the Metal GPU path (no fallback), shared between render targets.
// P0.4: 2D textures with mipmaps, cube and volume textures, autogen mipmaps and the full sampler
// state (MIPFILTER, MAXMIPLEVEL, MAXANISOTROPY, BORDER colour, SRGBTEXTURE) on Metal.
//
// Harness: a tiny guest program loops on an imported MackyTestNext(). The host handler hands it
// the next call (function pointer + arguments in .data), the guest pushes the arguments, calls
// it (stdcall) and stores EAX; the following MackyTestNext() checks the result on the host.

#include "macky/win32_system.hpp"
#include "macky/pe_loader.hpp"
#include "macky/d3d9_softraster.hpp"
#include "macky/dev_console.hpp"
#include "macky/render_core.hpp"
#include <set>
#include "macky/x86_hybrid.hpp"

#include <algorithm>
#include <array>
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
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <unistd.h>

namespace macky { extern bool g_d3d9_pv_scalar; } // x86_d3d9_bridge.cpp: ProcessVertices one vertex at a time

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
    kCreateTexture = 23, kCreateCubeTexture = 25, kSetTexture = 65, kSetSamplerState = 69, kCreatePixelShader = 106,
    kSetPixelShader = 107,
};
constexpr uint32_t kTexLockRect = 19, kTexUnlockRect = 20; // IDirect3DTexture9 (Level) / IDirect3DCubeTexture9 (Face, Level)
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
constexpr uint32_t kRtypeSurface = 1, kRtypeTexture = 3, kRtypeVolume = 4, kRtypeCube = 5;
constexpr uint32_t kUsageAutoGen = 0x400u;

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
    // P0.4: cube and volume textures take the 2D texture formats (sampled only).
    ExpectFormat(s, env, 0, kRtypeCube, kFmtA8R8G8B8, kOk);
    ExpectFormat(s, env, 0, kRtypeCube, kFmtDxt5, kOk);
    ExpectFormat(s, env, kUsageAutoGen, kRtypeCube, kFmtA8R8G8B8, kOk);
    ExpectFormat(s, env, 0, kRtypeVolume, kFmtA8R8G8B8, kOk);
    ExpectFormat(s, env, 0, kRtypeVolume, kFmtDxt1, kOk);
    // P1: float and 10-bit render targets (MRT up to 4).
    ExpectFormat(s, env, kUsageRt, kRtypeTexture, kFmtR16F, kOk);
    ExpectFormat(s, env, kUsageRt, kRtypeTexture, kFmtA16B16G16R16F, kOk);
    ExpectFormat(s, env, kUsageRt, kRtypeTexture, 112u, kOk);   // G16R16F
    ExpectFormat(s, env, kUsageRt, kRtypeSurface, 114u, kOk);   // R32F
    ExpectFormat(s, env, kUsageRt, kRtypeTexture, 35u, kOk);    // A2R10G10B10
    ExpectFormat(s, env, kUsageRt | 0x80000u, kRtypeTexture, 114u, kNotAvailable); // R32F + QUERY_POSTPIXELSHADER_BLENDING
    ExpectFormat(s, env, kUsageRt, kRtypeTexture, 114u, kOk);                      // R32F: Sims2EP9 0xf48a23 (class 8)
    ExpectFormat(s, env, kUsageRt | 0x20000u, kRtypeTexture, 114u, kNotAvailable); // R32F + QUERY_FILTER: 0xecf730 (N-07)
    ExpectFormat(s, env, kUsageRt, kRtypeTexture, 116u, kNotAvailable);            // A32B32G32R32F: not yet
    // Not on the GPU yet: depth textures, cube / volume render targets, autogen on volumes,
    // vertex texture fetch.
    ExpectFormat(s, env, kUsageDs, kRtypeTexture, kFmtIntz, kNotAvailable);
    ExpectFormat(s, env, kUsageDs, kRtypeTexture, kFmtD24S8, kNotAvailable);
    ExpectFormat(s, env, kUsageRt, kRtypeCube, kFmtA8R8G8B8, kNotAvailable);
    ExpectFormat(s, env, kUsageAutoGen, kRtypeVolume, kFmtA8R8G8B8, kNotAvailable);
    ExpectFormat(s, env, kUsageDs, kRtypeCube, kFmtD24S8, kNotAvailable);
    ExpectFormat(s, env, kUsageQueryVertexTexture, kRtypeTexture, kFmtA8R8G8B8, kNotAvailable);
    // Lote A / CAP-01: sRGB queries only where the backend does sRGB (BGRA8 / BC1-3 read, BGRA8 write).
    constexpr uint32_t kQuerySrgbRead = 0x10000u, kQuerySrgbWrite = 0x40000u;
    ExpectFormat(s, env, kQuerySrgbRead, kRtypeTexture, kFmtA8R8G8B8, kOk);
    ExpectFormat(s, env, kQuerySrgbRead, kRtypeTexture, kFmtX8R8G8B8, kOk);
    ExpectFormat(s, env, kQuerySrgbRead, kRtypeTexture, kFmtDxt1, kOk);
    ExpectFormat(s, env, kQuerySrgbRead, kRtypeTexture, kFmtDxt5, kOk);
    ExpectFormat(s, env, kQuerySrgbRead, kRtypeCube, kFmtA8R8G8B8, kOk);
    ExpectFormat(s, env, kQuerySrgbRead, kRtypeTexture, 23u, kNotAvailable);      // R5G6B5: decoded, no sRGB view claimed
    ExpectFormat(s, env, kQuerySrgbRead, kRtypeTexture, kFmtR16F, kNotAvailable);
    ExpectFormat(s, env, kQuerySrgbWrite, kRtypeSurface, kFmtA8R8G8B8, kOk);
    ExpectFormat(s, env, kUsageRt | kQuerySrgbWrite, kRtypeTexture, kFmtX8R8G8B8, kOk);
    ExpectFormat(s, env, kUsageRt | kQuerySrgbWrite, kRtypeTexture, kFmtA16B16G16R16F, kNotAvailable);
    ExpectFormat(s, env, kQuerySrgbWrite, kRtypeTexture, kFmtDxt1, kNotAvailable); // compressed: not a render target format
    ExpectFormat(s, env, kUsageDs | kQuerySrgbRead, kRtypeSurface, kFmtD24S8, kNotAvailable);

    s.Host([&env] { env.caps = env.e.GuestAlloc(304u); assert(env.caps); });
    s.ComOk(env.d3d9, kD3d9GetDeviceCaps, [&env] { return std::vector<uint32_t>{0u, 1u, env.caps}; });
    s.Host([&env] {
        auto cap = [&env](uint32_t dword) { return env.U32(env.caps + dword * 4u); };
        assert(cap(60) == 4u);                       // NumSimultaneousRTs: MRT (P1)
        assert((cap(8) & 0xC4000u) == 0xC4000u);     // INDEPENDENTWRITEMASKS, MRTINDEPENDENTBITDEPTHS, MRTPOSTPIXELSHADERBLENDING
        assert(cap(34) != 0u);                       // StencilCaps (P0.3)
        assert((cap(34) & 0x100u) != 0u);            // D3DSTENCILCAPS_TWOSIDED
        // Lote 5A: 8 FFP lights on Metal. VertexProcessingCaps with DIRECTIONALLIGHTS (0x8) and
        // POSITIONALLIGHTS (0x10): Sims2EP9.exe 0x6b2980-0x6b29c5 needs them for HW T&L.
        assert(cap(39) == 0x13Bu);                   // VertexProcessingCaps
        assert(cap(40) == 8u);                       // MaxActiveLights
        assert(cap(41) == 6u);                       // MaxUserClipPlanes (P1: [[clip_distance]])
        assert((cap(15) & 0x800u) && (cap(15) & 0x2000u));       // CUBEMAP, VOLUMEMAP (P0.4)
        assert((cap(15) & 0x10000u) && (cap(15) & 0x8000u));     // MIPCUBEMAP, MIPVOLUMEMAP
        assert((cap(15) & (0x20000u | 0x40000u)) == 0);          // no CUBEMAP_POW2 / VOLUMEMAP_POW2
        assert(cap(27) == 16u);                                  // MaxAnisotropy
        assert(cap(9) & 0x20000u);                               // D3DPRASTERCAPS_ANISOTROPY
        assert((cap(16) & 0x400u) && (cap(16) & 0x4000000u));    // MINFANISOTROPIC, MAGFANISOTROPIC
        assert(cap(71) == 0u);                       // VertexTextureFilterCaps
        assert((cap(59) & 0x3FFu) == 0x3FFu); // DeclTypes: UDEC3 / DEC3N drawn by translated vertex shaders (SH-08)
        assert((cap(8) & 0x8000u) != 0u);            // PrimitiveMiscCaps: PERSTAGECONSTANT, D3DTA_CONSTANT works (ST-04)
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

// ---- P0.4 through the guest vtables: a 3-level A8R8G8B8 texture and a 2-level cube texture
// (every level / face written with LockRect), sampled by a ps_2_0 (dcl_2d + dcl_cube) with
// anisotropic + mip filtering, BORDER addressing and SRGBTEXTURE. The draw must stay on Metal.

namespace bc { // D3D9 shader token encoders (same as test_shader_translator.cpp)
enum : uint32_t { kTemp = 0, kInput = 1, kConst = 2, kTex = 3, kColorOut = 8, kSampler = 10 };
constexpr uint32_t kEnd = 0x0000FFFFu;
uint32_t Ins(uint32_t op, uint32_t len) { return op | (len << 24); }
uint32_t Bits(uint32_t type) { return ((type & 7u) << 28) | ((type & 0x18u) << 8); }
uint32_t Dst(uint32_t type, uint32_t num, uint32_t mask = 0xF) { return 0x80000000u | Bits(type) | (mask << 16) | num; }
uint32_t Src(uint32_t type, uint32_t num, uint32_t swizzle = 0xE4) { return 0x80000000u | Bits(type) | (swizzle << 16) | num; }
constexpr uint32_t SamplerType(uint32_t t) { return 0x80000000u | (t << 27); } // 2 = 2D, 3 = CUBE, 4 = VOLUME
} // namespace bc

// ps_2_0: r0 = tex2D(s0, t0) * texCUBE(s1, t0.xyz).
std::vector<uint32_t> MipCubePs() {
    using namespace bc;
    return {0xFFFF0200u,
            Ins(31, 2), 0x80000000u, Dst(kTex, 0),                       // dcl t0
            Ins(31, 2), SamplerType(2), Dst(kSampler, 0),                // dcl_2d s0
            Ins(31, 2), SamplerType(3), Dst(kSampler, 1),                // dcl_cube s1
            Ins(66, 3), Dst(kTemp, 0), Src(kTex, 0), Src(kSampler, 0),  // texld r0, t0, s0
            Ins(66, 3), Dst(kTemp, 1), Src(kTex, 0), Src(kSampler, 1),  // texld r1, t0, s1
            Ins(5, 3), Dst(kTemp, 0), Src(kTemp, 0), Src(kTemp, 1),     // mul r0, r0, r1
            Ins(1, 2), Dst(kColorOut, 0), Src(kTemp, 0),                // mov oC0, r0
            kEnd};
}

// LockRect(sub) -> fill every texel with `argb` -> UnlockRect. `lock_args` / `unlock_args` are the
// method arguments before pLockedRect (Level, or FaceType + Level).
void FillLevel(Script& s, Env& env, const uint32_t& tex, std::vector<uint32_t> lock_args, uint32_t w, uint32_t h, uint32_t argb) {
    s.ComOk(tex, kTexLockRect, [&env, lock_args] {
        std::vector<uint32_t> a = lock_args;
        a.push_back(env.out); a.push_back(0u); a.push_back(0u);
        return a;
    });
    s.Host([&env, w, h, argb] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        assert(pitch >= w * 4u && bits);
        std::vector<uint32_t> row(w, argb);
        for (uint32_t y = 0; y < h; ++y) env.e.WriteGuestBytes(bits + y * pitch, row.data(), w * 4u);
    });
    s.ComOk(tex, kTexUnlockRect, [lock_args] { return lock_args; });
}

void MipCubeFrame(Script& s, Env& env, const uint32_t& dev) {
    static uint32_t tex2d = 0, cube = 0, ps = 0, code = 0, quad = 0;
    s.Host([&env] {
        const std::vector<uint32_t> tokens = MipCubePs();
        code = env.e.GuestAlloc(static_cast<uint32_t>(tokens.size() * 4u));
        quad = env.e.GuestAlloc(6u * 24u);
        assert(code && quad);
        env.e.WriteGuestBytes(code, tokens.data(), tokens.size() * 4u);
        struct V { float x, y, z, rhw, u, v; }; // XYZRHW | TEX1
        const V v[6] = {{0, 0, 0.5f, 1, 0, 0}, {64, 0, 0.5f, 1, 1, 0}, {0, 64, 0.5f, 1, 0, 1},
                        {64, 0, 0.5f, 1, 1, 0}, {64, 64, 0.5f, 1, 1, 1}, {0, 64, 0.5f, 1, 0, 1}};
        env.e.WriteGuestBytes(quad, v, sizeof(v));
    });
    // CreateTexture(4, 4, 3 levels, 0, A8R8G8B8, MANAGED) and CreateCubeTexture(4, 2 levels, ...).
    s.ComOk(dev, kCreateTexture, [&env] { return std::vector<uint32_t>{4u, 4u, 3u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
    s.Host([&env] { tex2d = env.U32(env.out); assert(tex2d); });
    const uint32_t level_colors[3] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu};
    for (uint32_t l = 0; l < 3; ++l) FillLevel(s, env, tex2d, {l}, 4u >> l, 4u >> l, level_colors[l]);
    s.ComOk(dev, kCreateCubeTexture, [&env] { return std::vector<uint32_t>{4u, 2u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
    s.Host([&env] { cube = env.U32(env.out); assert(cube); });
    for (uint32_t f = 0; f < 6; ++f)
        for (uint32_t l = 0; l < 2; ++l) FillLevel(s, env, cube, {f, l}, 4u >> l, 4u >> l, 0xFF808080u | (f * 0x101010u));
    s.ComOk(dev, kCreatePixelShader, [&env] { return std::vector<uint32_t>{code, env.out}; });
    s.Host([&env] { ps = env.U32(env.out); assert(ps); });

    s.ComOk(dev, kSetPixelShader, [] { return std::vector<uint32_t>{ps}; });
    s.ComOk(dev, kSetTexture, [] { return std::vector<uint32_t>{0u, tex2d}; });
    s.ComOk(dev, kSetTexture, [] { return std::vector<uint32_t>{1u, cube}; });
    const uint32_t samp[][3] = {
        {0, 6, 3}, {0, 5, 2}, {0, 7, 2}, {0, 10, 16}, {0, 9, 1},    // s0: MIN ANISOTROPIC, MAG LINEAR, MIP LINEAR, 16x, MAXMIPLEVEL 1
        {0, 1, 4}, {0, 4, 0xFFFFFFFFu}, {0, 11, 1},                 // s0: ADDRESSU BORDER (white), SRGBTEXTURE
        {1, 5, 2}, {1, 6, 2}, {1, 7, 1}, {1, 3, 3},                 // s1: LINEAR, MIP POINT, ADDRESSW CLAMP
    };
    for (const auto& st : samp) {
        const uint32_t smp = st[0], type = st[1], value = st[2];
        s.ComOk(dev, kSetSamplerState, [smp, type, value] { return std::vector<uint32_t>{smp, type, value}; });
    }
    s.ComOk(dev, kSetRenderState, [] { return std::vector<uint32_t>{52u, 0u}; }); // STENCILENABLE off
    s.ComOk(dev, kSetFVF, [] { return std::vector<uint32_t>{0x104u}; });          // XYZRHW | TEX1
    s.ComOk(dev, kBeginScene, {});
    s.ComOk(dev, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    s.ComOk(dev, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{4u, 2u, quad, 24u}; });
    s.ComOk(dev, kEndScene, {});
    s.ComOk(dev, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
}

// ---- Lote 4A through the guest vtables on Metal: vertex / index buffer Lock with a range, and
// DISCARD / NOOVERWRITE in one frame. Pixels come back with GetRenderTargetData (GPU readback).

constexpr uint32_t kBufLock = 11, kBufUnlock = 12;                    // IDirect3DVertex/IndexBuffer9
constexpr uint32_t kSurfLockRect = 13, kSurfUnlockRect = 14;          // IDirect3DSurface9
constexpr uint32_t kGetBackBuffer = 18, kCreateVertexBuffer = 26, kCreateIndexBuffer = 27, kGetRenderTargetData = 32,
                   kCreateOffscreenPlainSurface = 36, kDrawPrimitive = 81, kDrawIndexedPrimitive = 82, kSetStreamSource = 100,
                   kSetIndices = 104, kSetVertexShader = 92;
constexpr uint32_t kLockNoOverwrite = 0x1000u, kLockDiscard = 0x2000u, kLockReadOnly = 0x10u;
constexpr uint32_t kRed = 0xFF0000u, kGreen = 0x00FF00u, kBlue = 0x0000FFu, kYellow = 0xFFFF00u;

struct TVtx { float x, y, z, rhw; uint32_t color; }; // XYZRHW | DIFFUSE, stride 20

// Every channel of `got` within `tol` of `want`.
bool Near(uint32_t got, uint32_t want, uint32_t tol) {
    for (int sh = 0; sh < 32; sh += 8) {
        const int d = static_cast<int>((got >> sh) & 0xFFu) - static_cast<int>((want >> sh) & 0xFFu);
        if (static_cast<uint32_t>(d < 0 ? -d : d) > tol) return false;
    }
    return true;
}

// Strip quad (TL, TR, BL, BR) covering [x, x + 30) x [y, y + 30).
void QuadVerts(TVtx* v, float x, float y, uint32_t rgb) {
    const uint32_t c = 0xFF000000u | rgb;
    v[0] = {x, y, 0.5f, 1, c}; v[1] = {x + 30, y, 0.5f, 1, c}; v[2] = {x, y + 30, 0.5f, 1, c}; v[3] = {x + 30, y + 30, 0.5f, 1, c};
}

struct Lot4 {
    uint32_t vb = 0, vb2 = 0, ib = 0, bb = 0, sys = 0;
    std::vector<uint32_t> px; // 640 x 480, 0x00RRGGBB
    std::vector<uint32_t> px_saved; // a copy of `px` taken between two read-backs
    uint32_t At(uint32_t x, uint32_t y) const { return px[y * 640u + x] & 0xFFFFFFu; }
};

// Lock(off, size, flags) -> host writes at the returned pointer -> Unlock.
void LockWrite(Script& s, Env& env, const uint32_t& buf, uint32_t off, uint32_t size, uint32_t flags,
               std::function<void(uint32_t ptr)> write) {
    s.ComOk(buf, kBufLock, [&env, off, size, flags] { return std::vector<uint32_t>{off, size, env.out, flags}; });
    s.Host([&env, write] { write(env.U32(env.out)); });
    s.ComOk(buf, kBufUnlock, {});
}

// GetRenderTargetData(back buffer -> system-memory surface) and LockRect(READONLY) into lot.px.
void ReadBack(Script& s, Env& env, Lot4& lot) {
    s.ComOk(env.dev_gpu, kGetRenderTargetData, [&lot] { return std::vector<uint32_t>{lot.bb, lot.sys}; });
    s.ComOk(lot.sys, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, kLockReadOnly}; });
    s.Host([&env, &lot] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        assert(pitch >= 640u * 4u && bits);
        lot.px.assign(640u * 480u, 0u);
        for (uint32_t y = 0; y < 480u; ++y) env.e.ReadGuestBytes(bits + y * pitch, &lot.px[y * 640u], 640u * 4u);
    });
    s.ComOk(lot.sys, kSurfUnlockRect, {});
}

void ExpectPx(const Lot4& lot, const char* what, uint32_t x, uint32_t y, uint32_t rgb) {
    if (lot.At(x, y) != rgb)
        std::cerr << "[test_d3d9_bridge] " << what << " at (" << x << "," << y << "): 0x" << std::hex << lot.At(x, y) << ", expected 0x" << rgb << std::dec << "\n";
    assert(lot.At(x, y) == rgb);
}

void Lot4Setup(Script& s, Env& env, Lot4& lot) {
    s.ComOk(env.dev_gpu, kGetBackBuffer, [&env] { return std::vector<uint32_t>{0u, 0u, 0u, env.out}; });
    s.Host([&env, &lot] { lot.bb = env.U32(env.out); assert(lot.bb); });
    s.ComOk(env.dev_gpu, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtX8R8G8B8, 2u, env.out, 0u}; });
    s.Host([&env, &lot] { lot.sys = env.U32(env.out); assert(lot.sys); });
    // Fixed function, untextured, no depth / stencil / cull: the vertex colour lands as is.
    s.ComOk(env.dev_gpu, kSetPixelShader, [] { return std::vector<uint32_t>{0u}; });
    s.ComOk(env.dev_gpu, kSetVertexShader, [] { return std::vector<uint32_t>{0u}; });
    s.ComOk(env.dev_gpu, kSetTexture, [] { return std::vector<uint32_t>{0u, 0u}; });
    s.ComOk(env.dev_gpu, kSetTexture, [] { return std::vector<uint32_t>{1u, 0u}; });
    for (const auto& st : {std::pair<uint32_t, uint32_t>{7u, 0u}, {14u, 0u}, {22u, 1u}, {52u, 0u}, {27u, 0u}, {15u, 0u}})
        s.ComOk(env.dev_gpu, kSetRenderState, [st] { return std::vector<uint32_t>{st.first, st.second}; });
    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x44u}; });
    // VB: 3 quads (12 vertices, 240 bytes), DEFAULT pool, WRITEONLY | DYNAMIC.
    s.ComOk(env.dev_gpu, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{240u, 0x208u, 0x44u, 0u, env.out, 0u}; });
    s.Host([&env, &lot] { lot.vb = env.U32(env.out); assert(lot.vb); });
    s.ComOk(env.dev_gpu, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{240u, 0x8u, 0x44u, 0u, env.out, 0u}; });
    s.Host([&env, &lot] { lot.vb2 = env.U32(env.out); assert(lot.vb2); });
    // IB: 18 16-bit indices (3 quads as triangle lists).
    s.ComOk(env.dev_gpu, kCreateIndexBuffer, [&env] { return std::vector<uint32_t>{36u, 0x8u, 101u, 0u, env.out, 0u}; });
    s.Host([&env, &lot] { lot.ib = env.U32(env.out); assert(lot.ib); });
}

// lock_range: Lock(OffsetToLock, SizeToLock) changes that range of the VB / IB and nothing else,
// also when the GPU still has draws recorded from the buffer (rename keeps the rest).
void LockRangeFrame(Script& s, Env& env, Lot4& lot) {
    LockWrite(s, env, lot.vb, 0, 0, 0, [&env](uint32_t p) {
        TVtx v[12];
        for (int q = 0; q < 3; ++q) QuadVerts(&v[q * 4], 10.0f + 40.0f * q, 10.0f, kRed);
        env.e.WriteGuestBytes(p, v, sizeof(v));
    });
    s.ComOk(env.dev_gpu, kSetStreamSource, [&lot] { return std::vector<uint32_t>{0u, lot.vb, 0u, 20u}; });
    s.ComOk(env.dev_gpu, kBeginScene, {});
    s.ComOk(env.dev_gpu, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    for (uint32_t q = 0; q < 3; ++q) s.ComOk(env.dev_gpu, kDrawPrimitive, [q] { return std::vector<uint32_t>{5u, q * 4u, 2u}; });
    // The draws above are recorded, not finished: lock only quad 1 (bytes 80..159), move it down
    // and turn it green. Writing outside the range (quad 0's colour, before the pointer) is
    // undefined in D3D9 and must not reach the buffer.
    LockWrite(s, env, lot.vb, 80, 80, 0, [&env](uint32_t p) {
        TVtx v[4];
        QuadVerts(v, 50.0f, 60.0f, kGreen);
        env.e.WriteGuestBytes(p, v, sizeof(v));
        TVtx scribble[4];
        QuadVerts(scribble, 10.0f, 10.0f, kBlue);
        env.e.WriteGuestBytes(p - 80u, scribble, sizeof(scribble));
    });
    s.ComOk(env.dev_gpu, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    for (uint32_t q = 0; q < 3; ++q) s.ComOk(env.dev_gpu, kDrawPrimitive, [q] { return std::vector<uint32_t>{5u, q * 4u, 2u}; });
    ReadBack(s, env, lot);
    s.Host([&lot] {
        ExpectPx(lot, "lock_range VB quad 0 (outside the range)", 25, 25, kRed);
        ExpectPx(lot, "lock_range VB quad 1 old place", 65, 25, 0u);
        ExpectPx(lot, "lock_range VB quad 1 moved", 65, 75, kGreen);
        ExpectPx(lot, "lock_range VB quad 2 (outside the range)", 105, 25, kRed);
    });

    // Index buffer: static VB of 3 red quads, IB 0,1,2,2,1,3 (+4 per quad). Lock indices 6..11
    // (bytes 12..23) and make quad 1 degenerate; zeroing quad 0's indices outside the range is ignored.
    LockWrite(s, env, lot.vb2, 0, 0, 0, [&env](uint32_t p) {
        TVtx v[12];
        for (int q = 0; q < 3; ++q) QuadVerts(&v[q * 4], 10.0f + 40.0f * q, 110.0f, kRed);
        env.e.WriteGuestBytes(p, v, sizeof(v));
    });
    LockWrite(s, env, lot.ib, 0, 0, 0, [&env](uint32_t p) {
        uint16_t idx[18];
        for (uint16_t q = 0; q < 3; ++q) {
            const uint16_t b = static_cast<uint16_t>(q * 4u);
            const uint16_t t[6] = {b, static_cast<uint16_t>(b + 1), static_cast<uint16_t>(b + 2), static_cast<uint16_t>(b + 2),
                                   static_cast<uint16_t>(b + 1), static_cast<uint16_t>(b + 3)};
            std::memcpy(&idx[q * 6], t, sizeof(t));
        }
        env.e.WriteGuestBytes(p, idx, sizeof(idx));
    });
    s.ComOk(env.dev_gpu, kSetStreamSource, [&lot] { return std::vector<uint32_t>{0u, lot.vb2, 0u, 20u}; });
    s.ComOk(env.dev_gpu, kSetIndices, [&lot] { return std::vector<uint32_t>{lot.ib}; });
    s.ComOk(env.dev_gpu, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    s.ComOk(env.dev_gpu, kDrawIndexedPrimitive, [] { return std::vector<uint32_t>{4u, 0u, 0u, 12u, 0u, 6u}; });
    LockWrite(s, env, lot.ib, 12, 12, 0, [&env](uint32_t p) {
        const uint16_t degenerate[6] = {4, 4, 4, 4, 4, 4};
        env.e.WriteGuestBytes(p, degenerate, sizeof(degenerate));
        const uint16_t zero[6] = {};
        env.e.WriteGuestBytes(p - 12u, zero, sizeof(zero));
    });
    s.ComOk(env.dev_gpu, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    s.ComOk(env.dev_gpu, kDrawIndexedPrimitive, [] { return std::vector<uint32_t>{4u, 0u, 0u, 12u, 0u, 6u}; });
    ReadBack(s, env, lot);
    s.Host([&lot] {
        ExpectPx(lot, "lock_range IB quad 0 (outside the range)", 25, 125, kRed);
        ExpectPx(lot, "lock_range IB quad 1 (degenerate)", 65, 125, 0u);
        ExpectPx(lot, "lock_range IB quad 2 (outside the range)", 105, 125, kRed);
    });
    // READONLY lock: the contents read back are the buffer's, and nothing is written back.
    s.ComOk(lot.vb, kBufLock, [&env] { return std::vector<uint32_t>{80u, 80u, env.out, kLockReadOnly}; });
    s.Host([&env] {
        TVtx v[4];
        const uint32_t p = env.U32(env.out);
        env.e.ReadGuestBytes(p, v, sizeof(v));
        assert(v[0].x == 50.0f && v[0].y == 60.0f && (v[0].color & 0xFFFFFFu) == kGreen);
        TVtx junk[4];
        QuadVerts(junk, 300.0f, 300.0f, kBlue);
        env.e.WriteGuestBytes(p, junk, sizeof(junk));
    });
    s.ComOk(lot.vb, kBufUnlock, {});
    s.ComOk(env.dev_gpu, kSetStreamSource, [&lot] { return std::vector<uint32_t>{0u, lot.vb, 0u, 20u}; });
    s.ComOk(env.dev_gpu, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    s.ComOk(env.dev_gpu, kDrawPrimitive, [] { return std::vector<uint32_t>{5u, 4u, 2u}; });
    ReadBack(s, env, lot);
    s.Host([&lot] {
        ExpectPx(lot, "READONLY lock left the buffer alone", 65, 75, kGreen);
        ExpectPx(lot, "READONLY lock wrote nothing back", 315, 315, 0u);
    });
    s.ComOk(env.dev_gpu, kEndScene, {});
    // Dev console on: this Present publishes the GPU counters (once per second, the first Present is due).
    s.Host([] {
        static macky::devconsole::detail::CounterTable table;
        macky::devconsole::detail::g_counters.store(&table, std::memory_order_release);
    });
    s.ComOk(env.dev_gpu, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
    s.Host([] {
        auto* t = macky::devconsole::detail::g_counters.exchange(nullptr, std::memory_order_acq_rel);
        assert(t);
        std::set<std::string> names;
        for (const auto& c : t->Snapshot()) names.insert(c.name);
        for (const char* n : {"gpu.mem.used_mib", "gpu.mem.budget_mib", "gpu.mem.dedicated_mib", "pipeline.cache.hits",
                              "pipeline.cache.misses", "pipeline.compile.inflight", "pipeline.msl.refusals",
                              // accumulated time counters (PublishTimeCounters)
                              "file.read.ms", "file.read.mib", "file.map.ms", "file.map.mib", "pipeline.compile.ms",
                              "pipeline.compile.wait.ms", "pipeline.compile.async.ms", "upload.texture.ms"}) {
            if (!names.count(n)) { std::cerr << "missing counter " << n << "\n"; assert(false); }
        }
        // The executor's own x86.unwind.* totals may come too (ScheduleNext, once a second).
        size_t bridge_counters = 0;
        for (const std::string& n : names) bridge_counters += n.rfind("x86.unwind.", 0) == 0 ? 0u : 1u;
        assert(bridge_counters == 15);
    });
    s.Host([] { std::cout << "[test_d3d9_bridge] lock_range: VB / IB Lock(offset, size) and READONLY on Metal OK.\n"; });
}

// lock_discard_nooverwrite: in one frame, DISCARD relocks of the same bytes and a NOOVERWRITE
// append, each followed by a draw. Every draw must keep the vertices it was recorded with.
void LockDiscardFrame(Script& s, Env& env, Lot4& lot) {
    struct Step { uint32_t off, flags, start; float x, y; uint32_t rgb; };
    static const Step steps[] = {
        {0, kLockDiscard, 0, 200, 10, kRed},
        {0, kLockDiscard, 0, 240, 10, kGreen},
        {80, kLockNoOverwrite, 4, 280, 10, kBlue},
        {0, kLockDiscard, 0, 320, 10, kYellow},
        {80, kLockNoOverwrite, 4, 360, 10, kGreen},
        {160, kLockNoOverwrite, 8, 400, 10, kBlue},
    };
    s.ComOk(env.dev_gpu, kSetStreamSource, [&lot] { return std::vector<uint32_t>{0u, lot.vb, 0u, 20u}; });
    s.ComOk(env.dev_gpu, kBeginScene, {});
    s.ComOk(env.dev_gpu, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    for (const Step& st : steps) {
        LockWrite(s, env, lot.vb, st.off, 80, st.flags, [&env, st](uint32_t p) {
            TVtx v[4];
            QuadVerts(v, st.x, st.y, st.rgb);
            env.e.WriteGuestBytes(p, v, sizeof(v));
        });
        const uint32_t start = st.start;
        s.ComOk(env.dev_gpu, kDrawPrimitive, [start] { return std::vector<uint32_t>{5u, start, 2u}; });
    }
    s.ComOk(env.dev_gpu, kEndScene, {});
    ReadBack(s, env, lot);
    s.Host([&lot] {
        for (const Step& st : steps) ExpectPx(lot, "lock_discard_nooverwrite draw", static_cast<uint32_t>(st.x) + 15u, 25u, st.rgb);
        ExpectPx(lot, "lock_discard_nooverwrite gap", 235, 25, 0u);
        std::cout << "[test_d3d9_bridge] lock_discard_nooverwrite: DISCARD / NOOVERWRITE in one frame keep every recorded draw on Metal OK.\n";
    });
    s.ComOk(env.dev_gpu, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
}

// lock_managed (N-04, N-05): MANAGED buffers (pool 1, SOFTWAREPROCESSING, as Sims 2 creates them)
// keep their contents through DISCARD, and a Lock never shows bytes of another resource or bytes
// the game wrote where it must not, although the staging block is kept between locks.
void LockManagedFrame(Script& s, Env& env, Lot4& lot) {
    struct Ids { uint32_t a = 0, b = 0; };
    auto ids = std::make_shared<Ids>();
    for (uint32_t* dst : {&ids->a, &ids->b}) {
        s.ComOk(env.dev_gpu, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{240u, 0x10u, 0x44u, 1u, env.out, 0u}; });
        s.Host([&env, ids, dst] { *dst = env.U32(env.out); assert(*dst); });
    }
    auto fill = [&env](uint32_t p, uint32_t n, uint8_t v) {
        const std::vector<uint8_t> d(n, v);
        env.e.WriteGuestBytes(p, d.data(), d.size());
    };
    // Lock(off, size, flags): the n bytes there are all `want`.
    auto expect = [&s, &env, ids](uint32_t off, uint32_t n, uint32_t flags, std::function<uint8_t(uint32_t)> want, const char* what) {
        s.ComOk(ids->a, kBufLock, [&env, off, n, flags] { return std::vector<uint32_t>{off, n, env.out, flags}; });
        s.Host([&env, off, n, want, what] {
            std::vector<uint8_t> d(n);
            env.e.ReadGuestBytes(env.U32(env.out), d.data(), n);
            for (uint32_t i = 0; i < n; ++i) {
                if (d[i] != want(off + i)) std::cerr << "[test_d3d9_bridge] lock_managed " << what << ": byte " << off + i << " = " << int(d[i]) << "\n";
                assert(d[i] == want(off + i));
            }
        });
        s.ComOk(ids->a, kBufUnlock, {});
    };
    auto all = [](uint8_t v) { return [v](uint32_t) { return v; }; };

    LockWrite(s, env, ids->b, 0, 0, 0, [fill](uint32_t p) { fill(p, 240u, 0xEE); }); // junk in the free block
    expect(0, 240, kLockDiscard, all(0), "DISCARD of a buffer never written");
    LockWrite(s, env, ids->a, 0, 0, 0, [fill](uint32_t p) { fill(p, 240u, 0x11); });
    LockWrite(s, env, ids->b, 0, 0, 0, [fill](uint32_t p) { fill(p, 240u, 0xEE); });
    expect(0, 240, kLockDiscard, all(0x11), "DISCARD keeps the contents");
    expect(80, 80, kLockDiscard, all(0x11), "partial DISCARD keeps the contents");
    // Written through a partial lock: the rest of the buffer stays.
    LockWrite(s, env, ids->a, 80, 80, kLockDiscard, [fill](uint32_t p) { fill(p, 40u, 0x22); });
    auto two = [](uint32_t i) { return static_cast<uint8_t>(i >= 80u && i < 120u ? 0x22 : 0x11); };
    expect(0, 240, 0, two, "after a partial DISCARD write");
    LockWrite(s, env, ids->a, 120, 20, kLockNoOverwrite, [fill](uint32_t p) { fill(p, 20u, 0x33); });
    auto three = [two](uint32_t i) { return i >= 120u && i < 140u ? uint8_t{0x33} : two(i); };
    expect(0, 240, kLockNoOverwrite | kLockDiscard, three, "NOOVERWRITE append (DISCARD with it is ignored)");
    // READONLY scribbles and writes outside the range never reach the buffer, now or later.
    LockWrite(s, env, ids->a, 0, 0, kLockReadOnly, [fill](uint32_t p) { fill(p, 240u, 0x99); });
    expect(0, 240, 0, three, "after a READONLY scribble");
    LockWrite(s, env, ids->a, 120, 20, 0, [fill](uint32_t p) { fill(p - 120u, 120u, 0x88); fill(p + 20u, 100u, 0x88); });
    expect(60, 30, 0, three, "after writes outside the range");
    expect(0, 240, kLockReadOnly, three, "after writes outside the range, READONLY");
    // Nested locks: the gap between both ranges is the buffer's, and READONLY + plain writes back.
    s.ComOk(ids->a, kBufLock, [&env] { return std::vector<uint32_t>{0u, 20u, env.out, kLockReadOnly}; });
    s.ComOk(ids->a, kBufLock, [&env] { return std::vector<uint32_t>{200u, 20u, env.out, 0u}; });
    s.Host([&env, fill] { fill(env.U32(env.out), 20u, 0x44); });
    s.ComOk(ids->a, kBufUnlock, {});
    auto four = [three](uint32_t i) { return i >= 200u && i < 220u ? uint8_t{0x44} : three(i); };
    expect(0, 240, 0, four, "after nested locks");
    // A released buffer gives its block back; the next one of that size does not see its bytes.
    s.Com(ids->a, 2u, {});
    s.ComOk(env.dev_gpu, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{240u, 0x10u, 0x44u, 1u, env.out, 0u}; });
    s.Host([&env, ids] { ids->a = env.U32(env.out); assert(ids->a); });
    expect(0, 240, 0, all(0), "new buffer in a reused block");

    // On Metal: three quads, then whole-buffer rewrites and a partial DISCARD, each with draws
    // recorded before it. Every draw keeps its vertices; untouched quads stay.
    auto quads = [&env](float y, uint32_t rgb) {
        return [&env, y, rgb](uint32_t p) {
            TVtx v[12];
            for (int q = 0; q < 3; ++q) QuadVerts(&v[q * 4], 10.0f + 40.0f * q, y, rgb);
            env.e.WriteGuestBytes(p, v, sizeof(v));
        };
    };
    s.ComOk(env.dev_gpu, kSetStreamSource, [ids] { return std::vector<uint32_t>{0u, ids->a, 0u, 20u}; });
    s.ComOk(env.dev_gpu, kBeginScene, {});
    s.ComOk(env.dev_gpu, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    auto draw3 = [&s, &env] {
        for (uint32_t q = 0; q < 3; ++q) s.ComOk(env.dev_gpu, kDrawPrimitive, [q] { return std::vector<uint32_t>{5u, q * 4u, 2u}; });
    };
    LockWrite(s, env, ids->a, 0, 0, 0, quads(10.0f, kRed));
    draw3();
    LockWrite(s, env, ids->a, 0, 0, 0, quads(60.0f, kGreen));
    draw3();
    LockWrite(s, env, ids->a, 80, 80, kLockDiscard, [&env](uint32_t p) {
        TVtx v[4];
        QuadVerts(v, 50.0f, 110.0f, kBlue);
        env.e.WriteGuestBytes(p, v, sizeof(v));
    });
    draw3();
    s.ComOk(env.dev_gpu, kEndScene, {});
    ReadBack(s, env, lot);
    s.Host([&lot] {
        for (uint32_t x : {25u, 65u, 105u}) {
            ExpectPx(lot, "lock_managed first draws", x, 25, kRed);
            ExpectPx(lot, "lock_managed whole rewrite", x, 75, kGreen);
        }
        ExpectPx(lot, "lock_managed partial DISCARD", 65, 125, kBlue);
        ExpectPx(lot, "lock_managed outside the DISCARD", 25, 125, 0u);
        std::cout << "[test_d3d9_bridge] lock_managed: MANAGED DISCARD keeps contents, no stale staging bytes OK.\n";
    });
}

// ---- Lote 5A through the guest vtables on Metal: fixed-function lighting (SetMaterial,
// SetLight, LightEnable, D3DRS_AMBIENT) on XYZ | NORMAL triangles, and a D3DPT_POINTLIST with
// POINTSPRITEENABLE. Identity transforms: positions are clip space.

constexpr uint32_t kSetMaterial = 49, kSetLight = 51, kLightEnable = 53;

struct NVtx { float x, y, z, nx, ny, nz; }; // XYZ | NORMAL (FVF 0x12), stride 24

void LightPointFrame(Script& s, Env& env, Lot4& lot) {
    static uint32_t tri = 0, mat = 0, light = 0, pts = 0;
    s.Host([&env] {
        tri = env.e.GuestAlloc(3u * 3u * 24u);
        mat = env.e.GuestAlloc(68u);
        light = env.e.GuestAlloc(2u * 104u);
        pts = env.e.GuestAlloc(3u * 20u);
        assert(tri && mat && light && pts);
        // Three triangles facing the camera (normal -z): top-left, top-right and bottom-left quarters.
        const NVtx v[9] = {{-1, 1, 0.5f, 0, 0, -1}, {0, 1, 0.5f, 0, 0, -1}, {-1, 0, 0.5f, 0, 0, -1},
                           {0, 1, 0.5f, 0, 0, -1},  {1, 1, 0.5f, 0, 0, -1}, {0, 0, 0.5f, 0, 0, -1},
                           {-1, 0, 0.5f, 0, 0, -1}, {0, 0, 0.5f, 0, 0, -1}, {-1, -1, 0.5f, 0, 0, -1}};
        env.e.WriteGuestBytes(tri, v, sizeof(v));
        // D3DMATERIAL9: Diffuse red, Ambient white, Specular 0, Emissive 0, Power 0.
        const float m[17] = {1, 0, 0, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        env.e.WriteGuestBytes(mat, m, sizeof(m));
        // D3DLIGHT9 #0: DIRECTIONAL white, Direction +z. #1: POINT green at (-0.5, -0.5, -1000), Range 1e5, Att0 1.
        uint8_t l[2][104] = {};
        const uint32_t dir_type = 3u, point_type = 1u;
        const float white[4] = {1, 1, 1, 1}, green[4] = {0, 1, 0, 1}, dir[3] = {0, 0, 1}, pos[3] = {-0.5f, -0.5f, -1000.0f};
        const float range_att[5] = {1e5f, 0.0f, 1.0f, 0.0f, 0.0f}; // Range, Falloff, Att0, Att1, Att2
        std::memcpy(l[0], &dir_type, 4); std::memcpy(l[0] + 4, white, 16); std::memcpy(l[0] + 64, dir, 12);
        std::memcpy(l[1], &point_type, 4); std::memcpy(l[1] + 4, green, 16); std::memcpy(l[1] + 52, pos, 12);
        std::memcpy(l[1] + 76, range_att, sizeof(range_att));
        env.e.WriteGuestBytes(light, l, sizeof(l));
        TVtx p[3] = {{500, 300, 0.5f, 1, 0xFFFFFF00u}, {520, 300, 0.5f, 1, 0xFFFFFF00u}, {540, 300, 0.5f, 1, 0xFFFFFF00u}};
        env.e.WriteGuestBytes(pts, p, sizeof(p));
    });
    s.ComOk(env.dev_gpu, kSetMaterial, [] { return std::vector<uint32_t>{mat}; });
    s.ComOk(env.dev_gpu, kSetLight, [] { return std::vector<uint32_t>{0u, light}; });
    s.ComOk(env.dev_gpu, kSetLight, [] { return std::vector<uint32_t>{1u, light + 104u}; });
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{137u, 1u}; });         // LIGHTING
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{139u, 0xFF202020u}; }); // AMBIENT
    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x12u}; });                    // XYZ | NORMAL
    s.ComOk(env.dev_gpu, kBeginScene, {});
    s.ComOk(env.dev_gpu, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    // Directional light on: red diffuse * N.L 1 + ambient 0x20 -> 0xFF2020.
    s.ComOk(env.dev_gpu, kLightEnable, [] { return std::vector<uint32_t>{0u, 1u}; });
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{4u, 1u, tri, 24u}; });
    // Light off: ambient only -> 0x202020.
    s.ComOk(env.dev_gpu, kLightEnable, [] { return std::vector<uint32_t>{0u, 0u}; });
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{4u, 1u, tri + 72u, 24u}; });
    // Point light (far along -z, attenuation 1): green * red material = 0 in green, so the
    // material goes white for this one -> 0x20 + (0, 1, 0) = 0x20FF20.
    s.Host([&env] { const float m[4] = {1, 1, 1, 1}; env.e.WriteGuestBytes(mat, m, 16); });
    s.ComOk(env.dev_gpu, kSetMaterial, [] { return std::vector<uint32_t>{mat}; });
    s.ComOk(env.dev_gpu, kLightEnable, [] { return std::vector<uint32_t>{1u, 1u}; });
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{4u, 1u, tri + 144u, 24u}; });
    s.ComOk(env.dev_gpu, kLightEnable, [] { return std::vector<uint32_t>{1u, 0u}; });
    // Points: XYZRHW | DIFFUSE, POINTSIZE 6, POINTSPRITEENABLE (no texture: the stage reads white).
    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x44u}; });
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{154u, FloatBits(6.0f)}; }); // POINTSIZE
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{156u, 1u}; });             // POINTSPRITEENABLE
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{1u, 3u, pts, 20u}; });
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{156u, 0u}; });
    s.ComOk(env.dev_gpu, kEndScene, {});
    ReadBack(s, env, lot);
    s.Host([&lot] {
        const auto near = [&lot](const char* what, uint32_t x, uint32_t y, uint32_t rgb) {
            const uint32_t got = lot.At(x, y);
            if (!Near(got, rgb, 2)) std::cerr << "[test_d3d9_bridge] " << what << ": 0x" << std::hex << got << ", expected 0x" << rgb << std::dec << "\n";
            assert(Near(got, rgb, 2));
        };
        near("FFP directional light", 40, 40, 0xFF2020u);
        near("FFP light off (ambient only)", 360, 40, 0x202020u);
        near("FFP point light", 40, 280, 0x20FF20u);
        near("point list point 0", 500, 300, kYellow);
        near("point list point 0 edge", 502, 302, kYellow);
        near("point list point 2", 540, 300, kYellow);
        near("point list gap", 510, 300, 0u);
        std::cout << "[test_d3d9_bridge] light_point: FFP lights + material + POINTLIST / POINTSPRITEENABLE on Metal OK.\n";
    });
    s.ComOk(env.dev_gpu, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
}

// ---- P1 through the guest vtables: D3DRS_FOG* table fog, SetRenderTarget(1, R16F surface)
// with a ps_2_0 writing oC0 + oC1, and real EVENT / OCCLUSION queries (CreateQuery, Issue,
// GetData until S_OK). Every draw must stay on Metal.
constexpr uint32_t kCreateQuery = 118, kQueryIssue = 6, kQueryGetData = 7;

void P1Frame(Script& s, Env& env, Lot4& lot) {
    static uint32_t verts = 0, occl = 0, evt = 0, data = 0, rt1 = 0, ps_tokens = 0, ps = 0;
    static uint32_t got_occl = 0xFFFFFFFFu, got_evt = 0;
    s.Host([&env] {
        verts = env.e.GuestAlloc(3u * 4u * 20u);
        data = env.e.GuestAlloc(16u);
        assert(verts && data);
        // Strip quads (TL, TR, BL, BR), white: A at z 0.25, B at z 0.75, C (MRT) at z 0.5.
        auto quad = [](TVtx* v, float x, float y, float z) {
            v[0] = {x, y, z, 1, 0xFFFFFFFFu}; v[1] = {x + 30, y, z, 1, 0xFFFFFFFFu};
            v[2] = {x, y + 30, z, 1, 0xFFFFFFFFu}; v[3] = {x + 30, y + 30, z, 1, 0xFFFFFFFFu};
        };
        TVtx v[12];
        quad(&v[0], 10, 100, 0.25f);
        quad(&v[4], 50, 100, 0.75f);
        quad(&v[8], 100, 100, 0.5f);
        env.e.WriteGuestBytes(verts, v, sizeof(v));
        using namespace bc;
        const std::vector<uint32_t> tokens = {0xFFFF0200u,
                                              Ins(81, 5), Dst(kConst, 0), FloatBits(0), FloatBits(1), FloatBits(0), FloatBits(1),   // green
                                              Ins(81, 5), Dst(kConst, 1), FloatBits(2.5f), FloatBits(0), FloatBits(0), FloatBits(1),
                                              Ins(1, 2), Dst(kColorOut, 0), Src(kConst, 0),
                                              Ins(1, 2), Dst(kColorOut, 1), Src(kConst, 1),
                                              kEnd};
        ps_tokens = env.e.GuestAlloc(static_cast<uint32_t>(tokens.size() * 4u));
        assert(ps_tokens);
        env.e.WriteGuestBytes(ps_tokens, tokens.data(), tokens.size() * 4u);
    });
    s.ComOk(env.dev_gpu, kCreateQuery, [&env] { return std::vector<uint32_t>{9u, env.out}; }); // OCCLUSION
    s.Host([&env] { occl = env.U32(env.out); assert(occl); });
    s.ComOk(env.dev_gpu, kCreateQuery, [&env] { return std::vector<uint32_t>{8u, env.out}; }); // EVENT
    s.Host([&env] { evt = env.U32(env.out); assert(evt); });
    s.ComOk(env.dev_gpu, kCreateRenderTarget, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtR16F, 0u, 0u, 0u, env.out, 0u}; });
    s.Host([&env] { rt1 = env.U32(env.out); assert(rt1); });
    s.ComOk(env.dev_gpu, kCreatePixelShader, [&env] { return std::vector<uint32_t>{ps_tokens, env.out}; });
    s.Host([&env] { ps = env.U32(env.out); assert(ps); });
    for (const auto& st : {std::pair<uint32_t, uint32_t>{137u, 0u}, {7u, 0u}, {27u, 0u}, {15u, 0u}, {22u, 1u}})
        s.ComOk(env.dev_gpu, kSetRenderState, [st] { return std::vector<uint32_t>{st.first, st.second}; });
    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x44u}; });
    s.ComOk(env.dev_gpu, kBeginScene, {});
    s.ComOk(env.dev_gpu, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    // Table fog LINEAR 0..1, black: XYZRHW with an identity projection -> z fog, f = 1 - z.
    for (const auto& st : {std::pair<uint32_t, uint32_t>{28u, 1u}, {34u, 0xFF000000u}, {35u, 3u}, {36u, FloatBits(0.0f)}, {37u, FloatBits(1.0f)}})
        s.ComOk(env.dev_gpu, kSetRenderState, [st] { return std::vector<uint32_t>{st.first, st.second}; });
    s.ComOk(occl, kQueryIssue, [] { return std::vector<uint32_t>{2u}; }); // D3DISSUE_BEGIN
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, verts, 20u}; });
    s.ComOk(occl, kQueryIssue, [] { return std::vector<uint32_t>{1u}; }); // D3DISSUE_END
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, verts + 80u, 20u}; });
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{28u, 0u}; });
    // MRT: R16F surface as render target 1, ps_2_0 writes green to RT0 and 2.5 to RT1.
    s.ComOk(env.dev_gpu, kSetRenderTarget, [] { return std::vector<uint32_t>{1u, rt1}; });
    s.ComOk(env.dev_gpu, kSetPixelShader, [] { return std::vector<uint32_t>{ps}; });
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, verts + 160u, 20u}; });
    s.ComOk(env.dev_gpu, kSetPixelShader, [] { return std::vector<uint32_t>{0u}; });
    s.ComOk(env.dev_gpu, kSetRenderTarget, [] { return std::vector<uint32_t>{1u, 0u}; });
    s.ComOk(evt, kQueryIssue, [] { return std::vector<uint32_t>{1u}; });
    s.ComOk(env.dev_gpu, kEndScene, {});
    // GetData(D3DGETDATA_FLUSH) until S_OK (S_FALSE while the GPU works).
    for (int i = 0; i < 200; ++i) {
        s.Com(occl, kQueryGetData, [] { return std::vector<uint32_t>{data, 4u, 1u}; }, [&env](uint32_t hr) {
            assert(hr == kOk || hr == 1u);
            if (hr == kOk && got_occl == 0xFFFFFFFFu) got_occl = env.U32(data);
        });
        s.Com(evt, kQueryGetData, [] { return std::vector<uint32_t>{data + 4u, 4u, 1u}; }, [&env](uint32_t hr) {
            assert(hr == kOk || hr == 1u);
            if (hr == kOk) got_evt = env.U32(data + 4u);
        });
        s.Host([] { if (got_occl == 0xFFFFFFFFu || !got_evt) usleep(2000); });
    }
    ReadBack(s, env, lot);
    s.Host([&lot] {
        const auto near = [&lot](const char* what, uint32_t x, uint32_t y, uint32_t rgb) {
            const uint32_t got = lot.At(x, y);
            if (!Near(got, rgb, 2)) std::cerr << "[test_d3d9_bridge] " << what << ": 0x" << std::hex << got << ", expected 0x" << rgb << std::dec << "\n";
            assert(Near(got, rgb, 2));
        };
        near("D3DRS_FOG linear table fog, z 0.25", 25, 115, 0xBFBFBFu);
        near("D3DRS_FOG linear table fog, z 0.75", 65, 115, 0x404040u);
        near("MRT draw, render target 0", 115, 115, kGreen);
        if (got_occl != 900u || got_evt != 1u)
            std::cerr << "[test_d3d9_bridge] guest queries: occlusion " << got_occl << " event " << got_evt << "\n";
        assert(got_occl == 900u); // 30 x 30 pixels
        assert(got_evt == 1u);
        std::cout << "[test_d3d9_bridge] p1_frame: D3DRS_FOG table fog, SetRenderTarget(1, R16F) MRT, OCCLUSION (900) and EVENT queries via the guest vtables on Metal OK.\n";
    });
}

// ---- Lote 12 through the guest vtables on Metal: D3DFILL_WIREFRAME, D3DRS_DEPTHBIAS, six texture
// stages (stage 5 sampling), D3DTSS_TEXTURETRANSFORMFLAGS + D3DTS_TEXTURE0, D3DTSS_TCI_
// CAMERASPACEPOSITION texgen, SetStreamSourceFreq instancing (one DrawIndexedPrimitive, two
// instances) and Set/GetGammaRamp. Every draw must stay on Metal (Present line: cpu=0 fallbacks=0).
constexpr uint32_t kCreateVertexDeclaration = 86, kSetVertexDeclaration = 87, kCreateVertexShader = 91,
                   kSetStreamSourceFreq = 102, kSetGammaRamp = 21, kGetGammaRamp = 22;

struct UvVtx { float x, y, z, rhw; uint32_t color; float u, v; }; // XYZRHW | DIFFUSE | TEX1 (0x144), stride 28
struct GenVtx { float x, y, z; uint32_t color; };                  // XYZ | DIFFUSE (0x42), stride 16

void Lote12Frame(Script& s, Env& env, Lot4& lot) {
    static uint32_t quads = 0, uvq = 0, genq = 0, tex = 0, decl = 0, decl_mem = 0, vs = 0, vs_mem = 0, vb0 = 0, vb1 = 0, ib = 0,
                    mtx = 0, ramp = 0, ibq = 0, twq = 0, decl2 = 0, decl2_mem = 0, bumpq = 0, bumptex = 0;
    constexpr uint32_t kMagenta = 0xFF00FFu;
    s.Host([&env] {
        quads = env.e.GuestAlloc(6u * 4u * 20u);
        ibq = env.e.GuestAlloc(2u * 4u * 24u);
        bumpq = env.e.GuestAlloc(4u * 28u);
        twq = env.e.GuestAlloc(4u * 28u);
        decl2_mem = env.e.GuestAlloc(4u * 8u);
        uvq = env.e.GuestAlloc(2u * 4u * 28u);
        genq = env.e.GuestAlloc(4u * 16u);
        decl_mem = env.e.GuestAlloc(4u * 8u);
        mtx = env.e.GuestAlloc(64u);
        ramp = env.e.GuestAlloc(2u * 3u * 256u * 2u);
        assert(quads && uvq && genq && decl_mem && mtx && ramp);
        // Strip quads (TL, TR, BL, BR), z 0.5: wireframe, depth-bias pairs.
        auto quad = [](TVtx* v, float x, float y, uint32_t c) {
            v[0] = {x, y, 0.5f, 1, c}; v[1] = {x + 30, y, 0.5f, 1, c}; v[2] = {x, y + 30, 0.5f, 1, c}; v[3] = {x + 30, y + 30, 0.5f, 1, c};
        };
        TVtx v[24];
        quad(&v[20], 260, 200, 0xFFFFFF00u); // D3DFILL_POINT, yellow: only the four corners
        quad(&v[0], 10, 200, 0xFFFFFF00u);   // wireframe, yellow
        quad(&v[4], 60, 200, 0xFFFF0000u);   // red, then green at the same z (LESS: hidden)
        quad(&v[8], 60, 200, 0xFF00FF00u);
        quad(&v[12], 100, 200, 0xFFFF0000u); // red, then blue at the same z with DEPTHBIAS -0.0005 (passes)
        quad(&v[16], 100, 200, 0xFF0000FFu);
        env.e.WriteGuestBytes(quads, v, sizeof(v));
        // Textured strip quads, u 0..1 across: stage 5 at x 150, texture transform at x 200.
        UvVtx t[8];
        for (int q = 0; q < 2; ++q) {
            const float x = 150.0f + 50.0f * q;
            t[q * 4 + 0] = {x, 200, 0.5f, 1, 0xFFFFFFFFu, 0, 0}; t[q * 4 + 1] = {x + 30, 200, 0.5f, 1, 0xFFFFFFFFu, 1, 0};
            t[q * 4 + 2] = {x, 230, 0.5f, 1, 0xFFFFFFFFu, 0, 1}; t[q * 4 + 3] = {x + 30, 230, 0.5f, 1, 0xFFFFFFFFu, 1, 1};
        }
        env.e.WriteGuestBytes(uvq, t, sizeof(t));
        // Untransformed quad (identity transforms: clip space) x -0.5..0.5, y -0.6..-0.9 for texgen.
        const GenVtx g[4] = {{-0.5f, -0.6f, 0.5f, 0xFFFFFFFFu}, {0.5f, -0.6f, 0.5f, 0xFFFFFFFFu},
                             {-0.5f, -0.9f, 0.5f, 0xFFFFFFFFu}, {0.5f, -0.9f, 0.5f, 0xFFFFFFFFu}};
        env.e.WriteGuestBytes(genq, g, sizeof(g));
        // D3DVERTEXELEMENT9 {Stream, Offset, Type, Method, Usage, UsageIndex}: stream 0 FLOAT4 POSITION +
        // D3DCOLOR COLOR0, stream 1 FLOAT4 TEXCOORD0 (per-instance offset), D3DDECL_END.
        const uint8_t el[4][8] = {{0, 0, 0, 0, 3, 0, 0, 0}, {0, 0, 16, 0, 4, 0, 10, 0}, {1, 0, 0, 0, 3, 0, 5, 0}, {0xFF, 0, 0, 0, 17, 0, 0, 0}};
        env.e.WriteGuestBytes(decl_mem, el, sizeof(el));
        // Tweening declaration: stream 0 POSITION0 FLOAT3, POSITION1 FLOAT3 (offset 12), COLOR0 D3DCOLOR (24).
        const uint8_t el2[4][8] = {{0, 0, 0, 0, 2, 0, 0, 0}, {0, 0, 12, 0, 2, 0, 0, 1}, {0, 0, 24, 0, 4, 0, 10, 0}, {0xFF, 0, 0, 0, 17, 0, 0, 0}};
        env.e.WriteGuestBytes(decl2_mem, el2, sizeof(el2));
        // Indexed vertex blending: FVF XYZB2 | LASTBETA_UBYTE4 | DIFFUSE (0x1048): x y z, one weight, UBYTE4 index, colour.
        struct IVtx { float x, y, z, w; uint32_t idx, color; };
        const uint32_t cyan = 0xFF00FFFFu;
        const IVtx iv[8] = {{-0.2f, 0.4f, 0.5f, 1.0f, 3u, cyan}, {0.0f, 0.4f, 0.5f, 1.0f, 3u, cyan}, {-0.2f, 0.1f, 0.5f, 1.0f, 3u, cyan}, {0.0f, 0.1f, 0.5f, 1.0f, 3u, cyan},
                            {-0.2f, -0.1f, 0.5f, 1.0f, 9u, cyan}, {0.0f, -0.1f, 0.5f, 1.0f, 9u, cyan}, {-0.2f, -0.3f, 0.5f, 1.0f, 9u, cyan}, {0.0f, -0.3f, 0.5f, 1.0f, 9u, cyan}};
        env.e.WriteGuestBytes(ibq, iv, sizeof(iv));
        // Tweening: POSITION0 at x -0.9..-0.7, POSITION1 at x -0.1..0.1 (y -0.4..-0.55), green.
        struct TwVtx { float p0[3], p1[3]; uint32_t color; };
        const uint32_t grn = 0xFF00FF00u;
        const TwVtx tv[4] = {{{-0.9f, -0.4f, 0.5f}, {-0.1f, -0.4f, 0.5f}, grn}, {{-0.7f, -0.4f, 0.5f}, {0.1f, -0.4f, 0.5f}, grn},
                             {{-0.9f, -0.55f, 0.5f}, {-0.1f, -0.55f, 0.5f}, grn}, {{-0.7f, -0.55f, 0.5f}, {0.1f, -0.55f, 0.5f}, grn}};
        env.e.WriteGuestBytes(twq, tv, sizeof(tv));
        // BUMPENVMAP quad (FVF 0x144, u 0..1 across) at x 330..360, y 200..230.
        UvVtx bq[4] = {{330, 200, 0.5f, 1, 0xFFFFFFFFu, 0, 0}, {360, 200, 0.5f, 1, 0xFFFFFFFFu, 1, 0},
                       {330, 230, 0.5f, 1, 0xFFFFFFFFu, 0, 1}, {360, 230, 0.5f, 1, 0xFFFFFFFFu, 1, 1}};
        env.e.WriteGuestBytes(bumpq, bq, sizeof(bq));
        using namespace bc;
        const std::vector<uint32_t> tokens = {0xFFFE0200u,
                                              Ins(31, 2), 0x80000000u, Dst(kInput, 0),                 // dcl_position v0
                                              Ins(31, 2), 0x80000005u, Dst(kInput, 1),                 // dcl_texcoord v1
                                              Ins(31, 2), 0x8000000Au, Dst(kInput, 2),                 // dcl_color v2
                                              Ins(2, 3), Dst(4, 0), Src(kInput, 0), Src(kInput, 1),    // add oPos, v0, v1
                                              Ins(1, 2), Dst(5, 0), Src(kInput, 2),                    // mov oD0, v2
                                              kEnd};
        vs_mem = env.e.GuestAlloc(static_cast<uint32_t>(tokens.size() * 4u));
        assert(vs_mem);
        env.e.WriteGuestBytes(vs_mem, tokens.data(), tokens.size() * 4u);
        // D3DGAMMARAMP: inverted ramp (red, green, blue).
        uint16_t r[3 * 256];
        for (uint32_t i = 0; i < 3 * 256; ++i) r[i] = static_cast<uint16_t>((255u - (i & 255u)) * 257u);
        env.e.WriteGuestBytes(ramp, r, sizeof(r));
    });
    // 2x2 A8R8G8B8 texture, MANAGED: left column green, right column blue.
    s.ComOk(env.dev_gpu, kCreateTexture, [&env] { return std::vector<uint32_t>{2u, 2u, 1u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
    s.Host([&env] { tex = env.U32(env.out); assert(tex); });
    s.ComOk(tex, kTexLockRect, [&env] { return std::vector<uint32_t>{0u, env.out, 0u, 0u}; });
    s.Host([&env] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        const uint32_t row[2] = {0xFF00FF00u, 0xFF0000FFu};
        env.e.WriteGuestBytes(bits, row, 8);
        env.e.WriteGuestBytes(bits + pitch, row, 8);
    });
    s.ComOk(tex, kTexUnlockRect, [] { return std::vector<uint32_t>{0u}; });
    // 2x2 D3DFMT_V8U8 bump map (real format: signed bytes U, V): left column U = +127, right U = -127.
    s.ComOk(env.dev_gpu, kCreateTexture, [&env] { return std::vector<uint32_t>{2u, 2u, 1u, 0u, 60u, 1u, env.out, 0u}; });
    s.Host([&env] { bumptex = env.U32(env.out); assert(bumptex); });
    s.ComOk(bumptex, kTexLockRect, [&env] { return std::vector<uint32_t>{0u, env.out, 0u, 0u}; });
    s.Host([&env] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        const uint8_t row[4] = {127u, 0u, 0x81u, 0u}; // (U, V) per texel
        env.e.WriteGuestBytes(bits, row, 4);
        env.e.WriteGuestBytes(bits + pitch, row, 4);
    });
    s.ComOk(bumptex, kTexUnlockRect, [] { return std::vector<uint32_t>{0u}; });
    // Instancing resources: VB0 one quad (clip x -1..-0.5, y 0.5..1), VB1 two offsets, IB 6 indices.
    s.ComOk(env.dev_gpu, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{80u, 0x8u, 0u, 0u, env.out, 0u}; });
    s.Host([&env] { vb0 = env.U32(env.out); assert(vb0); });
    s.ComOk(env.dev_gpu, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{32u, 0x8u, 0u, 0u, env.out, 0u}; });
    s.Host([&env] { vb1 = env.U32(env.out); assert(vb1); });
    s.ComOk(env.dev_gpu, kCreateIndexBuffer, [&env] { return std::vector<uint32_t>{12u, 0x8u, 101u, 0u, env.out, 0u}; });
    s.Host([&env] { ib = env.U32(env.out); assert(ib); });
    LockWrite(s, env, vb0, 0, 0, 0, [&env](uint32_t p) {
        struct V { float x, y, z, w; uint32_t c; };
        const V v[4] = {{-1, 1, 0.5f, 1, 0xFFFF00FFu}, {-0.5f, 1, 0.5f, 1, 0xFFFF00FFu}, {-1, 0.5f, 0.5f, 1, 0xFFFF00FFu}, {-0.5f, 0.5f, 0.5f, 1, 0xFFFF00FFu}};
        env.e.WriteGuestBytes(p, v, sizeof(v));
    });
    LockWrite(s, env, vb1, 0, 0, 0, [&env](uint32_t p) {
        const float off[8] = {0, 0, 0, 0, 1.0f, -1.0f, 0, 0}; // instance 1: one quadrant right, one down
        env.e.WriteGuestBytes(p, off, sizeof(off));
    });
    LockWrite(s, env, ib, 0, 0, 0, [&env](uint32_t p) {
        const uint16_t idx[6] = {0, 1, 2, 2, 1, 3};
        env.e.WriteGuestBytes(p, idx, sizeof(idx));
    });
    s.ComOk(env.dev_gpu, kCreateVertexDeclaration, [&env] { return std::vector<uint32_t>{decl_mem, env.out}; });
    s.Host([&env] { decl = env.U32(env.out); assert(decl); });
    s.ComOk(env.dev_gpu, kCreateVertexShader, [&env] { return std::vector<uint32_t>{vs_mem, env.out}; });
    s.Host([&env] { vs = env.U32(env.out); assert(vs); });

    for (const auto& st : {std::pair<uint32_t, uint32_t>{137u, 0u}, {27u, 0u}, {15u, 0u}, {22u, 1u}, {28u, 0u}, {7u, 1u}, {14u, 1u}, {23u, 2u}})
        s.ComOk(env.dev_gpu, kSetRenderState, [st] { return std::vector<uint32_t>{st.first, st.second}; }); // LIGHTING off .. ZFUNC LESS
    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x44u}; });
    s.ComOk(env.dev_gpu, kBeginScene, {});
    s.ComOk(env.dev_gpu, kClear, [] { return std::vector<uint32_t>{0u, 0u, 3u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    // Wireframe: only the edges (and the strip's diagonal) are drawn.
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{8u, 2u}; }); // FILLMODE WIREFRAME
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, quads, 20u}; });
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{8u, 3u}; }); // SOLID
    // Coplanar pairs: without bias the second quad fails LESS; DEPTHBIAS -0.0005 pulls it in front.
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, quads + 80u, 20u}; });
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, quads + 160u, 20u}; });
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, quads + 240u, 20u}; });
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{195u, FloatBits(-0.0005f)}; }); // DEPTHBIAS
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, quads + 320u, 20u}; });
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{195u, 0u}; });
    for (const auto& st : {std::pair<uint32_t, uint32_t>{7u, 0u}, {14u, 0u}})
        s.ComOk(env.dev_gpu, kSetRenderState, [st] { return std::vector<uint32_t>{st.first, st.second}; });
    // Six stages: 0 SELECTARG1 DIFFUSE, 1..4 SELECTARG1 CURRENT, 5 MODULATE TEXTURE x CURRENT with
    // the texture on stage 5 reading texcoord set 0.
    auto tss = [&s, &env](uint32_t stage, uint32_t type, uint32_t value) {
        s.ComOk(env.dev_gpu, kSetTextureStageState, [stage, type, value] { return std::vector<uint32_t>{stage, type, value}; });
    };
    // Samplers 0 and 5: POINT, no mips, WRAP (earlier frames left sampler 0 filtering).
    for (uint32_t smp : {0u, 5u})
        for (const auto& st : {std::pair<uint32_t, uint32_t>{1u, 1u}, {2u, 1u}, {5u, 1u}, {6u, 1u}, {7u, 0u}})
            s.ComOk(env.dev_gpu, kSetSamplerState, [smp, st] { return std::vector<uint32_t>{smp, st.first, st.second}; });
    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x144u}; });
    tss(0, 1, 2); tss(0, 2, 0); tss(0, 4, 2); tss(0, 5, 0);
    for (uint32_t st = 1; st < 5; ++st) { tss(st, 1, 2); tss(st, 2, 1); tss(st, 4, 2); tss(st, 5, 1); }
    tss(5, 1, 4); tss(5, 2, 2); tss(5, 3, 1); tss(5, 4, 2); tss(5, 5, 1); tss(5, 11, 0);
    s.ComOk(env.dev_gpu, kSetTexture, [] { return std::vector<uint32_t>{5u, tex}; });
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, uvq, 28u}; });
    s.ComOk(env.dev_gpu, kSetTexture, [] { return std::vector<uint32_t>{5u, 0u}; });
    for (uint32_t st = 1; st < 6; ++st) { tss(st, 1, 1); tss(st, 4, 1); } // DISABLE
    tss(5, 11, 5);
    // Stage 0 MODULATE TEXTURE x DIFFUSE with D3DTTFF_COUNT2 and D3DTS_TEXTURE0 translating u by 0.5
    // (_31: a 2D set enters the matrix as (u, v, 1, 0)).
    tss(0, 1, 4); tss(0, 2, 2); tss(0, 3, 0); tss(0, 4, 2); tss(0, 5, 2);
    s.ComOk(env.dev_gpu, kSetTexture, [] { return std::vector<uint32_t>{0u, tex}; });
    s.Host([&env] { const float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0.5f, 0, 1, 0, 0, 0, 0, 1}; env.e.WriteGuestBytes(mtx, m, 64); });
    s.ComOk(env.dev_gpu, kSetTransform, [] { return std::vector<uint32_t>{16u, mtx}; }); // D3DTS_TEXTURE0
    tss(0, 24, 2); // TEXTURETRANSFORMFLAGS COUNT2
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, uvq + 112u, 28u}; });
    // Texgen: CAMERASPACEPOSITION (identity transforms: clip x -0.5..0.5) -> u = 0.5 x + 0.5 by
    // the texture matrix (_11 0.5, _41 0.5): left half green, right half blue.
    s.Host([&env] { const float m[16] = {0.5f, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 1, 0, 0.5f, 0.5f, 0, 1}; env.e.WriteGuestBytes(mtx, m, 64); });
    s.ComOk(env.dev_gpu, kSetTransform, [] { return std::vector<uint32_t>{16u, mtx}; });
    tss(0, 11, 0x20000u); // D3DTSS_TCI_CAMERASPACEPOSITION | set 0
    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x42u}; });
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, genq, 16u}; });
    tss(0, 11, 0); tss(0, 24, 0);
    s.ComOk(env.dev_gpu, kSetTexture, [] { return std::vector<uint32_t>{0u, 0u}; });
    tss(0, 1, 4); tss(0, 2, 2); tss(0, 3, 1); tss(0, 4, 2); tss(0, 5, 2); // stage 0 back to the defaults
    // Instancing: stream 0 INDEXEDDATA | 2, stream 1 INSTANCEDATA | 1, vs_2_0 adds the offset.
    s.ComOk(env.dev_gpu, kSetVertexDeclaration, [] { return std::vector<uint32_t>{decl}; });
    s.ComOk(env.dev_gpu, kSetVertexShader, [] { return std::vector<uint32_t>{vs}; });
    s.ComOk(env.dev_gpu, kSetStreamSource, [] { return std::vector<uint32_t>{0u, vb0, 0u, 20u}; });
    s.ComOk(env.dev_gpu, kSetStreamSource, [] { return std::vector<uint32_t>{1u, vb1, 0u, 16u}; });
    s.ComOk(env.dev_gpu, kSetStreamSourceFreq, [] { return std::vector<uint32_t>{0u, 0x40000000u | 2u}; });
    s.ComOk(env.dev_gpu, kSetStreamSourceFreq, [] { return std::vector<uint32_t>{1u, 0x80000000u | 1u}; });
    s.ComOk(env.dev_gpu, kSetIndices, [] { return std::vector<uint32_t>{ib}; });
    s.ComOk(env.dev_gpu, kDrawIndexedPrimitive, [] { return std::vector<uint32_t>{4u, 0u, 0u, 4u, 0u, 2u}; });
    s.ComOk(env.dev_gpu, kSetStreamSourceFreq, [] { return std::vector<uint32_t>{0u, 1u}; });
    s.ComOk(env.dev_gpu, kSetStreamSourceFreq, [] { return std::vector<uint32_t>{1u, 1u}; });
    s.ComOk(env.dev_gpu, kSetVertexShader, [] { return std::vector<uint32_t>{0u}; });
    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x44u}; });
    // D3DFILL_POINT: the strip's four vertices as points (no fallback), then back to SOLID.
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{8u, 1u}; });
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, quads + 400u, 20u}; });
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{8u, 3u}; });
    // D3DRS_INDEXEDVERTEXBLENDENABLE with 1WEIGHTS: the first quad uses WORLDMATRIX(3) (x + 0.8),
    // the second WORLDMATRIX(9), which the game never set (identity: no move).
    s.Host([&env] { const float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0.8f, 0, 0, 1}; env.e.WriteGuestBytes(mtx, m, 64); });
    s.ComOk(env.dev_gpu, kSetTransform, [] { return std::vector<uint32_t>{259u, mtx}; }); // D3DTS_WORLDMATRIX(3)
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{151u, 1u}; });   // VERTEXBLEND 1WEIGHTS
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{167u, 1u}; });   // INDEXEDVERTEXBLENDENABLE
    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x1048u}; });
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, ibq, 24u}; });
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, ibq + 96u, 24u}; });
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{167u, 0u}; });
    // D3DVBF_TWEENING, D3DRS_TWEENFACTOR 0.5: POSITION0 and POSITION1 meet halfway (x -0.5..-0.3).
    s.ComOk(env.dev_gpu, kCreateVertexDeclaration, [&env] { return std::vector<uint32_t>{decl2_mem, env.out}; });
    s.Host([&env] { decl2 = env.U32(env.out); assert(decl2); });
    s.ComOk(env.dev_gpu, kSetVertexDeclaration, [] { return std::vector<uint32_t>{decl2}; });
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{151u, 255u}; });            // VERTEXBLEND TWEENING
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{170u, FloatBits(0.5f)}; }); // TWEENFACTOR
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, twq, 28u}; });
    s.ComOk(env.dev_gpu, kSetRenderState, [] { return std::vector<uint32_t>{151u, 0u}; });
    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x44u}; });
    // D3DTOP_BUMPENVMAP with the V8U8 map: stage 0 reads it (M00 = M11 = 0.5), stage 1 samples
    // `tex` (left green, right blue) with u' = u + 0.5 * U/127: the left half (U +127) shows blue,
    // the right half (U -127) green (WRAP).
    for (const auto& st : {std::pair<uint32_t, uint32_t>{1u, 1u}, {2u, 1u}, {5u, 1u}, {6u, 1u}, {7u, 0u}})
        s.ComOk(env.dev_gpu, kSetSamplerState, [st] { return std::vector<uint32_t>{1u, st.first, st.second}; });
    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x144u}; });
    tss(0, 1, 22); tss(0, 2, 2); tss(0, 3, 1); tss(0, 4, 3); // BUMPENVMAP, alpha SELECTARG2 (CURRENT)
    tss(0, 7, FloatBits(0.5f)); tss(0, 8, 0); tss(0, 9, 0); tss(0, 10, FloatBits(0.5f));
    tss(1, 1, 2); tss(1, 2, 2); tss(1, 4, 3); tss(1, 11, 0); // SELECTARG1 TEXTURE, texcoord set 0
    s.ComOk(env.dev_gpu, kSetTexture, [] { return std::vector<uint32_t>{0u, bumptex}; });
    s.ComOk(env.dev_gpu, kSetTexture, [] { return std::vector<uint32_t>{1u, tex}; });
    s.ComOk(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, bumpq, 28u}; });
    s.ComOk(env.dev_gpu, kSetTexture, [] { return std::vector<uint32_t>{0u, 0u}; });
    s.ComOk(env.dev_gpu, kSetTexture, [] { return std::vector<uint32_t>{1u, 0u}; });
    tss(1, 1, 1); tss(1, 4, 1); tss(1, 11, 1);
    tss(0, 1, 4); tss(0, 2, 2); tss(0, 3, 1); tss(0, 4, 2); tss(0, 5, 2); // stage 0 back to the defaults
    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x44u}; });
    s.ComOk(env.dev_gpu, kEndScene, {});
    ReadBack(s, env, lot);
    s.Host([&lot] {
        const auto near = [&lot](const char* what, uint32_t x, uint32_t y, uint32_t rgb) {
            const uint32_t got = lot.At(x, y);
            if (!Near(got, rgb, 2)) std::cerr << "[test_d3d9_bridge] " << what << " (" << x << "," << y << "): 0x" << std::hex << got << ", expected 0x" << rgb << std::dec << "\n";
            assert(Near(got, rgb, 2));
        };
        // Wireframe: the top edge row is lit, the interior off the diagonal stays black.
        bool edge = false;
        for (uint32_t y = 199; y <= 201; ++y) edge |= lot.At(25, y) == kYellow;
        if (!edge) std::cerr << "[test_d3d9_bridge] wireframe top edge not drawn: 0x" << std::hex << lot.At(25, 200) << std::dec << "\n";
        assert(edge);
        near("wireframe interior", 15, 205, 0u);
        near("wireframe interior", 35, 225, 0u);
        near("coplanar quad without bias (LESS keeps the first)", 75, 215, kRed);
        near("coplanar quad with DEPTHBIAS -0.0005", 115, 215, kBlue);
        near("stage 5 texture, left texel", 155, 215, kGreen);
        near("stage 5 texture, right texel", 175, 215, kBlue);
        near("D3DTS_TEXTURE0 u + 0.5, left", 205, 215, kBlue);
        near("D3DTS_TEXTURE0 u + 0.5, right (wrapped)", 225, 215, kGreen);
        near("CAMERASPACEPOSITION texgen, left half", 240, 420, kGreen);
        near("CAMERASPACEPOSITION texgen, right half", 400, 420, kBlue);
        near("instance 0 (top-left quadrant)", 80, 60, kMagenta);
        near("instance 1 (offset +1, -1)", 400, 300, kMagenta);
        near("no instance there", 400, 60, 0u);
        near("no instance there", 80, 300, 0u);
        // D3DFILL_POINT: the four corners only (default point size 1); no edge, no interior.
        near("D3DFILL_POINT corner", 260, 200, kYellow);
        near("D3DFILL_POINT corner", 290, 230, kYellow);
        near("D3DFILL_POINT edge midpoint", 275, 200, 0u);
        near("D3DFILL_POINT interior", 275, 215, 0u);
        near("indexed blend WORLDMATRIX(3) moved the quad", 544, 180, 0x00FFFFu);
        near("indexed blend: not at the unmoved place", 288, 180, 0u);
        near("indexed blend: unset WORLDMATRIX(9) = identity", 288, 288, 0x00FFFFu);
        near("BUMPENVMAP V8U8: left half (U +127) reads the right texel", 338, 215, kBlue);
        near("BUMPENVMAP V8U8: right half (U -127) reads the left texel", 352, 215, kGreen);
        near("tweening halfway", 192, 350, kGreen);
        near("tweening: not at POSITION0", 64, 350, 0u);
        near("tweening: not at POSITION1", 300, 350, 0u);
        std::cout << "[test_d3d9_bridge] lote12_frame: WIREFRAME, DEPTHBIAS, stage 5, TEXTURETRANSFORM, texgen, "
                     "2-instance DrawIndexedPrimitive, FILL_POINT, indexed vertex blending and tweening on Metal OK.\n";
    });
    // SetGammaRamp reaches the device (GetGammaRamp returns it) and the direct presentation.
    s.ComOk(env.dev_gpu, kSetGammaRamp, [] { return std::vector<uint32_t>{0u, 0u, ramp}; });
    s.ComOk(env.dev_gpu, kGetGammaRamp, [] { return std::vector<uint32_t>{0u, ramp + 1536u}; });
    s.Host([&env] {
        uint16_t got[3 * 256], want[3 * 256];
        env.e.ReadGuestBytes(ramp + 1536u, got, sizeof(got));
        env.e.ReadGuestBytes(ramp, want, sizeof(want));
        assert(std::memcmp(got, want, sizeof(got)) == 0);
    });
    s.ComOk(env.dev_gpu, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
}

// ---- Lote A / SH-01: a shader the translator rejects leaves the draw undrawn, and the log says why
// (instruction, grouped by cause) in the "[x86 D3D9 descartes]" summary at Present.
void DiscardLogFrame(Script& s, Env& env) {
    static StderrCapture cap;
    static uint32_t verts = 0, ps_tokens = 0, ps = 0;
    s.Host([&env] {
        using namespace bc;
        verts = env.e.GuestAlloc(3u * 20u);
        const TVtx v[3] = {{10, 10, 0.5f, 1, 0xFFFFFFFFu}, {60, 10, 0.5f, 1, 0xFFFFFFFFu}, {10, 60, 0.5f, 1, 0xFFFFFFFFu}};
        env.e.WriteGuestBytes(verts, v, sizeof(v));
        // ps_2_0 with texm3x2pad (a ps_1_x-only instruction): "texm3x*pad outside ps_1_1..1_3 @texm3x2pad#0".
        const std::vector<uint32_t> tokens = {0xFFFF0200u, Ins(71, 2), Dst(kTemp, 0), Src(kTemp, 1),
                                              Ins(1, 2), Dst(kColorOut, 0), Src(kConst, 0), kEnd};
        ps_tokens = env.e.GuestAlloc(static_cast<uint32_t>(tokens.size() * 4u));
        env.e.WriteGuestBytes(ps_tokens, tokens.data(), tokens.size() * 4u);
        assert(verts && ps_tokens);
        cap.Begin();
    });
    s.ComOk(env.dev_gpu, kCreatePixelShader, [&env] { return std::vector<uint32_t>{ps_tokens, env.out}; });
    s.Host([&env] { ps = env.U32(env.out); assert(ps); });
    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x44u}; });
    s.ComOk(env.dev_gpu, kSetPixelShader, [] { return std::vector<uint32_t>{ps}; });
    s.ComOk(env.dev_gpu, kBeginScene, {});
    // SH-01 follow-up: a draw whose shader cannot run is not drawn and says so (D3DERR_INVALIDCALL).
    for (int i = 0; i < 2; ++i)
        s.Com(env.dev_gpu, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{4u, 1u, verts, 20u}; },
              [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.ComOk(env.dev_gpu, kEndScene, {});
    s.ComOk(env.dev_gpu, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
    s.ComOk(env.dev_gpu, kSetPixelShader, [] { return std::vector<uint32_t>{0u}; });
    s.Host([] {
        const std::string log = cap.End();
        const bool ok = log.find("[x86 D3D9 descartes]") != std::string::npos &&
                        log.find("untranslated shaders 1 of ") != std::string::npos &&
                        log.find("ps_2_0: texm3x*pad outside ps_1_1..1_3: shaders=1 draws=2") != std::string::npos &&
                        log.find("ej: texm3x*pad outside ps_1_1..1_3 @texm3x2pad#0") != std::string::npos &&
                        log.find("shader_fail=2") != std::string::npos;
        if (!ok) std::cerr << "[test_d3d9_bridge] discard log:\n" << log;
        assert(ok);
        std::cout << "[test_d3d9_bridge] discarded draws log the shader instruction and a per-cause summary OK.\n";
    });
}

// ---- Lote C / SH-01 + DEV-07: The Sims 2's shader validation (Sims2EP9.exe 0x6b730a and
// 0x6b8506): ValidateDevice, then a one-triangle DrawPrimitive(TRIANGLELIST, 0, 1) and
// DrawIndexedPrimitive(TRIANGLELIST, 0, 0, 1, 0, 1), or ProcessVertices of one vertex
// (Flags 0x800). A shader we translate passes all of them; one we cannot fails every one, so the
// engine moves to its fallback shader instead of drawing nothing.
void ShaderValidationFrame(Script& s, Env& env) {
    constexpr uint32_t kValidateDevice = 70, kProcessVertices = 85;
    constexpr uint32_t kUnsupportedColorOperation = 0x88760819u, kConflictingRenderState = 0x88760821u;
    constexpr uint32_t kSentinel = 0xDEADBEEFu;
    static uint32_t mem_good_vs = 0, mem_bad_vs = 0, mem_good_ps = 0, mem_bad_ps = 0;
    static uint32_t good_vs = 0, bad_vs = 0, good_ps = 0, bad_ps = 0, vb = 0, ib = 0, dst = 0;
    static StderrCapture cap;
    s.Host([&env] {
        using namespace bc;
        auto put = [&env](const std::vector<uint32_t>& t) {
            const uint32_t m = env.e.GuestAlloc(static_cast<uint32_t>(t.size() * 4u));
            env.e.WriteGuestBytes(m, t.data(), t.size() * 4u);
            assert(m);
            return m;
        };
        // vs_2_0: oPos = v0, oD0 = v1.
        mem_good_vs = put({0xFFFE0200u, Ins(31, 2), 0x80000000u, Dst(kInput, 0), Ins(31, 2), 0x8000000Au, Dst(kInput, 1),
                           Ins(1, 2), Dst(4, 0), Src(kInput, 0), Ins(1, 2), Dst(5, 0), Src(kInput, 1), kEnd});
        // vs_2_0 with dsx (pixel shaders only): the translator rejects it.
        mem_bad_vs = put({0xFFFE0200u, Ins(31, 2), 0x80000000u, Dst(kInput, 0), Ins(91, 2), Dst(kTemp, 0), Src(kInput, 0),
                          Ins(1, 2), Dst(4, 0), Src(kTemp, 0), kEnd});
        // ps_2_0: oC0 = c0.
        mem_good_ps = put({0xFFFF0200u, Ins(1, 2), Dst(kColorOut, 0), Src(kConst, 0), kEnd});
        // ps_2_0 with texm3x2pad (ps_1_x only): rejected.
        mem_bad_ps = put({0xFFFF0200u, Ins(71, 2), Dst(kTemp, 0), Src(kTemp, 1), Ins(1, 2), Dst(kColorOut, 0), Src(kConst, 0), kEnd});
        cap.Begin();
    });
    auto create = [&s, &env](uint32_t slot, const uint32_t& mem, uint32_t& obj) {
        s.ComOk(env.dev_gpu, slot, [&env, &mem] { return std::vector<uint32_t>{mem, env.out}; });
        s.Host([&env, &obj] { obj = env.U32(env.out); assert(obj); });
    };
    create(kCreateVertexShader, mem_good_vs, good_vs);
    create(kCreateVertexShader, mem_bad_vs, bad_vs);
    create(kCreatePixelShader, mem_good_ps, good_ps);
    create(kCreatePixelShader, mem_bad_ps, bad_ps);
    // XYZ | DIFFUSE triangle (0x42, stride 16), 16-bit indices 0, 1, 2, one XYZRHW | DIFFUSE destination.
    s.ComOk(env.dev_gpu, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{3u * 16u, 0x8u, 0x42u, 1u, env.out, 0u}; });
    s.Host([&env] { vb = env.U32(env.out); assert(vb); });
    LockWrite(s, env, vb, 0, 0, 0, [&env](uint32_t p) {
        const GenVtx v[3] = {{-0.5f, -0.5f, 0.5f, 0xFFFFFFFFu}, {0.5f, -0.5f, 0.5f, 0xFFFFFFFFu}, {0.0f, 0.5f, 0.5f, 0xFFFFFFFFu}};
        env.e.WriteGuestBytes(p, v, sizeof(v));
    });
    s.ComOk(env.dev_gpu, kCreateIndexBuffer, [&env] { return std::vector<uint32_t>{6u, 0x8u, 101u, 1u, env.out, 0u}; }); // D3DFMT_INDEX16
    s.Host([&env] { ib = env.U32(env.out); assert(ib); });
    LockWrite(s, env, ib, 0, 0, 0, [&env](uint32_t p) {
        const uint16_t idx[3] = {0, 1, 2};
        env.e.WriteGuestBytes(p, idx, sizeof(idx));
    });
    s.ComOk(env.dev_gpu, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{20u, 0x10u, 0x44u, 2u, env.out, 0u}; }); // SOFTWAREPROCESSING, SYSTEMMEM
    s.Host([&env] { dst = env.U32(env.out); assert(dst); });

    s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x42u}; });
    s.ComOk(env.dev_gpu, kSetStreamSource, [] { return std::vector<uint32_t>{0u, vb, 0u, 16u}; });
    s.ComOk(env.dev_gpu, kSetIndices, [] { return std::vector<uint32_t>{ib}; });
    s.ComOk(env.dev_gpu, kBeginScene, {});
    // One validation as the engine runs it: `want` from ValidateDevice and the two test draws.
    auto validate = [&s, &env](const uint32_t& vs, const uint32_t& ps, uint32_t want, const char* what) {
        s.ComOk(env.dev_gpu, kSetVertexShader, [&vs] { return std::vector<uint32_t>{vs}; });
        s.ComOk(env.dev_gpu, kSetPixelShader, [&ps] { return std::vector<uint32_t>{ps}; });
        s.Host([&env] { env.e.WriteGuestU32(env.out, kSentinel); });
        s.Com(env.dev_gpu, kValidateDevice, [&env] { return std::vector<uint32_t>{env.out}; }, [&env, want, what](uint32_t hr) {
            const uint32_t passes = env.U32(env.out);
            if (hr != want) std::cerr << "[test_d3d9_bridge] ValidateDevice " << what << ": hr=0x" << std::hex << hr << ", expected 0x" << want << std::dec << "\n";
            assert(hr == want);
            assert(passes == (want == kOk ? 1u : kSentinel)); // pNumPasses written only on success
        });
        const uint32_t draw_hr = want == kOk ? kOk : kInvalidCall;
        s.Com(env.dev_gpu, kDrawPrimitive, [] { return std::vector<uint32_t>{4u, 0u, 1u}; }, [draw_hr, what](uint32_t hr) {
            if (hr != draw_hr) std::cerr << "[test_d3d9_bridge] test DrawPrimitive " << what << ": hr=0x" << std::hex << hr << std::dec << "\n";
            assert(hr == draw_hr);
        });
        s.Com(env.dev_gpu, kDrawIndexedPrimitive, [] { return std::vector<uint32_t>{4u, 0u, 0u, 1u, 0u, 1u}; }, [draw_hr, what](uint32_t hr) {
            if (hr != draw_hr) std::cerr << "[test_d3d9_bridge] test DrawIndexedPrimitive " << what << ": hr=0x" << std::hex << hr << std::dec << "\n";
            assert(hr == draw_hr);
        });
    };
    validate(good_vs, good_ps, kOk, "vs_2_0 + ps_2_0 translatable");
    validate(good_vs, bad_ps, kUnsupportedColorOperation, "pixel shader not translatable");
    validate(bad_vs, good_ps, kConflictingRenderState, "vertex shader not translatable");
    validate(bad_vs, bad_ps, kConflictingRenderState, "both not translatable (the vertex shader is reported)");
    // No shaders bound (fixed function): the device validates as before.
    s.ComOk(env.dev_gpu, kSetVertexShader, [] { return std::vector<uint32_t>{0u}; });
    s.ComOk(env.dev_gpu, kSetPixelShader, [] { return std::vector<uint32_t>{0u}; });
    s.ComOk(env.dev_gpu, kValidateDevice, [&env] { return std::vector<uint32_t>{env.out}; });
    s.ComOk(env.dev_gpu, kEndScene, {});
    // DEV-07: ProcessVertices of one vertex with the vertex shader bound (the CPU interpreter):
    // translatable -> D3D_OK and the vertex lands through the viewport; not translatable ->
    // D3DERR_INVALIDCALL, the same answer as the test draw.
    s.ComOk(env.dev_gpu, kSetVertexShader, [] { return std::vector<uint32_t>{good_vs}; });
    s.ComOk(env.dev_gpu, kProcessVertices, [] { return std::vector<uint32_t>{0u, 0u, 1u, dst, 0u, 0x800u}; });
    s.ComOk(env.dev_gpu, kSetVertexShader, [] { return std::vector<uint32_t>{bad_vs}; });
    s.Com(env.dev_gpu, kProcessVertices, [] { return std::vector<uint32_t>{0u, 0u, 1u, dst, 0u, 0x800u}; },
          [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.ComOk(env.dev_gpu, kSetVertexShader, [] { return std::vector<uint32_t>{0u}; });
    s.ComOk(env.dev_gpu, kSetIndices, [] { return std::vector<uint32_t>{0u}; });
    s.ComOk(env.dev_gpu, kSetStreamSource, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
    s.ComOk(env.dev_gpu, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
    s.Host([] {
        const std::string log = cap.End();
        const bool ok = log.find("[x86 D3D9] ValidateDevice: pixel shader not translatable (ps_2_0: texm3x*pad") != std::string::npos &&
                        log.find("[x86 D3D9] ValidateDevice: vertex shader not translatable (vs_2_0: dsx/dsy in a vertex shader") != std::string::npos;
        if (!ok) std::cerr << "[test_d3d9_bridge] shader validation log:\n" << log;
        assert(ok);
        std::cout << "[test_d3d9_bridge] Sims 2 shader validation: ValidateDevice + test draws + ProcessVertices "
                     "OK for a translatable shader, errors for an untranslatable VS / PS.\n";
    });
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
        const uint32_t p[14] = {640u, 480u, kFmtX8R8G8B8, 1u, 0u, 0u, 1u, 0u, 1u, 1u, kFmtD24S8, 0u, 0u, 0u}; // windowed, auto D24S8
        env.e.WriteGuestBytes(env.pp, p, sizeof(p));
        cap.Begin();
    });
    s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, 0x20u, env.pp, env.out}; });
    s.Host([&env] { env.dev_gpu = env.U32(env.out); assert(env.dev_gpu != 0); });
    s.ComOk(env.dev_gpu, kCreateDepthStencilSurface, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtD24S8, 0u, 0u, 0u, env.out, 0u}; });
    s.Host([&env] { env.ds = env.U32(env.out); assert(env.ds != 0); });
    StencilFrame(s, env, env.dev_gpu);
    MipCubeFrame(s, env, env.dev_gpu);
    static Lot4 lot;
    Lot4Setup(s, env, lot);
    LockRangeFrame(s, env, lot);
    LockDiscardFrame(s, env, lot);
    LockManagedFrame(s, env, lot);
    LightPointFrame(s, env, lot);
    P1Frame(s, env, lot);
    Lote12Frame(s, env, lot);
    s.Host([&cap, &gpu_log] { gpu_log = cap.End(); });
    DiscardLogFrame(s, env);
    ShaderValidationFrame(s, env);
    s.Host([] { setenv("MACKY_USE_SOFTRASTER", "1", 1); });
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

// ---- P0.4 on the backend: what each sampler really reads (one colour per level / face / slice).

// Full 8x8 target drawn by a ps_2_0 `texld r0, c0, s0` (FF pretransformed vertices); returns
// the centre pixel. `type`: D3DSAMPLER_TEXTURE_TYPE of s0.
uint32_t SampleWithPs(macky::MetalBackend& gpu, uint32_t type, uint64_t tex, const macky::GpuSamplerState& st, const float c0[4]) {
    using namespace bc;
    const std::vector<uint32_t> ps = {0xFFFF0200u,
                                      Ins(31, 2), SamplerType(type), Dst(kSampler, 0),            // dcl_<type> s0
                                      Ins(1, 2), Dst(kTemp, 1), Src(kConst, 0),                   // mov r1, c0
                                      Ins(66, 3), Dst(kTemp, 0), Src(kTemp, 1), Src(kSampler, 0), // texld r0, r1, s0
                                      Ins(1, 2), Dst(kColorOut, 0), Src(kTemp, 0),                // mov oC0, r0
                                      kEnd};
    macky::GpuShaderInfo info;
    const uint64_t psh = gpu.CreateShader(ps.data(), ps.size(), &info);
    assert(psh && info.pixel && info.sampler_mask == 1u);
    assert(info.sampler_cube_mask == (type == 3 ? 1u : 0u) && info.sampler_volume_mask == (type == 4 ? 1u : 0u));
    constexpr uint32_t W = 8, H = 8;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    std::vector<float> consts(224 * 4, 0.0f);
    std::memcpy(consts.data(), c0, 16);
    const int32_t ints[16][4] = {};
    const uint32_t bools[16] = {};
    const BVtx v[6] = {{0, 0, 0.5f, 1, 0}, {W, 0, 0.5f, 1, 0}, {0, H, 0.5f, 1, 0}, {W, 0, 0.5f, 1, 0}, {W, H, 0.5f, 1, 0}, {0, H, 0.5f, 1, 0}};
    macky::GpuDrawDesc g;
    g.target = rt;
    g.pretransformed = true;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
    g.streams[0].data = v;
    g.streams[0].size = sizeof(v);
    g.streams[0].stride = sizeof(BVtx);
    g.count = 6;
    g.cull = 1;
    g.viewport[2] = W; g.viewport[3] = H; g.viewport[5] = 1.0f;
    g.pixel_shader = psh;
    static_cast<macky::GpuSamplerState&>(g.samplers[0]) = st;
    g.samplers[0].texture = tex;
    g.ps_float = consts.data(); g.ps_int = &ints[0][0]; g.ps_bool = bools;
    const bool ok = gpu.Draw(g);
    assert(ok);
    std::vector<uint32_t> px(W * H);
    const bool read = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(read);
    gpu.DestroyRenderTarget(rt);
    return px[4 * W + 4];
}

void ExpectSample(const char* what, uint32_t got, uint32_t want, uint32_t tol = 1) {
    if (!Near(got, want, tol)) std::cerr << "[test_d3d9_bridge] " << what << ": 0x" << std::hex << got << ", expected 0x" << want << std::dec << "\n";
    assert(Near(got, want, tol));
}

// ---- Lote 12 on the backend: D3DRS_VERTEXBLEND (BLENDWEIGHT, WORLD + WORLD1), SRGBWRITEENABLE
// (FFP), wireframe without a fallback, and the gamma LUT in the direct presentation.
void TestBackendLote12(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 32, H = 32;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    assert(rt);
    std::vector<uint32_t> px(W * H);
    // Vertex blending: left-half quad (clip x -1..0), weight 0.25 on WORLD (identity), 0.75 on
    // WORLD1 (x + 1): x moves by 0.75 -> clip -0.25..0.75 = pixels 12..28.
    struct BwVtx { float x, y, z, w0; };
    const BwVtx v[6] = {{-1, 1, 0.5f, 0.25f}, {0, 1, 0.5f, 0.25f}, {-1, -1, 0.5f, 0.25f},
                        {0, 1, 0.5f, 0.25f}, {0, -1, 0.5f, 0.25f}, {-1, -1, 0.5f, 0.25f}};
    macky::GpuDrawDesc g;
    g.target = rt;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float3, 0, 0};
    g.attrs[macky::kGpuAttrBlendWeight] = {macky::GpuVertexFormat::Float1, 0, 12};
    g.streams[0].data = v;
    g.streams[0].size = sizeof(v);
    g.streams[0].stride = sizeof(BwVtx);
    g.count = 6;
    g.cull = 1;
    for (int i = 0; i < 16; i += 5) g.wvp[i] = g.world[i] = g.view[i] = g.proj[i] = g.world_blend[0][i] = 1.0f;
    g.world_blend[0][12] = 1.0f; // WORLD1: translate x + 1 (row-major _41)
    g.vertex_blend = 1;          // D3DVBF_1WEIGHTS: 2 matrices
    g.viewport[2] = W; g.viewport[3] = H; g.viewport[5] = 1;
    g.default_diffuse = 0xFFFFFFFFu;
    g.stage_count = 1;
    g.stages[0].color_op = 2; g.stages[0].color_arg1 = 0; g.stages[0].alpha_op = 2; g.stages[0].alpha_arg1 = 0; // DIFFUSE
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    bool ok = gpu.Draw(g);
    assert(ok);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    if (px[16 * W + 8] != 0xFF000000u || px[16 * W + 20] != 0xFFFFFFFFu || px[16 * W + 30] != 0xFF000000u)
        std::cerr << "[test_d3d9_bridge] vertex blend: 0x" << std::hex << px[16 * W + 8] << " 0x" << px[16 * W + 20] << " 0x" << px[16 * W + 30] << std::dec << "\n";
    assert(px[16 * W + 8] == 0xFF000000u && px[16 * W + 20] == 0xFFFFFFFFu && px[16 * W + 30] == 0xFF000000u);

    // SRGBWRITEENABLE: linear 0x80 (0.502) is written as sRGB 0.735 (0xBC); off it stays 0x80.
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    ok = DrawQuad(gpu, rt, 0, 0, 0, 16, 32, 0.5f, 0xFF808080u, [](macky::GpuDrawDesc& d) { d.depth_test = false; d.srgb_write = true; });
    assert(ok);
    ok = DrawQuad(gpu, rt, 0, 16, 0, 32, 32, 0.5f, 0xFF808080u, [](macky::GpuDrawDesc& d) { d.depth_test = false; });
    assert(ok);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    ExpectSample("SRGBWRITEENABLE on", px[16 * W + 8], 0xFFBCBCBCu, 1);
    ExpectSample("SRGBWRITEENABLE off", px[16 * W + 24], 0xFF808080u, 0);

    // Wireframe on the backend: the edges only (no fallback in the descriptor).
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    ok = DrawQuad(gpu, rt, 0, 4, 4, 28, 28, 0.5f, 0xFFFFFFFFu, [](macky::GpuDrawDesc& d) { d.depth_test = false; d.wireframe = true; });
    assert(ok);
    // A clear after a wireframe draw in the same pass still fills (fill mode reset).
    const int32_t rect[4] = {0, 0, 2, 2};
    gpu.ClearRenderTarget(rt, 1, 0xFF00FF00u, 1.0f, rect, 1);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    assert(px[4 * W + 16] == 0xFFFFFFFFu); // top edge
    assert(px[8 * W + 20] == 0xFF000000u); // interior, off the diagonal
    assert(px[0] == 0xFF00FF00u && px[1 * W + 1] == 0xFF00FF00u);

    // Gamma ramp through the direct presentation (MTL_DEBUG_LAYER validates the LUT binding).
    struct Size { double w, h; };
    id layer = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(reinterpret_cast<id>(objc_getClass("CAMetalLayer")), sel_registerName("new"));
    assert(layer);
    reinterpret_cast<void (*)(id, SEL, Size)>(objc_msgSend)(layer, sel_registerName("setDrawableSize:"), Size{W, H});
    gpu.SetPresentLayer(layer);
    // The drawable is read back (SetPresentReadback): D3DGAMMARAMP maps every channel through its
    // own 256-entry WORD table (red inverted, green identity, blue constant 0x8080 -> 0x80), the
    // default is the identity.
    gpu.SetPresentReadback(true);
    uint16_t ramp[3 * 256];
    for (uint32_t i = 0; i < 256; ++i) {
        ramp[i] = static_cast<uint16_t>((255u - i) * 257u);
        ramp[256 + i] = static_cast<uint16_t>(i * 257u);
        ramp[512 + i] = 0x8080u;
    }
    gpu.ClearRenderTarget(rt, 1, 0xFF204080u, 1.0f, nullptr, 0);
    std::vector<uint32_t> shown(W * H);
    gpu.SetGammaRamp(ramp);
    bool presented = gpu.PresentRenderTargetToLayer(rt);
    assert(presented);
    ok = gpu.ReadLastPresented(shown.data(), W, H);
    assert(ok);
    ExpectSample("gamma ramp: R inverted, G identity, B constant", shown[5 * W + 5], 0xFFDF4080u, 1);
    ExpectSample("gamma ramp (corner)", shown[(H - 1) * W + W - 1], 0xFFDF4080u, 1);
    gpu.SetGammaRamp(nullptr);
    presented = gpu.PresentRenderTargetToLayer(rt);
    assert(presented);
    ok = gpu.ReadLastPresented(shown.data(), W, H);
    assert(ok);
    ExpectSample("identity gamma", shown[5 * W + 5], 0xFF204080u, 0);
    gpu.SetPresentReadback(false);
    gpu.SetPresentLayer(nullptr);
    reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(layer, sel_registerName("release"));
    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_bridge] lote12_backend: VERTEXBLEND (2 matrices), SRGBWRITEENABLE, wireframe and gamma LUT present on Metal OK.\n";
}

void TestBackendTextures(macky::MetalBackend& gpu) {
    using macky::GpuTextureDesc;
    using macky::GpuTextureType;
    macky::GpuSamplerState point; // POINT / POINT, MIPFILTER NONE, WRAP
    const float centre[4] = {0.5f, 0.5f, 0.5f, 1.0f};

    // 2D, 3 levels (red / green / blue): MIPFILTER NONE reads level 0, MAXMIPLEVEL picks the level.
    GpuTextureDesc d2;
    d2.width = d2.height = 4;
    d2.levels = 3;
    const uint64_t mip = gpu.CreateTexture(d2);
    assert(mip && gpu.TextureLevelCount(mip) == 3);
    const uint32_t level_colors[3] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu};
    for (uint32_t l = 0; l < 3; ++l) {
        const uint32_t n = 4u >> l;
        std::vector<uint32_t> texels(n * n, level_colors[l]);
        gpu.UploadTextureLevel(mip, l, 0, texels.data(), n * 4u);
    }
    ExpectSample("2D MIPFILTER NONE", SampleWithPs(gpu, 2, mip, point, centre), 0xFFFF0000u);
    macky::GpuSamplerState lod = point;
    lod.mip_filter = 1;
    lod.max_mip_level = 2;
    ExpectSample("2D MAXMIPLEVEL 2", SampleWithPs(gpu, 2, mip, lod, centre), 0xFF0000FFu);
    lod.max_mip_level = 1;
    lod.min_filter = lod.mag_filter = 3; // ANISOTROPIC
    lod.max_anisotropy = 16;
    ExpectSample("2D MAXMIPLEVEL 1, anisotropic 16x", SampleWithPs(gpu, 2, mip, lod, centre), 0xFF00FF00u);
    // Re-upload of level 0 while the draws above may still be pending: the other levels survive.
    std::vector<uint32_t> yellow(16, 0xFFFFFF00u);
    gpu.UploadTexture(mip, yellow.data(), 16);
    ExpectSample("2D level 0 re-upload", SampleWithPs(gpu, 2, mip, point, centre), 0xFFFFFF00u);
    ExpectSample("2D level 1 kept", SampleWithPs(gpu, 2, mip, lod, centre), 0xFF00FF00u);

    // BORDER: outside [0, 1] reads the border colour (opaque white / transparent black).
    macky::GpuSamplerState border = point;
    border.address_u = border.address_v = 4;
    border.border_color = 0xFFFFFFFFu;
    const float outside[4] = {1.5f, 0.5f, 0.0f, 1.0f};
    ExpectSample("BORDER white", SampleWithPs(gpu, 2, mip, border, outside), 0xFFFFFFFFu);
    border.border_color = 0x00000000u;
    ExpectSample("BORDER transparent black", SampleWithPs(gpu, 2, mip, border, outside), 0x00000000u);

    // SRGBTEXTURE: 0x80 stored in sRGB reads back linear (~0x37).
    const uint64_t grey = gpu.CreateTexture(1, 1, macky::GpuTextureFormat::BGRA8);
    const uint32_t g80 = 0xFF808080u;
    gpu.UploadTexture(grey, &g80, 4);
    macky::GpuSamplerState srgb = point;
    srgb.srgb = 1;
    ExpectSample("SRGBTEXTURE off", SampleWithPs(gpu, 2, grey, point, centre), 0xFF808080u);
    ExpectSample("SRGBTEXTURE on", SampleWithPs(gpu, 2, grey, srgb, centre), 0xFF373737u, 2);

    // Autogen: 4x4 red / blue checkerboard -> the 1x1 level is the average.
    GpuTextureDesc da;
    da.width = da.height = 4;
    da.autogen_mipmaps = true;
    const uint64_t autogen = gpu.CreateTexture(da);
    assert(autogen && gpu.TextureLevelCount(autogen) == 3);
    std::vector<uint32_t> checker(16);
    for (uint32_t i = 0; i < 16; ++i) checker[i] = ((i ^ (i >> 2)) & 1u) ? 0xFFFF0000u : 0xFF0000FFu;
    gpu.UploadTexture(autogen, checker.data(), 16);
    gpu.GenerateMipmaps(autogen);
    macky::GpuSamplerState last = point;
    last.mip_filter = 1;
    last.max_mip_level = 2;
    ExpectSample("autogen 1x1 level", SampleWithPs(gpu, 2, autogen, last, centre), 0xFF800080u, 2);

    // Cube 2x2, 2 levels: one colour per face (D3DCUBEMAP_FACES order +X -X +Y -Y +Z -Z).
    GpuTextureDesc dc;
    dc.type = GpuTextureType::Cube;
    dc.width = 2;
    dc.levels = 0; // full chain
    const uint64_t cube = gpu.CreateTexture(dc);
    assert(cube && gpu.TextureLevelCount(cube) == 2);
    const uint32_t face_colors[6] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFF00u, 0xFFFF00FFu, 0xFF00FFFFu};
    for (uint32_t f = 0; f < 6; ++f) {
        const uint32_t t4[4] = {face_colors[f], face_colors[f], face_colors[f], face_colors[f]};
        gpu.UploadTextureLevel(cube, 0, f, t4, 8);
        gpu.UploadTextureLevel(cube, 1, f, t4, 4);
    }
    const float dirs[6][4] = {{1, 0, 0, 1}, {-1, 0, 0, 1}, {0, 1, 0, 1}, {0, -1, 0, 1}, {0, 0, 1, 1}, {0, 0, -1, 1}};
    for (uint32_t f = 0; f < 6; ++f) ExpectSample("cube face", SampleWithPs(gpu, 3, cube, point, dirs[f]), face_colors[f]);
    // A 2D texture on a cube sampler (or the reverse) reads white, never another texture type.
    ExpectSample("2D on cube sampler", SampleWithPs(gpu, 3, mip, point, dirs[0]), 0xFFFFFFFFu);
    ExpectSample("cube on 2D sampler", SampleWithPs(gpu, 2, cube, point, centre), 0xFFFFFFFFu);

    // Volume 2x2x2, 1 level: slice 0 red, slice 1 green (slices back to back, slice_pitch 8).
    GpuTextureDesc dv;
    dv.type = GpuTextureType::Volume;
    dv.width = dv.height = dv.depth = 2;
    const uint64_t vol = gpu.CreateTexture(dv);
    assert(vol);
    const uint32_t slices[8] = {0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u, 0xFF00FF00u, 0xFF00FF00u, 0xFF00FF00u, 0xFF00FF00u};
    gpu.UploadTextureLevel(vol, 0, 0, slices, 8, 16);
    const float z0[4] = {0.5f, 0.5f, 0.25f, 1.0f}, z1[4] = {0.5f, 0.5f, 0.75f, 1.0f};
    ExpectSample("volume slice 0", SampleWithPs(gpu, 4, vol, point, z0), 0xFFFF0000u);
    ExpectSample("volume slice 1", SampleWithPs(gpu, 4, vol, point, z1), 0xFF00FF00u);

    for (uint64_t h : {mip, grey, autogen, cube, vol}) gpu.DestroyTexture2D(h);
    std::cout << "[test_d3d9_bridge] mipmaps, autogen, cube, volume, border, sRGB and anisotropic samplers on Metal OK.\n";
}

// ---- Deferred clear and D3DSAMP_MIPMAPLODBIAS on the backend.

// (a) A whole-target Clear with no pass open is kept as a pending load-action clear: the next
// Draw applies it in its own render pass (background exact + triangle exact), and a
// ReadRenderTarget with no Draw in between still sees it (the clear is never lost).
void TestBackendDeferredClear(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 16, H = 16;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    assert(rt);
    std::vector<uint32_t> px(W * H);
    // Something else on the target first, so a lost clear would show.
    gpu.ClearRenderTarget(rt, 1, 0xFFFFFFFFu, 1.0f, nullptr, 0, 0u, 0);
    bool ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok && px[0] == 0xFFFFFFFFu && px[W * H - 1] == 0xFFFFFFFFu);
    // Clear -> ReadRenderTarget (no Draw): the pending clear is resolved before the readback.
    gpu.ClearRenderTarget(rt, 7, 0xFF203040u, 1.0f, nullptr, 0, 0u, 0);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    for (uint32_t i = 0; i < W * H; ++i) {
        if (px[i] != 0xFF203040u) std::cerr << "[test_d3d9_bridge] deferred clear (read): px " << i << " 0x" << std::hex << px[i] << std::dec << "\n";
        assert(px[i] == 0xFF203040u);
    }
    // Clear -> Draw -> Read: one triangle over the top-left half, the rest the clear colour.
    gpu.ClearRenderTarget(rt, 7, 0xFF102030u, 1.0f, nullptr, 0, 0u, 0);
    const BVtx tri[3] = {{0, 0, 0.5f, 1, 0xFFFF0000u}, {W, 0, 0.5f, 1, 0xFFFF0000u}, {0, H, 0.5f, 1, 0xFFFF0000u}};
    macky::GpuDrawDesc g;
    g.target = rt;
    g.pretransformed = true;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
    g.attrs[macky::kGpuAttrColor0] = {macky::GpuVertexFormat::ColorBGRA8, 0, 16};
    g.streams[0].data = tri;
    g.streams[0].size = sizeof(tri);
    g.streams[0].stride = sizeof(BVtx);
    g.stage_count = 1;
    g.stages[0].color_op = 4; g.stages[0].alpha_op = 2; g.stages[0].alpha_arg1 = 0;
    g.count = 3;
    g.cull = 1;
    g.depth_test = true; g.depth_write = true; g.depth_func = 2; // LESS against the cleared 1.0
    ok = gpu.Draw(g);
    assert(ok);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const float cx = x + 0.5f, cy = y + 0.5f; // pixel centre
            if (cx + cy == static_cast<float>(W)) continue; // on the edge: fill rule, not tested
            const uint32_t want = (cx + cy < static_cast<float>(W)) ? 0xFFFF0000u : 0xFF102030u;
            if (px[y * W + x] != want)
                std::cerr << "[test_d3d9_bridge] deferred clear + draw: (" << x << "," << y << ") 0x" << std::hex << px[y * W + x]
                          << ", expected 0x" << want << std::dec << "\n";
            assert(px[y * W + x] == want);
        }
    }
    // A colour-only read of a pending clear is answered without the GPU: the same bytes the GPU
    // gives once a pass applied the clear (odd channels, alpha 1).
    gpu.ClearRenderTarget(rt, 1, 0x017F80FEu, 1.0f, nullptr, 0, 0u, 0);
    std::vector<uint32_t> pending(W * H);
    ok = gpu.ReadRenderTarget(rt, pending.data(), nullptr);
    assert(ok);
    const BVtx off[3] = {{-8, -8, 0.5f, 1, 0xFFFF0000u}, {-4, -8, 0.5f, 1, 0xFFFF0000u}, {-8, -4, 0.5f, 1, 0xFFFF0000u}};
    g.streams[0].data = off; // outside the target: the pass applies the clear and draws nothing
    ok = gpu.Draw(g);
    assert(ok);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok && px == pending && px[0] == 0x017F80FEu);
    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_bridge] deferred_clear: Clear -> Draw as loadAction (background + triangle exact), Clear -> ReadRenderTarget on Metal OK.\n";
}

// (b) D3DSAMP_MIPMAPLODBIAS: an 8x8 texture (levels red / green / blue / white) drawn 1:1 over an
// 8x8 target samples LOD 0; a positive bias moves the selected level (MIPFILTER POINT). The bias
// comes as the DWORD the game passes to SetSamplerState, reinterpreted as float like the bridge.
uint32_t SampleBiased(macky::MetalBackend& gpu, uint64_t tex, uint32_t bias_bits) {
    struct TVtx { float x, y, z, rhw, u, v; };
    constexpr uint32_t W = 8, H = 8;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    assert(rt);
    const TVtx v[6] = {{0, 0, 0.5f, 1, 0, 0}, {W, 0, 0.5f, 1, 1, 0}, {0, H, 0.5f, 1, 0, 1},
                       {W, 0, 0.5f, 1, 1, 0}, {W, H, 0.5f, 1, 1, 1}, {0, H, 0.5f, 1, 0, 1}};
    macky::GpuDrawDesc g;
    g.target = rt;
    g.pretransformed = true;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
    g.attrs[macky::kGpuAttrTex0] = {macky::GpuVertexFormat::Float2, 0, 16};
    g.streams[0].data = v;
    g.streams[0].size = sizeof(v);
    g.streams[0].stride = sizeof(TVtx);
    g.stage_count = 1;
    g.stages[0].color_op = 2; g.stages[0].color_arg1 = 2; // SELECTARG1 TEXTURE
    g.stages[0].alpha_op = 2; g.stages[0].alpha_arg1 = 2;
    g.stages[0].texture = tex;
    g.stages[0].mag_filter = g.stages[0].min_filter = 1; // POINT
    g.stages[0].mip_filter = 1;                          // POINT: nearest level
    std::memcpy(&g.stages[0].lod_bias, &bias_bits, sizeof(float));
    g.count = 6;
    g.cull = 1;
    const bool ok = gpu.Draw(g);
    assert(ok);
    std::vector<uint32_t> px(W * H);
    const bool read = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(read);
    gpu.DestroyRenderTarget(rt);
    return px[3 * W + 3];
}

void TestBackendLodBias(macky::MetalBackend& gpu) {
    macky::GpuTextureDesc d;
    d.width = d.height = 8;
    d.levels = 4;
    const uint64_t tex = gpu.CreateTexture(d);
    assert(tex && gpu.TextureLevelCount(tex) == 4);
    const uint32_t colors[4] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu};
    for (uint32_t l = 0; l < 4; ++l) {
        const uint32_t n = 8u >> l;
        std::vector<uint32_t> texels(n * n, colors[l]);
        gpu.UploadTextureLevel(tex, l, 0, texels.data(), n * 4u);
    }
    const auto bits = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
    ExpectSample("LODBIAS 0 (level 0)", SampleBiased(gpu, tex, 0u), colors[0], 0);
    ExpectSample("LODBIAS +1.0 (level 1)", SampleBiased(gpu, tex, bits(1.0f)), colors[1], 0);
    ExpectSample("LODBIAS +2.0 (level 2)", SampleBiased(gpu, tex, bits(2.0f)), colors[2], 0);
    ExpectSample("LODBIAS +8.0 (last level)", SampleBiased(gpu, tex, bits(8.0f)), colors[3], 0);
    ExpectSample("LODBIAS -1.0 (clamped to level 0)", SampleBiased(gpu, tex, bits(-1.0f)), colors[0], 0);
    gpu.DestroyTexture2D(tex);
    std::cout << "[test_d3d9_bridge] lod_bias: D3DSAMP_MIPMAPLODBIAS 0 / +1 / +2 / +8 / -1 select mip 0 / 1 / 2 / 3 / 0 on Metal OK.\n";
}

// ---- ring_constants_isolation: 16 draws in one command buffer, each with its own VS and PS c0,
// with 1.5 MB transient streams between them so the ring changes 4 MB blocks mid-frame. Every
// quad must come out with its own constants (nothing shared, nothing overwritten).
void TestRingConstantsIsolation(macky::MetalBackend& gpu) {
    using namespace bc;
    constexpr uint32_t kRastOut = 4, kAttrOut = 5, kInput = 1;
    const std::vector<uint32_t> vs = {
        0xFFFE0200u,
        Ins(31, 2), 0x80000000u, Dst(kInput, 0),                // dcl_position v0
        Ins(1, 2), Dst(kRastOut, 0), Src(kInput, 0),            // mov oPos, v0
        Ins(1, 2), Dst(kAttrOut, 0), Src(kConst, 0),            // mov oD0, c0
        kEnd};
    const std::vector<uint32_t> ps = {
        0xFFFF0200u,
        Ins(31, 2), 0x80000000u, Dst(kInput, 0),                // dcl v0
        Ins(5, 3), Dst(kTemp, 0), Src(kInput, 0), Src(kConst, 0), // mul r0, v0, c0
        Ins(1, 2), Dst(kColorOut, 0), Src(kTemp, 0),            // mov oC0, r0
        kEnd};
    const uint64_t vsh = gpu.CreateShader(vs.data(), vs.size());
    const uint64_t psh = gpu.CreateShader(ps.data(), ps.size());
    assert(vsh && psh);
    constexpr uint32_t W = 32, H = 32;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    gpu.ClearRenderTarget(rt, 1, 0xFF404040u, 1.0f, nullptr, 0);
    std::vector<float> vsc(256 * 4, 0.0f), psc(224 * 4, 0.0f); // one bank, rewritten between draws
    const int32_t ints[16][4] = {};
    const uint32_t bools[16] = {};
    std::vector<uint8_t> filler(3u << 19, 0); // 1.5 MB of zero vertices (w = 0: nothing drawn)
    uint32_t want[16];
    auto base = [&](macky::GpuDrawDesc& g) {
        g.target = rt;
        g.vertex_shader = vsh;
        g.pixel_shader = psh;
        g.elements[0] = {macky::GpuVertexFormat::Float4, 0, 0, 0, 0};
        g.element_count = 1;
        g.streams[0].stride = 16;
        g.cull = 1;
        g.viewport[2] = W; g.viewport[3] = H; g.viewport[5] = 1.0f;
        g.vs_float = vsc.data(); g.vs_int = &ints[0][0]; g.vs_bool = bools;
        g.ps_float = psc.data(); g.ps_int = &ints[0][0]; g.ps_bool = bools;
    };
    for (uint32_t i = 0; i < 16; ++i) {
        const float r = (i & 1u) ? 1.0f : 0.0f, gr = (i & 2u) ? 1.0f : 0.0f, b = (i & 4u) ? 1.0f : 0.0f;
        const float pg = (i & 8u) ? 1.0f : 0.5f;
        vsc[0] = r; vsc[1] = gr; vsc[2] = b; vsc[3] = 1.0f;
        psc[0] = 1.0f; psc[1] = pg; psc[2] = 1.0f; psc[3] = 1.0f;
        auto ch = [](float v) { return static_cast<uint32_t>(v * 255.0f + 0.5f); };
        want[i] = 0xFF000000u | (ch(r) << 16) | (ch(gr * pg) << 8) | ch(b);
        // Cell (i % 4, i / 4), 8x8 pixels, in clip space (y up).
        const float x0 = -1.0f + 0.5f * static_cast<float>(i % 4), x1 = x0 + 0.5f;
        const float y0 = 1.0f - 0.5f * static_cast<float>(i / 4), y1 = y0 - 0.5f;
        const float quad[6][4] = {{x0, y0, 0.5f, 1}, {x1, y0, 0.5f, 1}, {x0, y1, 0.5f, 1}, {x1, y0, 0.5f, 1}, {x1, y1, 0.5f, 1}, {x0, y1, 0.5f, 1}};
        macky::GpuDrawDesc g;
        base(g);
        g.streams[0].data = quad;
        g.streams[0].size = sizeof(quad);
        g.count = 6;
        bool ok = gpu.Draw(g);
        assert(ok);
        if (i % 3 == 2) { // push the ring past a block boundary between draws
            macky::GpuDrawDesc f;
            base(f);
            f.streams[0].data = filler.data();
            f.streams[0].size = filler.size();
            f.count = 3;
            ok = gpu.Draw(f);
            assert(ok);
        }
    }
    std::vector<uint32_t> px(W * H);
    const bool read = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(read);
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t x = (i % 4) * 8u + 4u, y = (i / 4) * 8u + 4u;
        char what[64];
        std::snprintf(what, sizeof(what), "ring_constants_isolation draw %u", i);
        ExpectSample(what, px[y * W + x], want[i]);
    }
    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_bridge] ring_constants_isolation: 16 draws with their own VS / PS constants across ring blocks on Metal OK.\n";
}

// ---- present_layer: PresentRenderTargetToLayer draws a target into a real CAMetalLayer drawable
// (layer without a window, made through the Objective-C runtime) without reading it back. The
// drawable is framebuffer-only, so the check is that it presents, in order, and that the target
// is still intact and readable afterwards.
void TestPresentToLayer(macky::MetalBackend& gpu) {
    struct Size { double w, h; }; // CGSize
    id layer = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(reinterpret_cast<id>(objc_getClass("CAMetalLayer")), sel_registerName("new"));
    assert(layer);
    reinterpret_cast<void (*)(id, SEL, Size)>(objc_msgSend)(layer, sel_registerName("setDrawableSize:"), Size{64, 48});
    assert(!gpu.HasPresentLayer());
    gpu.SetPresentLayer(layer);
    assert(gpu.HasPresentLayer());
    const uint64_t rt = gpu.CreateRenderTarget(32, 24); // scaled 2x into the drawable (linear sampler)
    gpu.ClearRenderTarget(rt, 1, 0xFF00FF00u, 1.0f, nullptr, 0);
    for (int frame = 0; frame < 4; ++frame) {
        const bool ok = DrawQuad(gpu, rt, 0, 0, 0, 16, 24, 0.5f, 0xFFFF0000u, [](macky::GpuDrawDesc& g) { g.depth_test = false; });
        assert(ok);
        const bool presented = gpu.PresentRenderTargetToLayer(rt);
        assert(presented);
    }
    assert(!gpu.PresentRenderTargetToLayer(0)); // unknown target
    std::vector<uint32_t> px(32 * 24);
    const bool read = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(read && px[4 * 32 + 4] == 0xFFFF0000u && px[4 * 32 + 28] == 0xFF00FF00u);
    gpu.SetPresentLayer(nullptr);
    assert(!gpu.HasPresentLayer());
    gpu.DestroyRenderTarget(rt);
    reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(layer, sel_registerName("release"));
    std::cout << "[test_d3d9_bridge] present_layer: render target presented to a CAMetalLayer on the GPU, no readback OK.\n";
}

// ---- present_source_rect: SetPresentSourceRect crops the shown area (the host window is smaller than
// the back buffer: no strip of the clear color). The drawable is read back (SetPresentReadback); each size gets its own layer because a
// prefetched drawable keeps the size it was requested with.
void TestPresentSourceRect(macky::MetalBackend& gpu) {
    struct Size { double w, h; };
    constexpr uint32_t kBg = 0xFF404080u, kGreen = 0xFF00FF00u, kRed = 0xFFFF0000u;
    auto present = [&](uint64_t rt, uint32_t dw, uint32_t dh) {
        id layer = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(reinterpret_cast<id>(objc_getClass("CAMetalLayer")), sel_registerName("new"));
        assert(layer);
        reinterpret_cast<void (*)(id, SEL, Size)>(objc_msgSend)(layer, sel_registerName("setDrawableSize:"), Size{double(dw), double(dh)});
        gpu.SetPresentLayer(layer);
        assert(gpu.HasPresentLayer());
        gpu.SetPresentReadback(true);
        const bool presented = gpu.PresentRenderTargetToLayer(rt);
        assert(presented);
        std::vector<uint32_t> px(size_t(dw) * dh);
        const bool ok = gpu.ReadLastPresented(px.data(), dw, dh);
        assert(ok);
        gpu.SetPresentReadback(false);
        gpu.SetPresentLayer(nullptr);
        reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(layer, sel_registerName("release"));
        return px;
    };
    const uint64_t rt = gpu.CreateRenderTarget(64, 48);
    // Back buffer 64x48 of the clear color; the "window" is its 54x38 top-left corner (green) and a
    // red 4x4 marks (10, 10).
    gpu.ClearRenderTarget(rt, 1, kBg, 1.0f, nullptr, 0);
    const int32_t window[4] = {0, 0, 54, 38};
    gpu.ClearRenderTarget(rt, 1, kGreen, 1.0f, window, 1);
    const int32_t mark[4] = {10, 10, 14, 14};
    gpu.ClearRenderTarget(rt, 1, kRed, 1.0f, mark, 1);

    // Without a rectangle: the whole back buffer, 1:1 (as before); the full rectangle is the same.
    std::vector<uint32_t> px = present(rt, 64, 48);
    ExpectSample("whole target, 1:1: window", px[5 * 64 + 5], kGreen, 0);
    ExpectSample("whole target, 1:1: strip right", px[5 * 64 + 60], kBg, 0);
    ExpectSample("whole target, 1:1: strip bottom", px[44 * 64 + 5], kBg, 0);
    gpu.SetPresentSourceRect(0, 0, 64, 48);
    const std::vector<uint32_t> full = present(rt, 64, 48);
    assert(full == px);
    gpu.ClearPresentSourceRect();
    assert(present(rt, 64, 48) == px);

    // Stretched into the shrunken window without a rectangle: the strip leaks into the last column.
    px = present(rt, 54, 38);
    assert(px[37 * 54 + 53] != kGreen);
    // With the rectangle: only the window, 1:1, no strip.
    gpu.SetPresentSourceRect(0, 0, 54, 38);
    px = present(rt, 54, 38);
    for (uint32_t y = 0; y < 38; ++y) {
        for (uint32_t x = 0; x < 54; ++x) {
            const bool in_mark = x >= 10 && x < 14 && y >= 10 && y < 14;
            assert(px[y * 54 + x] == (in_mark ? kRed : kGreen));
        }
    }
    // An offset rectangle: (10, 10, 20, 20) starts at the red mark.
    gpu.SetPresentSourceRect(10, 10, 20, 20);
    px = present(rt, 20, 20);
    ExpectSample("offset rect: mark", px[0], kRed, 0);
    ExpectSample("offset rect: mark end", px[3 * 20 + 3], kRed, 0);
    ExpectSample("offset rect: after the mark", px[4 * 20 + 4], kGreen, 0);
    // Scaled (2x, linear): the corner still comes from the rectangle.
    px = present(rt, 40, 40);
    ExpectSample("offset rect x2: mark", px[1 * 40 + 1], kRed, 0);
    ExpectSample("offset rect x2: far corner", px[38 * 40 + 38], kGreen, 0);
    // A rectangle beyond the target is clamped (here to the strip); an empty one counts as none.
    gpu.SetPresentSourceRect(56, 40, 100, 100);
    px = present(rt, 16, 16);
    ExpectSample("clamped rect: strip", px[8 * 16 + 8], kBg, 0);
    gpu.SetPresentSourceRect(5, 5, 0, 0);
    assert(present(rt, 64, 48) == full);
    gpu.ClearPresentSourceRect();

    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_bridge] present_source_rect: the rectangle crops the strip, no rectangle (or the full one) leaves the output unchanged OK.\n";
}

// ---- present_keep_aspect: in native full screen (SetPresentKeepAspect 1 here; -1, the default, follows
// the layer's window) the image keeps its proportions: centered, 1:1 when it fits, black bars on the
// leftover sides. Without it (0, or -1 with no window in full screen) the output is the old stretch,
// pixel for pixel, and a drawable of the same shape gives the same frame either way.
void TestPresentKeepAspect(macky::MetalBackend& gpu) {
    struct Size { double w, h; };
    constexpr uint32_t kGreen = 0xFF00FF00u, kRed = 0xFFFF0000u, kBlack = 0xFF000000u;
    auto present = [&](uint64_t rt, uint32_t dw, uint32_t dh) {
        id layer = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(reinterpret_cast<id>(objc_getClass("CAMetalLayer")), sel_registerName("new"));
        assert(layer);
        reinterpret_cast<void (*)(id, SEL, Size)>(objc_msgSend)(layer, sel_registerName("setDrawableSize:"), Size{double(dw), double(dh)});
        gpu.SetPresentLayer(layer);
        assert(gpu.HasPresentLayer());
        gpu.SetPresentReadback(true);
        const bool presented = gpu.PresentRenderTargetToLayer(rt);
        assert(presented);
        std::vector<uint32_t> px(size_t(dw) * dh);
        const bool ok = gpu.ReadLastPresented(px.data(), dw, dh);
        assert(ok);
        gpu.SetPresentReadback(false);
        gpu.SetPresentLayer(nullptr);
        reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(layer, sel_registerName("release"));
        return px;
    };
    const uint64_t rt = gpu.CreateRenderTarget(64, 48);
    gpu.ClearRenderTarget(rt, 1, kGreen, 1.0f, nullptr, 0);
    const int32_t mark[4] = {0, 0, 4, 4}; // red top-left corner of the image
    gpu.ClearRenderTarget(rt, 1, kRed, 1.0f, mark, 1);

    // Default (-1) with a layer that has no window: never in full screen, the old stretch.
    const std::vector<uint32_t> stretched = present(rt, 128, 48);
    ExpectSample("auto, no window: stretched, no bar on the left", stretched[1 * 128 + 2], kRed, 0);
    ExpectSample("auto, no window: stretched, no bar on the right", stretched[24 * 128 + 125], kGreen, 0);
    gpu.SetPresentKeepAspect(0);
    assert(present(rt, 128, 48) == stretched);
    const std::vector<uint32_t> same_shape = present(rt, 64, 48);

    // Kept: 64x48 on 128x48 = the image 1:1 at x 32..95, pillarbox bars of 32 px.
    gpu.SetPresentKeepAspect(1);
    std::vector<uint32_t> px = present(rt, 128, 48);
    for (uint32_t y = 0; y < 48; ++y) {
        for (uint32_t x = 0; x < 128; ++x) {
            const bool bar = x < 32 || x >= 96;
            const bool in_mark = x >= 32 && x < 36 && y < 4;
            assert(px[y * 128 + x] == (bar ? kBlack : in_mark ? kRed : kGreen));
        }
    }
    // Letterbox: 64x48 on 64x96 = the image at y 24..71.
    px = present(rt, 64, 96);
    ExpectSample("letterbox: top bar", px[10 * 64 + 32], kBlack, 0);
    ExpectSample("letterbox: image corner", px[24 * 64 + 1], kRed, 0);
    ExpectSample("letterbox: image", px[50 * 64 + 32], kGreen, 0);
    ExpectSample("letterbox: bottom bar", px[80 * 64 + 32], kBlack, 0);
    // Same shape: no bars, the very frame of the stretch.
    assert(present(rt, 64, 48) == same_shape);
    // With a source rectangle the shape is the rectangle's (54x38 on 128x38: image at x 37..90).
    gpu.SetPresentSourceRect(0, 0, 54, 38);
    px = present(rt, 128, 38);
    ExpectSample("source rect kept: left bar", px[19 * 128 + 36], kBlack, 0);
    ExpectSample("source rect kept: corner", px[1 * 128 + 37], kRed, 0);
    ExpectSample("source rect kept: image", px[19 * 128 + 89], kGreen, 0);
    ExpectSample("source rect kept: right bar", px[19 * 128 + 91], kBlack, 0);
    gpu.ClearPresentSourceRect();
    gpu.SetPresentKeepAspect(-1);
    assert(present(rt, 128, 48) == stretched);

    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_bridge] present_keep_aspect: full screen keeps the proportions with black bars, a window keeps the old stretch OK.\n";
}

// ---- present_pacing: the drawable never comes from nextDrawable on the presenting thread
// (DrawableSource). PresentationInterval reaches the layer: IMMEDIATE turns displaySyncEnabled
// off, ONE turns it on, TWO presents with a minimum duration. A hidden window skips the frame
// without asking for a drawable, and the frame's draws still run (the target keeps them).
void TestPresentPacing(macky::MetalBackend& gpu) {
    struct Size { double w, h; }; // CGSize
    id layer = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(reinterpret_cast<id>(objc_getClass("CAMetalLayer")), sel_registerName("new"));
    assert(layer);
    reinterpret_cast<void (*)(id, SEL, Size)>(objc_msgSend)(layer, sel_registerName("setDrawableSize:"), Size{32, 24});
    auto vsync = [&] { return reinterpret_cast<bool (*)(id, SEL)>(objc_msgSend)(layer, sel_registerName("displaySyncEnabled")); };
    gpu.SetPresentLayer(layer);
    assert(gpu.HasPresentLayer());
    const uint64_t rt = gpu.CreateRenderTarget(32, 24);
    const macky::GpuPresentStats s0 = gpu.PresentStats();
    auto frames = [&](int n) {
        for (int i = 0; i < n; ++i) {
            gpu.ClearRenderTarget(rt, 1, 0xFF000000u | static_cast<uint32_t>(i * 40), 1.0f, nullptr, 0);
            const bool presented = gpu.PresentRenderTargetToLayer(rt);
            assert(presented);
            gpu.Flush();
        }
    };
    gpu.SetPresentInterval(1); // D3DPRESENT_INTERVAL_ONE
    assert(vsync());
    frames(3);
    gpu.SetPresentInterval(0); // D3DPRESENT_INTERVAL_IMMEDIATE
    assert(!vsync());
    frames(3);
    gpu.SetPresentInterval(2); // D3DPRESENT_INTERVAL_TWO: presentAfterMinimumDuration
    assert(vsync());
    frames(2);
    macky::GpuPresentStats s1 = gpu.PresentStats();
    assert(s1.presented == s0.presented + 8 && s1.skipped_hidden == s0.skipped_hidden && s1.skipped_busy == s0.skipped_busy);

    // Hidden window: skipped at once, no drawable, the clear still reaches the target.
    gpu.SetPresentWindowHidden(1);
    for (int i = 0; i < 3; ++i) {
        gpu.ClearRenderTarget(rt, 1, 0xFF0000FFu, 1.0f, nullptr, 0);
        const auto t0 = std::chrono::steady_clock::now();
        const bool presented = gpu.PresentRenderTargetToLayer(rt);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        assert(!presented && ms < 50.0);
        gpu.Flush();
    }
    const macky::GpuPresentStats s2 = gpu.PresentStats();
    assert(s2.skipped_hidden == s1.skipped_hidden + 3 && s2.presented == s1.presented);
    std::vector<uint32_t> px(32 * 24);
    const bool read = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(read && px[5 * 32 + 5] == 0xFF0000FFu);
    gpu.SetPresentWindowHidden(-1); // automatic again: a layer without a window counts as visible
    gpu.SetPresentInterval(1);
    frames(1);
    assert(gpu.PresentStats().presented == s2.presented + 1);
    gpu.SetPresentLayer(nullptr);
    gpu.DestroyRenderTarget(rt);
    reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(layer, sel_registerName("release"));
    std::cout << "[test_d3d9_bridge] present_pacing: interval IMMEDIATE / ONE / TWO on the layer, hidden window skips without a drawable OK.\n";
}

// ---- Lote 5A on the backend: fixed-function lighting (directional, point, spot, ambient,
// emissive, specular add) and point lists / point sprites, read back from the render target.

struct LVtx { float x, y, z, nx, ny, nz; };

// Full-target quad (clip space, identity transforms) with normal -z, lit by `setup`.
uint32_t LitQuadColor(macky::MetalBackend& gpu, uint64_t rt, const std::function<void(macky::GpuDrawDesc&)>& setup) {
    const LVtx v[6] = {{-1, 1, 0.5f, 0, 0, -1}, {1, 1, 0.5f, 0, 0, -1}, {-1, -1, 0.5f, 0, 0, -1},
                       {1, 1, 0.5f, 0, 0, -1},  {1, -1, 0.5f, 0, 0, -1}, {-1, -1, 0.5f, 0, 0, -1}};
    macky::GpuDrawDesc g;
    g.target = rt;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float3, 0, 0};
    g.attrs[macky::kGpuAttrNormal] = {macky::GpuVertexFormat::Float3, 0, 12};
    g.streams[0].data = v;
    g.streams[0].size = sizeof(v);
    g.streams[0].stride = sizeof(LVtx);
    g.count = 6;
    g.cull = 1;
    for (int i = 0; i < 16; i += 5) g.wvp[i] = g.world[i] = g.view[i] = 1.0f;
    g.viewport[2] = 32; g.viewport[3] = 32; g.viewport[5] = 1;
    g.stage_count = 1;
    g.stages[0].color_op = 4; g.stages[0].alpha_op = 2; g.stages[0].alpha_arg1 = 0; // MODULATE (white) / SELECTARG1 DIFFUSE
    g.lighting_enabled = true;
    g.material.diffuse[0] = g.material.diffuse[1] = g.material.diffuse[2] = g.material.diffuse[3] = 1.0f;
    setup(g);
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    const bool drawn = gpu.Draw(g);
    assert(drawn);
    std::vector<uint32_t> px(32 * 32);
    const bool read = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(read);
    return px[16 * 32 + 16];
}

void TestBackendLightingAndPoints(macky::MetalBackend& gpu) {
    const uint64_t rt = gpu.CreateRenderTarget(32, 32);
    assert(rt);
    auto white_light = [](macky::GpuLight& l, uint32_t type) {
        l.type = type;
        l.diffuse[0] = l.diffuse[1] = l.diffuse[2] = l.diffuse[3] = 1.0f;
    };
    // Directional white, Direction +z onto a -z normal: N.L = 1 -> material diffuse (orange).
    ExpectSample("FFP directional", LitQuadColor(gpu, rt, [&](macky::GpuDrawDesc& g) {
        g.material.diffuse[1] = 0.5f; g.material.diffuse[2] = 0.0f;
        white_light(g.lights[0], 3);
        g.lights[0].direction[2] = 1.0f;
        g.light_count = 1;
    }), 0xFFFF8000u);
    // Light shining away from the surface: N.L < 0 -> black (alpha from material diffuse).
    ExpectSample("FFP directional, back side", LitQuadColor(gpu, rt, [&](macky::GpuDrawDesc& g) {
        white_light(g.lights[0], 3);
        g.lights[0].direction[2] = -1.0f;
        g.light_count = 1;
    }), 0xFF000000u);
    // No lights: Emissive + MatAmbient * D3DRS_AMBIENT.
    ExpectSample("FFP ambient + emissive", LitQuadColor(gpu, rt, [&](macky::GpuDrawDesc& g) {
        g.ambient_color = 0xFF808080u;
        g.material.ambient[0] = 1.0f; g.material.ambient[1] = 0.5f; g.material.ambient[3] = 1.0f;
        g.material.emissive[2] = 0.25f;
        g.light_count = 0;
    }), 0xFF804040u);
    // Point light 1 in front of the quad's centre, Att1 2. Lighting is per vertex (Gouraud): at
    // every corner (+-1, +-1, 0.5) the distance is sqrt(3), N.L = 1/sqrt(3), attenuation
    // 1/(2 sqrt(3)) -> 1/6 of the diffuse (42.5 / 255) across the quad.
    ExpectSample("FFP point, attenuation", LitQuadColor(gpu, rt, [&](macky::GpuDrawDesc& g) {
        white_light(g.lights[0], 1);
        g.lights[0].position[2] = -0.5f;
        g.lights[0].range = 10.0f;
        g.lights[0].attenuation1 = 2.0f;
        g.light_count = 1;
    }), 0xFF2B2B2Bu, 1);
    // Same light beyond its Range: no contribution.
    ExpectSample("FFP point, out of range", LitQuadColor(gpu, rt, [&](macky::GpuDrawDesc& g) {
        white_light(g.lights[0], 1);
        g.lights[0].position[2] = -0.5f;
        g.lights[0].range = 0.5f;
        g.lights[0].attenuation0 = 1.0f;
        g.light_count = 1;
    }), 0xFF000000u);
    // Spot far in front, pointing at the quad: every corner inside Theta -> full diffuse.
    auto far_spot = [&](macky::GpuDrawDesc& g) {
        white_light(g.lights[0], 2);
        g.lights[0].position[2] = -1000.0f;
        g.lights[0].direction[2] = 1.0f;
        g.lights[0].range = 1e4f;
        g.lights[0].attenuation0 = 1.0f;
        g.lights[0].theta = 0.5f; g.lights[0].phi = 1.0f; g.lights[0].falloff = 1.0f;
        g.light_count = 1;
    };
    ExpectSample("FFP spot, inside theta", LitQuadColor(gpu, rt, far_spot), 0xFFFFFFFFu);
    // Same spot turned 90 degrees away: every corner outside Phi -> nothing.
    ExpectSample("FFP spot, outside phi", LitQuadColor(gpu, rt, [&](macky::GpuDrawDesc& g) {
        far_spot(g);
        g.lights[0].direction[0] = 1.0f; g.lights[0].direction[2] = 0.0f;
    }), 0xFF000000u);
    // Narrow spot 1 in front of the centre: lit per vertex, the corners (rho = 1/sqrt(3)) are
    // outside Phi, so the whole quad stays dark even though the centre is in the cone.
    ExpectSample("FFP spot, per-vertex corners outside phi", LitQuadColor(gpu, rt, [&](macky::GpuDrawDesc& g) {
        white_light(g.lights[0], 2);
        g.lights[0].position[2] = -0.5f;
        g.lights[0].direction[2] = 1.0f;
        g.lights[0].range = 10.0f;
        g.lights[0].attenuation0 = 1.0f;
        g.lights[0].theta = 0.5f; g.lights[0].phi = 1.0f; g.lights[0].falloff = 1.0f;
        g.light_count = 1;
    }), 0xFF000000u);
    // COLORVERTEX + DIFFUSEMATERIALSOURCE COLOR1 without a vertex colour: the material is used.
    // SPECULARENABLE: Power 1, white specular, LOCALVIEWER, eye straight on -> N.H = 1, added.
    ExpectSample("FFP specular add", LitQuadColor(gpu, rt, [&](macky::GpuDrawDesc& g) {
        g.material.diffuse[0] = 0.25f; g.material.diffuse[1] = 0.0f; g.material.diffuse[2] = 0.0f;
        g.material.specular[1] = 1.0f; g.material.power = 1.0f;
        white_light(g.lights[0], 3);
        g.lights[0].specular[0] = g.lights[0].specular[1] = g.lights[0].specular[2] = 1.0f;
        g.lights[0].direction[2] = 1.0f;
        g.light_count = 1;
        g.specular_enabled = true;
        g.local_viewer = false;
    }), 0xFF40FF00u);
    // Lighting off: the old path (default_diffuse) exactly.
    ExpectSample("lighting off keeps default_diffuse", LitQuadColor(gpu, rt, [&](macky::GpuDrawDesc& g) {
        g.lighting_enabled = false;
        g.default_diffuse = 0xFF336699u;
        white_light(g.lights[0], 3);
        g.light_count = 1;
    }), 0xFF336699u, 0);

    // Point list + point sprite: one 16-pixel sprite at (16, 16) textured with a 2x2 texture
    // (point filter): the sprite coordinate picks each quadrant.
    const uint64_t tex = gpu.CreateTexture(2, 2, macky::GpuTextureFormat::BGRA8);
    const uint32_t texels[4] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu};
    gpu.UploadTexture(tex, texels, 8);
    struct PVtx { float x, y, z, rhw; uint32_t color; };
    const PVtx pv[2] = {{16, 16, 0.5f, 1, 0xFFFFFFFFu}, {4, 28, 0.5f, 1, 0xFFFFFF00u}};
    macky::GpuDrawDesc g;
    g.target = rt;
    g.primitive = macky::GpuPrimitive::Points;
    g.pretransformed = true;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
    g.attrs[macky::kGpuAttrColor0] = {macky::GpuVertexFormat::ColorBGRA8, 0, 16};
    g.streams[0].data = pv;
    g.streams[0].size = sizeof(pv);
    g.streams[0].stride = sizeof(PVtx);
    g.count = 1;
    g.cull = 1;
    g.point_size = 16.0f;
    g.point_sprite_enable = true;
    g.stage_count = 1;
    g.stages[0].color_op = 4; g.stages[0].alpha_op = 2; // MODULATE TEXTURE x DIFFUSE
    g.stages[0].texture = tex;
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    bool drawn = gpu.Draw(g);
    assert(drawn);
    // Second point: no sprite, size 2 (diffuse only, untextured stage).
    macky::GpuDrawDesc g2 = g;
    g2.vertex_start = 1;
    g2.point_size = 2.0f;
    g2.point_sprite_enable = false;
    g2.stages[0].texture = 0;
    drawn = gpu.Draw(g2);
    assert(drawn);
    std::vector<uint32_t> px(32 * 32);
    const bool read = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(read);
    ExpectSample("sprite top-left texel", px[10 * 32 + 10], 0xFFFF0000u, 0);
    ExpectSample("sprite top-right texel", px[10 * 32 + 21], 0xFF00FF00u, 0);
    ExpectSample("sprite bottom-left texel", px[21 * 32 + 10], 0xFF0000FFu, 0);
    ExpectSample("sprite bottom-right texel", px[21 * 32 + 21], 0xFFFFFFFFu, 0);
    ExpectSample("outside the sprite", px[2 * 32 + 2], 0xFF000000u, 0);
    ExpectSample("plain point", px[28 * 32 + 4], 0xFFFFFF00u, 0);
    ExpectSample("plain point size 2", px[28 * 32 + 7], 0xFF000000u, 0);
    gpu.DestroyTexture2D(tex);
    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_bridge] lighting_points: 8-light FFP (directional / point / spot / ambient / specular) and point sprites on Metal OK.\n";
}

// ---- Fixed-function texture coordinates on the backend: D3DTS_TEXTURE0 + D3DTSS_TEXTURETRANSFORMFLAGS
// (2D coordinates padded to (u, v, 1, 0): row 3 translates), D3DTSS_TCI_CAMERASPACEPOSITION and
// D3DTTFF_PROJECTED. Full-target quad in clip space (identity WORLD / VIEW / PROJECTION) sampling a
// 2x2 texture (point, clamp): red top-left, green top-right, blue bottom-left, white bottom-right.

struct TgVtx { float x, y, z, u, v; };

std::vector<uint32_t> TexgenQuad(macky::MetalBackend& gpu, uint64_t rt, uint64_t tex, float u, float v,
                                 const std::function<void(macky::GpuDrawDesc&)>& setup) {
    const TgVtx q[6] = {{-1, 1, 0.5f, u, v}, {1, 1, 0.5f, u, v}, {-1, -1, 0.5f, u, v},
                       {1, 1, 0.5f, u, v},  {1, -1, 0.5f, u, v}, {-1, -1, 0.5f, u, v}};
    macky::GpuDrawDesc g;
    g.target = rt;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float3, 0, 0};
    g.attrs[macky::kGpuAttrTex0] = {macky::GpuVertexFormat::Float2, 0, 12};
    g.streams[0].data = q;
    g.streams[0].size = sizeof(q);
    g.streams[0].stride = sizeof(TgVtx);
    g.count = 6;
    g.cull = 1;
    for (int i = 0; i < 16; i += 5) g.wvp[i] = g.world[i] = g.view[i] = 1.0f;
    g.viewport[2] = 32; g.viewport[3] = 32; g.viewport[5] = 1;
    g.stage_count = 1;
    g.stages[0].color_op = 2; g.stages[0].alpha_op = 2; // SELECTARG1 TEXTURE
    g.stages[0].texture = tex;
    g.stages[0].address_u = g.stages[0].address_v = 3;  // CLAMP
    setup(g);
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    const bool drawn = gpu.Draw(g);
    assert(drawn);
    std::vector<uint32_t> px(32 * 32);
    const bool read = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(read);
    return px;
}

void TestBackendTexgenAndTextureTransform(macky::MetalBackend& gpu) {
    const uint64_t rt = gpu.CreateRenderTarget(32, 32);
    const uint64_t tex = gpu.CreateTexture(2, 2, macky::GpuTextureFormat::BGRA8);
    assert(rt && tex);
    const uint32_t texels[4] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu};
    gpu.UploadTexture(tex, texels, 8);
    constexpr uint32_t kRed = 0xFFFF0000u, kGreen = 0xFF00FF00u, kBlue = 0xFF0000FFu, kWhite = 0xFFFFFFFFu;

    // No transform (TTFF DISABLE): the matrix is ignored, (0, 0) samples red.
    auto px = TexgenQuad(gpu, rt, tex, 0.0f, 0.0f, [](macky::GpuDrawDesc& g) {
        g.texcoords[0].matrix[8] = 0.75f; g.texcoords[0].matrix[9] = 0.25f;
    });
    ExpectSample("TTFF DISABLE ignores D3DTS_TEXTURE0", px[16 * 32 + 16], kRed, 0);
    // COUNT2, _31/_32 = (0.75, 0.25): (u, v, 1, 0) * M translates to the green quadrant.
    px = TexgenQuad(gpu, rt, tex, 0.0f, 0.0f, [](macky::GpuDrawDesc& g) {
        g.texcoords[0].matrix[8] = 0.75f; g.texcoords[0].matrix[9] = 0.25f;
        g.texcoords[0].transform = 2;
    });
    ExpectSample("COUNT2 row-3 translation", px[16 * 32 + 16], kGreen, 0);
    // COUNT2, scale 2 then _32 = 0.6: (0.1, 0.1) -> (0.2, 0.8) = blue.
    px = TexgenQuad(gpu, rt, tex, 0.1f, 0.1f, [](macky::GpuDrawDesc& g) {
        g.texcoords[0].matrix[0] = 2.0f; g.texcoords[0].matrix[5] = 2.0f;
        g.texcoords[0].matrix[9] = 0.6f;
        g.texcoords[0].transform = 2;
    });
    ExpectSample("COUNT2 scale + translation", px[16 * 32 + 16], kBlue, 0);

    // CAMERASPACEPOSITION (identity WORLD * VIEW: camera = object position), no TEXCOORD set:
    // u = 0.5x + 0.5, v = 0.5 - 0.5y maps the target onto the texture quadrants.
    auto camera_space = [](macky::GpuDrawDesc& g) {
        g.attrs[macky::kGpuAttrTex0] = {};
        float* m = g.texcoords[0].matrix;
        std::fill(m, m + 16, 0.0f);
        m[0] = 0.5f; m[5] = -0.5f; m[12] = 0.5f; m[13] = 0.5f; m[15] = 1.0f;
        g.texcoords[0].gen = 2;
        g.texcoords[0].index = 0;
        g.texcoords[0].transform = 2;
    };
    px = TexgenQuad(gpu, rt, tex, 0.0f, 0.0f, camera_space);
    ExpectSample("TCI_CAMERASPACEPOSITION top-left", px[6 * 32 + 6], kRed, 0);
    ExpectSample("TCI_CAMERASPACEPOSITION top-right", px[6 * 32 + 25], kGreen, 0);
    ExpectSample("TCI_CAMERASPACEPOSITION bottom-left", px[25 * 32 + 6], kBlue, 0);
    ExpectSample("TCI_CAMERASPACEPOSITION bottom-right", px[25 * 32 + 25], kWhite, 0);
    // COUNT3 | PROJECTED: (x + 1, 1 - y, 2) from z = 0.5 (row 3 = (2, 2, 4)), divided by the
    // third coordinate per pixel -> the same quadrants (undivided, v > 1 would clamp to blue).
    px = TexgenQuad(gpu, rt, tex, 0.0f, 0.0f, [](macky::GpuDrawDesc& g) {
        g.attrs[macky::kGpuAttrTex0] = {};
        float* m = g.texcoords[0].matrix;
        std::fill(m, m + 16, 0.0f);
        m[0] = 1.0f; m[5] = -1.0f; m[8] = 2.0f; m[9] = 2.0f; m[10] = 4.0f; m[15] = 1.0f;
        g.texcoords[0].gen = 2;
        g.texcoords[0].transform = 3 | 0x100;
    });
    ExpectSample("PROJECTED COUNT3 top-left", px[4 * 32 + 4], kRed, 0);
    ExpectSample("PROJECTED COUNT3 top-right", px[4 * 32 + 27], kGreen, 0);
    ExpectSample("PROJECTED COUNT3 bottom-left", px[27 * 32 + 4], kBlue, 0);
    ExpectSample("PROJECTED COUNT3 bottom-right", px[27 * 32 + 27], kWhite, 0);
    // Stage 1 reading texcoord set 0 (TEXCOORDINDEX 0) samples like stage 0.
    px = TexgenQuad(gpu, rt, tex, 0.75f, 0.25f, [&](macky::GpuDrawDesc& g) {
        g.stage_count = 2;
        g.stages[0].texture = 0; g.stages[0].color_op = 2; g.stages[0].color_arg1 = 0; // DIFFUSE (white)
        g.stages[1] = g.stages[0];
        g.stages[1].color_op = 2; g.stages[1].color_arg1 = 2; g.stages[1].alpha_op = 2; g.stages[1].alpha_arg1 = 2;
        g.stages[1].texture = tex;
        g.texcoords[1].index = 0;
    });
    ExpectSample("stage 1, TEXCOORDINDEX 0", px[16 * 32 + 16], kGreen, 0);
    gpu.DestroyTexture2D(tex);
    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_bridge] texgen: D3DTS_TEXTURE0 COUNT2 (scale / row-3 translation), TCI_CAMERASPACEPOSITION and PROJECTED on Metal OK.\n";
}

// ---- D3DTTFF_PROJECTED as a planar reflection uses it (Sims 2 mirrors: a vertex shader writes the
// projective screen position of the mirror to oT0, the stage carries PROJECTED alone, and ps_1_1
// `tex t0` or the fixed-function stage samples the reflection render target at oT0.xy / oT0.w;
// the engine refuses any other TEXTURETRANSFORMFLAGS with a vertex shader, Sims2EP9.exe 0x6c0650,
// and sets them as PROJECTED | count, 0x6c0bc0). Windows divides by w whatever the COUNT bits,
// with or without a vertex shader, for ps_1_0..1_3 and the fixed-function stages (Wine d3d9
// visual.c test_texture_transform_flags). Before: both ignored it and the mirror sampled the clamped
// edge of its render target (black).
// Expected values are those of the D3D9 rules above (the reference rasterizer has no shaders).
void TestBackendProjectedTexcoords(macky::MetalBackend& gpu) {
    using namespace bc;
    constexpr uint32_t W = 32, H = 32;
    constexpr uint32_t kRed = 0xFFFF0000u, kGreen = 0xFF00FF00u, kBlue = 0xFF0000FFu, kWhite = 0xFFFFFFFFu;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    const uint64_t tex = gpu.CreateTexture(2, 2, macky::GpuTextureFormat::BGRA8);
    assert(rt && tex);
    const uint32_t texels[4] = {kRed, kGreen, kBlue, kWhite}; // TL, TR, BL, BR
    gpu.UploadTexture(tex, texels, 8);
    // vs_1_1: oPos = v0, oT0 = c0 (the projective coordinate, same at every vertex).
    const std::vector<uint32_t> vs = {0xFFFE0101u,
                                      31, 0x80000000u, Dst(kInput, 0), // dcl_position v0
                                      1, Dst(4, 0), Src(kInput, 0),    // mov oPos, v0
                                      1, Dst(6, 0), Src(kConst, 0),    // mov oT0, c0
                                      kEnd};
    // ps_1_1: tex t0; mov r0, t0.
    const std::vector<uint32_t> ps = {0xFFFF0101u, 66, Dst(kTex, 0), 1, Dst(kTemp, 0), Src(kTex, 0), kEnd};
    // ps_1_4: texld r0, t0 (no TTFF projection in 1.4: _dw does it).
    const std::vector<uint32_t> ps14 = {0xFFFF0104u, 66, Dst(kTemp, 0), Src(kTex, 0), kEnd};
    const uint64_t vsh = gpu.CreateShader(vs.data(), vs.size());
    const uint64_t psh = gpu.CreateShader(ps.data(), ps.size());
    const uint64_t psh14 = gpu.CreateShader(ps14.data(), ps14.size());
    assert(vsh && psh && psh14);
    // oT0 = (1, 3, 0, 4): projected (0.25, 0.75) = blue; as is (1, 3) clamps to white.
    std::vector<float> vconst(256 * 4, 0.0f);
    vconst[0] = 1.0f; vconst[1] = 3.0f; vconst[2] = 0.0f; vconst[3] = 4.0f;
    static const std::vector<float> pconst(224 * 4, 0.0f);
    static const int32_t ints[16][4] = {};
    static const uint32_t bools[16] = {};
    struct PVtx { float x, y, z; uint32_t color; };
    const PVtx v[3] = {{-1, 3, 0.5f, 0xFFFFFFFFu}, {3, -1, 0.5f, 0xFFFFFFFFu}, {-1, -1, 0.5f, 0xFFFFFFFFu}};
    auto draw = [&](uint64_t pixel_shader, uint32_t ttff0, uint32_t ttff1) {
        macky::GpuDrawDesc g;
        g.target = rt;
        g.streams[0].data = v;
        g.streams[0].size = sizeof(v);
        g.streams[0].stride = sizeof(PVtx);
        g.count = 3;
        g.cull = 1;
        g.viewport[2] = W; g.viewport[3] = H; g.viewport[5] = 1.0f;
        g.vertex_shader = vsh;
        g.elements[0] = {macky::GpuVertexFormat::Float3, 0, 0, 0, 0};
        g.element_count = 1;
        g.vs_float = vconst.data(); g.vs_int = &ints[0][0]; g.vs_bool = bools;
        g.texcoords[0].transform = ttff0;
        g.texcoords[1].transform = ttff1;
        if (pixel_shader) {
            g.pixel_shader = pixel_shader;
            g.ps_float = pconst.data(); g.ps_int = &ints[0][0]; g.ps_bool = bools;
            g.samplers[0].texture = tex;
            g.samplers[0].address_u = g.samplers[0].address_v = 3; // CLAMP
            g.samplers[0].mag_filter = g.samplers[0].min_filter = 1; // POINT
        } else {
            g.stage_count = 1;
            g.stages[0].color_op = 2; g.stages[0].color_arg1 = 2; // SELECTARG1 TEXTURE
            g.stages[0].alpha_op = 2; g.stages[0].alpha_arg1 = 2;
            g.stages[0].texture = tex;
            g.stages[0].address_u = g.stages[0].address_v = 3;
            g.stages[0].mag_filter = g.stages[0].min_filter = 1;
        }
        gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
        const bool drawn = gpu.Draw(g);
        assert(drawn);
        std::vector<uint32_t> px(W * H);
        const bool read = gpu.ReadRenderTarget(rt, px.data(), nullptr);
        assert(read);
        return px[16 * W + 16];
    };
    ExpectSample("vs_1_1 + ps_1_1 tex, PROJECTED alone", draw(psh, 0x100u, 0), kBlue, 0);
    ExpectSample("vs_1_1 + ps_1_1 tex, COUNT4 | PROJECTED (count ignored)", draw(psh, 0x104u, 0), kBlue, 0);
    ExpectSample("vs_1_1 + ps_1_1 tex, no PROJECTED", draw(psh, 0, 0), kWhite, 0);
    ExpectSample("vs_1_1 + ps_1_1 tex, PROJECTED on another stage", draw(psh, 0, 0x100u), kWhite, 0);
    ExpectSample("vs_1_1 + ps_1_4 texld ignores PROJECTED", draw(psh14, 0x100u, 0), kWhite, 0);
    ExpectSample("vs_1_1 + fixed-function stage, PROJECTED alone", draw(0, 0x100u, 0), kBlue, 0);
    ExpectSample("vs_1_1 + fixed-function stage, no PROJECTED", draw(0, 0, 0), kWhite, 0);
    vconst[3] = 0.0f; // w = 0: Windows samples (0, 0)
    ExpectSample("vs_1_1 + ps_1_1 tex, PROJECTED with w = 0", draw(psh, 0x100u, 0), kRed, 0);
    vconst[3] = 4.0f;

    // Same family (stage states a ps_1_x reads): texbem t1, t0 takes D3DTSS_BUMPENVMAT of stage 1
    // with the pixel shader bound. t0 = (0.5, 0, 0) from a 1x1 texture, BUMPENVMAT00(1) = 1:
    // t1 = (0.1, 0.1) + (0.5, 0) samples green (before: the matrix read as 0, red).
    {
        const std::vector<uint32_t> vs2 = {0xFFFE0101u,
                                           31, 0x80000000u, Dst(kInput, 0), // dcl_position v0
                                           1, Dst(4, 0), Src(kInput, 0),    // mov oPos, v0
                                           1, Dst(6, 0), Src(kConst, 0),    // mov oT0, c0
                                           1, Dst(6, 1), Src(kConst, 1),    // mov oT1, c1
                                           kEnd};
        const std::vector<uint32_t> psb = {0xFFFF0101u, 66, Dst(kTex, 0),            // tex t0
                                           67, Dst(kTex, 1), Src(kTex, 0),           // texbem t1, t0
                                           1, Dst(kTemp, 0), Src(kTex, 1), kEnd};    // mov r0, t1
        const uint64_t vsh2 = gpu.CreateShader(vs2.data(), vs2.size());
        const uint64_t pshb = gpu.CreateShader(psb.data(), psb.size());
        const uint64_t du = gpu.CreateTexture(1, 1, macky::GpuTextureFormat::BGRA8);
        assert(vsh2 && pshb && du);
        const uint32_t du_texel = 0xFF800000u; // r = 0.5
        gpu.UploadTexture(du, &du_texel, 4);
        std::vector<float> c2(256 * 4, 0.0f);
        c2[0] = 0.5f; c2[1] = 0.5f; c2[3] = 1.0f;  // c0: t0
        c2[4] = 0.1f; c2[5] = 0.1f; c2[7] = 1.0f;  // c1: t1
        auto bem = [&](float m00) {
            macky::GpuDrawDesc g;
            g.target = rt;
            g.streams[0].data = v;
            g.streams[0].size = sizeof(v);
            g.streams[0].stride = sizeof(PVtx);
            g.count = 3;
            g.cull = 1;
            g.viewport[2] = W; g.viewport[3] = H; g.viewport[5] = 1.0f;
            g.vertex_shader = vsh2;
            g.elements[0] = {macky::GpuVertexFormat::Float3, 0, 0, 0, 0};
            g.element_count = 1;
            g.vs_float = c2.data(); g.vs_int = &ints[0][0]; g.vs_bool = bools;
            g.pixel_shader = pshb;
            g.ps_float = pconst.data(); g.ps_int = &ints[0][0]; g.ps_bool = bools;
            for (uint32_t s = 0; s < 2; ++s) {
                g.samplers[s].texture = s ? tex : du;
                g.samplers[s].address_u = g.samplers[s].address_v = 3;
                g.samplers[s].mag_filter = g.samplers[s].min_filter = 1;
            }
            g.stages[1].bump_mat[0] = m00;
            gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
            const bool drawn = gpu.Draw(g);
            assert(drawn);
            std::vector<uint32_t> px(W * H);
            const bool read = gpu.ReadRenderTarget(rt, px.data(), nullptr);
            assert(read);
            return px[16 * W + 16];
        };
        ExpectSample("ps_1_1 texbem reads BUMPENVMAT of its stage", bem(1.0f), kGreen, 0);
        ExpectSample("ps_1_1 texbem, BUMPENVMAT 0", bem(0.0f), kRed, 0);
        gpu.DestroyTexture2D(du);
    }

    // Fixed-function vertex stage, 2D set (u, v) = (0.1, 0.4), no texture matrix in play.
    // PROJECTED alone divides by the last component the set has (v): (0.25, 1) = blue (before:
    // not divided, red). COUNT1 does not apply D3DTS_TEXTURE0 (wined3d compute_texture_matrix;
    // before: the _31 translation of 0.75 made it green).
    auto px = TexgenQuad(gpu, rt, tex, 0.1f, 0.4f, [](macky::GpuDrawDesc& g) { g.texcoords[0].transform = 0x100u; });
    ExpectSample("FF vertex, PROJECTED alone divides by v", px[16 * 32 + 16], kBlue, 0);
    px = TexgenQuad(gpu, rt, tex, 0.1f, 0.4f, [](macky::GpuDrawDesc& g) {
        g.texcoords[0].matrix[8] = 0.75f;
        g.texcoords[0].transform = 1u;
    });
    ExpectSample("FF vertex, COUNT1 ignores the matrix", px[16 * 32 + 16], kRed, 0);
    // COUNT2 | PROJECTED: w = the second output (v' = v + 0.5 = 0.9): (0.1 / 0.9, 1) = blue.
    px = TexgenQuad(gpu, rt, tex, 0.1f, 0.4f, [](macky::GpuDrawDesc& g) {
        g.texcoords[0].matrix[9] = 0.5f;
        g.texcoords[0].transform = 2u | 0x100u;
    });
    ExpectSample("FF vertex, COUNT2 | PROJECTED divides by v'", px[16 * 32 + 16], kBlue, 0);

    gpu.DestroyTexture2D(tex);
    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_bridge] projected texcoords: D3DTTFF_PROJECTED with vs_1_1 + ps_1_1 / FFP stage, ps_1_4 untouched, FF vertex COUNT0/1/2 on Metal OK.\n";
}

// ---- P1 on the backend: MRT + float targets, fog, user clip planes, occlusion / event queries.


float Half(uint16_t h) {
    __fp16 v;
    std::memcpy(&v, &h, 2);
    return static_cast<float>(v);
}

// Pretransformed full-target quad through the pixel shader `ps` onto rt0 (+ rt1 as RT1).
bool DrawPsQuad(macky::MetalBackend& gpu, uint64_t ps, uint64_t rt0, uint64_t rt1, uint32_t w, uint32_t h) {
    const BVtx v[6] = {{0, 0, 0.5f, 1, 0}, {float(w), 0, 0.5f, 1, 0}, {0, float(h), 0.5f, 1, 0},
                       {float(w), 0, 0.5f, 1, 0}, {float(w), float(h), 0.5f, 1, 0}, {0, float(h), 0.5f, 1, 0}};
    static const std::vector<float> consts(224 * 4, 0.0f);
    static const int32_t ints[16][4] = {};
    static const uint32_t bools[16] = {};
    macky::GpuDrawDesc g;
    g.target = rt0;
    g.extra_targets[0] = rt1;
    g.pretransformed = true;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
    g.streams[0].data = v;
    g.streams[0].size = sizeof(v);
    g.streams[0].stride = sizeof(BVtx);
    g.count = 6;
    g.cull = 1;
    g.viewport[2] = float(w); g.viewport[3] = float(h); g.viewport[5] = 1.0f;
    g.pixel_shader = ps;
    g.ps_float = consts.data(); g.ps_int = &ints[0][0]; g.ps_bool = bools;
    return gpu.Draw(g);
}

void TestBackendMrtAndFloatTargets(macky::MetalBackend& gpu) {
    using namespace bc;
    // ps_2_0: oC0 = red, oC1 = (2.5, 0.25, 0, 1): above 1.0 on purpose.
    const std::vector<uint32_t> ps = {0xFFFF0200u,
                                      Ins(81, 5), Dst(kConst, 0), FloatBits(1), FloatBits(0), FloatBits(0), FloatBits(1),
                                      Ins(81, 5), Dst(kConst, 1), FloatBits(2.5f), FloatBits(0.25f), FloatBits(0), FloatBits(1),
                                      Ins(1, 2), Dst(kColorOut, 0), Src(kConst, 0),
                                      Ins(1, 2), Dst(kColorOut, 1), Src(kConst, 1),
                                      kEnd};
    const uint64_t psh = gpu.CreateShader(ps.data(), ps.size());
    assert(psh);
    constexpr uint32_t W = 8, H = 8;
    const uint64_t rt0 = gpu.CreateRenderTarget(W, H);
    const uint64_t rt1 = gpu.CreateRenderTarget(W, H, macky::GpuTextureFormat::RGBA16F);
    const uint64_t rt_bgra = gpu.CreateRenderTarget(W, H);
    assert(rt0 && rt1 && rt_bgra);
    assert(gpu.RenderTargetFormat(rt1) == macky::GpuTextureFormat::RGBA16F);
    bool ok = DrawPsQuad(gpu, psh, rt0, rt1, W, H);
    assert(ok);
    std::vector<uint32_t> px(W * H);
    ok = gpu.ReadRenderTarget(rt0, px.data(), nullptr);
    assert(ok);
    ExpectSample("MRT RT0 (oC0)", px[4 * W + 4], 0xFFFF0000u, 0);
    std::vector<uint16_t> half(W * H * 4);
    ok = gpu.ReadRenderTargetRaw(rt1, half.data(), half.size() * 2);
    assert(ok);
    const float r = Half(half[(4 * W + 4) * 4 + 0]), g = Half(half[(4 * W + 4) * 4 + 1]);
    if (std::abs(r - 2.5f) > 1e-3f || std::abs(g - 0.25f) > 1e-3f)
        std::cerr << "[test_d3d9_bridge] MRT RT1 float: r=" << r << " g=" << g << "\n";
    assert(std::abs(r - 2.5f) < 1e-3f); // RGBA16F target: not saturated
    assert(std::abs(g - 0.25f) < 1e-3f);
    ok = gpu.ReadRenderTarget(rt1, px.data(), nullptr); // converted readback: clamped
    assert(ok);
    ExpectSample("MRT RT1 as ARGB", px[4 * W + 4], 0xFFFF4000u, 1);
    // Same shader with RT1 on a BGRA8 target: oC1 saturated there.
    ok = DrawPsQuad(gpu, psh, rt0, rt_bgra, W, H);
    assert(ok);
    ok = gpu.ReadRenderTarget(rt_bgra, px.data(), nullptr);
    assert(ok);
    ExpectSample("MRT RT1 BGRA8 (saturated)", px[4 * W + 4], 0xFFFF4000u, 1);
    // ... and with no RT1 bound: oC1 goes nowhere, RT0 still drawn.
    ok = DrawPsQuad(gpu, psh, rt_bgra, 0, W, H);
    assert(ok);
    ok = gpu.ReadRenderTarget(rt_bgra, px.data(), nullptr);
    assert(ok);
    ExpectSample("MRT shader with one target", px[4 * W + 4], 0xFFFF0000u, 0);

    // A2R10G10B10: D3D9's bit layout (blue low). Red quad -> R = 1023 in bits 20-29, A = 3.
    const uint64_t rt10 = gpu.CreateRenderTarget(W, H, macky::GpuTextureFormat::RGB10A2);
    assert(rt10);
    gpu.ClearRenderTarget(rt10, 1, 0xFF000000u, 1.0f, nullptr, 0);
    ok = DrawQuad(gpu, rt10, 0, 0, 0, W, H, 0.5f, 0xFFFF0000u, {});
    assert(ok);
    std::vector<uint32_t> raw(W * H);
    ok = gpu.ReadRenderTargetRaw(rt10, raw.data(), raw.size() * 4);
    assert(ok);
    if (raw[4 * W + 4] != 0xFFF00000u) std::cerr << "[test_d3d9_bridge] A2R10G10B10 raw 0x" << std::hex << raw[4 * W + 4] << std::dec << "\n";
    assert(raw[4 * W + 4] == 0xFFF00000u);

    // R16F render-to-texture: 0.5 in red, sampled back as (0.5, 1, 1, 1) like D3D9.
    const uint64_t rt16 = gpu.CreateRenderTarget(W, H, macky::GpuTextureFormat::R16F);
    assert(rt16);
    gpu.ClearRenderTarget(rt16, 1, 0xFF000000u, 1.0f, nullptr, 0);
    ok = DrawQuad(gpu, rt16, 0, 0, 0, W, H, 0.5f, 0xFF808080u, {});
    assert(ok);
    gpu.ClearRenderTarget(rt0, 1, 0xFF000000u, 1.0f, nullptr, 0);
    ok = DrawQuad(gpu, rt0, 0, 0, 0, W, H, 0.5f, 0xFFFFFFFFu, [rt16](macky::GpuDrawDesc& d) {
        d.stages[0].color_op = 2; d.stages[0].color_arg1 = 2; // SELECTARG1 TEXTURE
        d.stages[0].alpha_op = 2; d.stages[0].alpha_arg1 = 2;
        d.stages[0].texture = rt16;
        d.depth_test = false;
    });
    assert(ok);
    ok = gpu.ReadRenderTarget(rt0, px.data(), nullptr);
    assert(ok);
    ExpectSample("R16F sampled (r, 1, 1, 1)", px[4 * W + 4], 0xFF80FFFFu, 1);

    gpu.DestroyRenderTarget(rt16);
    gpu.DestroyRenderTarget(rt10);
    gpu.DestroyRenderTarget(rt_bgra);
    gpu.DestroyRenderTarget(rt1);
    gpu.DestroyRenderTarget(rt0);
    std::cout << "[test_d3d9_bridge] mrt_float: oC0/oC1 to two targets, RGBA16F unclamped (2.5), A2R10G10B10, R16F sampling on Metal OK.\n";
}

// N-07: what Metal does with R32F, the evidence for CheckDeviceFormat(R32F + QUERY_FILTER /
// QUERY_POSTPIXELSHADER_BLENDING). The GPU does both on Apple Silicon; the answer stays NOTAVAILABLE
// because Sims2EP9 0xecfa30 switches R32F samplers to POINT on that "no" (docs/d3d9-brechas.md N-07).
void TestBackendR32fFilterAndBlend(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 8, H = 8;
    const uint64_t rt32 = gpu.CreateRenderTarget(2, 1, macky::GpuTextureFormat::R32F);
    const uint64_t out = gpu.CreateRenderTarget(W, H);
    assert(rt32 && out);
    const auto read32 = [&](float (&v)[2]) { const bool ok = gpu.ReadRenderTargetRaw(rt32, v, sizeof(v)); assert(ok); };
    const auto no_depth = [](macky::GpuDrawDesc& d) { d.depth_test = d.depth_write = false; };

    // Blending ONE + ONE: 64/255 drawn twice gives 128/255.
    gpu.ClearRenderTarget(rt32, 1, 0xFF000000u, 1.0f, nullptr, 0);
    for (int i = 0; i < 2; ++i) {
        const bool ok = DrawQuad(gpu, rt32, 0, 0, 0, 2, 1, 0.5f, 0xFF400000u, [&](macky::GpuDrawDesc& d) {
            no_depth(d);
            d.blend = true; d.src_blend = 2; d.dst_blend = 2;
        });
        assert(ok);
    }
    float v[2] = {};
    read32(v);
    assert(std::abs(v[0] - 128.0f / 255.0f) < 1e-3f && std::abs(v[1] - 128.0f / 255.0f) < 1e-3f);

    // Filtering: texels 0 and 1, sampled half way between their centres: LINEAR 0.5, POINT 0 or 1.
    gpu.ClearRenderTarget(rt32, 1, 0xFF000000u, 1.0f, nullptr, 0);
    bool ok = DrawQuad(gpu, rt32, 0, 1, 0, 2, 1, 0.5f, 0xFFFF0000u, no_depth);
    assert(ok);
    read32(v);
    assert(v[0] == 0.0f && v[1] == 1.0f);
    const auto sample = [&](uint32_t filter) {
        struct TVtx { float x, y, z, w; uint32_t c; float u, v; };
        const float fw = float(W), fh = float(H);
        const TVtx q[6] = {{0, 0, 0.5f, 1, 0xFFFFFFFFu, 0.5f, 0.5f}, {fw, 0, 0.5f, 1, 0xFFFFFFFFu, 0.5f, 0.5f},
                           {0, fh, 0.5f, 1, 0xFFFFFFFFu, 0.5f, 0.5f}, {fw, 0, 0.5f, 1, 0xFFFFFFFFu, 0.5f, 0.5f},
                           {fw, fh, 0.5f, 1, 0xFFFFFFFFu, 0.5f, 0.5f}, {0, fh, 0.5f, 1, 0xFFFFFFFFu, 0.5f, 0.5f}};
        const bool drawn = DrawQuad(gpu, out, 0, 0, 0, fw, fh, 0.5f, 0xFFFFFFFFu, [&](macky::GpuDrawDesc& d) {
            no_depth(d);
            d.streams[0].data = q; d.streams[0].size = sizeof(q); d.streams[0].stride = sizeof(TVtx);
            d.attrs[macky::kGpuAttrTex0] = {macky::GpuVertexFormat::Float2, 0, 20};
            d.stages[0].color_op = 2; d.stages[0].color_arg1 = 2;
            d.stages[0].texture = rt32;
            d.stages[0].mag_filter = d.stages[0].min_filter = filter;
        });
        assert(drawn);
        std::vector<uint32_t> px(W * H);
        const bool read = gpu.ReadRenderTarget(out, px.data(), nullptr);
        assert(read);
        return (px[4 * W + 4] >> 16) & 0xFFu;
    };
    const uint32_t linear = sample(2), point = sample(1);
    if (linear < 127 || linear > 128) std::cerr << "[test_d3d9_bridge] R32F linear red " << linear << "\n";
    assert(linear >= 127 && linear <= 128);
    assert(point == 0 || point == 255);
    gpu.DestroyRenderTarget(out);
    gpu.DestroyRenderTarget(rt32);
    std::cout << "[test_d3d9_bridge] r32f: additive blending and linear filtering on Metal OK (not announced, N-07).\n";
}

void TestBackendFog(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 32, H = 32;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    assert(rt);
    // Table fog LINEAR, z-based (start 0, end 1): f = 1 - z. White quads at z 0.25 / 0.75 under
    // black fog -> 0.75 * 255 and 0.25 * 255.
    auto fog = [](macky::GpuDrawDesc& d) {
        d.fog_enable = true; d.fog_color = 0xFF000000u; d.fog_table_mode = 3; d.fog_start = 0.0f; d.fog_end = 1.0f;
        d.depth_test = false;
    };
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    bool ok = DrawQuad(gpu, rt, 0, 0, 0, 16, 32, 0.25f, 0xFFFFFFFFu, fog);
    ok = ok && DrawQuad(gpu, rt, 0, 16, 0, 32, 32, 0.75f, 0xFFFFFFFFu, fog);
    assert(ok);
    std::vector<uint32_t> px(W * H);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    ExpectSample("linear table fog z 0.25", px[16 * W + 4], 0xFFBFBFBFu, 2);
    ExpectSample("linear table fog z 0.75", px[16 * W + 24], 0xFF404040u, 2);
    // EXP with density 2 at z 0.5: e^-1 = 0.368, red fog -> red + 0.368 * (white - red).
    ok = DrawQuad(gpu, rt, 0, 0, 0, 32, 32, 0.5f, 0xFFFFFFFFu, [](macky::GpuDrawDesc& d) {
        d.fog_enable = true; d.fog_color = 0xFFFF0000u; d.fog_table_mode = 1; d.fog_density = 2.0f; d.depth_test = false;
    });
    assert(ok);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    ExpectSample("exp table fog", px[16 * W + 16], 0xFFFF5E5Eu, 2);
    // Vertex fog on POSITIONT: the specular alpha is the factor (0x40 / 255): white -> 0x40.
    ok = DrawQuad(gpu, rt, 0, 0, 0, 32, 32, 0.5f, 0x40FFFFFFu, [](macky::GpuDrawDesc& d) {
        d.fog_enable = true; d.fog_color = 0xFF000000u; d.depth_test = false;
        d.attrs[macky::kGpuAttrColor1] = {macky::GpuVertexFormat::ColorBGRA8, 0, 16}; // specular = diffuse bytes
        d.default_diffuse = 0xFFFFFFFFu;
    });
    assert(ok);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    ExpectSample("vertex fog from specular alpha", px[16 * W + 16], 0x40404040u, 1);
    // Same table fog through a ps_2_0 (mov oC0, c0 white): fog applied after the pixel shader.
    using namespace bc;
    const std::vector<uint32_t> ps = {0xFFFF0200u, Ins(81, 5), Dst(kConst, 0), FloatBits(1), FloatBits(1), FloatBits(1), FloatBits(1),
                                      Ins(1, 2), Dst(kColorOut, 0), Src(kConst, 0), kEnd};
    const uint64_t psh = gpu.CreateShader(ps.data(), ps.size());
    assert(psh);
    ok = DrawQuad(gpu, rt, 0, 0, 0, 32, 32, 0.25f, 0, [&](macky::GpuDrawDesc& d) {
        fog(d);
        d.pixel_shader = psh;
        static const std::vector<float> consts(224 * 4, 0.0f);
        static const int32_t ints[16][4] = {};
        static const uint32_t bools[16] = {};
        d.ps_float = consts.data(); d.ps_int = &ints[0][0]; d.ps_bool = bools;
        d.stage_count = 0;
    });
    assert(ok);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    ExpectSample("linear table fog after ps_2_0", px[16 * W + 16], 0xFFBFBFBFu, 2);
    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_bridge] fog: LINEAR / EXP table fog (FFP and after ps_2_0), vertex fog factor on Metal OK.\n";
}

struct UVtx { float x, y, z; uint32_t color; }; // XYZ | DIFFUSE

void TestBackendClipPlanes(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 32, H = 32;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    assert(rt);
    // One triangle covering the whole target (NDC), identity transforms.
    const UVtx v[3] = {{-1, 3, 0.5f, 0xFF00FF00u}, {3, -1, 0.5f, 0xFF00FF00u}, {-1, -1, 0.5f, 0xFF00FF00u}};
    auto base = [&](macky::GpuDrawDesc& g) {
        g.target = rt;
        g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float3, 0, 0};
        g.attrs[macky::kGpuAttrColor0] = {macky::GpuVertexFormat::ColorBGRA8, 0, 12};
        g.streams[0].data = v;
        g.streams[0].size = sizeof(v);
        g.streams[0].stride = sizeof(UVtx);
        g.count = 3;
        g.cull = 1;
        g.viewport[2] = W; g.viewport[3] = H; g.viewport[5] = 1.0f;
        for (int i = 0; i < 4; ++i) g.wvp[i * 5] = g.world[i * 5] = g.view[i * 5] = 1.0f;
        g.stage_count = 1;
        g.stages[0].color_op = 2; g.stages[0].color_arg1 = 0; // SELECTARG1 DIFFUSE
        g.stages[0].alpha_op = 2; g.stages[0].alpha_arg1 = 0;
    };
    // Fixed function, world space: plane x >= 0.25 keeps the right part (x > 0.25 in NDC = column 20+).
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    macky::GpuDrawDesc g;
    base(g);
    g.clip_plane_enable = 1u << 3; // plane 3, to check the mask is per plane
    g.clip_planes[3][0] = 1.0f; g.clip_planes[3][3] = -0.25f;
    bool ok = gpu.Draw(g);
    assert(ok);
    std::vector<uint32_t> px(W * H);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    ExpectSample("FF clip plane: clipped side", px[16 * W + 8], 0xFF000000u, 0);
    ExpectSample("FF clip plane: kept side", px[16 * W + 28], 0xFF00FF00u, 0);
    // World matrix in play: translate x by -0.5, plane x >= 0 in world space -> object x >= 0.5
    // (the plane moves with the world, not with the object).
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    macky::GpuDrawDesc gw;
    base(gw);
    gw.world[12] = -0.5f; // the wvp stays identity: only the clip test sees the world matrix
    gw.clip_plane_enable = 1u;
    gw.clip_planes[0][0] = 1.0f;
    ok = gpu.Draw(gw);
    assert(ok);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    ExpectSample("FF clip plane in world space: clipped", px[16 * W + 20], 0xFF000000u, 0);
    ExpectSample("FF clip plane in world space: kept", px[16 * W + 28], 0xFF00FF00u, 0);
    // Disabled plane: nothing clipped.
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    g.clip_plane_enable = 0;
    ok = gpu.Draw(g);
    assert(ok);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    ExpectSample("clip planes off", px[16 * W + 8], 0xFF00FF00u, 0);

    // vs_2_0 (mov oPos, v0; mov oD0, c0): clip space plane y >= 0 keeps the top half.
    using namespace bc;
    const std::vector<uint32_t> vs = {0xFFFE0200u,
                                      Ins(31, 2), 0x80000000u, Dst(kInput, 0),  // dcl_position v0
                                      Ins(1, 2), Dst(4, 0), Src(kInput, 0),     // mov oPos, v0
                                      Ins(1, 2), Dst(5, 0), Src(kConst, 0),     // mov oD0, c0
                                      kEnd};
    const uint64_t vsh = gpu.CreateShader(vs.data(), vs.size());
    assert(vsh);
    std::vector<float> vconst(256 * 4, 0.0f);
    vconst[0] = 0.0f; vconst[1] = 0.0f; vconst[2] = 1.0f; vconst[3] = 1.0f; // blue
    const int32_t ints[16][4] = {};
    const uint32_t bools[16] = {};
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    macky::GpuDrawDesc gv;
    base(gv);
    gv.vertex_shader = vsh;
    gv.elements[0] = {macky::GpuVertexFormat::Float3, 0, 0, 0, 0};
    gv.element_count = 1;
    gv.vs_float = vconst.data(); gv.vs_int = &ints[0][0]; gv.vs_bool = bools;
    gv.clip_plane_enable = 1u;
    gv.clip_planes[0][1] = 1.0f;
    ok = gpu.Draw(gv);
    assert(ok);
    ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    ExpectSample("VS clip plane: top kept", px[4 * W + 4], 0xFF0000FFu, 0);
    ExpectSample("VS clip plane: bottom clipped", px[28 * W + 4], 0xFF000000u, 0);
    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_bridge] clip_planes: FF world-space and vs_2_0 clip-space user planes clip on Metal OK.\n";
}

uint64_t WaitQuery(macky::MetalBackend& gpu, uint64_t q) {
    uint64_t v = 0;
    for (int i = 0; i < 2000; ++i) {
        if (gpu.GetQueryResult(q, &v)) return v;
        usleep(1000);
    }
    std::cerr << "[test_d3d9_bridge] query never completed\n";
    assert(false);
    return 0;
}

void TestBackendQueries(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 32, H = 32;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    assert(rt);
    gpu.ClearRenderTarget(rt, 7, 0xFF000000u, 1.0f, nullptr, 0);
    // Occluder: left half at z 0.2 (not counted: no query active).
    bool ok = DrawQuad(gpu, rt, 0, 0, 0, 16, 32, 0.2f, 0xFFFF0000u, {});
    assert(ok);
    const uint64_t hidden = gpu.CreateQuery(macky::GpuQueryType::Occlusion);
    const uint64_t visible = gpu.CreateQuery(macky::GpuQueryType::Occlusion);
    const uint64_t split = gpu.CreateQuery(macky::GpuQueryType::Occlusion);
    const uint64_t cleared = gpu.CreateQuery(macky::GpuQueryType::Occlusion);
    const uint64_t event = gpu.CreateQuery(macky::GpuQueryType::Event);
    assert(hidden && visible && split && cleared && event);
    // Behind the occluder (z 0.5 over the left half): 0 samples.
    gpu.BeginQuery(hidden);
    ok = DrawQuad(gpu, rt, 0, 0, 0, 16, 32, 0.5f, 0xFF00FF00u, {});
    gpu.EndQuery(hidden);
    // 8 x 8 quad on the free right half: 64 samples.
    gpu.BeginQuery(visible);
    ok = ok && DrawQuad(gpu, rt, 0, 16, 0, 24, 8, 0.5f, 0xFF00FF00u, {});
    gpu.EndQuery(visible);
    // Spanning a submit: 64 samples, Flush, 64 more -> 128 (slots of two command buffers).
    gpu.BeginQuery(split);
    ok = ok && DrawQuad(gpu, rt, 0, 16, 8, 24, 16, 0.5f, 0xFF0000FFu, {});
    gpu.Flush();
    ok = ok && DrawQuad(gpu, rt, 0, 24, 8, 32, 16, 0.5f, 0xFF0000FFu, {});
    gpu.EndQuery(split);
    // A rect Clear inside a query is not a draw: 0.
    gpu.BeginQuery(cleared);
    const int32_t rect[4] = {16, 16, 32, 32};
    gpu.ClearRenderTarget(rt, 1, 0xFFFFFFFFu, 1.0f, rect, 1);
    gpu.EndQuery(cleared);
    gpu.EndQuery(event);
    assert(ok);
    const uint64_t n_hidden = WaitQuery(gpu, hidden), n_visible = WaitQuery(gpu, visible);
    const uint64_t n_split = WaitQuery(gpu, split), n_cleared = WaitQuery(gpu, cleared), n_event = WaitQuery(gpu, event);
    if (n_hidden != 0 || n_visible != 64 || n_split != 128 || n_cleared != 0 || n_event != 1)
        std::cerr << "[test_d3d9_bridge] queries: hidden " << n_hidden << " visible " << n_visible << " split " << n_split
                  << " cleared " << n_cleared << " event " << n_event << "\n";
    assert(n_hidden == 0);
    assert(n_visible == 64);
    assert(n_split == 128);
    assert(n_cleared == 0);
    assert(n_event == 1);
    // Re-issued: the old count is gone.
    gpu.BeginQuery(visible);
    gpu.EndQuery(visible);
    assert(WaitQuery(gpu, visible) == 0);
    for (uint64_t q : {hidden, visible, split, cleared, event}) gpu.DestroyQuery(q);
    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_bridge] queries: occlusion (0 hidden / 64 visible / 128 across a submit / clears not counted) and event on Metal OK.\n";
}

} // namespace

// ---- IUnknown::QueryInterface on the bridge objects (Sims2EP9 0x6beda2 -> 0xecf730 crash at
// 0xecf754: QI(IID_IDirect3DTexture9) on a bound texture answered E_NOINTERFACE, ppv = NULL).

struct GuidBytes { uint8_t b[16]; };
GuidBytes Guid(uint32_t d1, uint16_t d2, uint16_t d3, std::initializer_list<uint8_t> d4) {
    GuidBytes g{};
    std::memcpy(g.b, &d1, 4);
    std::memcpy(g.b + 4, &d2, 2);
    std::memcpy(g.b + 6, &d3, 2);
    size_t i = 8;
    for (uint8_t v : d4) g.b[i++] = v;
    return g;
}

void BuildQueryInterfaceScript(Script& s, Env& env) {
    constexpr uint32_t kQi = 0, kRelease = 2, kGetDevice = 3, kGetType = 10, kGetLevelDesc = 17, kGetSurfaceLevel = 18;
    constexpr uint32_t kDevGetDirect3D = 6, kDevGetDisplayMode = 8, kDevGetCreationParameters = 9;
    constexpr uint32_t kNoInterface = 0x80004002u, kPointer = 0x80004003u;
    enum { kUnknown, kResource, kBaseTexture, kTexture, kCube, kSurface, kDevice, kVertexBuffer, kCount };
    static uint32_t iids = 0, ppv = 0, desc = 0, params = 0, mode = 0, tex = 0, cube = 0, surf = 0, got = 0, dev2 = 0, d3d = 0;
    static uint32_t rtype = 0;
    s.Host([&env] {
        const GuidBytes g[kCount] = {
            Guid(0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}),
            Guid(0x05EEC05D, 0x8F7D, 0x4362, {0xB9, 0x99, 0xD1, 0xBA, 0xF3, 0x57, 0xC7, 0x04}),
            Guid(0x580CA87E, 0x1D3C, 0x4D54, {0x99, 0x1D, 0xB7, 0xD3, 0xE3, 0xC2, 0x98, 0xCE}),
            Guid(0x85C31227, 0x3DE5, 0x4F00, {0x9B, 0x3A, 0xF1, 0x1A, 0xC3, 0x8C, 0x18, 0xB5}),
            Guid(0xFFF32F81, 0xD953, 0x473A, {0x92, 0x23, 0x93, 0xD6, 0x52, 0xAB, 0xA9, 0x3F}),
            Guid(0x0CFBAF3A, 0x9FF6, 0x429A, {0x99, 0xB3, 0xA2, 0x79, 0x6A, 0xF8, 0xB8, 0x9B}),
            Guid(0xD0223B96, 0xBF7A, 0x43FD, {0x92, 0xBD, 0xA4, 0x3B, 0x0D, 0x82, 0xB9, 0xEB}),
            Guid(0xB64BB1B5, 0xFD70, 0x4DF6, {0xBF, 0x91, 0x19, 0xD0, 0xA1, 0x24, 0x55, 0xE3}),
        };
        iids = env.e.GuestAlloc(sizeof(g));
        ppv = env.e.GuestAlloc(16u);
        desc = env.e.GuestAlloc(32u);
        params = env.e.GuestAlloc(16u);
        mode = env.e.GuestAlloc(16u);
        assert(iids && ppv && desc && params && mode);
        env.e.WriteGuestBytes(iids, g, sizeof(g));
    });
    auto iid = [](int i) { return iids + static_cast<uint32_t>(i) * 16u; };
    auto refs = [&env](uint32_t obj) { return env.U32(obj + 4u); };
    // QI that must succeed: ppv = obj, one more reference; then Release it back.
    auto expect_ok = [&s, &env, iid, refs](const uint32_t& obj, int which, const char* what) {
        static uint32_t before = 0;
        s.Host([&obj, refs] { before = refs(obj); });
        s.Com(obj, kQi, [which, iid] { return std::vector<uint32_t>{iid(which), ppv}; }, [&obj, &env, refs, what](uint32_t hr) {
            if (hr != kOk || env.U32(ppv) != obj || refs(obj) != before + 1u)
                std::cerr << "[test_d3d9_bridge] QI " << what << " hr=0x" << std::hex << hr << " ppv=0x" << env.U32(ppv) << std::dec << "\n";
            assert(hr == kOk);
            assert(env.U32(ppv) == obj);
            assert(refs(obj) == before + 1u);
        });
        s.Com(obj, kRelease, {}, [&obj, refs](uint32_t) { assert(refs(obj) == before); });
    };
    // QI that must fail: E_NOINTERFACE, ppv = NULL, refcount unchanged.
    auto expect_no = [&s, &env, iid, refs](const uint32_t& obj, int which, const char* what) {
        static uint32_t before = 0;
        s.Host([&obj, &env, refs] { before = refs(obj); env.e.WriteGuestU32(ppv, 0xDEADBEEFu); });
        s.Com(obj, kQi, [which, iid] { return std::vector<uint32_t>{iid(which), ppv}; }, [&obj, &env, refs, what](uint32_t hr) {
            if (hr != kNoInterface || env.U32(ppv) != 0u)
                std::cerr << "[test_d3d9_bridge] QI " << what << " hr=0x" << std::hex << hr << " ppv=0x" << env.U32(ppv) << std::dec << "\n";
            assert(hr == kNoInterface);
            assert(env.U32(ppv) == 0u);
            assert(refs(obj) == before);
        });
    };

    // CreateTexture(8, 8, 1, 0, A8R8G8B8, MANAGED), CreateCubeTexture(8, 1, 0, A8R8G8B8, MANAGED), level-0 surface.
    s.ComOk(env.dev, kCreateTexture, [&env] { return std::vector<uint32_t>{8u, 8u, 1u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
    s.Host([&env] { tex = env.U32(env.out); assert(tex); });
    s.ComOk(env.dev, kCreateCubeTexture, [&env] { return std::vector<uint32_t>{8u, 1u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
    s.Host([&env] { cube = env.U32(env.out); assert(cube); });
    s.ComOk(tex, kGetSurfaceLevel, [&env] { return std::vector<uint32_t>{0u, env.out}; });
    s.Host([&env] { surf = env.U32(env.out); assert(surf); });

    expect_ok(tex, kUnknown, "tex IUnknown");
    expect_ok(tex, kResource, "tex Resource9");
    expect_ok(tex, kBaseTexture, "tex BaseTexture9");
    expect_ok(tex, kTexture, "tex Texture9");
    expect_no(tex, kCube, "tex CubeTexture9");
    expect_no(tex, kSurface, "tex Surface9");
    expect_no(tex, kDevice, "tex Device9");

    expect_ok(cube, kUnknown, "cube IUnknown");
    expect_ok(cube, kBaseTexture, "cube BaseTexture9");
    expect_ok(cube, kCube, "cube CubeTexture9");
    expect_no(cube, kTexture, "cube Texture9");

    expect_ok(surf, kUnknown, "surf IUnknown");
    expect_ok(surf, kResource, "surf Resource9");
    expect_ok(surf, kSurface, "surf Surface9");
    expect_no(surf, kBaseTexture, "surf BaseTexture9");
    expect_no(surf, kTexture, "surf Texture9");

    expect_ok(env.dev, kUnknown, "dev IUnknown");
    expect_ok(env.dev, kDevice, "dev Device9");
    expect_no(env.dev, kTexture, "dev Texture9");
    expect_no(env.dev, kVertexBuffer, "dev VertexBuffer9");

    // ppvObj == NULL: E_POINTER.
    s.Com(tex, kQi, [iid] { return std::vector<uint32_t>{iid(kTexture), 0u}; }, [](uint32_t hr) { assert(hr == kPointer); });

    // The Sims2EP9 path, in its call order: 0x6bed4a GetType() == 3 -> QI(IID_IDirect3DTexture9)
    // -> 0xecf730: GetDevice, GetLevelDesc(0), dev GetCreationParameters, GetDisplayMode(0),
    // GetDirect3D, GetType, IDirect3D9::CheckDeviceFormat(Usage | D3DUSAGE_QUERY_FILTER) -> 0x6bedde GetLevelDesc(0).
    s.Com(tex, kGetType, {}, [](uint32_t t) { rtype = t; assert(t == kRtypeTexture); });
    s.ComOk(tex, kQi, [iid] { return std::vector<uint32_t>{iid(kTexture), ppv}; });
    s.Host([&env] { got = env.U32(ppv); assert(got == tex); });
    s.ComOk(got, kGetDevice, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env] { dev2 = env.U32(env.out); assert(dev2 == env.dev); });
    s.ComOk(got, kGetLevelDesc, [] { return std::vector<uint32_t>{0u, desc}; });
    s.Host([&env] {
        assert(env.U32(desc + 0u) == kFmtA8R8G8B8);      // Format
        assert(env.U32(desc + 4u) == kRtypeSurface);     // Type
        assert(env.U32(desc + 12u) == 1u);               // Pool MANAGED
        assert(env.U32(desc + 24u) == 8u && env.U32(desc + 28u) == 8u); // Width, Height
    });
    s.ComOk(dev2, kDevGetCreationParameters, [] { return std::vector<uint32_t>{params}; });
    s.Host([&env] { assert(env.U32(params + 4u) == 1u); }); // DeviceType HAL
    s.ComOk(dev2, kDevGetDisplayMode, [] { return std::vector<uint32_t>{0u, mode}; });
    s.Host([&env] { assert(env.U32(mode + 12u) == kFmtX8R8G8B8); });
    s.ComOk(dev2, kDevGetDirect3D, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env] { d3d = env.U32(env.out); assert(d3d == env.d3d9); });
    s.Com(d3d, kD3d9CheckDeviceFormat,
          [&env] {
              return std::vector<uint32_t>{env.U32(params), env.U32(params + 4u), env.U32(mode + 12u),
                                           env.U32(desc + 8u) | 0x20000u, rtype, env.U32(desc)};
          },
          [](uint32_t hr) { assert(hr == kOk); });
    s.ComOk(got, kGetLevelDesc, [] { return std::vector<uint32_t>{0u, desc}; });
    s.Com(got, kRelease, {}, {});
    s.Com(dev2, kRelease, {}, {});

    // Same for the cube twin (0x6bed64 -> 0xed10f0): GetType() == 5 -> QI(IID_IDirect3DCubeTexture9).
    s.Com(cube, kGetType, {}, [](uint32_t t) { assert(t == kRtypeCube); });
    s.ComOk(cube, kQi, [iid] { return std::vector<uint32_t>{iid(kCube), ppv}; });
    s.Host([&env] { got = env.U32(ppv); assert(got == cube); });
    s.ComOk(got, kGetLevelDesc, [] { return std::vector<uint32_t>{0u, desc}; });
    s.Host([&env] { assert(env.U32(desc + 24u) == 8u && env.U32(desc + 28u) == 8u); });
    s.Com(got, kRelease, {}, {});
    s.Host([] { std::cout << "[test_d3d9_bridge] QueryInterface (IID matching + COM inheritance + refcount) OK.\n"; });
}

// ---- Lote 11-B: GetRasterStatus, SetRenderTarget(0) scissor, Reset defaults, GetFrontBufferData,
// ProcessVertices, CheckDepthStencilMatch / CheckDeviceFormatConversion ----------------------

constexpr uint32_t kDevReset = 16, kDevGetRasterStatus = 19, kDevGetFrontBufferData = 33, kDevGetRenderTarget = 38,
                   kDevSetScissorRect = 75, kDevGetScissorRect = 76, kDevProcessVertices = 85, kDevGetSwapChain = 14;
constexpr uint32_t kScGetFrontBufferData = 4, kScGetRasterStatus = 6;   // IDirect3DSwapChain9
constexpr uint32_t kComRelease = 2, kSurfGetDesc = 12;
constexpr uint32_t kD3d9CheckDepthStencilMatch = 12, kD3d9CheckDeviceFormatConversion = 13;
constexpr uint32_t kFmtD16 = 80, kFmtD32 = 71;
constexpr uint64_t kRefreshUs = 16667;

struct L11 {
    uint32_t sc = 0, bb = 0, rt = 0, ds = 0, sys = 0, sys_x8 = 0, sys_small = 0, vb_src = 0, vb_dst = 0, buf = 0;
    uint32_t last_line = 0;
};

// Moves the virtual clock forward to the given phase of the 60 Hz refresh (grid anchored at 0:
// MACKY_NO_VSYNC leaves next_vsync_us at 0).
void ToPhase(Script& s, Env& env, uint64_t phase_us) {
    s.Host([&env, phase_us] {
        const uint64_t now = env.e.PeekVirtualMicros() % kRefreshUs;
        env.e.AdvanceVirtualClock((phase_us + kRefreshUs - now) % kRefreshUs);
    });
}

// D3DRASTER_STATUS at env.out: InVBlank, ScanLine. 640x480 -> 525 lines per refresh.
void ExpectRaster(Script& s, Env& env, const uint32_t& obj, bool swapchain, bool vblank, uint32_t line, const char* what) {
    auto check = [&env, vblank, line, what](uint32_t hr) {
        const uint32_t in_vb = env.U32(env.out), sl = env.U32(env.out + 4u);
        const bool ok = hr == kOk && in_vb == (vblank ? 1u : 0u) && (vblank ? sl == 0u : (sl + 1u >= line && sl <= line + 1u));
        if (!ok) std::cerr << "[test_d3d9_bridge] " << what << ": hr=0x" << std::hex << hr << std::dec << " InVBlank=" << in_vb
                           << " ScanLine=" << sl << ", expected " << vblank << "/" << line << "\n";
        assert(ok);
    };
    if (swapchain) s.Com(obj, kScGetRasterStatus, [&env] { return std::vector<uint32_t>{env.out}; }, check);
    else s.Com(obj, kDevGetRasterStatus, [&env] { return std::vector<uint32_t>{0u, env.out}; }, check);
}

void ExpectScissor(Script& s, Env& env, uint32_t l, uint32_t t, uint32_t r, uint32_t b, const char* what) {
    s.ComOk(env.dev, kDevGetScissorRect, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env, l, t, r, b, what] {
        const bool ok = env.U32(env.out) == l && env.U32(env.out + 4) == t && env.U32(env.out + 8) == r && env.U32(env.out + 12) == b;
        if (!ok) std::cerr << "[test_d3d9_bridge] " << what << ": scissor " << env.U32(env.out) << "," << env.U32(env.out + 4) << ","
                           << env.U32(env.out + 8) << "," << env.U32(env.out + 12) << "\n";
        assert(ok);
    });
}

void SetScissor(Script& s, Env& env, uint32_t l, uint32_t t, uint32_t r, uint32_t b) {
    s.Host([&env, l, t, r, b] { const uint32_t rc[4] = {l, t, r, b}; env.e.WriteGuestBytes(env.vec, rc, 16); });
    s.ComOk(env.dev, kDevSetScissorRect, [&env] { return std::vector<uint32_t>{env.vec}; });
}

void ResetDevice(Script& s, Env& env, uint32_t w, uint32_t h, uint32_t auto_ds, uint32_t ds_fmt) {
    s.Host([&env, w, h, auto_ds, ds_fmt] {
        const uint32_t p[14] = {w, h, 0u, 1u, 0u, 0u, 1u, 0u, 1u, auto_ds, ds_fmt, 0u, 0u, 0u};
        env.e.WriteGuestBytes(env.pp, p, sizeof(p));
    });
    s.ComOk(env.dev, kDevReset, [&env] { return std::vector<uint32_t>{env.pp}; });
}

uint32_t Pattern(uint32_t x, uint32_t y) { return 0x12000000u | ((x * 7u + y * 13u) & 0xFFFFFFu); }

void BuildLote11bScript(Script& s, Env& env) {
    static L11 l;

    // ---- GetRasterStatus follows the virtual 60 Hz clock (device and swap chain agree).
    s.ComOk(env.dev, kDevGetSwapChain, [&env] { return std::vector<uint32_t>{0u, env.out}; });
    s.Host([&env] { l.sc = env.U32(env.out); assert(l.sc); });
    ToPhase(s, env, 1000);   // 1000 / 16667 * 525 = line 31
    ExpectRaster(s, env, env.dev, false, false, 31, "GetRasterStatus phase 1000us");
    ToPhase(s, env, 8000);   // line 251
    ExpectRaster(s, env, env.dev, false, false, 251, "GetRasterStatus phase 8000us");
    ToPhase(s, env, 9000);   // line 283
    ExpectRaster(s, env, l.sc, true, false, 283, "SwapChain::GetRasterStatus phase 9000us");
    ToPhase(s, env, 16000);  // line 503 >= 480: vertical blank, ScanLine 0
    ExpectRaster(s, env, env.dev, false, true, 0, "GetRasterStatus in vblank");
    ExpectRaster(s, env, l.sc, true, true, 0, "SwapChain::GetRasterStatus in vblank");
    ToPhase(s, env, 100);    // wrapped into the next refresh: line 3, out of vblank
    ExpectRaster(s, env, env.dev, false, false, 3, "GetRasterStatus after the refresh");
    // A polling loop always sees ScanLine move and InVBlank come: 2000us steps from line 3
    // (lines 66, 129, ..., 444, then 507 = vertical blank).
    static bool prev_vb = false, saw_vb = false;
    for (int i = 0; i < 8; ++i) {
        s.Host([&env] { env.e.AdvanceVirtualClock(2000); });
        s.Com(env.dev, kDevGetRasterStatus, [&env] { return std::vector<uint32_t>{0u, env.out}; }, [&env, i](uint32_t hr) {
            assert(hr == kOk);
            const bool vb = env.U32(env.out) != 0u;
            const uint32_t sl = env.U32(env.out + 4u);
            if (i > 0 && !vb && !prev_vb) assert(sl > l.last_line); // advances inside the visible scan-out
            if (vb) { assert(sl == 0u); saw_vb = true; }
            prev_vb = vb;
            l.last_line = sl;
        });
    }
    s.Host([] { assert(saw_vb); });
    s.Com(env.dev, kDevGetRasterStatus, [&env] { return std::vector<uint32_t>{1u, env.out}; },
          [](uint32_t hr) { assert(hr == kInvalidCall); }); // iSwapChain 1
    s.Com(env.dev, kDevGetRasterStatus, [] { return std::vector<uint32_t>{0u, 0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });

    // ---- SetRenderTarget(0, rt) resets the scissor rect to the whole target too.
    s.ComOk(env.dev, kGetBackBuffer, [&env] { return std::vector<uint32_t>{0u, 0u, 0u, env.out}; });
    s.Host([&env] { l.bb = env.U32(env.out); assert(l.bb); });
    s.ComOk(env.dev, kCreateRenderTarget, [&env] { return std::vector<uint32_t>{200u, 100u, kFmtA8R8G8B8, 0u, 0u, 0u, env.out, 0u}; });
    s.Host([&env] { l.rt = env.U32(env.out); assert(l.rt); });
    SetScissor(s, env, 1, 2, 3, 4);
    s.ComOk(env.dev, kSetRenderTarget, [] { return std::vector<uint32_t>{0u, l.rt}; });
    ExpectScissor(s, env, 0, 0, 200, 100, "SetRenderTarget(0) scissor");
    SetScissor(s, env, 5, 6, 7, 8);
    s.ComOk(env.dev, kSetRenderTarget, [] { return std::vector<uint32_t>{1u, l.rt}; });
    ExpectScissor(s, env, 5, 6, 7, 8, "SetRenderTarget(1) keeps the scissor");
    s.ComOk(env.dev, kSetRenderTarget, [] { return std::vector<uint32_t>{0u, l.bb}; });
    ExpectScissor(s, env, 0, 0, 640, 480, "SetRenderTarget(0, back buffer) scissor");

    // ---- Reset: viewport, scissor, render states, transforms back to defaults; auto depth-stencil
    // created at the new size, render target 0 = back buffer again.
    SetViewport(s, env, 7, 8, 9, 10, 0.3f, 0.6f);
    SetScissor(s, env, 1, 1, 2, 2);
    SetRs(s, env, kRsSrcBlend, 5u);
    SetRs(s, env, kRsLighting, 0u);
    SetWorld(s, env, kTsWorld, 10.0f);
    static uint32_t rt_refs = 0;
    s.Host([&env] { rt_refs = env.U32(l.rt + 4u); });
    s.ComOk(env.dev, kSetRenderTarget, [] { return std::vector<uint32_t>{0u, l.rt}; });
    s.Host([&env] { assert(env.U32(l.rt + 4u) == rt_refs + 1u); });
    ResetDevice(s, env, 800, 600, 1, kFmtD24S8);
    // Reset drops the binding references of slots 0 and 1: only the creator's is left.
    s.Host([&env] { assert(env.U32(l.rt + 4u) == 1u); });
    ExpectViewport(s, env, 0, 0, 800, 600, 0.0f, 1.0f, "Reset viewport");
    ExpectScissor(s, env, 0, 0, 800, 600, "Reset scissor");
    ExpectRs(s, env, kRsSrcBlend, 2u, "Reset SRCBLEND default");
    ExpectRs(s, env, kRsLighting, 1u, "Reset LIGHTING default");
    ExpectRs(s, env, 7u, 1u, "Reset ZENABLE with auto depth-stencil");
    s.ComOk(env.dev, kGetTransform, [&env] { return std::vector<uint32_t>{kTsWorld, env.out}; });
    s.Host([&env] { for (uint32_t i = 0; i < 16; ++i) assert(env.OutF(i) == ((i % 5) == 0 ? 1.0f : 0.0f)); });
    s.ComOk(env.dev, kDevGetRenderTarget, [&env] { return std::vector<uint32_t>{0u, env.out}; });
    s.Host([&env] { assert(env.U32(env.out) == l.bb); });
    s.Com(l.bb, kComRelease, {}, {});
    s.ComOk(l.bb, kSurfGetDesc, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env] { assert(env.U32(env.out + 24u) == 800u && env.U32(env.out + 28u) == 600u); });
    s.ComOk(env.dev, kGetDepthStencilSurface, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env] { l.ds = env.U32(env.out); assert(l.ds); });
    s.ComOk(l.ds, kSurfGetDesc, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env] {
        assert(env.U32(env.out) == kFmtD24S8);
        assert(env.U32(env.out + 24u) == 800u && env.U32(env.out + 28u) == 600u);
    });
    s.Com(l.ds, kComRelease, {}, {});
    // Reset releases what the device holds bound (Bridge::BindRef): a texture whose only
    // reference left is the binding is destroyed; the back buffer keeps its count.
    static uint32_t tex = 0, bb_refs = 0, iid = 0, ppv = 0;
    s.Host([&env] {
        const GuidBytes g = Guid(0x85C31227, 0x3DE5, 0x4F00, {0x9B, 0x3A, 0xF1, 0x1A, 0xC3, 0x8C, 0x18, 0xB5});
        iid = env.e.GuestAlloc(16u);
        ppv = env.e.GuestAlloc(16u);
        assert(iid && ppv);
        env.e.WriteGuestBytes(iid, g.b, sizeof(g.b));
    });
    s.ComOk(env.dev, kCreateTexture, [&env] { return std::vector<uint32_t>{8u, 8u, 1u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
    s.Host([&env] { tex = env.U32(env.out); assert(tex && env.U32(tex + 4u) == 1u); });
    s.ComOk(env.dev, kSetTexture, [] { return std::vector<uint32_t>{3u, tex}; });
    s.Com(tex, kComRelease, {}, [](uint32_t rc) { assert(rc == 1u); });
    s.Host([&env] { bb_refs = env.U32(l.bb + 4u); });
    // Back to 640x480 without auto depth: no depth-stencil, ZENABLE FALSE.
    ResetDevice(s, env, 640, 480, 0, 0);
    s.Host([&env] { assert(env.U32(l.bb + 4u) == bb_refs); });
    s.Com(tex, 0u, [] { return std::vector<uint32_t>{iid, ppv}; }, [&env](uint32_t hr) {
        assert(hr == 0x80004002u && env.U32(ppv) == 0u); // E_NOINTERFACE: destroyed by Reset
    });
    s.Host([] { std::cout << "[test_d3d9_bridge] Reset releases the device's binding references OK.\n"; });
    ExpectViewport(s, env, 0, 0, 640, 480, 0.0f, 1.0f, "second Reset viewport");
    ExpectRs(s, env, 7u, 0u, "Reset ZENABLE without auto depth-stencil");

    // A windowed Reset leaves the device window alone; a full-screen one makes it cover the mode, with
    // no message (Sims 2 shrinks its window by 10 px before asking for full screen).
    static uint32_t fs_hwnd = 0;
    static auto fs_reset = [](Script& sc, Env& en, uint32_t windowed) {
        sc.Host([&en, windowed] {
            const uint32_t p[14] = {640u, 480u, 22u, 1u, 0u, 0u, 1u, fs_hwnd, windowed, 0u, 0u, 0u, 0u, 0u};
            en.e.WriteGuestBytes(en.pp, p, sizeof(p));
        });
        sc.ComOk(en.dev, kDevReset, [&en] { return std::vector<uint32_t>{en.pp}; });
    };
    static auto fs_expect = [](Env& en, int32_t x, int32_t y, int32_t w, int32_t h) {
        macky::win32wnd::Window win;
        const bool found = en.e.Windows().Snapshot(fs_hwnd, &win);
        assert(found && win.x == x && win.y == y && win.w == w && win.h == h);
    };
    s.Host([&env] {
        macky::win32wnd::Window win;
        win.client_is_window = true;
        win.x = 5; win.y = 5; win.w = 630; win.h = 470;
        fs_hwnd = static_cast<uint32_t>(env.e.Windows().CreateWindow(win));
    });
    fs_reset(s, env, 1u);
    s.Host([&env] { fs_expect(env, 5, 5, 630, 470); });
    fs_reset(s, env, 0u);
    s.Host([&env] {
        fs_expect(env, 0, 0, 640, 480);
        std::cout << "[test_d3d9_bridge] full-screen Reset fits the device window OK.\n";
    });
    ResetDevice(s, env, 640, 480, 0, 0);
    s.Com(env.dev, kGetDepthStencilSurface, [&env] { return std::vector<uint32_t>{env.out}; },
          [&env](uint32_t hr) { assert(hr == 0x88760866u && env.U32(env.out) == 0u); }); // D3DERR_NOTFOUND
    s.Com(env.dev, kDevReset, [] { return std::vector<uint32_t>{0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });

    // ---- GetFrontBufferData: the back buffer's pixels land in an A8R8G8B8 SYSTEMMEM surface.
    s.ComOk(l.bb, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, 0u}; });
    s.Host([&env] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        assert(pitch >= 640u * 4u && bits);
        std::vector<uint32_t> row(640);
        for (uint32_t y = 0; y < 480u; ++y) {
            for (uint32_t x = 0; x < 640u; ++x) row[x] = Pattern(x, y);
            env.e.WriteGuestBytes(bits + y * pitch, row.data(), 640u * 4u);
        }
    });
    s.ComOk(l.bb, kSurfUnlockRect, {});
    s.ComOk(env.dev, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtA8R8G8B8, 2u, env.out, 0u}; });
    s.Host([&env] { l.sys = env.U32(env.out); assert(l.sys); });
    s.ComOk(env.dev, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtX8R8G8B8, 2u, env.out, 0u}; });
    s.Host([&env] { l.sys_x8 = env.U32(env.out); assert(l.sys_x8); });
    s.ComOk(env.dev, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{320u, 240u, kFmtA8R8G8B8, 2u, env.out, 0u}; });
    s.Host([&env] { l.sys_small = env.U32(env.out); assert(l.sys_small); });
    auto check_front = [&s, &env](const char* what) {
        s.ComOk(l.sys, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, kLockReadOnly}; });
        s.Host([&env, what] {
            const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
            std::vector<uint32_t> row(640);
            for (uint32_t y = 0; y < 480u; y += 37u) {
                env.e.ReadGuestBytes(bits + y * pitch, row.data(), 640u * 4u);
                for (uint32_t x = 0; x < 640u; x += 13u) {
                    const uint32_t want = Pattern(x, y) | 0xFF000000u;
                    if (row[x] != want) std::cerr << "[test_d3d9_bridge] " << what << " (" << x << "," << y << "): 0x" << std::hex << row[x] << " want 0x" << want << std::dec << "\n";
                    assert(row[x] == want);
                }
            }
        });
        s.ComOk(l.sys, kSurfUnlockRect, {});
    };
    s.ComOk(env.dev, kDevGetFrontBufferData, [] { return std::vector<uint32_t>{0u, l.sys}; });
    check_front("Device::GetFrontBufferData");
    s.ComOk(l.sc, kScGetFrontBufferData, [] { return std::vector<uint32_t>{l.sys}; });
    check_front("SwapChain::GetFrontBufferData");
    s.Com(env.dev, kDevGetFrontBufferData, [] { return std::vector<uint32_t>{0u, l.sys_x8}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.Com(env.dev, kDevGetFrontBufferData, [] { return std::vector<uint32_t>{0u, l.sys_small}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.Com(env.dev, kDevGetFrontBufferData, [] { return std::vector<uint32_t>{1u, l.sys}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });

    // ---- ProcessVertices: XYZ | DIFFUSE -> XYZRHW | DIFFUSE through world * view * proj and the
    // viewport (Reset left view / proj identity and the 640x480 viewport).
    struct InV { float x, y, z; uint32_t c; };
    struct OutV { float x, y, z, rhw; uint32_t c; };
    s.ComOk(env.dev, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{3u * 16u, 0x8u, 0x42u, 1u, env.out, 0u}; });
    s.Host([&env] { l.vb_src = env.U32(env.out); assert(l.vb_src); });
    s.ComOk(env.dev, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{4u * 20u, 0x10u, 0x44u, 2u, env.out, 0u}; });
    s.Host([&env] { l.vb_dst = env.U32(env.out); assert(l.vb_dst); });
    LockWrite(s, env, l.vb_src, 0, 0, 0, [&env](uint32_t p) {
        const InV v[3] = {{0.0f, 0.0f, 0.5f, 0xFF112233u}, {1.0f, 1.0f, 0.0f, 0xFF445566u}, {-1.0f, -1.0f, 1.0f, 0xFF778899u}};
        env.e.WriteGuestBytes(p, v, sizeof(v));
    });
    s.ComOk(env.dev, kSetFVF, [] { return std::vector<uint32_t>{0x42u}; });
    s.ComOk(env.dev, kSetStreamSource, [] { return std::vector<uint32_t>{0u, l.vb_src, 0u, 16u}; });
    // World: x + 0.5 for the first pass.
    s.Host([&env] {
        float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0.5f, 0, 0, 1};
        env.e.WriteGuestBytes(env.mat, m, sizeof(m));
    });
    s.ComOk(env.dev, kSetTransform, [&env] { return std::vector<uint32_t>{kTsWorld, env.mat}; });
    s.ComOk(env.dev, kDevProcessVertices, [] { return std::vector<uint32_t>{0u, 1u, 3u, l.vb_dst, 0u, 0u}; });
    s.ComOk(l.vb_dst, kBufLock, [&env] { return std::vector<uint32_t>{0u, 0u, env.out, kLockReadOnly}; });
    s.Host([&env] {
        OutV o[4];
        env.e.ReadGuestBytes(env.U32(env.out), o, sizeof(o));
        auto near = [](float a, float b) { return std::fabs(a - b) < 1e-3f; };
        // DestIndex 1: vertex 0 of the source lands in slot 1.
        assert(near(o[1].x, 480.0f) && near(o[1].y, 240.0f) && near(o[1].z, 0.5f) && near(o[1].rhw, 1.0f) && o[1].c == 0xFF112233u);
        assert(near(o[2].x, 800.0f) && near(o[2].y, 0.0f) && near(o[2].z, 0.0f) && o[2].c == 0xFF445566u);
        assert(near(o[3].x, 160.0f) && near(o[3].y, 480.0f) && near(o[3].z, 1.0f) && o[3].c == 0xFF778899u);
    });
    s.ComOk(l.vb_dst, kBufUnlock, {});
    // Vertex blending: XYZB1 | DIFFUSE, D3DRS_VERTEXBLEND = 1WEIGHTS, WORLD = identity,
    // WORLDMATRIX(1) = x + 1, weight 0.5 -> x + 0.5.
    s.ComOk(env.dev, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{20u, 0x8u, 0x46u, 1u, env.out, 0u}; });
    s.Host([&env] { l.buf = env.U32(env.out); assert(l.buf); });
    LockWrite(s, env, l.buf, 0, 0, 0, [&env](uint32_t p) {
        const float v[4] = {0.0f, 0.0f, 0.25f, 0.5f};
        const uint32_t c = 0xFFABCDEFu;
        env.e.WriteGuestBytes(p, v, sizeof(v));
        env.e.WriteGuestBytes(p + 16u, &c, 4);
    });
    s.Host([&env] {
        const float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        env.e.WriteGuestBytes(env.mat, id, sizeof(id));
    });
    s.ComOk(env.dev, kSetTransform, [&env] { return std::vector<uint32_t>{kTsWorld, env.mat}; });
    s.Host([&env] {
        const float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 0, 0, 1};
        env.e.WriteGuestBytes(env.mat, m, sizeof(m));
    });
    s.ComOk(env.dev, kSetTransform, [&env] { return std::vector<uint32_t>{kTsWorld + 1u, env.mat}; });
    SetRs(s, env, 151u, 1u); // D3DRS_VERTEXBLEND = D3DVBF_1WEIGHTS
    s.ComOk(env.dev, kSetFVF, [] { return std::vector<uint32_t>{0x46u}; });
    s.ComOk(env.dev, kSetStreamSource, [] { return std::vector<uint32_t>{0u, l.buf, 0u, 20u}; });
    s.ComOk(env.dev, kDevProcessVertices, [] { return std::vector<uint32_t>{0u, 0u, 1u, l.vb_dst, 0u, 0u}; });
    s.ComOk(l.vb_dst, kBufLock, [&env] { return std::vector<uint32_t>{0u, 20u, env.out, kLockReadOnly}; });
    s.Host([&env] {
        OutV o;
        env.e.ReadGuestBytes(env.U32(env.out), &o, sizeof(o));
        assert(std::fabs(o.x - 480.0f) < 1e-3f && std::fabs(o.y - 240.0f) < 1e-3f && std::fabs(o.z - 0.25f) < 1e-3f);
        assert(o.c == 0xFFABCDEFu);
    });
    s.ComOk(l.vb_dst, kBufUnlock, {});
    SetRs(s, env, 151u, 0u);
    // Destination without XYZRHW: D3DERR_INVALIDCALL.
    s.Com(env.dev, kDevProcessVertices, [] { return std::vector<uint32_t>{0u, 0u, 1u, l.vb_src, 0u, 0u}; },
          [](uint32_t hr) { assert(hr == kInvalidCall); });

    // ---- CheckDepthStencilMatch / CheckDeviceFormatConversion validate the formats.
    auto dsm = [&s, &env](uint32_t adapter, uint32_t rt, uint32_t ds, uint32_t want) {
        s.Com(env.d3d9, kD3d9CheckDepthStencilMatch, [adapter, rt, ds] { return std::vector<uint32_t>{adapter, 1u, kFmtX8R8G8B8, rt, ds}; },
              [rt, ds, want](uint32_t hr) {
                  if (hr != want) std::cerr << "[test_d3d9_bridge] CheckDepthStencilMatch(rt " << rt << ", ds " << ds << ") = 0x" << std::hex << hr << std::dec << "\n";
                  assert(hr == want);
              });
    };
    dsm(0, kFmtA8R8G8B8, kFmtD24S8, kOk);
    dsm(0, kFmtX8R8G8B8, kFmtD24S8, kOk);
    dsm(0, kFmtX8R8G8B8, kFmtD16, kOk);
    dsm(0, kFmtA8R8G8B8, kFmtD32, kOk);
    dsm(0, kFmtA16B16G16R16F, kFmtD24S8, kOk);
    dsm(0, kFmtR16F, kFmtD16, kOk);
    dsm(0, kFmtX8R8G8B8, kFmtA8R8G8B8, kNotAvailable);  // colour format as depth-stencil
    dsm(0, kFmtD24S8, kFmtD24S8, kNotAvailable);        // depth format as render target
    dsm(0, kFmtDxt1, kFmtD24S8, kNotAvailable);
    dsm(0, kFmtA8R8G8B8, kFmtIntz, kNotAvailable);
    dsm(1, kFmtA8R8G8B8, kFmtD24S8, kInvalidCall);      // no second adapter
    auto conv = [&s, &env](uint32_t src, uint32_t dst, uint32_t want) {
        s.Com(env.d3d9, kD3d9CheckDeviceFormatConversion, [src, dst] { return std::vector<uint32_t>{0u, 1u, src, dst}; },
              [src, dst, want](uint32_t hr) {
                  if (hr != want) std::cerr << "[test_d3d9_bridge] CheckDeviceFormatConversion(" << src << " -> " << dst << ") = 0x" << std::hex << hr << std::dec << "\n";
                  assert(hr == want);
              });
    };
    conv(kFmtX8R8G8B8, kFmtA8R8G8B8, kOk);
    conv(kFmtA8R8G8B8, kFmtX8R8G8B8, kOk);
    conv(kFmtX8R8G8B8, kFmtX8R8G8B8, kOk);
    conv(kFmtA16B16G16R16F, kFmtA16B16G16R16F, kOk);
    conv(kFmtDxt1, kFmtX8R8G8B8, kNotAvailable);
    conv(kFmtX8R8G8B8, kFmtDxt1, kNotAvailable);
    conv(kFmtR16F, kFmtA8R8G8B8, kOk); // the GPU draw converts between render target formats, floats included
    // ---- FMT-01: CheckDeviceMultiSampleType answers what MetalBackend renders (per colour / depth
    // format, as the Metal device reports it); CreateRenderTarget takes the same and refuses the rest.
    constexpr uint32_t kD3d9CheckDeviceMultiSampleType = 11, kCreateRt = 28, kCreateDs = 29;
    auto msq = [&s, &env](uint32_t adapter, uint32_t fmt, uint32_t type, uint32_t want, uint32_t want_levels) {
        s.Com(env.d3d9, kD3d9CheckDeviceMultiSampleType, [&env, adapter, fmt, type] { return std::vector<uint32_t>{adapter, 1u, fmt, 1u, type, env.out}; },
              [&env, fmt, type, want, want_levels](uint32_t hr) {
                  const uint32_t levels = env.U32(env.out);
                  if (hr != want || levels != want_levels)
                      std::cerr << "[test_d3d9_bridge] CheckDeviceMultiSampleType(fmt " << fmt << ", type " << type << ") = 0x" << std::hex << hr
                                << std::dec << " levels " << levels << "\n";
                  assert(hr == want && levels == want_levels);
              });
    };
    using macky::MetalBackend;
    const bool c2 = MetalBackend::SupportsSampleCount(macky::GpuTextureFormat::BGRA8, 2);
    const bool c4 = MetalBackend::SupportsSampleCount(macky::GpuTextureFormat::BGRA8, 4);
    const bool c8 = MetalBackend::SupportsSampleCount(macky::GpuTextureFormat::BGRA8, 8);
    const bool d4 = MetalBackend::SupportsDepthSampleCount(4);
    msq(0, kFmtX8R8G8B8, 0u, kOk, 1u);
    msq(0, kFmtX8R8G8B8, 2u, c2 ? kOk : kNotAvailable, c2 ? 1u : 0u);
    msq(0, kFmtA8R8G8B8, 4u, c4 ? kOk : kNotAvailable, c4 ? 1u : 0u);
    msq(0, kFmtX8R8G8B8, 8u, c8 ? kOk : kNotAvailable, c8 ? 1u : 0u);
    msq(0, kFmtD24S8, 4u, d4 ? kOk : kNotAvailable, d4 ? 1u : 0u);
    const uint32_t nm = (c2 ? 1u : 0u) + (c4 ? 1u : 0u) + (c8 ? 1u : 0u);
    msq(0, kFmtX8R8G8B8, 1u, nm ? kOk : kNotAvailable, nm); // NONMASKABLE: one level per count
    msq(0, kFmtX8R8G8B8, 3u, kNotAvailable, 0u);
    msq(0, 114u, 4u, kNotAvailable, 0u);                   // R32F: resolve not promised
    msq(0, kFmtDxt1, 4u, kNotAvailable, 0u);
    msq(0, kFmtX8R8G8B8, 17u, kInvalidCall, 0u);
    msq(1, kFmtX8R8G8B8, 4u, kInvalidCall, 0u);
    static uint32_t ms_rt = 0, ms_ds = 0;
    if (c4 && d4) {
        s.ComOk(env.dev, kCreateRt, [&env] { return std::vector<uint32_t>{64u, 64u, kFmtX8R8G8B8, 4u, 0u, 0u, env.out, 0u}; });
        s.Host([&env] { ms_rt = env.U32(env.out); assert(ms_rt); });
        s.ComOk(ms_rt, kSurfGetDesc, [&env] { return std::vector<uint32_t>{env.out}; });
        s.Host([&env] { assert(env.U32(env.out + 16u) == 4u && env.U32(env.out + 20u) == 0u); }); // MultiSampleType / Quality
        s.ComOk(ms_rt, kComRelease, {});
        s.ComOk(env.dev, kCreateDs, [&env] { return std::vector<uint32_t>{64u, 64u, kFmtD24S8, 1u, 0u, 0u, env.out, 0u}; }); // NONMASKABLE q0
        s.Host([&env] { ms_ds = env.U32(env.out); assert(ms_ds); });
        s.ComOk(ms_ds, kComRelease, {});
    }
    s.Com(env.dev, kCreateRt, [&env] { return std::vector<uint32_t>{64u, 64u, kFmtX8R8G8B8, 3u, 0u, 0u, env.out, 0u}; },
          [](uint32_t hr) { assert(hr == kNotAvailable); });
    s.Com(env.dev, kCreateRt, [&env] { return std::vector<uint32_t>{64u, 64u, kFmtX8R8G8B8, 4u, 1u, 0u, env.out, 0u}; }, // quality 1 of 1
          [](uint32_t hr) { assert(hr == kNotAvailable); });
    s.Host([] { std::cout << "[test_d3d9_bridge] Lote 11-B: GetRasterStatus, scissor reset, Reset, GetFrontBufferData, ProcessVertices, CheckDepthStencilMatch, CheckDeviceMultiSampleType OK.\n"; });
}

// ---- PRES-01 / PRES-03 / DEV-06 / DEV-11: D3DPRESENT_PARAMETERS, swap chains, display mode ------

constexpr uint32_t kDevCreateAdditionalSwapChain = 13, kDevGetNumberOfSwapChains = 15, kDevGetDisplayMode = 8,
                   kDevSetSoftwareVP = 77, kDevGetSoftwareVP = 78, kDevGetCreationParameters = 9;
constexpr uint32_t kScGetBackBuffer = 5, kScGetDisplayMode = 7, kScGetPresentParameters = 9, kScPresent = 3;

struct Pres {
    uint32_t bb[3]{}, sc = 0, sc2 = 0, extra_bb = 0, hwnd = 0;
};

void WritePp(Script& s, Env& env, uint32_t w, uint32_t h, uint32_t count, uint32_t swap, uint32_t windowed, uint32_t interval) {
    s.Host([&env, w, h, count, swap, windowed, interval] {
        const uint32_t p[14] = {w, h, 0u, count, 0u, 0u, swap, 0u, windowed, 0u, 0u, 0u, 0u, interval};
        env.e.WriteGuestBytes(env.pp, p, sizeof(p));
    });
}

void SetPixel0(Script& s, Env& env, const uint32_t& surf, uint32_t value) {
    s.ComOk(surf, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, 0u}; });
    s.Host([&env, value] {
        const uint32_t bits = env.U32(env.out + 4u);
        assert(bits);
        env.e.WriteGuestBytes(bits, &value, 4);
    });
    s.ComOk(surf, kSurfUnlockRect, {});
}

void ExpectPixel0(Script& s, Env& env, const uint32_t& surf, uint32_t value, const char* what) {
    s.ComOk(surf, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, kLockReadOnly}; });
    s.Host([&env, value, what] {
        const uint32_t bits = env.U32(env.out + 4u);
        uint32_t got = 0;
        assert(bits && env.e.ReadGuestU32(bits, got));
        if (got != value) std::cerr << "[test_d3d9_bridge] " << what << ": pixel 0x" << std::hex << got << ", expected 0x" << value << std::dec << "\n";
        assert(got == value);
    });
    s.ComOk(surf, kSurfUnlockRect, {});
}

void BuildPresentationScript(Script& s, Env& env) {
    static Pres pr;

    // ---- DEV-11: the BehaviorFlags are kept; GetSoftwareVertexProcessing starts from them
    // (the device was created with D3DCREATE_SOFTWARE_VERTEXPROCESSING) and the switch round-trips.
    s.ComOk(env.dev, kDevGetCreationParameters, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env] { assert(env.U32(env.out + 12u) == 0x20u); });
    s.Com(env.dev, kDevGetSoftwareVP, [] { return std::vector<uint32_t>{}; }, [](uint32_t v) { assert(v == 1u); });
    s.ComOk(env.dev, kDevSetSoftwareVP, [] { return std::vector<uint32_t>{0u}; });
    s.Com(env.dev, kDevGetSoftwareVP, [] { return std::vector<uint32_t>{}; }, [](uint32_t v) { assert(v == 0u); });
    s.ComOk(env.dev, kDevSetSoftwareVP, [] { return std::vector<uint32_t>{1u}; });
    s.Com(env.dev, kDevGetSoftwareVP, [] { return std::vector<uint32_t>{}; }, [](uint32_t v) { assert(v == 1u); });

    // ---- Reset validates D3DPRESENT_PARAMETERS like CreateDevice (Wine tests/device.c:12370-12395).
    auto bad = [&s, &env](uint32_t count, uint32_t swap, uint32_t interval, const char* what) {
        WritePp(s, env, 320u, 200u, count, swap, 1u, interval);
        s.Com(env.dev, kDevReset, [&env] { return std::vector<uint32_t>{env.pp}; }, [what](uint32_t hr) {
            if (hr != kInvalidCall) std::cerr << "[test_d3d9_bridge] Reset(" << what << ") hr=0x" << std::hex << hr << std::dec << "\n";
            assert(hr == kInvalidCall);
        });
    };
    bad(1u, 0u, 0u, "SwapEffect 0");
    bad(1u, 4u, 0u, "SwapEffect OVERLAY");
    bad(2u, 3u, 0u, "COPY with 2 back buffers");
    bad(4u, 1u, 0u, "4 back buffers");
    bad(1u, 1u, 3u, "PresentationInterval 3");

    // ---- Windowed 0x0 is the client area of the device window, read again on every Reset (wined3d
    // swapchain_state_init; the Steam build of The Sims 2 creates its device this way).
    s.Host([&env] {
        macky::win32wnd::Window w;
        w.client_is_window = true;
        w.w = 1604; w.h = 1008;
        pr.hwnd = static_cast<uint32_t>(env.e.Windows().CreateWindow(w));
        assert(pr.hwnd);
    });
    auto fit = [&s, &env](int32_t w, int32_t h, uint32_t want_w, uint32_t want_h) {
        s.Host([&env, w, h] {
            std::lock_guard<std::mutex> lock(env.e.Windows().Mutex());
            macky::win32wnd::Window* win = env.e.Windows().FindLocked(pr.hwnd);
            assert(win);
            win->w = w; win->h = h;
        });
        WritePp(s, env, 0u, 0u, 1u, 1u, 1u, 0u);
        s.Host([&env] { env.e.WriteGuestU32(env.pp + 28u, pr.hwnd); });
        s.ComOk(env.dev, kDevReset, [&env] { return std::vector<uint32_t>{env.pp}; });
        s.Host([&env, want_w, want_h] { assert(env.U32(env.pp) == want_w && env.U32(env.pp + 4u) == want_h); });
        ExpectViewport(s, env, 0, 0, want_w, want_h, 0.0f, 1.0f, "Reset 0x0 viewport");
    };
    fit(1604, 1008, 1604u, 1008u);
    fit(1280, 720, 1280u, 720u); // the window was resized
    fit(0, 0, 8u, 8u);           // empty client area
    // A size the game does give stays, whatever the window measures.
    WritePp(s, env, 320u, 200u, 1u, 1u, 1u, 0u);
    s.Host([&env] { env.e.WriteGuestU32(env.pp + 28u, pr.hwnd); });
    s.ComOk(env.dev, kDevReset, [&env] { return std::vector<uint32_t>{env.pp}; });
    s.Host([&env] { assert(env.U32(env.pp) == 320u && env.U32(env.pp + 4u) == 200u); });
    s.Host([&env] {
        env.e.Windows().RemoveWindow(pr.hwnd);
        std::cout << "[test_d3d9_bridge] windowed Reset 0x0 = client area of the device window OK.\n";
    });

    // ---- BackBufferCount 3, FLIP: Reset reads it back, GetBackBuffer(0..2) are three distinct surfaces.
    WritePp(s, env, 64u, 48u, 3u, 2u, 1u, 0u);
    s.ComOk(env.dev, kDevReset, [&env] { return std::vector<uint32_t>{env.pp}; });
    s.Host([&env] { assert(env.U32(env.pp + 12u) == 3u && env.U32(env.pp + 24u) == 2u); }); // count / swap kept
    for (uint32_t i = 0; i < 3; ++i) {
        s.ComOk(env.dev, kGetBackBuffer, [&env, i] { return std::vector<uint32_t>{0u, i, 0u, env.out}; });
        s.Host([&env, i] { pr.bb[i] = env.U32(env.out); assert(pr.bb[i]); });
    }
    s.Host([] { assert(pr.bb[0] != pr.bb[1] && pr.bb[1] != pr.bb[2] && pr.bb[0] != pr.bb[2]); });
    // Out of range: INVALIDCALL and the output pointer comes back NULL (device level).
    s.Host([&env] { env.e.WriteGuestU32(env.out, 0xDEADBEEFu); });
    s.Com(env.dev, kGetBackBuffer, [&env] { return std::vector<uint32_t>{0u, 3u, 0u, env.out}; },
          [&env](uint32_t hr) { assert(hr == kInvalidCall && env.U32(env.out) == 0u); });
    s.Com(env.dev, kGetBackBuffer, [&env] { return std::vector<uint32_t>{1u, 0u, 0u, env.out}; },
          [&env](uint32_t hr) { assert(hr == kInvalidCall && env.U32(env.out) == 0u); });
    s.Com(env.dev, kDevGetSwapChain, [&env] { return std::vector<uint32_t>{1u, env.out}; },
          [&env](uint32_t hr) { assert(hr == kInvalidCall && env.U32(env.out) == 0u); });

    // ---- The same buffers through the implicit swap chain, and its present parameters.
    s.ComOk(env.dev, kDevGetSwapChain, [&env] { return std::vector<uint32_t>{0u, env.out}; });
    s.Host([&env] { pr.sc = env.U32(env.out); assert(pr.sc); });
    s.ComOk(pr.sc, kScGetBackBuffer, [&env] { return std::vector<uint32_t>{2u, 0u, env.out}; });
    s.Host([&env] { assert(env.U32(env.out) == pr.bb[2]); });
    s.Host([&env] { env.e.WriteGuestU32(env.out, 0xDEADBEEFu); });
    s.Com(pr.sc, kScGetBackBuffer, [&env] { return std::vector<uint32_t>{3u, 0u, env.out}; },
          [&env](uint32_t hr) { assert(hr == kInvalidCall && env.U32(env.out) == 0xDEADBEEFu); }); // swap chain: left alone
    s.ComOk(pr.sc, kScGetPresentParameters, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env] { assert(env.U32(env.out + 12u) == 3u && env.U32(env.out + 24u) == 2u && env.U32(env.out) == 64u); });

    // ---- Present rotates the contents: buffer i takes buffer i+1's, the last one the old buffer 0's.
    SetPixel0(s, env, pr.bb[0], 0xFF0000AAu);
    SetPixel0(s, env, pr.bb[1], 0xFF0000BBu);
    SetPixel0(s, env, pr.bb[2], 0xFF0000CCu);
    s.ComOk(env.dev, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
    ExpectPixel0(s, env, pr.bb[0], 0xFF0000BBu, "rotation: buffer 0 after Present");
    ExpectPixel0(s, env, pr.bb[1], 0xFF0000CCu, "rotation: buffer 1 after Present");
    ExpectPixel0(s, env, pr.bb[2], 0xFF0000AAu, "rotation: buffer 2 after Present");
    s.ComOk(pr.sc, kScPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u, 0u}; });
    ExpectPixel0(s, env, pr.bb[0], 0xFF0000CCu, "rotation: swap chain Present");

    // ---- CreateAdditionalSwapChain: its own buffers, GetSwapChain never returns it.
    WritePp(s, env, 32u, 24u, 2u, 1u, 1u, 0u);
    s.ComOk(env.dev, kDevCreateAdditionalSwapChain, [&env] { return std::vector<uint32_t>{env.pp, env.out}; });
    s.Host([&env] {
        pr.sc2 = env.U32(env.out);
        assert(pr.sc2 && pr.sc2 != pr.sc);
        assert(env.U32(env.pp + 12u) == 2u && env.U32(env.pp + 28u) == 0u); // count kept, hDeviceWindow back as 0
    });
    s.ComOk(pr.sc2, kScGetBackBuffer, [&env] { return std::vector<uint32_t>{0u, 0u, env.out}; });
    s.Host([&env] {
        pr.extra_bb = env.U32(env.out);
        assert(pr.extra_bb && pr.extra_bb != pr.bb[0] && pr.extra_bb != pr.bb[1] && pr.extra_bb != pr.bb[2]);
    });
    s.ComOk(pr.sc2, kScGetBackBuffer, [&env] { return std::vector<uint32_t>{1u, 0u, env.out}; });
    s.Host([&env] { assert(env.U32(env.out) != pr.extra_bb && env.U32(env.out) != 0u); });
    s.Com(pr.sc2, kScGetBackBuffer, [&env] { return std::vector<uint32_t>{2u, 0u, env.out}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.ComOk(pr.sc2, kScGetPresentParameters, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env] { assert(env.U32(env.out) == 32u && env.U32(env.out + 12u) == 2u); });
    s.ComOk(pr.sc2, kScPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u, 0u}; });
    s.Com(env.dev, kDevGetNumberOfSwapChains, [] { return std::vector<uint32_t>{}; }, [](uint32_t n) { assert(n == 1u); }); // implicit chains only
    // Invalid additional chains: full screen, COPY with 2 buffers.
    WritePp(s, env, 32u, 24u, 1u, 1u, 0u, 0u);
    s.Com(env.dev, kDevCreateAdditionalSwapChain, [&env] { return std::vector<uint32_t>{env.pp, env.out}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    WritePp(s, env, 32u, 24u, 2u, 3u, 1u, 0u);
    s.Com(env.dev, kDevCreateAdditionalSwapChain, [&env] { return std::vector<uint32_t>{env.pp, env.out}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    // Releasing the chain releases its buffers: the one we hold a reference on survives it.
    s.Com(pr.sc2, kComRelease, [] { return std::vector<uint32_t>{}; }, [](uint32_t rc) { assert(rc == 0u); });
    s.ComOk(pr.extra_bb, kSurfGetDesc, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Com(pr.extra_bb, kComRelease, [] { return std::vector<uint32_t>{}; }, [](uint32_t rc) { assert(rc == 0u); });

    // ---- BackBufferCount back to 1 on Reset: buffers 1.. are gone; windowed GetDisplayMode = desktop.
    WritePp(s, env, 640u, 480u, 0u, 1u, 1u, 0u); // count 0 reads back as 1
    s.ComOk(env.dev, kDevReset, [&env] { return std::vector<uint32_t>{env.pp}; });
    s.Host([&env] { assert(env.U32(env.pp + 12u) == 1u); });
    s.Host([&env] { env.e.WriteGuestU32(env.out, 0xDEADBEEFu); });
    s.Com(env.dev, kGetBackBuffer, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, env.out}; },
          [&env](uint32_t hr) { assert(hr == kInvalidCall && env.U32(env.out) == 0u); });
    s.ComOk(env.dev, kDevGetDisplayMode, [&env] { return std::vector<uint32_t>{0u, env.out}; });
    s.Host([&env] {
        uint32_t dw = 0, dh = 0;
        macky::GetHostPrimaryDisplaySize(dw, dh);
        if (env.U32(env.out) != dw || env.U32(env.out + 4u) != dh)
            std::cerr << "[test_d3d9_bridge] GetDisplayMode " << env.U32(env.out) << "x" << env.U32(env.out + 4u) << " desktop " << dw << "x" << dh << "\n";
        assert(env.U32(env.out) == dw && env.U32(env.out + 4u) == dh && env.U32(env.out + 8u) == 60u &&
               env.U32(env.out + 12u) == kFmtX8R8G8B8);
    });
    s.Com(env.dev, kDevGetDisplayMode, [&env] { return std::vector<uint32_t>{1u, env.out}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    // Full screen: the mode asked for (size, refresh, format).
    s.Host([&env] {
        const uint32_t p[14] = {800u, 600u, kFmtX8R8G8B8, 1u, 0u, 0u, 1u, 0u, 0u, 0u, 0u, 0u, 75u, 1u};
        env.e.WriteGuestBytes(env.pp, p, sizeof(p));
    });
    s.ComOk(env.dev, kDevReset, [&env] { return std::vector<uint32_t>{env.pp}; });
    s.ComOk(pr.sc, kScGetDisplayMode, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env] {
        assert(env.U32(env.out) == 800u && env.U32(env.out + 4u) == 600u && env.U32(env.out + 8u) == 75u &&
               env.U32(env.out + 12u) == kFmtX8R8G8B8);
    });
    // Leave the device as the next scripts expect it: windowed 640x480, one buffer.
    WritePp(s, env, 640u, 480u, 1u, 1u, 1u, 0u);
    s.ComOk(env.dev, kDevReset, [&env] { return std::vector<uint32_t>{env.pp}; });
    s.Host([] { std::cout << "[test_d3d9_bridge] PRES-01/03, DEV-06, DEV-11: present parameters, swap chain buffers and rotation, display mode OK.\n"; });
}

// CreateDevice with a windowed 0x0 back buffer: the client area of the focus window (hDeviceWindow 0). Runs last:
// a new device takes over the host's one layer from the devices of the other scripts.
void BuildCreateWindowedSizeScript(Script& s, Env& env) {
    static uint32_t hwnd = 0;
    s.Host([&env] {
        macky::win32wnd::Window w;
        w.client_is_window = true;
        w.w = 1604; w.h = 1008;
        hwnd = static_cast<uint32_t>(env.e.Windows().CreateWindow(w));
    });
    WritePp(s, env, 0u, 0u, 1u, 1u, 1u, 0u);
    s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, hwnd, 0x20u, env.pp, env.out}; });
    s.Host([&env] {
        assert(env.U32(env.pp) == 1604u && env.U32(env.pp + 4u) == 1008u && env.U32(env.pp + 28u) == hwnd);
        env.e.Windows().RemoveWindow(hwnd);
        std::cout << "[test_d3d9_bridge] windowed CreateDevice 0x0 = client area of the focus window OK.\n";
    });
}

// GetFrontBufferData on the Metal device: a GPU clear, Present, then the pixels read back from the GPU.
void BuildLote11bGpuScript(Script& s, Env& env) {
    static uint32_t sys = 0;
    s.ComOk(env.dev_gpu, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtA8R8G8B8, 2u, env.out, 0u}; });
    s.Host([&env] { sys = env.U32(env.out); assert(sys); });
    s.ComOk(env.dev_gpu, kBeginScene, {});
    s.ComOk(env.dev_gpu, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF336699u, FloatBits(1.0f), 0u}; });
    s.ComOk(env.dev_gpu, kEndScene, {});
    s.ComOk(env.dev_gpu, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
    s.ComOk(env.dev_gpu, kDevGetFrontBufferData, [] { return std::vector<uint32_t>{0u, sys}; });
    s.ComOk(sys, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, kLockReadOnly}; });
    s.Host([&env] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        for (uint32_t y : {0u, 240u, 479u})
            for (uint32_t x : {0u, 320u, 639u}) {
                uint32_t px = 0;
                env.e.ReadGuestBytes(bits + y * pitch + x * 4u, &px, 4);
                if (px != 0xFF336699u) std::cerr << "[test_d3d9_bridge] GPU GetFrontBufferData (" << x << "," << y << "): 0x" << std::hex << px << std::dec << "\n";
                assert(px == 0xFF336699u);
            }
    });
    s.ComOk(sys, kSurfUnlockRect, {});
    s.Host([] { std::cout << "[test_d3d9_bridge] GetFrontBufferData reads the GPU-drawn back buffer OK.\n"; });
}

// ---- Lote B (DEV-01/02/03): surface copies on the GPU, in order with the frame's draws.
// "draw -> StretchRect to a texture -> draw sampling that texture" (the Sims 2 plumbob pattern):
// the copy must see every earlier draw, later draws must see the copy, a copy taken later in the
// same frame must not leak into a draw recorded before it, and the copy must not disturb the
// depth buffer the scene keeps using. Also LINEAR / POINT stretching, ColorFill in order,
// UpdateSurface into a render-target texture, GetRenderTargetData of a float target (raw bytes)
// and the INVALIDCALL cases of the D3D9 documentation. Runs on Metal 4 and, with
// MACKY_GPU_LEGACY=1, on Metal 3. With the copies on the CPU (before Lote B) both paths drew
// the yellow quad over the blue one: the copy marked the destination's stale depth mirror newer
// and the next sample of the texture uploaded it into the bound depth-stencil.
void BuildCopyGpuScript(Script& s, Env& env) {
    constexpr uint32_t kGetSurfaceLevel = 18, kUpdateSurface = 30, kStretchRect = 34, kColorFill = 35;
    constexpr uint32_t kGetBackBufferC = kGetBackBuffer, kCreateOffscreen = kCreateOffscreenPlainSurface, kGrtd = kGetRenderTargetData,
                       kDrawUP = kDrawPrimitiveUP;
    static uint32_t dev = 0, bb = 0, sys = 0, sys_small = 0, ctex = 0, csurf = 0, plain = 0, up = 0, frt = 0, fsys = 0, quads = 0, rect = 0;
    static std::vector<uint32_t> px;
    s.Host([&env] {
        unsetenv("MACKY_USE_SOFTRASTER");
        const uint32_t p[14] = {640u, 480u, kFmtX8R8G8B8, 1u, 0u, 0u, 1u, 0u, 1u, 1u, kFmtD24S8, 0u, 0u, 0u};
        env.e.WriteGuestBytes(env.pp, p, sizeof(p));
        quads = env.e.GuestAlloc(16u * 4u * 28u);
        rect = env.e.GuestAlloc(256u);
        assert(quads && rect);
    });
    s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, 0x20u, env.pp, env.out}; });
    s.Host([&env] { dev = env.U32(env.out); assert(dev); });
    s.ComOk(dev, kGetBackBufferC, [&env] { return std::vector<uint32_t>{0u, 0u, 0u, env.out}; });
    s.Host([&env] { bb = env.U32(env.out); assert(bb); });
    s.ComOk(dev, kCreateOffscreen, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtX8R8G8B8, 2u, env.out, 0u}; });
    s.Host([&env] { sys = env.U32(env.out); assert(sys); });
    s.ComOk(dev, kCreateOffscreen, [&env] { return std::vector<uint32_t>{32u, 32u, kFmtX8R8G8B8, 2u, env.out, 0u}; });
    s.Host([&env] { sys_small = env.U32(env.out); assert(sys_small); });
    s.ComOk(dev, kCreateOffscreen, [&env] { return std::vector<uint32_t>{64u, 64u, kFmtA8R8G8B8, 0u, env.out, 0u}; }); // DEFAULT plain
    s.Host([&env] { plain = env.U32(env.out); assert(plain); });
    s.ComOk(dev, kCreateOffscreen, [&env] { return std::vector<uint32_t>{4u, 4u, kFmtA8R8G8B8, 2u, env.out, 0u}; }); // UpdateSurface source
    s.Host([&env] { up = env.U32(env.out); assert(up); });
    s.ComOk(dev, kCreateTexture, [&env] { return std::vector<uint32_t>{256u, 256u, 1u, 1u, kFmtA8R8G8B8, 0u, env.out, 0u}; }); // RT texture
    s.Host([&env] { ctex = env.U32(env.out); assert(ctex); });
    s.ComOk(ctex, kGetSurfaceLevel, [&env] { return std::vector<uint32_t>{0u, env.out}; });
    s.Host([&env] { csurf = env.U32(env.out); assert(csurf); });
    s.ComOk(dev, kCreateRenderTarget, [&env] { return std::vector<uint32_t>{4u, 4u, kFmtA16B16G16R16F, 0u, 0u, 0u, env.out, 0u}; });
    s.Host([&env] { frt = env.U32(env.out); assert(frt); });
    s.ComOk(dev, kCreateOffscreen, [&env] { return std::vector<uint32_t>{4u, 4u, kFmtA16B16G16R16F, 2u, env.out, 0u}; });
    s.Host([&env] { fsys = env.U32(env.out); assert(fsys); });
    // UpdateSurface source: 4 x 4 cyan.
    s.ComOk(up, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, 0u}; });
    s.Host([&env] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        const uint32_t row[4] = {0xFF00FFFFu, 0xFF00FFFFu, 0xFF00FFFFu, 0xFF00FFFFu};
        for (uint32_t y = 0; y < 4; ++y) env.e.WriteGuestBytes(bits + y * pitch, row, sizeof(row));
    });
    s.ComOk(up, kSurfUnlockRect, {});

    // Quads (strip TL, TR, BL, BR, FVF XYZRHW | DIFFUSE | TEX1), 4 vertices (112 bytes) each.
    s.Host([&env] {
        const float k = 30.0f / 256.0f; // 30 texels of the 256 x 256 copy texture (it covers the scene below)
        auto q = [&env](uint32_t i, float l, float t, float r, float b, float z, uint32_t c, float u1) {
            const UvVtx v[4] = {{l, t, z, 1, c, 0, 0}, {r, t, z, 1, c, u1, 0}, {l, b, z, 1, c, 0, u1}, {r, b, z, 1, c, u1, u1}};
            env.e.WriteGuestBytes(quads + i * 112u, v, sizeof(v));
        };
        q(0, 100, 100, 130, 130, 0.2f, 0xFF00FF00u, 0); // "tree": green, near
        q(1, 200, 100, 230, 130, 0.5f, 0xFFFFFFFFu, k); // samples copy 1
        q(2, 90, 90, 140, 140, 0.9f, 0xFFFF0000u, 0);   // "background": red, far, around and behind the tree
        q(3, 100, 100, 115, 130, 0.1f, 0xFF0000FFu, 0); // blue in front of the tree's left half
        q(4, 250, 100, 280, 130, 0.5f, 0xFFFFFFFFu, k); // samples copy 2
        q(5, 410, 300, 430, 320, 0.5f, 0xFFFFFFFFu, 0); // white, half over the ColorFill
        q(6, 100, 100, 130, 110, 0.15f, 0xFFFFFF00u, 0); // yellow, between the blue (0.1) and the tree (0.2)
    });
    // rect slot n (16 bytes each) = {l, t, r, b}
    auto set_rect = [&s, &env](uint32_t n, int32_t l, int32_t t, int32_t r, int32_t b) {
        s.Host([&env, n, l, t, r, b] { const int32_t v[4] = {l, t, r, b}; env.e.WriteGuestBytes(rect + n * 16u, v, 16); });
    };
    auto rs = [&s](uint32_t st, uint32_t v) { s.ComOk(dev, kSetRenderState, [st, v] { return std::vector<uint32_t>{st, v}; }); };
    auto draw = [&s](uint32_t i) { s.ComOk(dev, kDrawUP, [i] { return std::vector<uint32_t>{5u, 2u, quads + i * 112u, 28u}; }); };
    auto tex = [&s](uint32_t* t) { s.ComOk(dev, kSetTexture, [t] { return std::vector<uint32_t>{0u, t ? *t : 0u}; }); };
    auto stretch = [&s](const uint32_t* src, int sr, const uint32_t* dst, int dr, uint32_t filter, uint32_t want = kOk) {
        s.Com(dev, kStretchRect,
              [src, dst, sr, dr, filter] {
                  return std::vector<uint32_t>{*src, sr < 0 ? 0u : rect + static_cast<uint32_t>(sr) * 16u, *dst,
                                               dr < 0 ? 0u : rect + static_cast<uint32_t>(dr) * 16u, filter};
              },
              [want](uint32_t hr) {
                  if (hr != want) std::cerr << "[test_d3d9_bridge] StretchRect hr=0x" << std::hex << hr << ", expected 0x" << want << std::dec << "\n";
                  assert(hr == want);
              });
    };
    auto expect_hr = [](uint32_t want, const char* what) {
        return [want, what](uint32_t hr) {
            if (hr != want) std::cerr << "[test_d3d9_bridge] " << what << " hr=0x" << std::hex << hr << ", expected 0x" << want << std::dec << "\n";
            assert(hr == want);
        };
    };

    s.ComOk(dev, kSetPixelShader, [] { return std::vector<uint32_t>{0u}; });
    s.ComOk(dev, kSetVertexShader, [] { return std::vector<uint32_t>{0u}; });
    s.ComOk(dev, kSetFVF, [] { return std::vector<uint32_t>{0x144u}; });
    rs(22, 1);  // CULLMODE NONE
    rs(137, 0); // LIGHTING off
    rs(7, 1);   // ZENABLE
    rs(14, 1);  // ZWRITEENABLE
    rs(23, 4);  // ZFUNC LESSEQUAL
    s.ComOk(dev, kBeginScene, {});
    // The copy texture was a render target before (render-to-texture earlier in the frame, as
    // games do with their reflection / effect textures): it has a GPU target and a CPU mirror.
    s.ComOk(dev, kSetRenderTarget, [] { return std::vector<uint32_t>{0u, csurf}; });
    s.ComOk(dev, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF404040u, FloatBits(1.0f), 0u}; });
    tex(nullptr);
    draw(5);
    s.ComOk(dev, kSetRenderTarget, [] { return std::vector<uint32_t>{0u, bb}; });
    s.ComOk(dev, kClear, [] { return std::vector<uint32_t>{0u, 0u, 3u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    draw(0);                                // tree
    set_rect(0, 100, 100, 130, 130);
    set_rect(1, 0, 0, 30, 30);
    stretch(&bb, 0, &csurf, 1, 1);          // copy 1: must contain the tree
    tex(&ctex);
    draw(1);                                // samples copy 1
    tex(nullptr);
    draw(2);                                // background: the depth buffer must still hide it behind the tree
    draw(3);                                // blue in front of the left half
    stretch(&bb, 0, &csurf, 1, 1);          // copy 2: left half blue, right half green
    tex(&ctex);
    draw(4);                                // samples copy 2
    tex(nullptr);
    draw(6);                                // depth test against the blue and the tree, after the copies
    // ColorFill of the copy texture after draw 4 sampled it: draw 4 keeps copy 2.
    set_rect(2, 0, 0, 1, 2);
    set_rect(3, 1, 0, 3, 2); // texel column 2 too: LINEAR at the rect's edge blends with its neighbour (clamp to the texture, not the rect)
    s.Com(dev, kColorFill, [] { return std::vector<uint32_t>{csurf, rect + 32u, 0xFFFF0000u}; }, expect_hr(kOk, "ColorFill red"));
    s.Com(dev, kColorFill, [] { return std::vector<uint32_t>{csurf, rect + 48u, 0xFFFFFF00u}; }, expect_hr(kOk, "ColorFill yellow"));
    set_rect(4, 0, 0, 2, 1);
    set_rect(5, 300, 200, 340, 220);
    set_rect(6, 300, 230, 340, 250);
    stretch(&csurf, 4, &bb, 5, 2);          // 2 -> 40 texels, D3DTEXF_LINEAR
    stretch(&csurf, 4, &bb, 6, 1);          // 2 -> 40 texels, D3DTEXF_POINT
    // ColorFill of the back buffer, then a draw over half of it.
    set_rect(7, 400, 300, 420, 320);
    s.Com(dev, kColorFill, [] { return std::vector<uint32_t>{bb, rect + 112u, 0xFFFF00FFu}; }, expect_hr(kOk, "ColorFill bb"));
    draw(5);
    // UpdateSurface into the render-target texture, then copied to the back buffer.
    s.Host([&env] { const int32_t pt[2] = {40, 40}; env.e.WriteGuestBytes(rect + 240u, pt, 8); });
    s.Com(dev, kUpdateSurface, [] { return std::vector<uint32_t>{up, 0u, csurf, rect + 240u}; }, expect_hr(kOk, "UpdateSurface"));
    set_rect(8, 40, 40, 44, 44);
    set_rect(9, 500, 100, 504, 104);
    stretch(&csurf, 8, &bb, 9, 0);
    s.ComOk(dev, kEndScene, {});

    // Read back the frame.
    s.ComOk(dev, kGrtd, [] { return std::vector<uint32_t>{bb, sys}; });
    s.ComOk(sys, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, kLockReadOnly}; });
    s.Host([&env] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        px.assign(640u * 480u, 0u);
        for (uint32_t y = 0; y < 480u; ++y) env.e.ReadGuestBytes(bits + y * pitch, &px[y * 640u], 640u * 4u);
    });
    s.ComOk(sys, kSurfUnlockRect, {});
    s.Host([] {
        auto at = [](uint32_t x, uint32_t y) { return px[y * 640u + x] & 0xFFFFFFu; };
        bool ok = true;
        auto want = [&](const char* what, uint32_t x, uint32_t y, uint32_t rgb) {
            if (!Near(at(x, y), rgb, 2)) {
                std::cerr << "[test_d3d9_bridge] copy_order " << what << " at (" << x << "," << y << "): 0x" << std::hex << at(x, y)
                          << ", expected 0x" << rgb << std::dec << "\n";
                ok = false;
            }
        };
        want("background around the tree", 95, 95, 0xFF0000u);
        want("tree kept by depth after the copy (no hole)", 122, 115, 0x00FF00u);
        want("blue in front", 107, 115, 0x0000FFu);
        want("draw after copy 1 samples the tree (left)", 207, 115, 0x00FF00u);
        want("draw after copy 1 samples the tree (right)", 222, 115, 0x00FF00u);
        want("draw after copy 2 samples blue (left)", 257, 115, 0x0000FFu);
        want("draw after copy 2 samples green (right)", 272, 115, 0x00FF00u);
        want("ColorFill after draw 4 does not leak into it", 251, 101, 0x0000FFu);
        want("depth after the copies: blue stays in front of yellow", 107, 105, 0x0000FFu);
        want("depth after the copies: yellow in front of the tree", 122, 105, 0xFFFF00u);
        want("POINT stretch left", 319, 240, 0xFF0000u);
        want("POINT stretch right", 320, 240, 0xFFFF00u);
        want("LINEAR stretch, far left", 302, 210, 0xFF0000u);
        want("LINEAR stretch, far right", 337, 210, 0xFFFF00u);
        const uint32_t g319 = (at(319, 210) >> 8) & 0xFFu, g320 = (at(320, 210) >> 8) & 0xFFu;
        if (g319 < 100 || g319 > 155 || g320 < 100 || g320 > 155 || g320 <= g319) {
            std::cerr << "[test_d3d9_bridge] copy_order LINEAR stretch centre: G " << g319 << ", " << g320 << " (expected ~121, ~134)\n";
            ok = false;
        }
        want("ColorFill", 405, 310, 0xFF00FFu);
        want("draw after ColorFill", 415, 310, 0xFFFFFFu);
        want("UpdateSurface reached the RT texture", 501, 101, 0x00FFFFu);
        assert(ok && "GPU surface copies out of order or wrong");
    });

    // INVALIDCALL cases (D3D9 documentation of each method; DXVK D3D9DeviceEx validates the same).
    set_rect(10, 600, 0, 700, 10);
    set_rect(11, 20, 20, 40, 40);
    set_rect(12, 0, 0, 10, 10);
    stretch(&bb, 10, &csurf, -1, 1, kInvalidCall);    // source rect outside the surface
    stretch(&csurf, 12, &csurf, 11, 1, kInvalidCall); // stretching within one surface
    stretch(&bb, -1, &plain, -1, 1, kInvalidCall);    // off-screen plain destination, source is not one
    stretch(&bb, 0, &csurf, 1, 3, kInvalidCall);      // D3DTEXF_ANISOTROPIC
    stretch(&sys, -1, &bb, -1, 1, kInvalidCall);      // SYSTEMMEM source
    s.Com(dev, kGrtd, [] { return std::vector<uint32_t>{bb, sys_small}; }, expect_hr(kInvalidCall, "GetRenderTargetData size mismatch"));
    s.Com(dev, kUpdateSurface, [] { return std::vector<uint32_t>{up, 0u, sys, 0u}; }, expect_hr(kInvalidCall, "UpdateSurface to SYSTEMMEM"));
    s.Com(dev, kColorFill, [] { return std::vector<uint32_t>{sys, 0u, 0u}; }, expect_hr(kInvalidCall, "ColorFill SYSTEMMEM"));

    // Float render target: GetRenderTargetData returns the target's own bytes (A16B16G16R16F).
    s.Com(dev, kColorFill, [] { return std::vector<uint32_t>{frt, 0u, 0xFF808080u}; }, expect_hr(kOk, "ColorFill float RT"));
    s.ComOk(dev, kGrtd, [] { return std::vector<uint32_t>{frt, fsys}; });
    s.ComOk(fsys, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, kLockReadOnly}; });
    s.Host([&env] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        assert(pitch >= 32u);
        uint16_t h[4] = {};
        env.e.ReadGuestBytes(bits + 3u * pitch + 3u * 8u, h, 8);
        // 128 / 255 = 0.50196 -> half 0x3804; alpha 1.0 -> 0x3C00. R, G, B, A in memory order.
        const bool ok = std::abs(h[0] - 0x3804) <= 1 && std::abs(h[1] - 0x3804) <= 1 && std::abs(h[2] - 0x3804) <= 1 && h[3] == 0x3C00;
        if (!ok) std::cerr << "[test_d3d9_bridge] float GetRenderTargetData: " << std::hex << h[0] << " " << h[1] << " " << h[2] << " " << h[3] << std::dec << "\n";
        assert(ok);
    });
    s.ComOk(fsys, kSurfUnlockRect, {});
    s.ComOk(dev, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
    s.Host([] {
        setenv("MACKY_USE_SOFTRASTER", "1", 1);
        std::cout << "[test_d3d9_bridge] copy_order: StretchRect / ColorFill / UpdateSurface / GetRenderTargetData in order with the draws OK.\n";
    });
}

// ---- Batch B pending items + Queries (Q-01..Q-03):
//  * StretchRect between depth-stencil surfaces as a GPU blit (depth copied, in order with the
//    draws) and its D3D9 restrictions (same format, whole surface, outside BeginScene);
//  * D3DTEXF_LINEAR on the CPU path of StretchRect (soft device), same texel-centre bilinear as
//    the GPU;
//  * CheckDeviceFormatConversion announcing the conversions the GPU does (floats included);
//  * D3DQUERYTYPE_VCACHE (D3DDEVINFO_VCACHE as DXVK answers on an NVIDIA adapter), EVENT, and the
//    types that stay D3DERR_NOTAVAILABLE.
void BuildStretchDepthQueryScript(Script& s, Env& env, bool gpu_ok) {
    constexpr uint32_t kStretchRect = 34, kColorFill = 35;
    constexpr uint32_t kQueryGetDataSize = 5;
    static uint32_t dev = 0, bb = 0, sys = 0, dsa = 0, dsb = 0, dsc = 0, quads = 0, rect = 0, data = 0, q4 = 0, q8 = 0;
    static std::vector<uint32_t> px;
    auto expect_hr = [](uint32_t want, const char* what) {
        return [want, what](uint32_t hr) {
            if (hr != want) std::cerr << "[test_d3d9_bridge] " << what << " hr=0x" << std::hex << hr << ", expected 0x" << want << std::dec << "\n";
            assert(hr == want);
        };
    };
    // CheckDeviceFormatConversion: every render target format converts into every other one.
    auto conv = [&s, &env](uint32_t src, uint32_t dst, uint32_t want) {
        s.Com(env.d3d9, kD3d9CheckDeviceFormatConversion, [src, dst] { return std::vector<uint32_t>{0u, 1u, src, dst}; },
              [src, dst, want](uint32_t hr) {
                  if (hr != want) std::cerr << "[test_d3d9_bridge] CheckDeviceFormatConversion(" << src << " -> " << dst << ") = 0x" << std::hex << hr << std::dec << "\n";
                  assert(hr == want);
              });
    };
    conv(kFmtR16F, kFmtA8R8G8B8, kOk);
    conv(kFmtA16B16G16R16F, kFmtX8R8G8B8, kOk);
    conv(kFmtA8R8G8B8, kFmtA16B16G16R16F, kOk);
    conv(114u, kFmtR16F, kOk);                  // R32F -> R16F
    conv(kFmtD24S8, kFmtX8R8G8B8, kNotAvailable); // a depth format is not a StretchRect colour source
    conv(kFmtDxt1, kFmtA8R8G8B8, kNotAvailable);
    conv(kFmtA8R8G8B8, kFmtDxt1, kNotAvailable);

    if (gpu_ok) {
        s.Host([&env] {
            unsetenv("MACKY_USE_SOFTRASTER");
            const uint32_t p[14] = {640u, 480u, kFmtX8R8G8B8, 1u, 0u, 0u, 1u, 0u, 1u, 1u, kFmtD24S8, 0u, 0u, 0u};
            env.e.WriteGuestBytes(env.pp, p, sizeof(p));
            quads = env.e.GuestAlloc(4u * 20u * 2u);
            rect = env.e.GuestAlloc(64u);
            data = env.e.GuestAlloc(32u);
            assert(quads && rect && data);
            // XYZRHW | DIFFUSE strips (TL, TR, BL, BR): z 0.7 white behind the copied depth (0.5),
            // z 0.3 red in front of it.
            auto q = [&env](uint32_t i, float l, float t, float r, float b, float z, uint32_t c) {
                const TVtx v[4] = {{l, t, z, 1, c}, {r, t, z, 1, c}, {l, b, z, 1, c}, {r, b, z, 1, c}};
                env.e.WriteGuestBytes(quads + i * 80u, v, sizeof(v));
            };
            q(0, 100, 100, 130, 130, 0.7f, 0xFFFFFFFFu);
            q(1, 200, 100, 230, 130, 0.3f, 0xFFFF0000u);
        });
        s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, 0x20u, env.pp, env.out}; });
        s.Host([&env] { dev = env.U32(env.out); assert(dev); });
        s.ComOk(dev, kGetBackBuffer, [&env] { return std::vector<uint32_t>{0u, 0u, 0u, env.out}; });
        s.Host([&env] { bb = env.U32(env.out); assert(bb); });
        s.ComOk(dev, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtX8R8G8B8, 2u, env.out, 0u}; });
        s.Host([&env] { sys = env.U32(env.out); assert(sys); });
        s.ComOk(dev, kCreateDepthStencilSurface, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtD24S8, 0u, 0u, 0u, env.out, 0u}; });
        s.Host([&env] { dsa = env.U32(env.out); assert(dsa); });
        s.ComOk(dev, kCreateDepthStencilSurface, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtD24S8, 0u, 0u, 0u, env.out, 0u}; });
        s.Host([&env] { dsb = env.U32(env.out); assert(dsb); });
        s.ComOk(dev, kCreateDepthStencilSurface, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtD16, 0u, 0u, 0u, env.out, 0u}; });
        s.Host([&env] { dsc = env.U32(env.out); assert(dsc); });
        auto rs = [&s](uint32_t st, uint32_t v) { s.ComOk(dev, kSetRenderState, [st, v] { return std::vector<uint32_t>{st, v}; }); };
        s.ComOk(dev, kSetPixelShader, [] { return std::vector<uint32_t>{0u}; });
        s.ComOk(dev, kSetVertexShader, [] { return std::vector<uint32_t>{0u}; });
        s.ComOk(dev, kSetFVF, [] { return std::vector<uint32_t>{0x44u}; });
        rs(22, 1);  // CULLMODE NONE
        rs(137, 0); // LIGHTING off
        rs(7, 1);   // ZENABLE
        rs(14, 1);  // ZWRITEENABLE
        rs(23, 4);  // ZFUNC LESSEQUAL
        // Surface A holds depth 0.5 (clear), surface B is untouched (depth 1.0).
        s.ComOk(dev, kSetDepthStencilSurface, [] { return std::vector<uint32_t>{dsa}; });
        s.ComOk(dev, kBeginScene, {});
        s.ComOk(dev, kClear, [] { return std::vector<uint32_t>{0u, 0u, 3u, 0xFF000000u, FloatBits(0.5f), 0u}; });
        // Inside a scene: D3DERR_INVALIDCALL (MSDN; DXVK: m_inScene).
        s.Com(dev, kStretchRect, [] { return std::vector<uint32_t>{dsa, 0u, dsb, 0u, 0u}; }, expect_hr(kInvalidCall, "StretchRect depth in a scene"));
        s.ComOk(dev, kEndScene, {});
        s.Host([&env] { const int32_t r[4] = {0, 0, 100, 100}; env.e.WriteGuestBytes(rect, r, 16); });
        s.Com(dev, kStretchRect, [] { return std::vector<uint32_t>{dsa, rect, dsb, rect, 0u}; }, expect_hr(kInvalidCall, "StretchRect depth, partial rect"));
        s.Com(dev, kStretchRect, [] { return std::vector<uint32_t>{dsa, 0u, dsc, 0u, 0u}; }, expect_hr(kInvalidCall, "StretchRect depth, other format"));
        s.Com(dev, kStretchRect, [] { return std::vector<uint32_t>{dsa, 0u, bb, 0u, 0u}; }, expect_hr(kInvalidCall, "StretchRect depth -> colour"));
        s.Com(dev, kStretchRect, [] { return std::vector<uint32_t>{dsa, 0u, dsb, 0u, 0u}; }, expect_hr(kOk, "StretchRect depth A -> B"));
        // The copy is a snapshot: clearing A afterwards (depth 0) does not reach B.
        s.ComOk(dev, kBeginScene, {});
        s.ComOk(dev, kClear, [] { return std::vector<uint32_t>{0u, 0u, 2u, 0u, FloatBits(0.0f), 0u}; });
        s.ComOk(dev, kEndScene, {});
        // Draw with B: the white quad (z 0.7) loses against the copied 0.5, the red one (0.3) wins.
        s.ComOk(dev, kSetDepthStencilSurface, [] { return std::vector<uint32_t>{dsb}; });
        s.ComOk(dev, kBeginScene, {});
        s.ComOk(dev, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
        s.ComOk(dev, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, quads, 20u}; });
        s.ComOk(dev, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{5u, 2u, quads + 80u, 20u}; });
        s.ComOk(dev, kEndScene, {});
        s.ComOk(dev, kGetRenderTargetData, [] { return std::vector<uint32_t>{bb, sys}; });
        s.ComOk(sys, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, kLockReadOnly}; });
        s.Host([&env] {
            const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
            px.assign(640u * 480u, 0u);
            for (uint32_t y = 0; y < 480u; ++y) env.e.ReadGuestBytes(bits + y * pitch, &px[y * 640u], 640u * 4u);
        });
        s.ComOk(sys, kSurfUnlockRect, {});
        s.Host([] {
            const uint32_t hidden = px[115u * 640u + 115u] & 0xFFFFFFu, visible = px[115u * 640u + 215u] & 0xFFFFFFu;
            if (hidden != 0x000000u || visible != 0xFF0000u)
                std::cerr << "[test_d3d9_bridge] depth StretchRect: hidden quad 0x" << std::hex << hidden << " (want 0), visible quad 0x" << visible
                          << " (want 0xff0000)" << std::dec << "\n";
            assert(hidden == 0x000000u && "the copied depth did not hide the far quad");
            assert(visible == 0xFF0000u && "the near quad was lost");
        });
        s.ComOk(dev, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });

        // Queries. EVENT: real on Metal (already covered by p1_frame); VCACHE: D3DDEVINFO_VCACHE.
        s.ComOk(dev, kCreateQuery, [&env] { return std::vector<uint32_t>{4u, env.out}; });
        s.Host([&env] { q4 = env.U32(env.out); assert(q4); });
        s.Com(q4, kQueryGetDataSize, [] { return std::vector<uint32_t>{}; }, expect_hr(16u, "VCACHE GetDataSize"));
        s.ComOk(q4, kQueryIssue, [] { return std::vector<uint32_t>{1u}; });
        s.Host([&env] { const uint32_t z[4] = {0, 0, 0, 0}; env.e.WriteGuestBytes(data, z, 16); });
        s.ComOk(q4, kQueryGetData, [] { return std::vector<uint32_t>{data, 16u, 1u}; });
        s.Host([&env] {
            uint32_t v[4] = {};
            env.e.ReadGuestBytes(data, v, 16);
            if (v[0] != 0x48434143u || v[1] != 1u || v[2] != 16u || v[3] != 7u)
                std::cerr << "[test_d3d9_bridge] VCACHE data: " << std::hex << v[0] << " " << v[1] << " " << v[2] << " " << v[3] << std::dec << "\n";
            assert(v[0] == 0x48434143u && v[1] == 1u && v[2] == 16u && v[3] == 7u); // 'CACH', vertex cache, 16 vertices, 7
        });
        s.ComOk(dev, kCreateQuery, [&env] { return std::vector<uint32_t>{8u, env.out}; });
        s.Host([&env] { q8 = env.U32(env.out); assert(q8); });
        for (uint32_t t : {5u, 6u, 7u, 13u, 14u, 15u, 16u, 17u, 18u, 19u})
            s.Com(dev, kCreateQuery, [t, &env] { return std::vector<uint32_t>{t, env.out}; }, expect_hr(kNotAvailable, "CreateQuery of an unsupported type"));
        s.Host([] {
            setenv("MACKY_USE_SOFTRASTER", "1", 1);
            std::cout << "[test_d3d9_bridge] stretch_depth_query: depth-stencil StretchRect on the GPU, format conversions, VCACHE / EVENT / NOTAVAILABLE queries OK.\n";
        });
    }

    // LINEAR on the CPU path (soft device): 2 x 1 red | yellow stretched to 40 x 2, as on the GPU.
    static uint32_t cdev = 0, csrc = 0, cdst = 0, csys = 0;
    s.Host([&env] { setenv("MACKY_USE_SOFTRASTER", "1", 1); });
    s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, 0x20u, env.pp, env.out}; });
    s.Host([&env] { cdev = env.U32(env.out); assert(cdev); });
    s.ComOk(cdev, kCreateRenderTarget, [&env] { return std::vector<uint32_t>{2u, 1u, kFmtA8R8G8B8, 0u, 0u, 0u, env.out, 0u}; });
    s.Host([&env] { csrc = env.U32(env.out); assert(csrc); });
    s.ComOk(cdev, kCreateRenderTarget, [&env] { return std::vector<uint32_t>{40u, 2u, kFmtA8R8G8B8, 0u, 0u, 0u, env.out, 0u}; });
    s.Host([&env] { cdst = env.U32(env.out); assert(cdst); });
    s.ComOk(cdev, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{40u, 2u, kFmtA8R8G8B8, 2u, env.out, 0u}; });
    s.Host([&env] { csys = env.U32(env.out); assert(csys); });
    s.Host([&env] {
        if (!rect) rect = env.e.GuestAlloc(64u);
        const int32_t r[8] = {0, 0, 1, 1, 1, 0, 2, 1};
        env.e.WriteGuestBytes(rect, r, sizeof(r));
    });
    s.Com(cdev, kColorFill, [] { return std::vector<uint32_t>{csrc, rect, 0xFFFF0000u}; }, expect_hr(kOk, "CPU ColorFill red"));
    s.Com(cdev, kColorFill, [] { return std::vector<uint32_t>{csrc, rect + 16u, 0xFFFFFF00u}; }, expect_hr(kOk, "CPU ColorFill yellow"));
    s.Com(cdev, kStretchRect, [] { return std::vector<uint32_t>{csrc, 0u, cdst, 0u, 2u}; }, expect_hr(kOk, "CPU StretchRect LINEAR"));
    s.ComOk(cdev, kGetRenderTargetData, [] { return std::vector<uint32_t>{cdst, csys}; });
    s.ComOk(csys, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, kLockReadOnly}; });
    s.Host([&env] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        auto at = [&](uint32_t x, uint32_t y) { uint32_t p = 0; env.e.ReadGuestBytes(bits + y * pitch + x * 4u, &p, 4); return p; };
        const uint32_t g19 = (at(19, 1) >> 8) & 0xFFu, g20 = (at(20, 1) >> 8) & 0xFFu;
        const bool ok = (at(0, 0) & 0xFFFFFFu) == 0xFF0000u && (at(39, 1) & 0xFFFFFFu) == 0xFFFF00u && std::abs(static_cast<int>(g19) - 121) <= 2 &&
                        std::abs(static_cast<int>(g20) - 134) <= 2 && (at(19, 1) >> 24) == 0xFFu;
        if (!ok)
            std::cerr << "[test_d3d9_bridge] CPU LINEAR StretchRect: x0 0x" << std::hex << at(0, 0) << " x39 0x" << at(39, 1) << std::dec << " G19 " << g19 << " G20 " << g20
                      << " (expected ~121, ~134)\n";
        assert(ok);
        std::cout << "[test_d3d9_bridge] CPU StretchRect D3DTEXF_LINEAR (bilinear, texel centres) OK.\n";
    });
    s.ComOk(csys, kSurfUnlockRect, {});
}

// ---- The device holds its own reference on bound objects (Sims2EP9: SetTexture(0, tex);
// tex->Release(); then QI(IID_IDirect3DTexture9) at 0x6beda2 on the still-bound texture).
void BuildBindRefScript(Script& s, Env& env) {
    constexpr uint32_t kQi = 0, kRelease = 2, kGetTexture = 64;
    constexpr uint32_t kGetRenderTarget = 38, kNoInterface = 0x80004002u;
    static uint32_t iid = 0, ppv = 0, tex = 0, rt = 0;
    auto refs = [&env](uint32_t obj) { return env.U32(obj + 4u); };
    s.Host([&env] {
        const GuidBytes g = Guid(0x85C31227, 0x3DE5, 0x4F00, {0x9B, 0x3A, 0xF1, 0x1A, 0xC3, 0x8C, 0x18, 0xB5});
        iid = env.e.GuestAlloc(16u);
        ppv = env.e.GuestAlloc(16u);
        assert(iid && ppv);
        env.e.WriteGuestBytes(iid, g.b, sizeof(g.b));
    });
    // The back buffer / auto depth-stencil carry the device's binding reference: GetX + Release
    // must not destroy them.
    s.ComOk(env.dev, kGetRenderTarget, [&env] { return std::vector<uint32_t>{0u, env.out}; });
    s.Host([&env, refs] { rt = env.U32(env.out); assert(rt && refs(rt) >= 2u); });
    s.Com(rt, kRelease, {}, [](uint32_t rc) { assert(rc >= 1u); });

    // CreateTexture(8, 8, 1, 0, A8R8G8B8, MANAGED) -> refs 1. SetTexture(0, tex) -> 2. Release -> 1, alive.
    s.ComOk(env.dev, kSetTexture, [] { return std::vector<uint32_t>{0u, 0u}; });
    s.ComOk(env.dev, kCreateTexture, [&env] { return std::vector<uint32_t>{8u, 8u, 1u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
    s.Host([&env, refs] { tex = env.U32(env.out); assert(tex && refs(tex) == 1u); });
    s.ComOk(env.dev, kSetTexture, [] { return std::vector<uint32_t>{0u, tex}; });
    s.Host([refs] { assert(refs(tex) == 2u); });
    s.ComOk(env.dev, kSetTexture, [] { return std::vector<uint32_t>{0u, tex}; }); // same object: no extra ref
    s.Host([refs] { assert(refs(tex) == 2u); });
    s.Com(tex, kRelease, {}, [](uint32_t rc) { assert(rc == 1u); });
    s.Com(tex, kQi, [] { return std::vector<uint32_t>{iid, ppv}; }, [&env](uint32_t hr) {
        assert(hr == kOk);
        assert(env.U32(ppv) == tex);
    });
    s.Com(tex, kRelease, {}, [](uint32_t rc) { assert(rc == 1u); });
    s.ComOk(env.dev, kGetTexture, [&env] { return std::vector<uint32_t>{0u, env.out}; });
    s.Host([&env, refs] { assert(env.U32(env.out) == tex && refs(tex) == 2u); });
    // Unbind: the device's reference goes; the GetTexture reference is the last one.
    s.ComOk(env.dev, kSetTexture, [] { return std::vector<uint32_t>{0u, 0u}; });
    s.Host([refs] { assert(refs(tex) == 1u); });
    s.Com(tex, kRelease, {}, [](uint32_t rc) { assert(rc == 0u); });
    s.Com(tex, kQi, [] { return std::vector<uint32_t>{iid, ppv}; }, [&env](uint32_t hr) {
        assert(hr == kNoInterface); // destroyed: Bridge::Find fails
        assert(env.U32(ppv) == 0u);
    });
    s.Host([] { std::cout << "[test_d3d9_bridge] SetTexture holds a device reference (bind / rebind / unbind) OK.\n"; });
}


// ---- COM contract, P3 rows (docs/d3d9-brechas.md Lote E): private data, level refcounts, GetContainer,
// LockBox boxes, SetLOD / SetPriority on non-managed resources, AutoGenFilterType, clip status, palettes,
// N-patch mode, patches, SetDialogBoxMode, CheckDeviceFormat of bump / R8G8B8 / palettized, CheckDeviceType.
void BuildContractScript(Script& s, Env& env) {
    constexpr uint32_t kRelease = 2, kSetPrivateData = 4, kGetPrivateData = 5, kFreePrivateData = 6, kSetPriority = 7,
                       kGetPriority = 8, kSetLOD = 11, kGetLOD = 12, kSetAutoGen = 14, kGetAutoGen = 15,
                       kGetSurfaceLevel = 18, kCreateVolumeTexture = 24;
    constexpr uint32_t kMoreData = 0x887600ABu, kNotFound = 0x88760866u;
    constexpr uint32_t kDevSetDialogBoxMode = 20, kDevSetClipStatus = 62, kDevGetClipStatus = 63, kDevSetPalette = 71,
                       kDevGetPalette = 72, kDevSetNPatch = 79, kDevGetNPatch = 80, kDevDrawRectPatch = 115,
                       kDevDeletePatch = 117;
    constexpr uint32_t kD3d9CheckDeviceType = 9;
    constexpr uint32_t kFmtR8G8B8 = 20, kFmtV8U8 = 60, kFmtL6V5U5 = 61, kFmtX8L8V8U8 = 62, kFmtP8 = 41, kFmtA8P8 = 40;
    static uint32_t buf = 0, guid = 0, guid2 = 0, tex = 0, surf = 0, vol = 0, voltex = 0, volv = 0, iid_tex = 0, got = 0;
    static uint32_t pal = 0, pal_out = 0;
    s.Host([&env] {
        buf = env.e.GuestAlloc(1200u);
        guid = env.e.GuestAlloc(16u);
        guid2 = env.e.GuestAlloc(16u);
        iid_tex = env.e.GuestAlloc(16u);
        pal = env.e.GuestAlloc(1024u);
        pal_out = env.e.GuestAlloc(1024u);
        assert(buf && guid && guid2 && iid_tex && pal && pal_out);
        const GuidBytes g1 = Guid(0x12345678, 0x1111, 0x2222, {1, 2, 3, 4, 5, 6, 7, 8});
        const GuidBytes g2 = Guid(0x87654321, 0x3333, 0x4444, {8, 7, 6, 5, 4, 3, 2, 1});
        const GuidBytes it = Guid(0x85C31227, 0x3DE5, 0x4F00, {0x9B, 0x3A, 0xF1, 0x1A, 0xC3, 0x8C, 0x18, 0xB5});
        env.e.WriteGuestBytes(guid, g1.b, 16);
        env.e.WriteGuestBytes(guid2, g2.b, 16);
        env.e.WriteGuestBytes(iid_tex, it.b, 16);
        std::vector<uint32_t> p(256);
        for (uint32_t i = 0; i < 256; ++i) p[i] = 0xFF000000u | (i * 0x010203u);
        env.e.WriteGuestBytes(pal, p.data(), 1024u);
    });
    auto refs = [&env](uint32_t obj) { return env.U32(obj + 4u); };

    // DEFAULT-pool texture 8x8 (non-managed) and a 4x4x4 MANAGED volume texture with 3 levels.
    s.ComOk(env.dev, kCreateTexture, [&env] { return std::vector<uint32_t>{8u, 8u, 0u, 0u, kFmtA8R8G8B8, 0u, env.out, 0u}; });
    s.Host([&env] { tex = env.U32(env.out); assert(tex); });
    s.ComOk(env.dev, kCreateVolumeTexture, [&env] { return std::vector<uint32_t>{4u, 4u, 4u, 3u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
    s.Host([&env] { voltex = env.U32(env.out); assert(voltex); });

    // ---- RES-02 private data: copy by value, MOREDATA / size query, NOTFOUND, replace, free.
    s.Host([&env] { const uint32_t d[3] = {0xA1A1A1A1u, 0xB2B2B2B2u, 0xC3C3C3C3u}; env.e.WriteGuestBytes(buf, d, sizeof(d)); });
    s.Com(tex, kSetPrivateData, [] { return std::vector<uint32_t>{guid, buf, 12u, 0u}; }, [](uint32_t hr) { assert(hr == kOk); });
    s.Host([&env] { // the caller's buffer changes: the stored copy must not
        const uint32_t d[3] = {0, 0, 0};
        env.e.WriteGuestBytes(buf, d, sizeof(d));
        env.e.WriteGuestU32(buf + 64u, 12u);
    });
    s.Com(tex, kGetPrivateData, [] { return std::vector<uint32_t>{guid, 0u, buf + 64u}; }, [&env](uint32_t hr) { // pData NULL: size only
        assert(hr == kOk && env.U32(buf + 64u) == 12u);
    });
    s.Host([&env] { env.e.WriteGuestU32(buf + 64u, 4u); });
    s.Com(tex, kGetPrivateData, [] { return std::vector<uint32_t>{guid, buf + 128u, buf + 64u}; }, [&env](uint32_t hr) {
        assert(hr == kMoreData && env.U32(buf + 64u) == 12u);
    });
    s.Host([&env] { env.e.WriteGuestU32(buf + 64u, 12u); });
    s.Com(tex, kGetPrivateData, [] { return std::vector<uint32_t>{guid, buf + 128u, buf + 64u}; }, [&env](uint32_t hr) {
        assert(hr == kOk && env.U32(buf + 128u) == 0xA1A1A1A1u && env.U32(buf + 136u) == 0xC3C3C3C3u);
    });
    s.Com(tex, kGetPrivateData, [] { return std::vector<uint32_t>{guid2, buf + 128u, buf + 64u}; }, [](uint32_t hr) { assert(hr == kNotFound); });
    s.Com(tex, kSetPrivateData, [] { return std::vector<uint32_t>{guid, buf, 4u, 0u}; }, [](uint32_t hr) { assert(hr == kOk); }); // replaces
    s.Host([&env] { env.e.WriteGuestU32(buf + 64u, 16u); });
    s.Com(tex, kGetPrivateData, [] { return std::vector<uint32_t>{guid, buf + 128u, buf + 64u}; }, [&env](uint32_t hr) { assert(hr == kOk && env.U32(buf + 64u) == 4u); });
    s.Com(tex, kSetPrivateData, [] { return std::vector<uint32_t>{guid, buf, 4u, 2u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); }); // unknown flag
    s.Com(tex, kSetPrivateData, [] { return std::vector<uint32_t>{guid, 0u, 4u, 0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); }); // pData NULL
    s.Com(tex, kSetPrivateData, [] { return std::vector<uint32_t>{guid, buf, 8u, 1u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); }); // IUNKNOWN, wrong size
    s.Com(tex, kFreePrivateData, [] { return std::vector<uint32_t>{guid}; }, [](uint32_t hr) { assert(hr == kOk); });
    s.Com(tex, kFreePrivateData, [] { return std::vector<uint32_t>{guid}; }, [](uint32_t hr) { assert(hr == kNotFound); });
    // D3DSPD_IUNKNOWN with a bridge object (the volume texture): one reference while stored, +1 on Get.
    s.Host([&env, refs] { env.e.WriteGuestU32(buf, voltex); assert(refs(voltex) == 1u); });
    s.Com(tex, kSetPrivateData, [] { return std::vector<uint32_t>{guid, buf, 4u, 1u}; }, [refs](uint32_t hr) { assert(hr == kOk && refs(voltex) == 2u); });
    s.Host([&env] { env.e.WriteGuestU32(buf + 64u, 4u); });
    s.Com(tex, kGetPrivateData, [] { return std::vector<uint32_t>{guid, buf + 128u, buf + 64u}; }, [&env, refs](uint32_t hr) {
        assert(hr == kOk && env.U32(buf + 128u) == voltex && refs(voltex) == 3u);
    });
    s.Com(voltex, kRelease, {}, [](uint32_t rc) { assert(rc == 2u); });
    s.Com(tex, kFreePrivateData, [] { return std::vector<uint32_t>{guid}; }, [refs](uint32_t hr) { assert(hr == kOk && refs(voltex) == 1u); });
    // A volume level (IDirect3DVolume9) takes private data too.
    s.ComOk(voltex, 18, [&env] { return std::vector<uint32_t>{1u, env.out}; }); // GetVolumeLevel(1)
    s.Host([&env, refs] { volv = env.U32(env.out); assert(volv && refs(volv) == 1u && refs(voltex) == 2u); });
    s.Host([&env] { env.e.WriteGuestU32(buf, 0xFEEDu); });
    s.Com(volv, kSetPrivateData, [] { return std::vector<uint32_t>{guid, buf, 4u, 0u}; }, [](uint32_t hr) { assert(hr == kOk); });
    s.Host([&env] { env.e.WriteGuestU32(buf + 64u, 4u); });
    s.Com(volv, kGetPrivateData, [] { return std::vector<uint32_t>{guid, buf + 128u, buf + 64u}; }, [&env](uint32_t hr) { assert(hr == kOk && env.U32(buf + 128u) == 0xFEEDu); });

    // ---- Level refcounts: a level keeps its container alive; GetContainer answers by IID.
    s.Com(voltex, kRelease, {}, [](uint32_t rc) { assert(rc == 1u); }); // the texture is held only by its level now
    s.Com(volv, 8, [&env] { return std::vector<uint32_t>{env.out}; }, [&env](uint32_t hr) { // GetDesc: level 1 of 4x4x4 = 2x2x2
        assert(hr == kOk && env.U32(env.out) == kFmtA8R8G8B8 && env.U32(env.out + 4u) == 2u);
        assert(env.U32(env.out + 16u) == 2u && env.U32(env.out + 20u) == 2u && env.U32(env.out + 24u) == 2u);
    });
    s.Com(volv, 7, [&env] { return std::vector<uint32_t>{iid_tex, env.out}; }, [](uint32_t hr) { assert(hr == 0x80004002u); }); // not a 2D texture: E_NOINTERFACE (Wine volume.c:106)
    s.Com(volv, 7, [] { return std::vector<uint32_t>{iid_tex, 0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });          // NULL out
    s.Com(volv, kRelease, {}, [](uint32_t rc) { assert(rc == 0u); }); // last reference of the level: the texture goes too
    // Surface level of a 2D texture: GetContainer(IID_IDirect3DTexture9) = the texture, +1 ref on it.
    s.ComOk(tex, kGetSurfaceLevel, [&env] { return std::vector<uint32_t>{0u, env.out}; });
    s.Host([&env, refs] { surf = env.U32(env.out); assert(surf && refs(tex) == 2u && refs(surf) == 1u); });
    s.Com(surf, 11, [&env] { return std::vector<uint32_t>{iid_tex, env.out}; }, [&env, refs](uint32_t hr) {
        assert(hr == kOk && env.U32(env.out) == tex && refs(tex) == 3u);
    });
    s.Com(tex, kRelease, {}, [](uint32_t rc) { assert(rc == 2u); }); // GetContainer's reference
    s.Com(surf, 3, [] { return std::vector<uint32_t>{0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); }); // GetDevice(NULL)
    s.Com(tex, kRelease, {}, [](uint32_t rc) { assert(rc == 1u); }); // the creation reference: the level keeps the texture alive
    s.Com(surf, 12, [&env] { return std::vector<uint32_t>{env.out}; }, [&env](uint32_t hr) { assert(hr == kOk && env.U32(env.out + 24u) == 8u); });
    s.Com(surf, kRelease, {}, [](uint32_t rc) { assert(rc == 0u); }); // level's last reference: texture destroyed with it

    // ---- GetContainer family: surface type x riid (Sims2EP9 probes IID_IDirect3DTexture9 between 0xdd4597 and
    // 0xdd45dd, FUN_00dd42f7). Wine d3d9 surface.c:197-211: the container's QueryInterface result; a container
    // without the riid answers E_NOINTERFACE (never INVALIDCALL); INVALIDCALL only for a NULL ppContainer.
    {
        struct IidRow { const char* name; GuidBytes g; };
        static const IidRow kIids[] = {
            {"IUnknown", Guid(0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46})},
            {"Device9", Guid(0xD0223B96, 0xBF7A, 0x43FD, {0x92, 0xBD, 0xA4, 0x3B, 0x0D, 0x82, 0xB9, 0xEB})},
            {"Resource9", Guid(0x05EEC05D, 0x8F7D, 0x4362, {0xB9, 0x99, 0xD1, 0xBA, 0xF3, 0x57, 0xC7, 0x04})},
            {"BaseTexture9", Guid(0x580CA87E, 0x1D3C, 0x4D54, {0x99, 0x1D, 0xB7, 0xD3, 0xE3, 0xC2, 0x98, 0xCE})},
            {"Texture9", Guid(0x85C31227, 0x3DE5, 0x4F00, {0x9B, 0x3A, 0xF1, 0x1A, 0xC3, 0x8C, 0x18, 0xB5})},
            {"CubeTexture9", Guid(0xFFF32F81, 0xD953, 0x473A, {0x92, 0x23, 0x93, 0xD6, 0x52, 0xAB, 0xA9, 0x3F})},
            {"VolumeTexture9", Guid(0x2518526C, 0xE789, 0x4111, {0xA7, 0xB9, 0x47, 0xEF, 0x32, 0x8D, 0x13, 0xE6})},
            {"Surface9", Guid(0x0CFBAF3A, 0x9FF6, 0x429A, {0x99, 0xB3, 0xA2, 0x79, 0x6A, 0xF8, 0xB8, 0x9B})},
            {"SwapChain9", Guid(0x794950F2, 0xADFC, 0x458A, {0x90, 0x5E, 0x10, 0xA1, 0x0B, 0x0B, 0x50, 0x3B})},
        };
        constexpr int kN = sizeof(kIids) / sizeof(kIids[0]);
        // Bit i of a mask = kIids[i] is accepted by that container.
        constexpr uint32_t kMaskTex = (1u << 0) | (1u << 2) | (1u << 3) | (1u << 4);
        constexpr uint32_t kMaskCube = (1u << 0) | (1u << 2) | (1u << 3) | (1u << 5);
        constexpr uint32_t kMaskDev = (1u << 0) | (1u << 1);
        constexpr uint32_t kMaskBackBuffer = (1u << 0) | (1u << 1) | (1u << 8); // swap chain (Wine) and device
        static uint32_t gc_iid[kN] = {}, gc_tex = 0, gc_cube = 0, gc_surf[7] = {}, gc_cont[7] = {};
        static const uint32_t kMasks[7] = {kMaskTex, kMaskTex, kMaskCube, kMaskCube, kMaskDev, kMaskDev, kMaskBackBuffer};
        s.Host([&env] {
            for (int i = 0; i < kN; ++i) {
                gc_iid[i] = env.e.GuestAlloc(16u);
                assert(gc_iid[i]);
                env.e.WriteGuestBytes(gc_iid[i], kIids[i].g.b, 16u);
            }
        });
        s.ComOk(env.dev, kCreateTexture, [&env] { return std::vector<uint32_t>{8u, 8u, 2u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
        s.Host([&env] { gc_tex = env.U32(env.out); assert(gc_tex); });
        s.ComOk(env.dev, kCreateCubeTexture, [&env] { return std::vector<uint32_t>{4u, 2u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
        s.Host([&env] { gc_cube = env.U32(env.out); assert(gc_cube); });
        s.ComOk(gc_tex, kGetSurfaceLevel, [&env] { return std::vector<uint32_t>{0u, env.out}; });
        s.Host([&env] { gc_surf[0] = env.U32(env.out); gc_cont[0] = gc_tex; });
        s.ComOk(gc_tex, kGetSurfaceLevel, [&env] { return std::vector<uint32_t>{1u, env.out}; }); // mip level 1
        s.Host([&env] { gc_surf[1] = env.U32(env.out); gc_cont[1] = gc_tex; });
        s.ComOk(gc_cube, 18, [&env] { return std::vector<uint32_t>{2u, 0u, env.out}; }); // GetCubeMapSurface(face 2, level 0)
        s.Host([&env] { gc_surf[2] = env.U32(env.out); gc_cont[2] = gc_cube; });
        s.ComOk(gc_cube, 18, [&env] { return std::vector<uint32_t>{5u, 1u, env.out}; }); // face 5, level 1
        s.Host([&env] { gc_surf[3] = env.U32(env.out); gc_cont[3] = gc_cube; });
        s.ComOk(env.dev, kCreateRenderTarget, [&env] { return std::vector<uint32_t>{64u, 64u, kFmtA8R8G8B8, 0u, 0u, 0u, env.out, 0u}; });
        s.Host([&env] { gc_surf[4] = env.U32(env.out); gc_cont[4] = env.dev; });
        s.ComOk(env.dev, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{64u, 64u, kFmtA8R8G8B8, 2u, env.out, 0u}; });
        s.Host([&env] { gc_surf[5] = env.U32(env.out); gc_cont[5] = env.dev; });
        s.ComOk(env.dev, kGetBackBuffer, [&env] { return std::vector<uint32_t>{0u, 0u, 0u, env.out}; });
        s.Host([&env] { gc_surf[6] = env.U32(env.out); });
        for (int k = 0; k < 7; ++k) {
            for (int i = 0; i < kN; ++i) {
                const bool want = (kMasks[k] >> i) & 1u;
                s.Com(gc_surf[k], 11, [&env, i] {
                    env.e.WriteGuestU32(env.out, 0xDEADBEEFu);
                    return std::vector<uint32_t>{gc_iid[i], env.out};
                }, [&env, i, k, want](uint32_t hr) {
                    const uint32_t got_pp = env.U32(env.out);
                    if (want) {
                        if (hr != kOk || got_pp == 0u || got_pp == 0xDEADBEEFu || (k < 6 && got_pp != gc_cont[k])) {
                            std::printf("GetContainer surface %d riid %s: hr=0x%08x pp=0x%08x\n", k, kIids[i].name, hr, got_pp);
                            assert(false);
                        }
                    } else if (hr != 0x80004002u || got_pp != 0u) { // E_NOINTERFACE, *pp = NULL
                        std::printf("GetContainer surface %d riid %s: hr=0x%08x pp=0x%08x (want E_NOINTERFACE)\n", k, kIids[i].name, hr, got_pp);
                        assert(false);
                    }
                });
            }
            s.Com(gc_surf[k], 11, [] { return std::vector<uint32_t>{gc_iid[0], 0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); }); // NULL ppContainer
        }
        s.Host([] { std::cout << "[test_d3d9_bridge] GetContainer surface type x riid OK.\n"; });
    }

    // ---- RES-05 LockBox with a box; volume texture and volume level agree.
    s.ComOk(env.dev, kCreateVolumeTexture, [&env] { return std::vector<uint32_t>{4u, 4u, 4u, 1u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
    s.Host([&env] {
        voltex = env.U32(env.out);
        assert(voltex);
        const uint32_t bx[6] = {1u, 2u, 3u, 4u, 1u, 3u}; // x 1..3, y 2..4, z 1..3
        env.e.WriteGuestBytes(buf + 256u, bx, sizeof(bx));
    });
    s.Com(voltex, 19, [] { return std::vector<uint32_t>{0u, buf + 512u, 0u, 0u}; }, [&env](uint32_t hr) { // whole level
        assert(hr == kOk && env.U32(buf + 512u) == 16u && env.U32(buf + 516u) == 64u);
        env.e.WriteGuestU32(buf + 600u, env.U32(buf + 520u));
    });
    // (still locked: the nested lock shares the staging block, so the corner offset is comparable)
    s.Com(voltex, 19, [] { return std::vector<uint32_t>{0u, buf + 512u, buf + 256u, 0u}; }, [&env](uint32_t hr) {
        const uint32_t base = env.U32(buf + 600u);
        assert(hr == kOk && env.U32(buf + 512u) == 16u && env.U32(buf + 516u) == 64u);
        assert(env.U32(buf + 520u) == base + 1u * 64u + 2u * 16u + 1u * 4u); // Front * slice + Top * row + Left * 4
    });
    for (int bad = 0; bad < 4; ++bad) {
        s.Host([&env, bad] {
            uint32_t bx[6] = {0u, 0u, 4u, 4u, 0u, 4u};
            if (bad == 0) bx[2] = 5u;              // Right > width
            if (bad == 1) { bx[0] = 2u; bx[2] = 2u; } // empty in x
            if (bad == 2) bx[5] = 0u;              // Back <= Front
            if (bad == 3) bx[3] = 9u;              // Bottom > height
            env.e.WriteGuestBytes(buf + 300u, bx, sizeof(bx));
        });
        s.Com(voltex, 19, [] { return std::vector<uint32_t>{0u, buf + 512u, buf + 300u, 0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    }
    s.Com(voltex, 19, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); }); // NULL pLockedVolume
    s.ComOk(voltex, 18, [&env] { return std::vector<uint32_t>{0u, env.out}; });
    s.Host([&env] { vol = env.U32(env.out); assert(vol); });
    s.Com(vol, 9, [] { return std::vector<uint32_t>{buf + 512u, buf + 256u, 0u}; }, [&env](uint32_t hr) { // IDirect3DVolume9::LockBox
        assert(hr == kOk && env.U32(buf + 520u) == env.U32(buf + 600u) + 1u * 64u + 2u * 16u + 1u * 4u);
    });
    s.ComOk(vol, 10, {});
    s.ComOk(voltex, 20, [] { return std::vector<uint32_t>{0u}; });

    // ---- Non-managed resource: SetLOD / SetPriority return 0 and store nothing (docs); managed: clamp.
    s.ComOk(env.dev, kCreateTexture, [&env] { return std::vector<uint32_t>{8u, 8u, 0u, 0u, kFmtA8R8G8B8, 0u, env.out, 0u}; }); // DEFAULT
    s.Host([&env] { tex = env.U32(env.out); assert(tex); });
    s.Com(tex, kSetLOD, [] { return std::vector<uint32_t>{2u}; }, [](uint32_t r) { assert(r == 0u); });
    s.Com(tex, kGetLOD, {}, [](uint32_t r) { assert(r == 0u); });
    s.Com(tex, kSetPriority, [] { return std::vector<uint32_t>{7u}; }, [](uint32_t r) { assert(r == 0u); });
    s.Com(tex, kGetPriority, {}, [](uint32_t r) { assert(r == 0u); });
    s.ComOk(env.dev, kCreateTexture, [&env] { return std::vector<uint32_t>{8u, 8u, 0u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; }); // MANAGED, 4 levels
    s.Host([&env] { got = env.U32(env.out); assert(got); });
    s.Com(got, kSetLOD, [] { return std::vector<uint32_t>{9u}; }, [](uint32_t r) { assert(r == 0u); });
    s.Com(got, kGetLOD, {}, [](uint32_t r) { assert(r == 3u); }); // clamped to levels - 1
    s.Com(got, kSetPriority, [] { return std::vector<uint32_t>{7u}; }, [](uint32_t r) { assert(r == 0u); });
    s.Com(got, kGetPriority, {}, [](uint32_t r) { assert(r == 7u); });
    // AutoGenFilterType: NONE rejected, the value round-trips, LINEAR (2) by default.
    s.Com(got, kGetAutoGen, {}, [](uint32_t r) { assert(r == 2u); });
    s.Com(got, kSetAutoGen, [] { return std::vector<uint32_t>{0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.Com(got, kSetAutoGen, [] { return std::vector<uint32_t>{1u}; }, [](uint32_t hr) { assert(hr == kOk); });
    s.Com(got, kGetAutoGen, {}, [](uint32_t r) { assert(r == 1u); });

    // ---- DEV-10 clip status / palettes, DEV-08 patches, N-patch mode, SetDialogBoxMode.
    s.Com(env.dev, kDevSetClipStatus, [] { return std::vector<uint32_t>{0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.Com(env.dev, kDevGetClipStatus, [] { return std::vector<uint32_t>{0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.Host([&env] { const uint32_t c[2] = {0x3Fu, 0x01u}; env.e.WriteGuestBytes(buf + 700u, c, 8); });
    s.ComOk(env.dev, kDevSetClipStatus, [] { return std::vector<uint32_t>{buf + 700u}; });
    s.ComOk(env.dev, kDevGetClipStatus, [] { return std::vector<uint32_t>{buf + 720u}; });
    s.Host([&env] { assert(env.U32(buf + 720u) == 0x3Fu && env.U32(buf + 724u) == 1u); });
    s.Com(env.dev, kDevSetPalette, [] { return std::vector<uint32_t>{3u, 0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.Com(env.dev, kDevGetPalette, [] { return std::vector<uint32_t>{3u, 0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.ComOk(env.dev, kDevSetPalette, [] { return std::vector<uint32_t>{3u, pal}; });
    s.ComOk(env.dev, kDevGetPalette, [] { return std::vector<uint32_t>{3u, pal_out}; });
    s.Host([&env] { assert(env.U32(pal_out + 4u * 200u) == (0xFF000000u | (200u * 0x010203u))); });
    s.ComOk(env.dev, kDevGetPalette, [] { return std::vector<uint32_t>{9u, pal_out}; }); // never set: zeros
    s.Host([&env] { assert(env.U32(pal_out + 4u * 200u) == 0u); });
    s.Com(env.dev, kDevDrawRectPatch, [] { return std::vector<uint32_t>{1u, 0u, 0u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.Com(env.dev, kDevDeletePatch, [] { return std::vector<uint32_t>{1u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.ComOk(env.dev, kDevSetNPatch, [] { return std::vector<uint32_t>{FloatBits(2.0f)}; });
    s.Com(env.dev, kDevGetNPatch, {}, [](uint32_t eax) { assert(eax == FloatBits(2.0f)); });
    s.ComOk(env.dev, kDevSetNPatch, [] { return std::vector<uint32_t>{FloatBits(0.0f)}; });
    s.ComOk(env.dev, kDevSetDialogBoxMode, [] { return std::vector<uint32_t>{1u}; }); // windowed device: no effect

    // ---- Formats: bump and R8G8B8 announced, palettized not; LEGACYBUMPMAP only on bump formats.
    ExpectFormat(s, env, 0u, kRtypeTexture, kFmtV8U8, kOk);
    ExpectFormat(s, env, 0u, kRtypeTexture, kFmtL6V5U5, kOk);
    ExpectFormat(s, env, 0u, kRtypeTexture, kFmtX8L8V8U8, kOk);
    ExpectFormat(s, env, 0x8000u, kRtypeTexture, kFmtV8U8, kOk);
    ExpectFormat(s, env, 0x8000u, kRtypeTexture, kFmtA8R8G8B8, kNotAvailable);
    ExpectFormat(s, env, 0x1u, kRtypeTexture, kFmtV8U8, kNotAvailable); // not a render target
    ExpectFormat(s, env, 0u, kRtypeTexture, kFmtR8G8B8, kOk);
    ExpectFormat(s, env, 0u, kRtypeTexture, kFmtP8, kNotAvailable);
    ExpectFormat(s, env, 0u, kRtypeTexture, kFmtA8P8, kNotAvailable);
    // R8G8B8 is 3 bytes per pixel: an 8x4 level has a 24-byte pitch.
    s.ComOk(env.dev, kCreateTexture, [&env] { return std::vector<uint32_t>{8u, 4u, 1u, 0u, kFmtR8G8B8, 1u, env.out, 0u}; });
    s.Host([&env] { got = env.U32(env.out); assert(got); });
    s.ComOk(got, kTexLockRect, [] { return std::vector<uint32_t>{0u, buf + 800u, 0u, 0u}; });
    s.Host([&env] { assert(env.U32(buf + 800u) == 24u); });
    s.ComOk(got, kTexUnlockRect, [] { return std::vector<uint32_t>{0u}; });

    // ---- CheckDeviceType (FMT-08): (adapter, type, display, back buffer, windowed).
    auto check_type = [&s, &env](uint32_t adapter, uint32_t type, uint32_t afmt, uint32_t bfmt, uint32_t windowed, uint32_t expect) {
        s.Com(env.d3d9, kD3d9CheckDeviceType, [=] { return std::vector<uint32_t>{adapter, type, afmt, bfmt, windowed}; },
              [=](uint32_t hr) {
                  if (hr != expect)
                      std::cerr << "[test_d3d9_bridge] CheckDeviceType(" << adapter << "," << type << "," << afmt << "," << bfmt << ","
                                << windowed << ") = 0x" << std::hex << hr << std::dec << "\n";
                  assert(hr == expect);
              });
    };
    check_type(0u, 1u, kFmtX8R8G8B8, kFmtX8R8G8B8, 0u, kOk);
    check_type(0u, 1u, kFmtX8R8G8B8, kFmtA8R8G8B8, 1u, kOk);
    check_type(0u, 1u, kFmtX8R8G8B8, 0u, 1u, kOk);                // windowed D3DFMT_UNKNOWN back buffer
    check_type(0u, 1u, kFmtX8R8G8B8, 0u, 0u, kNotAvailable);      // not windowed
    check_type(0u, 1u, 23u, 23u, 0u, kNotAvailable);              // R5G6B5: no 16-bit desktop
    check_type(0u, 1u, kFmtX8R8G8B8, 23u, 1u, kNotAvailable);
    check_type(0u, 2u, kFmtX8R8G8B8, kFmtX8R8G8B8, 0u, kNotAvailable); // REF
    check_type(0u, 9u, kFmtX8R8G8B8, kFmtX8R8G8B8, 0u, kInvalidCall);  // no such device type
    check_type(1u, 1u, kFmtX8R8G8B8, kFmtX8R8G8B8, 0u, kInvalidCall);  // no such adapter
    s.Host([] { std::cout << "[test_d3d9_bridge] COM contract P3 (private data, level refcounts, LockBox box, LOD, clip, palettes, patches, formats, CheckDeviceType) OK.\n"; });
}

// ---- ProcessVertices with a vertex shader (CPU interpreter of macky::ir) and the two FFP gaps
// (tweening interpolates the normal too; UBYTE4N blend indices scale by 255 like on the GPU).

namespace pvvs {

struct St {
    uint32_t vs_mem = 0, decl_mem = 0, vs = 0, decl = 0, src = 0, dst = 0, consts = 0, vp = 0, ident = 0;
};

// vs_2_0: skinning with a bone palette in c[a0.x + base..base + 2] (a0 = BLENDINDICES.x), colour
// modulated by c1, oT0 = c2. Bone 0 = x + 0.5, bone 1 (index 3) = scale 2, y - 0.5.
std::vector<uint32_t> SkinVs(uint32_t base = 10) {
    using namespace bc;
    constexpr uint32_t kRel = 0xB0000000u; // a0.x as the relative address token
    auto SrcR = [](uint32_t type, uint32_t num) { return Src(type, num) | 0x2000u; };
    return {0xFFFE0200u,
            Ins(31, 2), 0x80000000u, Dst(kInput, 0),                                    // dcl_position v0
            Ins(31, 2), 0x80000002u, Dst(kInput, 1),                                    // dcl_blendindices v1
            Ins(31, 2), 0x8000000Au, Dst(kInput, 2),                                    // dcl_color v2
            Ins(46, 2), Dst(3, 0, 0x1), Src(kInput, 1),                                 // mova a0.x, v1
            Ins(9, 4), Dst(kTemp, 0, 0x1), Src(kInput, 0), SrcR(kConst, base), kRel,    // dp4 r0.x, v0, c[a0.x + base]
            Ins(9, 4), Dst(kTemp, 0, 0x2), Src(kInput, 0), SrcR(kConst, base + 1), kRel,
            Ins(9, 4), Dst(kTemp, 0, 0x4), Src(kInput, 0), SrcR(kConst, base + 2), kRel,
            Ins(1, 2), Dst(kTemp, 0, 0x8), Src(kConst, 0, 0xFF),                        // mov r0.w, c0.w
            Ins(1, 2), Dst(4, 0), Src(kTemp, 0),                                        // mov oPos, r0
            Ins(5, 3), Dst(5, 0), Src(kInput, 2), Src(kConst, 1),                       // mul oD0, v2, c1
            Ins(1, 2), Dst(6, 0), Src(kConst, 2),                                       // mov oT0, c2
            kEnd};
}

struct SrcV { float p[3]; uint8_t idx[4]; uint32_t color; };  // 20 bytes
struct DstV { float x, y, z, rhw; uint32_t color; float u, v; }; // FVF 0x144, 28 bytes

// Creates the shader, declaration, buffers and constants on `dev`; the bone palette starts at c`base`.
void Setup(Script& s, Env& env, uint32_t Env::* devp, const std::shared_ptr<St>& st, uint32_t base = 10) {
    auto dev = [&env, devp]() -> const uint32_t& { return env.*devp; };
    s.Host([&env, st, base] {
        const std::vector<uint32_t> tokens = SkinVs(base);
        st->vs_mem = env.e.GuestAlloc(static_cast<uint32_t>(tokens.size() * 4u));
        env.e.WriteGuestBytes(st->vs_mem, tokens.data(), tokens.size() * 4u);
        // POSITION FLOAT3 @0, BLENDINDICES UBYTE4 @12, COLOR0 D3DCOLOR @16, D3DDECL_END.
        const uint8_t decl[4][8] = {{0, 0, 0, 0, 2, 0, 0, 0}, {0, 0, 12, 0, 5, 0, 2, 0}, {0, 0, 16, 0, 4, 0, 10, 0}, {0xFF, 0, 0, 0, 17, 0, 0, 0}};
        st->decl_mem = env.e.GuestAlloc(sizeof(decl));
        env.e.WriteGuestBytes(st->decl_mem, decl, sizeof(decl));
        std::vector<float> c(size_t{base + 11} * 4, 0.0f);
        auto set = [&c](uint32_t r, float x, float y, float z, float w) { c[r * 4] = x; c[r * 4 + 1] = y; c[r * 4 + 2] = z; c[r * 4 + 3] = w; };
        set(0, 0, 0, 0, 1);
        set(1, 0.5f, 1.0f, 0.25f, 1.0f);
        set(2, 0.125f, 0.75f, 0, 0);
        set(base, 1, 0, 0, 0.5f); set(base + 1, 0, 1, 0, 0); set(base + 2, 0, 0, 1, 0);      // bone 0
        set(base + 3, 2, 0, 0, 0); set(base + 4, 0, 2, 0, -0.5f); set(base + 5, 0, 0, 2, 0); // bone 1 (index 3)
        st->consts = env.e.GuestAlloc(static_cast<uint32_t>(c.size() * 4u));
        env.e.WriteGuestBytes(st->consts, c.data(), c.size() * 4u);
        const uint32_t vp[6] = {0u, 0u, 640u, 480u, FloatBits(0.0f), FloatBits(1.0f)};
        st->vp = env.e.GuestAlloc(sizeof(vp));
        env.e.WriteGuestBytes(st->vp, vp, sizeof(vp));
    });
    s.ComOk(dev(), kCreateVertexDeclaration, [&env, st] { return std::vector<uint32_t>{st->decl_mem, env.out}; });
    s.Host([&env, st] { st->decl = env.U32(env.out); assert(st->decl); });
    s.ComOk(dev(), kCreateVertexShader, [&env, st] { return std::vector<uint32_t>{st->vs_mem, env.out}; });
    s.Host([&env, st] { st->vs = env.U32(env.out); assert(st->vs); });
    s.ComOk(dev(), kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{3u * 20u, 0x8u, 0u, 1u, env.out, 0u}; });
    s.Host([&env, st] { st->src = env.U32(env.out); assert(st->src); });
    s.ComOk(dev(), kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{3u * 28u, 0x10u, 0x144u, 2u, env.out, 0u}; });
    s.Host([&env, st] { st->dst = env.U32(env.out); assert(st->dst); });
    LockWrite(s, env, st->src, 0, 0, 0, [&env](uint32_t p) {
        const SrcV v[3] = {{{0.5f, 0.25f, 0.5f}, {0, 0, 0, 0}, 0xFFFFFFFFu},
                           {{-0.5f, 0.25f, 0.5f}, {3, 0, 0, 0}, 0xFFFFFFFFu},
                           {{0.0f, -0.5f, 0.5f}, {0, 0, 0, 0}, 0xFFFFFFFFu}};
        env.e.WriteGuestBytes(p, v, sizeof(v));
    });
    s.ComOk(dev(), kSetViewport, [st] { return std::vector<uint32_t>{st->vp}; });
    s.ComOk(dev(), kSetVertexShaderConstantF, [st, base] { return std::vector<uint32_t>{0u, st->consts, base + 11u}; });
    s.ComOk(dev(), kSetVertexDeclaration, [st] { return std::vector<uint32_t>{st->decl}; });
    s.ComOk(dev(), kSetVertexShader, [st] { return std::vector<uint32_t>{st->vs}; });
    s.ComOk(dev(), kSetStreamSource, [st] { return std::vector<uint32_t>{0u, st->src, 0u, 20u}; });
}

bool Near(float a, float b) { return std::fabs(a - b) < 1e-3f; }

void CheckSkinned(const DstV* o, const char* what) {
    // v0: bone 0 -> (1, 0.25, 0.5); v1: bone 1 -> (-1, 0, 1); v2: bone 0 -> (0.5, -0.5, 0.5)
    // through the 640 x 480 viewport: x = (1 + cx) * 320, y = (1 - cy) * 240, z = cz, rhw = 1.
    const float want[3][3] = {{640.0f, 180.0f, 0.5f}, {0.0f, 240.0f, 1.0f}, {480.0f, 360.0f, 0.5f}};
    for (int i = 0; i < 3; ++i) {
        if (!Near(o[i].x, want[i][0]) || !Near(o[i].y, want[i][1]) || !Near(o[i].z, want[i][2]) || !Near(o[i].rhw, 1.0f))
            std::cerr << "[test_d3d9_bridge] " << what << " vertex " << i << ": (" << o[i].x << ", " << o[i].y << ", " << o[i].z << ", " << o[i].rhw << ")\n";
        assert(Near(o[i].x, want[i][0]) && Near(o[i].y, want[i][1]) && Near(o[i].z, want[i][2]) && Near(o[i].rhw, 1.0f));
        // oD0 = white * c1 (0.5, 1, 0.25, 1) packed: A 255, R 128, G 255, B 64; oT0 = c2.xy.
        if (o[i].color != 0xFF80FF40u) std::cerr << "[test_d3d9_bridge] " << what << " colour 0x" << std::hex << o[i].color << std::dec << "\n";
        assert(o[i].color == 0xFF80FF40u);
        assert(Near(o[i].u, 0.125f) && Near(o[i].v, 0.75f));
    }
}

void Script_(Script& s, Env& env, bool gpu_ok) {
    // ---- (a, b) vertex shader skinning, packed colours, texture coordinates (reference device).
    auto st = std::make_shared<St>();
    Setup(s, env, &Env::dev, st);
    s.ComOk(env.dev, kDevProcessVertices, [st] { return std::vector<uint32_t>{0u, 0u, 3u, st->dst, 0u, 0u}; });
    s.ComOk(st->dst, kBufLock, [&env] { return std::vector<uint32_t>{0u, 0u, env.out, kLockReadOnly}; });
    s.Host([&env] {
        DstV o[3];
        env.e.ReadGuestBytes(env.U32(env.out), o, sizeof(o));
        CheckSkinned(o, "ProcessVertices + vs_2_0 skinning");
    });
    s.ComOk(st->dst, kBufUnlock, {});
    // Locked for writing until its staging block is kept (N-05), then written by ProcessVertices:
    // a Lock shows the new vertices, not the kept block.
    for (int i = 0; i < 4; ++i)
        LockWrite(s, env, st->dst, 0, 0, 0, [&env](uint32_t p) {
            const std::vector<uint8_t> junk(3u * 28u, 0xEE);
            env.e.WriteGuestBytes(p, junk.data(), junk.size());
        });
    s.ComOk(env.dev, kDevProcessVertices, [st] { return std::vector<uint32_t>{0u, 0u, 3u, st->dst, 0u, 0u}; });
    s.ComOk(st->dst, kBufLock, [&env] { return std::vector<uint32_t>{0u, 0u, env.out, 0u}; });
    s.Host([&env] {
        DstV o[3];
        env.e.ReadGuestBytes(env.U32(env.out), o, sizeof(o));
        CheckSkinned(o, "ProcessVertices into a kept staging block");
    });
    s.ComOk(st->dst, kBufUnlock, {});
    // DestIndex / count / SrcStartIndex are honoured: vertex 1 of the source into slot 2.
    s.ComOk(env.dev, kDevProcessVertices, [st] { return std::vector<uint32_t>{1u, 2u, 1u, st->dst, 0u, 0u}; });
    s.ComOk(st->dst, kBufLock, [&env] { return std::vector<uint32_t>{0u, 0u, env.out, kLockReadOnly}; });
    s.Host([&env] {
        DstV o[3];
        env.e.ReadGuestBytes(env.U32(env.out), o, sizeof(o));
        assert(Near(o[2].x, 0.0f) && Near(o[2].y, 240.0f) && Near(o[2].z, 1.0f)); // bone 1 of source vertex 1
        assert(Near(o[0].x, 640.0f));                                               // slot 0 untouched
    });
    s.ComOk(st->dst, kBufUnlock, {});

    // ---- (c) differential: the same shader on the GPU (DrawPrimitive) and its ProcessVertices
    // output drawn as pretransformed vertices give the same picture.
    if (gpu_ok) {
        auto g = std::make_shared<St>();
        auto lot_a = std::make_shared<Lot4>(), lot_b = std::make_shared<Lot4>();
        Setup(s, env, &Env::dev_gpu, g);
        s.ComOk(env.dev_gpu, kGetBackBuffer, [&env] { return std::vector<uint32_t>{0u, 0u, 0u, env.out}; });
        s.Host([&env, lot_a, lot_b] { lot_a->bb = lot_b->bb = env.U32(env.out); assert(lot_a->bb); });
        s.ComOk(env.dev_gpu, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{640u, 480u, kFmtX8R8G8B8, 2u, env.out, 0u}; });
        s.Host([&env, lot_a, lot_b] { lot_a->sys = lot_b->sys = env.U32(env.out); assert(lot_a->sys); });
        s.ComOk(env.dev_gpu, kSetPixelShader, [] { return std::vector<uint32_t>{0u}; });
        s.ComOk(env.dev_gpu, kSetTexture, [] { return std::vector<uint32_t>{0u, 0u}; });
        for (const auto& rs : {std::pair<uint32_t, uint32_t>{7u, 0u}, {14u, 0u}, {22u, 1u}, {137u, 0u}, {27u, 0u}, {15u, 0u}})
            s.ComOk(env.dev_gpu, kSetRenderState, [rs] { return std::vector<uint32_t>{rs.first, rs.second}; });
        s.ComOk(env.dev_gpu, kBeginScene, {});
        s.ComOk(env.dev_gpu, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
        s.ComOk(env.dev_gpu, kDrawPrimitive, [] { return std::vector<uint32_t>{4u, 0u, 1u}; }); // vertex shader on the GPU
        ReadBack(s, env, *lot_a);
        s.Host([lot_a] { lot_a->px_saved = lot_a->px; });
        s.ComOk(env.dev_gpu, kDevProcessVertices, [g] { return std::vector<uint32_t>{0u, 0u, 3u, g->dst, 0u, 0u}; });
        s.ComOk(env.dev_gpu, kSetVertexShader, [] { return std::vector<uint32_t>{0u}; });
        s.ComOk(env.dev_gpu, kSetFVF, [] { return std::vector<uint32_t>{0x144u}; });
        s.ComOk(env.dev_gpu, kSetStreamSource, [g] { return std::vector<uint32_t>{0u, g->dst, 0u, 28u}; });
        s.ComOk(env.dev_gpu, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
        s.ComOk(env.dev_gpu, kDrawPrimitive, [] { return std::vector<uint32_t>{4u, 0u, 1u}; }); // the CPU-skinned vertices
        ReadBack(s, env, *lot_b);
        s.ComOk(env.dev_gpu, kEndScene, {});
        s.Host([lot_a, lot_b] {
            size_t lit = 0, diff = 0;
            for (size_t i = 0; i < lot_a->px_saved.size(); ++i) {
                const uint32_t a = lot_a->px_saved[i] & 0xFFFFFFu, b = lot_b->px[i] & 0xFFFFFFu;
                if (a) ++lit;
                for (int sh = 0; sh < 24; sh += 8) if (std::abs(static_cast<int>((a >> sh) & 255u) - static_cast<int>((b >> sh) & 255u)) > 1) { ++diff; break; }
            }
            std::cerr << "[test_d3d9_bridge] ProcessVertices vs GPU vertex shader: " << lit << " lit pixels, " << diff << " differ\n";
            assert(lit > 20000);   // a large triangle was drawn
            assert(diff <= 8);     // edge pixels only
            assert(lot_a->px_saved[240u * 640u + 320u] != 0u);
        });
    }

    // ---- FFP gaps. World / view / projection identity, viewport 640 x 480.
    s.Host([&env] {
        const float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        env.e.WriteGuestBytes(env.mat, id, sizeof(id));
    });
    for (uint32_t ts : {kTsWorld, kTsView, 3u})
        s.ComOk(env.dev, kSetTransform, [&env, ts] { return std::vector<uint32_t>{ts, env.mat}; });
    s.ComOk(env.dev, kSetVertexShader, [] { return std::vector<uint32_t>{0u}; });

    // Tweening: POSITION and NORMAL lerp by D3DRS_TWEENFACTOR (0.25).
    static uint32_t tw_decl_mem = 0, tw_decl = 0, tw_src = 0, tw_dst = 0, ub_decl_mem = 0, ub_decl = 0, ub_src = 0, ub_dst = 0;
    s.Host([&env] {
        const uint8_t d[5][8] = {{0, 0, 0, 0, 2, 0, 0, 0}, {0, 0, 12, 0, 2, 0, 0, 1}, {0, 0, 24, 0, 2, 0, 3, 0}, {0, 0, 36, 0, 2, 0, 3, 1},
                                 {0xFF, 0, 0, 0, 17, 0, 0, 0}};
        tw_decl_mem = env.e.GuestAlloc(sizeof(d));
        env.e.WriteGuestBytes(tw_decl_mem, d, sizeof(d));
        // POSITION FLOAT1 weight @12 (BLENDWEIGHT), BLENDINDICES UBYTE4N @16.
        const uint8_t u[4][8] = {{0, 0, 0, 0, 2, 0, 0, 0}, {0, 0, 12, 0, 0, 0, 1, 0}, {0, 0, 16, 0, 8, 0, 2, 0}, {0xFF, 0, 0, 0, 17, 0, 0, 0}};
        ub_decl_mem = env.e.GuestAlloc(sizeof(u));
        env.e.WriteGuestBytes(ub_decl_mem, u, sizeof(u));
    });
    s.ComOk(env.dev, kCreateVertexDeclaration, [&env] { return std::vector<uint32_t>{tw_decl_mem, env.out}; });
    s.Host([&env] { tw_decl = env.U32(env.out); assert(tw_decl); });
    s.ComOk(env.dev, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{48u, 0x8u, 0u, 1u, env.out, 0u}; });
    s.Host([&env] { tw_src = env.U32(env.out); assert(tw_src); });
    s.ComOk(env.dev, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{28u, 0x10u, 0x14u, 2u, env.out, 0u}; }); // XYZRHW | NORMAL
    s.Host([&env] { tw_dst = env.U32(env.out); assert(tw_dst); });
    LockWrite(s, env, tw_src, 0, 0, 0, [&env](uint32_t p) {
        const float v[12] = {0, 0, 0.5f, 1, 0, 0.5f, 0, 0, 1, 1, 0, 0}; // P0, P1, N0, N1
        env.e.WriteGuestBytes(p, v, sizeof(v));
    });
    s.ComOk(env.dev, kSetVertexDeclaration, [] { return std::vector<uint32_t>{tw_decl}; });
    s.ComOk(env.dev, kSetStreamSource, [] { return std::vector<uint32_t>{0u, tw_src, 0u, 48u}; });
    SetRs(s, env, 151u, 255u);                    // D3DVBF_TWEENING
    SetRs(s, env, 170u, FloatBits(0.25f));        // D3DRS_TWEENFACTOR
    s.ComOk(env.dev, kDevProcessVertices, [] { return std::vector<uint32_t>{0u, 0u, 1u, tw_dst, 0u, 0u}; });
    s.ComOk(tw_dst, kBufLock, [&env] { return std::vector<uint32_t>{0u, 0u, env.out, kLockReadOnly}; });
    s.Host([&env] {
        float o[7];
        env.e.ReadGuestBytes(env.U32(env.out), o, sizeof(o));
        // P = lerp((0,0,.5), (1,0,.5), .25) -> x = (1 + .25) * 320 = 400; N = lerp((0,0,1), (1,0,0), .25).
        if (!Near(o[0], 400.0f) || !Near(o[1], 240.0f) || !Near(o[4], 0.25f) || !Near(o[5], 0.0f) || !Near(o[6], 0.75f))
            std::cerr << "[test_d3d9_bridge] tween: pos (" << o[0] << ", " << o[1] << ") normal (" << o[4] << ", " << o[5] << ", " << o[6] << ")\n";
        assert(Near(o[0], 400.0f) && Near(o[1], 240.0f) && Near(o[4], 0.25f) && Near(o[5], 0.0f) && Near(o[6], 0.75f));
    });
    s.ComOk(tw_dst, kBufUnlock, {});
    SetRs(s, env, 151u, 0u);
    SetRs(s, env, 170u, 0u);

    // Indexed blending with UBYTE4N indices: bytes (1, 2) are matrices 1 and 2 (value * 255).
    s.ComOk(env.dev, kCreateVertexDeclaration, [&env] { return std::vector<uint32_t>{ub_decl_mem, env.out}; });
    s.Host([&env] { ub_decl = env.U32(env.out); assert(ub_decl); });
    s.ComOk(env.dev, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{20u, 0x8u, 0u, 1u, env.out, 0u}; });
    s.Host([&env] { ub_src = env.U32(env.out); assert(ub_src); });
    s.ComOk(env.dev, kCreateVertexBuffer, [&env] { return std::vector<uint32_t>{20u, 0x10u, 0x44u, 2u, env.out, 0u}; });
    s.Host([&env] { ub_dst = env.U32(env.out); assert(ub_dst); });
    LockWrite(s, env, ub_src, 0, 0, 0, [&env](uint32_t p) {
        const float v[4] = {0, 0, 0.5f, 0.5f};
        const uint8_t idx[4] = {1, 2, 0, 0};
        env.e.WriteGuestBytes(p, v, 16);
        env.e.WriteGuestBytes(p + 16u, idx, 4);
    });
    for (uint32_t m = 1; m <= 2; ++m) {
        s.Host([&env, m] {
            const float t[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, m == 1 ? 1.0f : 3.0f, 0, 0, 1};
            env.e.WriteGuestBytes(env.mat, t, sizeof(t));
        });
        s.ComOk(env.dev, kSetTransform, [&env, m] { return std::vector<uint32_t>{kTsWorld + m, env.mat}; });
    }
    SetRs(s, env, 151u, 1u);  // 1WEIGHTS
    SetRs(s, env, 167u, 1u);  // INDEXEDVERTEXBLENDENABLE
    s.ComOk(env.dev, kSetVertexDeclaration, [] { return std::vector<uint32_t>{ub_decl}; });
    s.ComOk(env.dev, kSetStreamSource, [] { return std::vector<uint32_t>{0u, ub_src, 0u, 20u}; });
    s.ComOk(env.dev, kDevProcessVertices, [] { return std::vector<uint32_t>{0u, 0u, 1u, ub_dst, 0u, 0u}; });
    s.ComOk(ub_dst, kBufLock, [&env] { return std::vector<uint32_t>{0u, 0u, env.out, kLockReadOnly}; });
    s.Host([&env] {
        float o[4];
        env.e.ReadGuestBytes(env.U32(env.out), o, sizeof(o));
        // 0.5 * (x + 1) + 0.5 * (x + 3) = x + 2 -> sx = (1 + 2) * 320 = 960 (the unscaled index read matrix 0: 320).
        if (!Near(o[0], 960.0f)) std::cerr << "[test_d3d9_bridge] UBYTE4N blend indices: sx = " << o[0] << "\n";
        assert(Near(o[0], 960.0f) && Near(o[1], 240.0f));
    });
    s.ComOk(ub_dst, kBufUnlock, {});
    SetRs(s, env, 151u, 0u);
    SetRs(s, env, 167u, 0u);
    s.Host([] { std::cout << "[test_d3d9_bridge] ProcessVertices with a vertex shader (skinning via a0, oD0, oT0, GPU differential), FFP tween normal, UBYTE4N blend indices OK.\n"; });
}

// ---- Software vertex processing: 8192 vertex shader float constants accepted (caps keep 256).
// Sims2EP9.exe (MIXED device) reads D3DCAPS9 under SetSoftwareVertexProcessing(TRUE) and FALSE
// (0x6b2b21..0x6b2bd1) and validates each "preprocess vertex program" (the ProcessVertices
// skinning) against the software MaxVertexShaderConst (0xf38750, "too many float vertex program
// constants bound"). With 256 reported there, Sims whose bone palette needs more registers fell
// back to the unskinned bind pose (red Sims in a T pose in some family thumbnails). Native d3d9 /
// DXVK: 8192 registers on a device that can do software vertex processing, 256 otherwise.
void SwvpScript(Script& s, Env& env) {
    constexpr uint32_t kDevGetDeviceCaps = 7, kDevSetSoftwareVp = 77;
    static uint32_t hw = 0, vecs = 0;
    auto caps_vs_const = [&s, &env](const uint32_t& dev, uint32_t want, const char* what) {
        s.ComOk(dev, kDevGetDeviceCaps, [&env] { return std::vector<uint32_t>{env.caps}; });
        s.Host([&env, want, what] {
            const uint32_t got = env.U32(env.caps + 200u); // MaxVertexShaderConst
            if (got != want) std::cerr << "[test_d3d9_bridge] " << what << ": MaxVertexShaderConst " << got << ", expected " << want << "\n";
            assert(got == want);
        });
    };
    s.Host([&env] {
        vecs = env.e.GuestAlloc(4u * 16u);
        const float v[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        env.e.WriteGuestBytes(vecs, v, sizeof(v));
    });
    // (a) caps say 256 in both modes. 8192 under software vertex processing (as native d3d9 does)
    // was announced by 4989807 and reverted after a Sims 2 slowdown. The cause is not proven: the
    // measurement compared build 7c26942 (fast) with one that had four more commits (fb712c9,
    // 28bed9a, a6e5bc5, 4989807) and did not isolate which one did it.
    // MACKY_D3D9_SWVP_CONSTS changes the announced value, for diagnosis only (N-11).
    s.ComOk(env.dev, kDevSetSoftwareVp, [] { return std::vector<uint32_t>{1u}; });
    s.Host([] { unsetenv("MACKY_D3D9_SWVP_CONSTS"); });
    caps_vs_const(env.dev, 256u, "software vertex processing (256 without the switch)");
    for (const auto& [text, want] : {std::pair<const char*, uint32_t>{"8192", 8192u}, {"1024", 1024u}, {"8193", 256u}, {"12", 256u}, {"x", 256u}}) {
        s.Host([text = text] { setenv("MACKY_D3D9_SWVP_CONSTS", text, 1); });
        caps_vs_const(env.dev, want, "MACKY_D3D9_SWVP_CONSTS");
    }
    s.Host([] { setenv("MACKY_D3D9_SWVP_CONSTS", "8192", 1); });
    s.ComOk(env.dev, kDevSetSoftwareVp, [] { return std::vector<uint32_t>{0u}; });
    caps_vs_const(env.dev, 256u, "MACKY_D3D9_SWVP_CONSTS under hardware vertex processing");
    s.Host([] { unsetenv("MACKY_D3D9_SWVP_CONSTS"); });
    caps_vs_const(env.dev, 256u, "hardware vertex processing on a software-capable device");
    s.ComOk(env.dev, kDevSetSoftwareVp, [] { return std::vector<uint32_t>{1u}; });

    // (b) c8190..c8191 round-trip; c8192 is past the file; a register never set reads 0.
    s.ComOk(env.dev, kSetVertexShaderConstantF, [] { return std::vector<uint32_t>{8190u, vecs, 2u}; });
    s.Com(env.dev, kSetVertexShaderConstantF, [] { return std::vector<uint32_t>{8192u, vecs, 1u}; },
          [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.ComOk(env.dev, kGetVertexShaderConstantF, [&env] { return std::vector<uint32_t>{8189u, env.out, 3u}; });
    s.Host([&env] {
        for (uint32_t k = 0; k < 4; ++k) assert(env.OutF(k) == 0.0f);
        for (uint32_t k = 0; k < 8; ++k) assert(env.OutF(4 + k) == static_cast<float>(k + 1));
    });

    // (c) a recorded state block keeps a register past c255 and puts it back on Apply.
    s.ComOk(env.dev, kBeginStateBlock, {});
    s.ComOk(env.dev, kSetVertexShaderConstantF, [] { return std::vector<uint32_t>{700u, vecs + 16u, 1u}; });
    s.ComOk(env.dev, kEndStateBlock, [&env] { return std::vector<uint32_t>{env.out + 60u}; });
    s.Host([&env] { hw = env.U32(env.out + 60u); assert(hw); }); // the block (hw reused below for the device)
    s.ComOk(env.dev, kSetVertexShaderConstantF, [] { return std::vector<uint32_t>{700u, vecs, 1u}; });
    s.ComOk(hw, kSbApply, {});
    s.ComOk(env.dev, kGetVertexShaderConstantF, [&env] { return std::vector<uint32_t>{700u, env.out, 1u}; });
    s.Host([&env] { assert(env.OutF(0) == 5.0f && env.OutF(3) == 8.0f); });

    // (d) ProcessVertices skinning with the bone palette at c[a0.x + 600]: the preprocess shader
    // reads past c255 like the portraits' skinning once the game sees 8192 registers.
    auto st = std::make_shared<St>();
    Setup(s, env, &Env::dev, st, 600u);
    s.ComOk(env.dev, kDevProcessVertices, [st] { return std::vector<uint32_t>{0u, 0u, 3u, st->dst, 0u, 0u}; });
    s.ComOk(st->dst, kBufLock, [&env] { return std::vector<uint32_t>{0u, 0u, env.out, kLockReadOnly}; });
    s.Host([&env] {
        DstV o[3];
        env.e.ReadGuestBytes(env.U32(env.out), o, sizeof(o));
        CheckSkinned(o, "ProcessVertices + bone palette at c600 (software vertex processing)");
    });
    s.ComOk(st->dst, kBufUnlock, {});

    // (e) a HARDWARE_VERTEXPROCESSING device keeps 256 registers, whatever the switch says.
    s.Host([&env] {
        const uint32_t p[14] = {64u, 64u, kFmtX8R8G8B8, 1u, 0u, 0u, 1u, 0u, 1u, 0u, 0u, 0u, 0u, 0u};
        env.e.WriteGuestBytes(env.pp, p, sizeof(p));
    });
    s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, 0x40u, env.pp, env.out}; });
    s.Host([&env] { hw = env.U32(env.out); assert(hw); });
    caps_vs_const(hw, 256u, "HARDWARE_VERTEXPROCESSING device");
    s.ComOk(hw, kDevSetSoftwareVp, [] { return std::vector<uint32_t>{1u}; });
    s.Host([] { setenv("MACKY_D3D9_SWVP_CONSTS", "8192", 1); });
    caps_vs_const(hw, 256u, "HARDWARE_VERTEXPROCESSING device with the switch on");
    s.Host([] { unsetenv("MACKY_D3D9_SWVP_CONSTS"); });
    s.ComOk(hw, kSetVertexShaderConstantF, [] { return std::vector<uint32_t>{255u, vecs, 1u}; });
    s.Com(hw, kSetVertexShaderConstantF, [] { return std::vector<uint32_t>{256u, vecs, 1u}; },
          [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.Host([] { std::cout << "[test_d3d9_bridge] software vertex processing: 8192 VS float constants (caps per mode, state block, ProcessVertices palette at c600), 256 on a HW device OK.\n"; });
}

// ---- N-02: the failing-HRESULT log has a limit per method. 45 failures of one method log at most
// 40 lines, and a different method that fails afterwards is still logged.
void FailureLogScript(Script& s, Env& env) {
    constexpr uint32_t kDevGetSwapChain = 14;
    static StderrCapture cap;
    s.Host([] { cap.Begin(); });
    for (int i = 0; i < 45; ++i)
        s.Com(env.dev, kDevGetSwapChain, [&env] { return std::vector<uint32_t>{99u, env.out}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.Com(env.dev, kSetVertexShaderConstantF, [] { return std::vector<uint32_t>{8192u, 0u, 1u}; }, [](uint32_t hr) { assert(hr == kInvalidCall); });
    s.Host([] {
        const std::string log = cap.End();
        auto count = [&log](const std::string& what) {
            size_t n = 0;
            for (size_t p = log.find(what); p != std::string::npos; p = log.find(what, p + 1)) ++n;
            return n;
        };
        const size_t first = count("IDirect3DDevice9::slot14 -> hr="), closing = count("slot14 -> hr=0x8876086c (more failures of this method");
        const size_t other = count("IDirect3DDevice9::slot94 -> hr=");
        if (first > 40 || first < 30 || closing != 1 || other != 1)
            std::cerr << "[test_d3d9_bridge] failure log: slot14 " << first << " lines (" << closing << " closing), slot94 " << other << "\n" << log;
        assert(first <= 40 && first >= 30 && closing == 1 && other == 1);
        std::cout << "[test_d3d9_bridge] failing HRESULT log: limit per method OK.\n";
    });
}

// ---- ProcessVertices output declarations with a vertex shader (DXVK d3d9_swvp_emu.cpp): every
// element takes the shader output of its semantic and index; POSITION#0 is the shader position
// as is, POSITIONT#0 goes through w and the viewport. Sims 2's "preprocess vertex program"
// (portrait skinning) writes an untransformed POSITION + NORMAL + TEXCOORD0: with POSITIONT
// required it got D3DERR_INVALIDCALL (slot85 -> 0x8876086c x12, no log) and the Sims stayed red
// in a T pose.

// vs_3_0 skinning: a0.x = BLENDINDICES.x, o0 = (v0 . c[a0.x + base..+2], 1),
// o1.xyz = v2 rotated by the same bone (dp3), o2 = v3.
std::vector<uint32_t> SkinVs30(uint32_t base) {
    using namespace bc;
    constexpr uint32_t kOut = 6, kRel = 0xB0000000u;
    auto SrcR = [](uint32_t type, uint32_t num) { return Src(type, num) | 0x2000u; };
    std::vector<uint32_t> t = {0xFFFE0300u,
                               Ins(31, 2), 0x80000000u, Dst(kInput, 0),  // dcl_position v0
                               Ins(31, 2), 0x80000002u, Dst(kInput, 1),  // dcl_blendindices v1
                               Ins(31, 2), 0x80000003u, Dst(kInput, 2),  // dcl_normal v2
                               Ins(31, 2), 0x80000005u, Dst(kInput, 3),  // dcl_texcoord0 v3
                               Ins(31, 2), 0x80000000u, Dst(kOut, 0),    // dcl_position o0
                               Ins(31, 2), 0x80000003u, Dst(kOut, 1),    // dcl_normal o1
                               Ins(31, 2), 0x80000005u, Dst(kOut, 2),    // dcl_texcoord0 o2
                               Ins(46, 2), Dst(3, 0, 0x1), Src(kInput, 1)}; // mova a0.x, v1
    for (uint32_t k = 0; k < 3; ++k) {
        for (uint32_t x : {Ins(9, 4), Dst(kOut, 0, 1u << k), Src(kInput, 0), SrcR(kConst, base + k), kRel}) t.push_back(x); // dp4 o0.?, v0, c[a0.x + base + k]
        for (uint32_t x : {Ins(8, 4), Dst(kOut, 1, 1u << k), Src(kInput, 2), SrcR(kConst, base + k), kRel}) t.push_back(x); // dp3 o1.?, v2, c[a0.x + base + k]
    }
    for (uint32_t x : {Ins(1, 2), Dst(kOut, 0, 0x8), Src(kConst, 0, 0xFF),  // mov o0.w, c0.w
                       Ins(1, 2), Dst(kOut, 1, 0x8), Src(kConst, 0, 0x00),  // mov o1.w, c0.x
                       Ins(1, 2), Dst(kOut, 2), Src(kInput, 3), kEnd})      // mov o2, v3
        t.push_back(x);
    return t;
}

// vs_1_1: oPos = v0 * (c4..c7), oD0 = c1 (saturated).
std::vector<uint32_t> PosVs11() {
    using namespace bc;
    std::vector<uint32_t> t = {0xFFFE0101u, Ins(31, 2), 0x80000000u, Dst(kInput, 0)};
    for (uint32_t k = 0; k < 4; ++k) for (uint32_t x : {Ins(9, 3), Dst(4, 0, 1u << k), Src(kInput, 0), Src(kConst, 4 + k)}) t.push_back(x);
    for (uint32_t x : {Ins(1, 2), Dst(5, 0), Src(kConst, 1), kEnd}) t.push_back(x);
    return t;
}

void OutputDeclScript(Script& s, Env& env) {
    constexpr uint32_t kBase = 10;
    struct In { float p[3]; uint8_t idx[4]; float n[3]; float uv[2]; }; // 36 bytes
    struct Pos { float p[3], n[3], uv[2]; };                           // POSITION FLOAT3 + NORMAL FLOAT3 + TEXCOORD0 FLOAT2
    struct PosT { float p[4], n[3]; uint16_t uv[2]; };                  // POSITIONT FLOAT4 + NORMAL FLOAT3 + TEXCOORD0 FLOAT16_2
    static uint32_t vs30 = 0, vs11 = 0, in_decl = 0, decl_pos = 0, decl_post = 0, decl_vs11 = 0, src = 0, dst_pos = 0, dst_post = 0, dst_vs11 = 0;
    static uint32_t m_vs30 = 0, m_vs11 = 0, m_in = 0, m_pos = 0, m_post = 0, m_vs11d = 0, m_consts = 0, m_vp = 0;
    static StderrCapture cap;
    s.Host([&env] {
        auto put = [&env](const void* p, size_t n) {
            const uint32_t m = env.e.GuestAlloc(static_cast<uint32_t>(n));
            assert(m);
            env.e.WriteGuestBytes(m, p, n);
            return m;
        };
        const std::vector<uint32_t> a = SkinVs30(kBase), b = PosVs11();
        m_vs30 = put(a.data(), a.size() * 4u);
        m_vs11 = put(b.data(), b.size() * 4u);
        // Input: POSITION FLOAT3 @0, BLENDINDICES UBYTE4 @12, NORMAL FLOAT3 @16, TEXCOORD0 FLOAT2 @28.
        const uint8_t in[5][8] = {{0, 0, 0, 0, 2, 0, 0, 0}, {0, 0, 12, 0, 5, 0, 2, 0}, {0, 0, 16, 0, 2, 0, 3, 0}, {0, 0, 28, 0, 1, 0, 5, 0},
                                  {0xFF, 0, 0, 0, 17, 0, 0, 0}};
        m_in = put(in, sizeof(in));
        const uint8_t pos[4][8] = {{0, 0, 0, 0, 2, 0, 0, 0}, {0, 0, 12, 0, 2, 0, 3, 0}, {0, 0, 24, 0, 1, 0, 5, 0}, {0xFF, 0, 0, 0, 17, 0, 0, 0}};
        m_pos = put(pos, sizeof(pos));
        const uint8_t post[4][8] = {{0, 0, 0, 0, 3, 0, 9, 0}, {0, 0, 16, 0, 2, 0, 3, 0}, {0, 0, 28, 0, 15, 0, 5, 0}, {0xFF, 0, 0, 0, 17, 0, 0, 0}};
        m_post = put(post, sizeof(post));
        const uint8_t v11[3][8] = {{0, 0, 0, 0, 3, 0, 0, 0}, {0, 0, 16, 0, 4, 0, 10, 0}, {0xFF, 0, 0, 0, 17, 0, 0, 0}}; // POSITION FLOAT4, COLOR0 D3DCOLOR
        m_vs11d = put(v11, sizeof(v11));
        // c0 = (0, 0, 0, 1), c1 = (2, 0.5, -1, 1), c4..c7 = diag(2, 2, 2, 4); bone 0 = translate x + 0.5,
        // bone 1 (index 3) = 90 degrees about z (x' = -y, y' = x) and z + 0.25.
        std::vector<float> c(size_t{kBase + 6} * 4, 0.0f);
        auto set = [&c](uint32_t r, float x, float y, float z, float w) { c[r * 4] = x; c[r * 4 + 1] = y; c[r * 4 + 2] = z; c[r * 4 + 3] = w; };
        set(0, 0, 0, 0, 1);
        set(1, 2.0f, 0.5f, -1.0f, 1.0f);
        set(4, 2, 0, 0, 0); set(5, 0, 2, 0, 0); set(6, 0, 0, 2, 0); set(7, 0, 0, 0, 4);
        set(kBase, 1, 0, 0, 0.5f); set(kBase + 1, 0, 1, 0, 0); set(kBase + 2, 0, 0, 1, 0);
        set(kBase + 3, 0, -1, 0, 0); set(kBase + 4, 1, 0, 0, 0); set(kBase + 5, 0, 0, 1, 0.25f);
        m_consts = put(c.data(), c.size() * 4u);
        const uint32_t vp[6] = {0u, 0u, 640u, 480u, FloatBits(0.0f), FloatBits(1.0f)};
        m_vp = put(vp, sizeof(vp));
    });
    auto create = [&s, &env](uint32_t slot, const uint32_t& mem, uint32_t& obj) {
        s.ComOk(env.dev, slot, [&env, &mem] { return std::vector<uint32_t>{mem, env.out}; });
        s.Host([&env, &obj] { obj = env.U32(env.out); assert(obj); });
    };
    create(kCreateVertexShader, m_vs30, vs30);
    create(kCreateVertexShader, m_vs11, vs11);
    create(kCreateVertexDeclaration, m_in, in_decl);
    create(kCreateVertexDeclaration, m_pos, decl_pos);
    create(kCreateVertexDeclaration, m_post, decl_post);
    create(kCreateVertexDeclaration, m_vs11d, decl_vs11);
    auto vb = [&s, &env](uint32_t size, uint32_t fvf, uint32_t& obj) {
        s.ComOk(env.dev, kCreateVertexBuffer, [&env, size, fvf] { return std::vector<uint32_t>{size, 0x8u, fvf, 2u, env.out, 0u}; });
        s.Host([&env, &obj] { obj = env.U32(env.out); assert(obj); });
    };
    vb(2u * sizeof(In), 0u, src);
    vb(2u * sizeof(Pos), 0u, dst_pos);
    vb(2u * sizeof(PosT), 0u, dst_post);
    vb(2u * 20u, 0u, dst_vs11);
    LockWrite(s, env, src, 0, 0, 0, [&env](uint32_t p) {
        const In v[2] = {{{1, 2, 3}, {0, 0, 0, 0}, {0, 0, 1}, {0.25f, 0.5f}}, {{1, 2, 3}, {3, 0, 0, 0}, {1, 0, 0}, {0.75f, 0.125f}}};
        env.e.WriteGuestBytes(p, v, sizeof(v));
    });
    s.ComOk(env.dev, kSetViewport, [] { return std::vector<uint32_t>{m_vp}; });
    s.ComOk(env.dev, kSetVertexShaderConstantF, [] { return std::vector<uint32_t>{0u, m_consts, kBase + 6u}; });
    s.ComOk(env.dev, kSetVertexDeclaration, [] { return std::vector<uint32_t>{in_decl}; });
    s.ComOk(env.dev, kSetStreamSource, [] { return std::vector<uint32_t>{0u, src, 0u, static_cast<uint32_t>(sizeof(In))}; });
    s.ComOk(env.dev, kSetVertexShader, [] { return std::vector<uint32_t>{vs30}; });
    s.Host([] { cap.Begin(); });

    // (a) vs_3_0 -> POSITION FLOAT3 + NORMAL FLOAT3 + TEXCOORD0 FLOAT2: skinned, untransformed.
    s.ComOk(env.dev, kDevProcessVertices, [] { return std::vector<uint32_t>{0u, 0u, 2u, dst_pos, decl_pos, 0u}; });
    s.ComOk(dst_pos, kBufLock, [&env] { return std::vector<uint32_t>{0u, 0u, env.out, kLockReadOnly}; });
    s.Host([&env] {
        Pos o[2];
        env.e.ReadGuestBytes(env.U32(env.out), o, sizeof(o));
        const Pos want[2] = {{{1.5f, 2, 3}, {0, 0, 1}, {0.25f, 0.5f}}, {{-2, 1, 3.25f}, {0, 1, 0}, {0.75f, 0.125f}}};
        for (int i = 0; i < 2; ++i) {
            if (std::memcmp(&o[i], &want[i], sizeof(Pos)) != 0)
                std::cerr << "[test_d3d9_bridge] vs_3_0 POSITION output vertex " << i << ": p (" << o[i].p[0] << ", " << o[i].p[1] << ", " << o[i].p[2]
                          << ") n (" << o[i].n[0] << ", " << o[i].n[1] << ", " << o[i].n[2] << ") uv (" << o[i].uv[0] << ", " << o[i].uv[1] << ")\n";
            assert(std::memcmp(&o[i], &want[i], sizeof(Pos)) == 0);
        }
    });
    s.ComOk(dst_pos, kBufUnlock, {});

    // (b) the same shader -> POSITIONT FLOAT4 (viewport 640 x 480, w = 1) + NORMAL + TEXCOORD0 FLOAT16_2.
    s.ComOk(env.dev, kDevProcessVertices, [] { return std::vector<uint32_t>{0u, 0u, 2u, dst_post, decl_post, 0u}; });
    s.ComOk(dst_post, kBufLock, [&env] { return std::vector<uint32_t>{0u, 0u, env.out, kLockReadOnly}; });
    s.Host([&env] {
        PosT o[2];
        env.e.ReadGuestBytes(env.U32(env.out), o, sizeof(o));
        // x = (1 + cx) * 320, y = (1 - cy) * 240, z = cz, rhw = 1; halves 0.25 / 0.5 / 0.75 / 0.125.
        const PosT want[2] = {{{800, -240, 3, 1}, {0, 0, 1}, {0x3400u, 0x3800u}}, {{-320, 0, 3.25f, 1}, {0, 1, 0}, {0x3A00u, 0x3000u}}};
        for (int i = 0; i < 2; ++i) {
            if (std::memcmp(&o[i], &want[i], sizeof(PosT)) != 0)
                std::cerr << "[test_d3d9_bridge] vs_3_0 POSITIONT output vertex " << i << ": (" << o[i].p[0] << ", " << o[i].p[1] << ", " << o[i].p[2]
                          << ", " << o[i].p[3] << ") uv 0x" << std::hex << o[i].uv[0] << " 0x" << o[i].uv[1] << std::dec << "\n";
            assert(std::memcmp(&o[i], &want[i], sizeof(PosT)) == 0);
        }
    });
    s.ComOk(dst_post, kBufUnlock, {});

    // (c) vs_1_1 -> POSITION FLOAT4 + COLOR0: oPos copied with no divide by w, oD0 saturated.
    s.ComOk(env.dev, kSetVertexShader, [] { return std::vector<uint32_t>{vs11}; });
    s.ComOk(env.dev, kDevProcessVertices, [] { return std::vector<uint32_t>{1u, 1u, 1u, dst_vs11, decl_vs11, 0u}; });
    s.ComOk(dst_vs11, kBufLock, [&env] { return std::vector<uint32_t>{0u, 0u, env.out, kLockReadOnly}; });
    s.Host([&env] {
        float p[4];
        uint32_t color = 0;
        env.e.ReadGuestBytes(env.U32(env.out) + 20u, p, sizeof(p));
        env.e.ReadGuestBytes(env.U32(env.out) + 36u, &color, 4);
        // v0 = (1, 2, 3, 1) * diag(2, 2, 2, 4) = (2, 4, 6, 4); oD0 = sat(2, 0.5, -1, 1) -> A 255 R 255 G 128 B 0.
        if (p[0] != 2.0f || p[1] != 4.0f || p[2] != 6.0f || p[3] != 4.0f || color != 0xFFFF8000u)
            std::cerr << "[test_d3d9_bridge] vs_1_1 POSITION output: (" << p[0] << ", " << p[1] << ", " << p[2] << ", " << p[3] << ") colour 0x" << std::hex
                      << color << std::dec << "\n";
        assert(p[0] == 2.0f && p[1] == 4.0f && p[2] == 6.0f && p[3] == 4.0f && color == 0xFFFF8000u);
    });
    s.ComOk(dst_vs11, kBufUnlock, {});

    // (d) errors, each with its log line: vs_3_0 with no output declaration; DestIndex + count
    // past the buffer; a destination that is not a vertex buffer; stream 0 with no buffer.
    auto fails = [&s, &env](uint32_t dst_index, uint32_t count, const uint32_t& dst, const uint32_t& decl) {
        s.Com(env.dev, kDevProcessVertices, [dst_index, count, &dst, &decl] { return std::vector<uint32_t>{0u, dst_index, count, dst, decl, 0u}; },
              [](uint32_t hr) { assert(hr == kInvalidCall); });
    };
    static const uint32_t kNull = 0;
    s.ComOk(env.dev, kSetVertexShader, [] { return std::vector<uint32_t>{vs30}; });
    fails(0u, 1u, dst_pos, kNull);
    fails(1u, 2u, dst_pos, decl_pos);
    fails(0u, 1u, decl_pos, decl_pos);
    s.ComOk(env.dev, kSetStreamSource, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
    fails(0u, 1u, dst_pos, decl_pos);
    s.ComOk(env.dev, kSetVertexShader, [] { return std::vector<uint32_t>{0u}; });
    s.Host([] {
        const std::string log = cap.End();
        for (const char* want : {"ProcessVertices: vs_3_0 -> output decl: FLOAT3 (2) as POSITION#0",
                                 "ProcessVertices: vs_1_1 -> output decl: FLOAT4 (3) as POSITION#0",
                                 "D3DERR_INVALIDCALL: vs_3_0 without an output declaration",
                                 "D3DERR_INVALIDCALL: destination range past the buffer | DestIndex 1 + VertexCount 2",
                                 "D3DERR_INVALIDCALL: pDestBuffer is not a vertex buffer",
                                 "D3DERR_INVALIDCALL: input stream without a vertex buffer bound | stream 0"}) {
            if (log.find(want) == std::string::npos) std::cerr << "[test_d3d9_bridge] missing log line: " << want << "\n" << log;
            assert(log.find(want) != std::string::npos);
        }
        std::cout << "[test_d3d9_bridge] ProcessVertices output declarations: vs_3_0 POSITION (as is) / POSITIONT (viewport) + NORMAL + TEXCOORD0 "
                     "by semantic, vs_1_1 POSITION, FLOAT16 / D3DCOLOR conversion, logged D3DERR_INVALIDCALL reasons OK.\n";
    });
}

// ProcessVertices in batches against one vertex at a time, byte by byte: random input and output
// declarations, random bytes in the source (NaN, infinities, denormals, palette indices out of
// range), sources that end before the last vertex, elements the shader does not write, both
// flag values. The case of Sims 2 (vs_3_0 -> POSITION FLOAT3 + NORMAL FLOAT3 + TEXCOORD0 FLOAT2)
// is case 0 of vs_3_0.
void BatchDifferentialScript(Script& s, Env& env) {
    constexpr uint32_t kCases = 240, kVerts = 41, kConsts = 60;
    struct Case {
        std::vector<uint8_t> in_decl, out_decl, src, dst;
        std::vector<float> consts;
        uint32_t shader = 0, in_stride = 0, src_size = 0, start = 0, dst_index = 0, count = 0, flags = 0;
        uint32_t m_in = 0, m_out = 0, m_consts = 0, in_obj = 0, out_obj = 0, src_obj = 0, dst_obj = 0;
        std::vector<uint8_t> got[2];
    };
    struct All { uint32_t vs[3] = {}, mem[3] = {}; uint64_t hash = 0xcbf29ce484222325ull; };
    auto all = std::make_shared<All>();
    auto seed = std::make_shared<uint64_t>(0x9E3779B97F4A7C15ull);
    auto rnd = [seed](uint32_t n) { uint64_t& x = *seed; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return static_cast<uint32_t>(x >> 20) % n; };
    auto wild = [rnd]() -> float {
        static const uint32_t k[] = {0u, 0x80000000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFC12345u, 0x7F812345u, 1u, 0x807FFFFFu, 0x7F7FFFFFu};
        uint32_t bits;
        if (rnd(12) == 0) bits = k[rnd(10)];
        else if (rnd(12) == 0) bits = rnd(0xFFFFFFFFu);
        else return (static_cast<float>(rnd(20001)) - 10000.0f) / 2500.0f;
        float f;
        std::memcpy(&f, &bits, 4);
        return f;
    };
    auto bytes = [](uint32_t t) -> uint32_t {
        static const uint8_t k[17] = {4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8};
        return k[t];
    };
    static const uint8_t kAny[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    auto element = [bytes](std::vector<uint8_t>& d, uint32_t& off, uint8_t type, uint8_t usage, uint8_t index = 0) {
        for (uint8_t b : {uint8_t{0}, uint8_t{0}, static_cast<uint8_t>(off), uint8_t{0}, type, uint8_t{0}, usage, index}) d.push_back(b);
        off += bytes(type);
    };
    auto end = [](std::vector<uint8_t>& d) { for (uint8_t b : {0xFF, 0, 0, 0, 17, 0, 0, 0}) d.push_back(b); };
    s.Host([&env, all] {
        const std::vector<uint32_t> t[3] = {PosVs11(), SkinVs(10), SkinVs30(10)};
        for (int k = 0; k < 3; ++k) {
            all->mem[k] = env.e.GuestAlloc(static_cast<uint32_t>(t[k].size() * 4u));
            env.e.WriteGuestBytes(all->mem[k], t[k].data(), t[k].size() * 4u);
        }
    });
    for (int k = 0; k < 3; ++k) {
        s.ComOk(env.dev, kCreateVertexShader, [&env, all, k] { return std::vector<uint32_t>{all->mem[k], env.out}; });
        s.Host([&env, all, k] { all->vs[k] = env.U32(env.out); assert(all->vs[k]); });
    }
    for (uint32_t n = 0; n < kCases; ++n) {
        auto c = std::make_shared<Case>();
        c->shader = n % 3;
        const bool game = n == 2; // the layouts of the game
        auto pick = [&](uint8_t usual) { return game || rnd(2) ? usual : kAny[rnd(17)]; };
        uint32_t off = 0;
        element(c->in_decl, off, pick(2), 0);                            // POSITION FLOAT3
        element(c->in_decl, off, game || rnd(3) ? 5 : kAny[rnd(17)], 2); // BLENDINDICES UBYTE4
        element(c->in_decl, off, pick(2), 3);                            // NORMAL FLOAT3
        element(c->in_decl, off, pick(1), 5);                            // TEXCOORD0 FLOAT2
        if (rnd(2)) element(c->in_decl, off, pick(4), 10);               // COLOR0 D3DCOLOR
        if (rnd(2)) element(c->in_decl, off, pick(2), 6);                // TANGENT
        end(c->in_decl);
        c->in_stride = off;
        off = 0;
        const bool post = !game && rnd(3) == 0;
        element(c->out_decl, off, post ? pick(3) : pick(2), post ? 9 : 0); // POSITIONT / POSITION
        element(c->out_decl, off, pick(2), 3);
        element(c->out_decl, off, pick(1), 5);
        if (!game) {
            if (rnd(2)) element(c->out_decl, off, pick(4), 10);
            if (rnd(2)) element(c->out_decl, off, pick(2), 6); // no shader writes it: copied from the input
            if (rnd(3) == 0) element(c->out_decl, off, pick(2), 7); // not in the input either
        }
        end(c->out_decl);
        c->count = 1u + rnd(kVerts);
        c->start = rnd(4);
        c->dst_index = rnd(4);
        c->flags = rnd(2);
        const uint32_t have = rnd(3) ? c->start + c->count : std::max(1u, c->start + rnd(c->count)); // sometimes short
        c->src_size = have * c->in_stride;
        for (uint32_t k = 0; k < c->src_size / 4u; ++k) {
            float f = wild();
            const uint8_t* p = reinterpret_cast<const uint8_t*>(&f);
            c->src.insert(c->src.end(), p, p + 4);
        }
        for (uint32_t v = 0; v < have; ++v) // small palette indices, mostly in range
            if (c->in_decl[12] == 5) c->src[v * c->in_stride + c->in_decl[10]] = static_cast<uint8_t>(rnd(rnd(8) ? 45 : 256));
        for (uint32_t k = 0; k < (c->dst_index + c->count) * off; ++k) c->dst.push_back(static_cast<uint8_t>(rnd(256)));
        for (uint32_t k = 0; k < kConsts * 4u; ++k) c->consts.push_back(wild());
        s.Host([&env, c] {
            auto put = [&env](const void* p, size_t size) {
                const uint32_t m = env.e.GuestAlloc(static_cast<uint32_t>(size));
                assert(m);
                env.e.WriteGuestBytes(m, p, size);
                return m;
            };
            c->m_in = put(c->in_decl.data(), c->in_decl.size());
            c->m_out = put(c->out_decl.data(), c->out_decl.size());
            c->m_consts = put(c->consts.data(), c->consts.size() * 4u);
        });
        s.ComOk(env.dev, kCreateVertexDeclaration, [&env, c] { return std::vector<uint32_t>{c->m_in, env.out}; });
        s.Host([&env, c] { c->in_obj = env.U32(env.out); });
        s.ComOk(env.dev, kCreateVertexDeclaration, [&env, c] { return std::vector<uint32_t>{c->m_out, env.out}; });
        s.Host([&env, c] { c->out_obj = env.U32(env.out); });
        s.ComOk(env.dev, kCreateVertexBuffer, [&env, c] { return std::vector<uint32_t>{c->src_size, 0x8u, 0u, 2u, env.out, 0u}; });
        s.Host([&env, c] { c->src_obj = env.U32(env.out); });
        s.ComOk(env.dev, kCreateVertexBuffer, [&env, c] { return std::vector<uint32_t>{static_cast<uint32_t>(c->dst.size()), 0x8u, 0u, 2u, env.out, 0u}; });
        s.Host([&env, c] { c->dst_obj = env.U32(env.out); });
        LockWrite(s, env, c->src_obj, 0, 0, 0, [&env, c](uint32_t p) { env.e.WriteGuestBytes(p, c->src.data(), c->src.size()); });
        s.ComOk(env.dev, kSetVertexShaderConstantF, [c] { return std::vector<uint32_t>{0u, c->m_consts, kConsts}; });
        s.ComOk(env.dev, kSetVertexDeclaration, [c] { return std::vector<uint32_t>{c->in_obj}; });
        s.ComOk(env.dev, kSetStreamSource, [c] { return std::vector<uint32_t>{0u, c->src_obj, 0u, c->in_stride}; });
        s.ComOk(env.dev, kSetVertexShader, [all, c] { return std::vector<uint32_t>{all->vs[c->shader]}; });
        for (int scalar = 0; scalar < 2; ++scalar) {
            LockWrite(s, env, c->dst_obj, 0, 0, 0, [&env, c](uint32_t p) { env.e.WriteGuestBytes(p, c->dst.data(), c->dst.size()); });
            s.Host([scalar] { macky::g_d3d9_pv_scalar = scalar != 0; });
            s.ComOk(env.dev, kDevProcessVertices,
                    [c] { return std::vector<uint32_t>{c->start, c->dst_index, c->count, c->dst_obj, c->out_obj, c->flags}; });
            s.ComOk(c->dst_obj, kBufLock, [&env] { return std::vector<uint32_t>{0u, 0u, env.out, kLockReadOnly}; });
            s.Host([&env, c, scalar] {
                macky::g_d3d9_pv_scalar = false;
                c->got[scalar].resize(c->dst.size());
                env.e.ReadGuestBytes(env.U32(env.out), c->got[scalar].data(), c->dst.size());
            });
            s.ComOk(c->dst_obj, kBufUnlock, {});
        }
        s.Host([c, all, n] {
            if (c->got[0] != c->got[1]) std::cerr << "[test_d3d9_bridge] ProcessVertices batch differs from one vertex at a time: case " << n << "\n";
            assert(c->got[0] == c->got[1]);
            for (uint8_t b : c->got[0]) { all->hash ^= b; all->hash *= 0x100000001b3ull; }
        });
    }
    s.ComOk(env.dev, kSetVertexShader, [] { return std::vector<uint32_t>{0u}; });
    s.ComOk(env.dev, kSetStreamSource, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
    s.Host([all] {
        std::cout << "[test_d3d9_bridge] ProcessVertices in batches == one vertex at a time: 240 random layouts byte by byte (hash " << std::hex << all->hash
                  << std::dec << ") OK.\n";
    });
}

} // namespace pvvs

// ---- FMT-01: a 4x back buffer (D3DPRESENT_PARAMETERS.MultiSampleType) with its 4x auto
// depth-stencil, a hard-edged triangle, StretchRect into a one-sample render target (the D3D9
// resolve), GetRenderTargetData: inside white, outside black, the edge pixels in between.
void BuildMsaaGpuScript(Script& s, Env& env) {
    if (!macky::MetalBackend::SupportsSampleCount(macky::GpuTextureFormat::BGRA8, 4) || !macky::MetalBackend::SupportsDepthSampleCount(4)) return;
    constexpr uint32_t kStretchRect = 34;
    static uint32_t dev = 0, bb = 0, rt = 0, sys = 0, tri = 0;
    s.Host([&env] {
        unsetenv("MACKY_USE_SOFTRASTER");
        const uint32_t p[14] = {64u, 64u, kFmtX8R8G8B8, 1u, 4u, 0u, 1u, 0u, 1u, 1u, kFmtD24S8, 0u, 0u, 0u}; // MultiSampleType 4
        env.e.WriteGuestBytes(env.pp, p, sizeof(p));
        tri = env.e.GuestAlloc(3u * 20u);
        const struct { float x, y, z, rhw; uint32_t c; } v[3] = {
            {2.3f, 1.7f, 0.5f, 1, 0xFFFFFFFFu}, {61.1f, 9.4f, 0.5f, 1, 0xFFFFFFFFu}, {9.9f, 62.6f, 0.5f, 1, 0xFFFFFFFFu}};
        env.e.WriteGuestBytes(tri, v, sizeof(v));
    });
    s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, 0x20u, env.pp, env.out}; });
    s.Host([&env] { dev = env.U32(env.out); assert(dev); });
    s.ComOk(dev, kGetBackBuffer, [&env] { return std::vector<uint32_t>{0u, 0u, 0u, env.out}; });
    s.Host([&env] { bb = env.U32(env.out); assert(bb); });
    s.ComOk(bb, kSurfGetDesc, [&env] { return std::vector<uint32_t>{env.out}; });
    s.Host([&env] { assert(env.U32(env.out + 16u) == 4u); });
    s.ComOk(dev, kCreateRenderTarget, [&env] { return std::vector<uint32_t>{64u, 64u, kFmtX8R8G8B8, 0u, 0u, 0u, env.out, 0u}; });
    s.Host([&env] { rt = env.U32(env.out); assert(rt); });
    s.ComOk(dev, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{64u, 64u, kFmtX8R8G8B8, 2u, env.out, 0u}; });
    s.Host([&env] { sys = env.U32(env.out); assert(sys); });
    s.ComOk(dev, kBeginScene, {});
    s.ComOk(dev, kClear, [] { return std::vector<uint32_t>{0u, 0u, 3u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    s.ComOk(dev, kSetRenderState, [] { return std::vector<uint32_t>{22u, 1u}; });  // D3DRS_CULLMODE NONE
    s.ComOk(dev, kSetRenderState, [] { return std::vector<uint32_t>{137u, 0u}; }); // D3DRS_LIGHTING FALSE
    s.ComOk(dev, kSetFVF, [] { return std::vector<uint32_t>{0x44u}; });            // XYZRHW | DIFFUSE
    s.ComOk(dev, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{4u, 1u, tri, 20u}; });
    s.ComOk(dev, kEndScene, {});
    s.ComOk(dev, kStretchRect, [] { return std::vector<uint32_t>{bb, 0u, rt, 0u, 0u}; }); // resolve
    s.ComOk(dev, kGetRenderTargetData, [] { return std::vector<uint32_t>{rt, sys}; });
    s.ComOk(sys, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, kLockReadOnly}; });
    s.Host([&env] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        auto px = [&env, pitch, bits](uint32_t x, uint32_t y) { uint32_t c = 0; env.e.ReadGuestBytes(bits + y * pitch + x * 4u, &c, 4); return c & 0xFFFFFFu; };
        assert(px(20, 20) == 0xFFFFFFu && px(60, 60) == 0u && px(2, 60) == 0u);
        uint32_t partial = 0;
        for (uint32_t y = 0; y < 64; ++y)
            for (uint32_t x = 0; x < 64; ++x) {
                const uint32_t g = (px(x, y) >> 8) & 0xFFu;
                if (g > 8u && g < 247u) ++partial;
            }
        if (partial < 20) std::cerr << "[test_d3d9_bridge] MSAA: only " << partial << " antialiased edge pixels\n";
        assert(partial >= 20);
        std::cout << "[test_d3d9_bridge] FMT-01: 4x back buffer resolved by StretchRect (" << partial << " edge pixels) OK.\n";
    });
    s.ComOk(sys, kSurfUnlockRect, {});
    s.Host([] { setenv("MACKY_USE_SOFTRASTER", "1", 1); });
}

// ---- Texture formats through the guest vtables on Metal (sims2-mac, Riverblossom Hills: objects
// with a white / black / bright blue look). Per D3DFORMAT the bridge offers in CheckDeviceFormat:
// CreateTexture -> LockRect -> raw D3D9 bytes -> fixed-function SELECTARG1(TEXTURE) for colour
// and alpha -> GetRenderTargetData of an A8R8G8B8 target. Expected texels are written by hand
// from the D3DFORMAT layouts (MSDN "D3DFORMAT", DXT block formats) and checked against
// softraster::DecodeTexture (the reference rasterizer) too.
// Then two cases of a stage whose texture is not 2D: a cube map on a fixed-function stage
// (FFP-01: 3-component texcoords and D3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR) and a volume, which
// reads white (not the 2D texture the previous draw had on that stage).
namespace texfmt {
constexpr uint32_t kFourCcDxt1 = 0x31545844u, kFourCcDxt3 = 0x33545844u, kFourCcDxt5 = 0x35545844u;
constexpr uint32_t kCreateVolumeTexture = 24;
constexpr uint32_t W = 64, H = 64;

struct Case {
    const char* name;
    uint32_t fmt;
    std::vector<uint8_t> block; // one texel (or one 4x4 block) repeated over the 4x4 texture
    uint32_t want;              // ARGB the stage outputs
};

std::vector<Case> Cases() {
    return {
        {"A8R8G8B8", 21, {0x20, 0x40, 0xFF, 0x80}, 0x80FF4020u},
        {"X8R8G8B8", 22, {0x20, 0x40, 0xFF, 0x00}, 0xFFFF4020u},
        {"R8G8B8", 20, {0x20, 0x40, 0xFF}, 0xFFFF4020u},                // bytes B, G, R
        {"R5G6B5", 23, {0x0A, 0xF8}, 0xFFFF0052u},                      // 0xF80A: R 31, G 0, B 10
        {"X1R5G5B5", 24, {0x1F, 0x00}, 0xFF0000FFu},                    // blue, X bit 0 -> alpha 1
        {"A1R5G5B5", 25, {0x00, 0x7C}, 0x00FF0000u},                    // red, A bit 0
        {"A4R4G4B4", 26, {0x40, 0x8F}, 0x88FF4400u},
        {"A8", 28, {0x80}, 0x80000000u},                                // D3D9: rgb 0
        {"L8", 50, {0x40}, 0xFF404040u},
        {"A8L8", 51, {0x40, 0x80}, 0x80404040u},
        // DXT1, 4-colour block (c0 0xF800 red > c1 0x001F blue), indices 0: red.
        {"DXT1", kFourCcDxt1, {0x00, 0xF8, 0x1F, 0x00, 0, 0, 0, 0}, 0xFFFF0000u},
        // DXT1 with 1-bit alpha: c0 <= c1 selects the 3-colour block, index 3 = transparent black.
        {"DXT1a", kFourCcDxt1, {0x1F, 0x00, 0x00, 0xF8, 0xFF, 0xFF, 0xFF, 0xFF}, 0x00000000u},
        {"DXT3", kFourCcDxt3, {0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0}, 0x88FF0000u},
        {"DXT5", kFourCcDxt5, {0x80, 0x80, 0, 0, 0, 0, 0, 0, 0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0}, 0x80FF0000u},
    };
}

// Bytes of a 4x4 texture made of `c.block` (pitch = what LockRect returns).
void FillTexture(Env& env, const Case& c, uint32_t pitch, uint32_t bits) {
    const bool dxt = c.fmt == kFourCcDxt1 || c.fmt == kFourCcDxt3 || c.fmt == kFourCcDxt5;
    const uint32_t rows = dxt ? 1u : 4u, per_row = dxt ? 1u : 4u;
    for (uint32_t y = 0; y < rows; ++y)
        for (uint32_t x = 0; x < per_row; ++x)
            env.e.WriteGuestBytes(bits + y * pitch + x * static_cast<uint32_t>(c.block.size()), c.block.data(), c.block.size());
}

std::vector<uint8_t> RawTexture(const Case& c) {
    const bool dxt = c.fmt == kFourCcDxt1 || c.fmt == kFourCcDxt3 || c.fmt == kFourCcDxt5;
    std::vector<uint8_t> raw;
    for (uint32_t i = 0; i < (dxt ? 1u : 16u); ++i) raw.insert(raw.end(), c.block.begin(), c.block.end());
    return raw;
}

struct Q { float x, y, z, rhw, u, v, w; }; // XYZRHW | TEX1 | TEXCOORDSIZE3(0), stride 28

// Quad over pixels [x, x + 8) x [y, y + 8) with one 3-component texcoord on every corner (2D
// textures read its .xy: (0.5, 0.5) is a texel centre of the 4x4 textures).
void WriteQuad(Env& env, uint32_t va, float x, float y, float u, float v, float w) {
    const float l = x - 0.5f, t = y - 0.5f, r = x + 7.5f, b = y + 7.5f;
    const Q q[6] = {{l, t, 0.5f, 1, u, v, w}, {r, t, 0.5f, 1, u, v, w}, {l, b, 0.5f, 1, u, v, w},
                    {r, t, 0.5f, 1, u, v, w}, {r, b, 0.5f, 1, u, v, w}, {l, b, 0.5f, 1, u, v, w}};
    env.e.WriteGuestBytes(va, q, sizeof(q));
}

// Untransformed XYZ | NORMAL quad (identity WORLD / VIEW / PROJECTION: x, y are clip space).
struct N { float x, y, z, nx, ny, nz; };
void WriteNormalQuad(Env& env, uint32_t va, float px, float py, float nx, float ny, float nz) {
    // Pixels [px, px + 8) x [py, py + 8) of the 64 x 64 viewport in clip space.
    auto cx = [](float p) { return p / 32.0f - 1.0f; };
    auto cy = [](float p) { return 1.0f - p / 32.0f; };
    const float l = cx(px), r = cx(px + 8.0f), t = cy(py), b = cy(py + 8.0f);
    const N q[6] = {{l, t, 0.5f, nx, ny, nz}, {r, t, 0.5f, nx, ny, nz}, {l, b, 0.5f, nx, ny, nz},
                    {r, t, 0.5f, nx, ny, nz}, {r, b, 0.5f, nx, ny, nz}, {l, b, 0.5f, nx, ny, nz}};
    env.e.WriteGuestBytes(va, q, sizeof(q));
}

bool NearArgb(uint32_t got, uint32_t want, int tol) {
    for (int sh = 0; sh < 32; sh += 8)
        if (std::abs(static_cast<int>((got >> sh) & 0xFFu) - static_cast<int>((want >> sh) & 0xFFu)) > tol) return false;
    return true;
}
} // namespace texfmt

void BuildTextureFormatGpuScript(Script& s, Env& env) {
    using namespace texfmt;
    static const std::vector<Case> cases = Cases();
    static uint32_t dev = 0, rt = 0, sys = 0, quads = 0, nquads = 0, red2d = 0, vol = 0, cube = 0;
    static std::vector<uint32_t> texs(cases.size(), 0u);
    static std::vector<uint32_t> px(W * H, 0u);
    s.Host([&env] {
        unsetenv("MACKY_USE_SOFTRASTER");
        const uint32_t p[14] = {W, H, kFmtX8R8G8B8, 1u, 0u, 0u, 1u, 0u, 1u, 1u, kFmtD24S8, 0u, 0u, 0u};
        env.e.WriteGuestBytes(env.pp, p, sizeof(p));
        quads = env.e.GuestAlloc(static_cast<uint32_t>(64u * 6u * sizeof(Q)));
        nquads = env.e.GuestAlloc(static_cast<uint32_t>(8u * 6u * sizeof(N)));
        assert(quads && nquads);
    });
    s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, 0x20u, env.pp, env.out}; });
    s.Host([&env] { dev = env.U32(env.out); assert(dev); });
    s.ComOk(dev, kCreateRenderTarget, [&env] { return std::vector<uint32_t>{W, H, kFmtA8R8G8B8, 0u, 0u, 0u, env.out, 0u}; });
    s.Host([&env] { rt = env.U32(env.out); assert(rt); });
    s.ComOk(dev, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{W, H, kFmtA8R8G8B8, 2u, env.out, 0u}; });
    s.Host([&env] { sys = env.U32(env.out); assert(sys); });

    // One 4x4, 1-level MANAGED texture per format, written with LockRect.
    for (size_t i = 0; i < cases.size(); ++i) {
        s.ComOk(dev, kCreateTexture, [&env, i] { return std::vector<uint32_t>{4u, 4u, 1u, 0u, cases[i].fmt, 1u, env.out, 0u}; });
        s.Host([&env, i] { texs[i] = env.U32(env.out); assert(texs[i]); });
        s.ComOk(texs[i], kTexLockRect, [&env] { return std::vector<uint32_t>{0u, env.out, 0u, 0u}; });
        s.Host([&env, i] {
            const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
            assert(bits && pitch);
            FillTexture(env, cases[i], pitch, bits);
        });
        s.ComOk(texs[i], kTexUnlockRect, [] { return std::vector<uint32_t>{0u}; });
    }
    // A red 2D texture, a volume texture and a cube map with one colour per face.
    s.ComOk(dev, kCreateTexture, [&env] { return std::vector<uint32_t>{4u, 4u, 1u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
    s.Host([&env] { red2d = env.U32(env.out); assert(red2d); });
    FillLevel(s, env, red2d, {0u}, 4u, 4u, 0xFFFF0000u);
    s.ComOk(dev, kCreateVolumeTexture, [&env] { return std::vector<uint32_t>{2u, 2u, 2u, 1u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
    s.Host([&env] { vol = env.U32(env.out); assert(vol); });
    s.ComOk(dev, kCreateCubeTexture, [&env] { return std::vector<uint32_t>{4u, 1u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
    s.Host([&env] { cube = env.U32(env.out); assert(cube); });
    static const uint32_t face_colors[6] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFF00u, 0xFFFF00FFu, 0xFF00FFFFu};
    for (uint32_t f = 0; f < 6; ++f) FillLevel(s, env, cube, {f, 0u}, 4u, 4u, face_colors[f]);

    s.ComOk(dev, kSetRenderTarget, [] { return std::vector<uint32_t>{0u, rt}; });
    s.ComOk(dev, kBeginScene, {});
    s.ComOk(dev, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF123456u, FloatBits(1.0f), 0u}; });
    for (const auto& rs : {std::pair<uint32_t, uint32_t>{7u, 0u}, {14u, 0u}, {22u, 1u}, {137u, 0u}, {27u, 0u}, {15u, 0u}, {52u, 0u}})
        s.ComOk(dev, kSetRenderState, [rs] { return std::vector<uint32_t>{rs.first, rs.second}; });
    // Stage 0: colour and alpha = TEXTURE; stage 1 off. POINT filtering, CLAMP.
    for (const auto& ts : {std::array<uint32_t, 3>{0u, 1u, 2u}, {0u, 2u, 2u}, {0u, 4u, 2u}, {0u, 5u, 2u}, {1u, 1u, 1u}})
        s.ComOk(dev, kSetTextureStageState, [ts] { return std::vector<uint32_t>{ts[0], ts[1], ts[2]}; });
    for (const auto& sm : {std::pair<uint32_t, uint32_t>{5u, 1u}, {6u, 1u}, {7u, 0u}, {1u, 3u}, {2u, 3u}})
        s.ComOk(dev, kSetSamplerState, [sm] { return std::vector<uint32_t>{0u, sm.first, sm.second}; });
    s.ComOk(dev, kSetFVF, [] { return std::vector<uint32_t>{0x004u | 0x100u | 0x10000u}; }); // XYZRHW | TEX1 | TEXCOORDSIZE3(0)
    for (size_t i = 0; i < cases.size(); ++i) {
        const float x = static_cast<float>((i % 8) * 8), y = static_cast<float>((i / 8) * 8);
        s.Host([&env, i, x, y] { WriteQuad(env, quads + static_cast<uint32_t>(i * 6u * sizeof(Q)), x, y, 0.5f, 0.5f, 0.0f); });
        s.ComOk(dev, kSetTexture, [i] { return std::vector<uint32_t>{0u, texs[i]}; });
        s.ComOk(dev, kDrawPrimitiveUP, [i] { return std::vector<uint32_t>{4u, 2u, quads + static_cast<uint32_t>(i * 6u * sizeof(Q)), static_cast<uint32_t>(sizeof(Q))}; });
    }
    // Row 3: red 2D on stage 0, then the volume on stage 0 (only SetTexture between the draws):
    // white, not red. Then the cube map with texcoord directions +X, -Y, -Z.
    const uint32_t row3 = 24u;
    struct Dir { float x, u, v, w; };
    static const Dir dirs[4] = {{0, 0.5f, 0.5f, 0}, {8, 0.5f, 0.5f, 0}, {16, 1, 0, 0}, {24, 0, -1, 0}};
    for (uint32_t k = 0; k < 4; ++k) {
        const uint32_t va_off = (32u + k) * 6u * static_cast<uint32_t>(sizeof(Q));
        s.Host([&env, k, va_off, row3] { WriteQuad(env, quads + va_off, dirs[k].x, static_cast<float>(row3), dirs[k].u, dirs[k].v, dirs[k].w); });
        s.ComOk(dev, kSetTexture, [k] { return std::vector<uint32_t>{0u, k == 0 ? red2d : k == 1 ? vol : cube}; });
        s.ComOk(dev, kDrawPrimitiveUP, [va_off] { return std::vector<uint32_t>{4u, 2u, quads + va_off, static_cast<uint32_t>(sizeof(Q))}; });
    }
    {
        const uint32_t va_off = 36u * 6u * static_cast<uint32_t>(sizeof(Q));
        s.Host([&env, va_off, row3] { WriteQuad(env, quads + va_off, 32.0f, static_cast<float>(row3), 0.0f, 0.0f, -1.0f); });
        s.ComOk(dev, kDrawPrimitiveUP, [va_off] { return std::vector<uint32_t>{4u, 2u, quads + va_off, static_cast<uint32_t>(sizeof(Q))}; });
    }
    // Row 4: D3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR (0x30000) into the cube, untransformed XYZ |
    // NORMAL with identity matrices and D3DRS_LOCALVIEWER (142) FALSE. Eye ray (0, 0, 1): normal
    // (0, 0, -1) reflects to -Z, normal (1, 0, 0) leaves it +Z, normal (0.7071, 0, -0.7071) turns it to +X.
    s.ComOk(dev, kSetRenderState, [] { return std::vector<uint32_t>{142u, 0u}; });
    s.ComOk(dev, kSetFVF, [] { return std::vector<uint32_t>{0x002u | 0x010u}; });
    s.ComOk(dev, kSetTextureStageState, [] { return std::vector<uint32_t>{0u, 11u, 0x30000u}; });
    struct Nq { float x, nx, ny, nz; };
    static const Nq nq[3] = {{0, 0, 0, -1}, {8, 1, 0, 0}, {16, 0.70710678f, 0, -0.70710678f}};
    for (uint32_t k = 0; k < 3; ++k) {
        const uint32_t va_off = k * 6u * static_cast<uint32_t>(sizeof(N));
        s.Host([&env, k, va_off] { WriteNormalQuad(env, nquads + va_off, nq[k].x, 32.0f, nq[k].nx, nq[k].ny, nq[k].nz); });
        s.ComOk(dev, kDrawPrimitiveUP, [va_off] { return std::vector<uint32_t>{4u, 2u, nquads + va_off, static_cast<uint32_t>(sizeof(N))}; });
    }
    s.ComOk(dev, kSetTextureStageState, [] { return std::vector<uint32_t>{0u, 11u, 0u}; });
    s.ComOk(dev, kEndScene, {});

    s.ComOk(dev, kGetRenderTargetData, [] { return std::vector<uint32_t>{rt, sys}; });
    s.ComOk(sys, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, kLockReadOnly}; });
    s.Host([&env] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        assert(bits && pitch >= W * 4u);
        for (uint32_t y = 0; y < H; ++y) env.e.ReadGuestBytes(bits + y * pitch, &px[y * W], W * 4u);
    });
    s.ComOk(sys, kSurfUnlockRect, {});
    s.Host([] {
        auto at = [](uint32_t x, uint32_t y) { return px[y * W + x]; };
        bool ok = true;
        auto expect = [&ok](const char* what, uint32_t got, uint32_t want, int tol) {
            const bool good = NearArgb(got, want, tol);
            std::cout << "[test_d3d9_bridge] texfmt " << what << ": 0x" << std::hex << got << " want 0x" << want << std::dec
                      << (good ? "" : "  <-- MISMATCH") << "\n";
            ok &= good;
        };
        for (size_t i = 0; i < cases.size(); ++i) {
            const uint32_t x = static_cast<uint32_t>((i % 8) * 8 + 4), y = static_cast<uint32_t>((i / 8) * 8 + 4);
            expect(cases[i].name, at(x, y), cases[i].want, 2);
            // The reference rasterizer's decoder agrees with the hand-written texel.
            std::vector<uint8_t> raw = RawTexture(cases[i]);
            std::vector<uint32_t> dec;
            const macky::softraster::Texture st{4u, 4u, cases[i].fmt, raw.data(), static_cast<uint32_t>(raw.size())};
            assert(macky::softraster::DecodeTexture(st, dec) && dec.size() == 16u);
            if (!NearArgb(dec[5], cases[i].want, 2)) {
                std::cerr << "[test_d3d9_bridge] texfmt " << cases[i].name << ": DecodeTexture 0x" << std::hex << dec[5] << std::dec << "\n";
                ok = false;
            }
        }
        expect("2D before volume (red)", at(4, 28), 0xFFFF0000u, 0);
        expect("volume on a FF stage (white, not the previous red)", at(12, 28), 0xFFFFFFFFu, 0);
        expect("FF cube +X", at(20, 28), face_colors[0], 0);
        expect("FF cube -Y", at(28, 28), face_colors[3], 0);
        expect("FF cube -Z", at(36, 28), face_colors[5], 0);
        expect("FF cube reflection -> -Z", at(4, 36), face_colors[5], 0);
        expect("FF cube reflection -> +Z", at(12, 36), face_colors[4], 0);
        expect("FF cube reflection -> +X", at(20, 36), face_colors[0], 0);
        assert(ok);
        std::cout << "[test_d3d9_bridge] texfmt: " << cases.size() << " texture formats, FF cube maps and a volume stage on Metal OK.\n";
    });
    s.Host([] { setenv("MACKY_USE_SOFTRASTER", "1", 1); });
}

// ---- What MetalBackend remembers per encoder (textures, samplers, buffer addresses, fill mode,
// depth bias; N-08). Every draw changes one of them against the previous draw of the same pass:
// FF cube / 2D / no texture / ps_2_0 reading s8 (the slot of the FF cube of stage 0), sampler only,
// textures destroyed and created between draws, fill mode and depth bias, and a state kept across
// a change of render target (new encoder).
void BuildBindShadowGpuScript(Script& s, Env& env) {
    using namespace texfmt;
    constexpr uint32_t kRelease = 2;
    static uint32_t dev = 0, rt = 0, rt2 = 0, sys = 0, quads = 0, red = 0, green = 0, two = 0, cube = 0, ps = 0, code = 0, tmp = 0;
    static std::vector<uint32_t> px(W * H, 0u);
    static uint32_t next_quad = 0;
    s.Host([&env] {
        unsetenv("MACKY_USE_SOFTRASTER");
        const uint32_t p[14] = {W, H, kFmtX8R8G8B8, 1u, 0u, 0u, 1u, 0u, 1u, 1u, kFmtD24S8, 0u, 0u, 0u};
        env.e.WriteGuestBytes(env.pp, p, sizeof(p));
        quads = env.e.GuestAlloc(static_cast<uint32_t>(64u * 6u * sizeof(Q)));
        using namespace bc;
        const std::vector<uint32_t> tokens = {0xFFFF0200u, Ins(31, 2), 0x80000000u, Dst(kTex, 0), Ins(31, 2), SamplerType(2), Dst(kSampler, 8),
                                              Ins(66, 3), Dst(kTemp, 0), Src(kTex, 0), Src(kSampler, 8),
                                              Ins(1, 2), Dst(kColorOut, 0), Src(kTemp, 0), kEnd};
        code = env.e.GuestAlloc(static_cast<uint32_t>(tokens.size() * 4u));
        assert(quads && code);
        env.e.WriteGuestBytes(code, tokens.data(), tokens.size() * 4u);
    });
    s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, 0x20u, env.pp, env.out}; });
    s.Host([&env] { dev = env.U32(env.out); assert(dev); });
    auto created = [&s, &env](uint32_t& obj) { s.Host([&env, &obj] { obj = env.U32(env.out); assert(obj); }); };
    s.ComOk(dev, kCreateRenderTarget, [&env] { return std::vector<uint32_t>{W, H, kFmtA8R8G8B8, 0u, 0u, 0u, env.out, 0u}; });
    created(rt);
    s.ComOk(dev, kCreateRenderTarget, [&env] { return std::vector<uint32_t>{W, H, kFmtA8R8G8B8, 0u, 0u, 0u, env.out, 0u}; });
    created(rt2);
    s.ComOk(dev, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{W, H, kFmtA8R8G8B8, 2u, env.out, 0u}; });
    created(sys);
    s.ComOk(dev, kCreatePixelShader, [&env] { return std::vector<uint32_t>{code, env.out}; });
    created(ps);
    auto texture = [&s, &env, &created](uint32_t& obj, uint32_t w, uint32_t argb) {
        s.ComOk(dev, kCreateTexture, [&env, w] { return std::vector<uint32_t>{w, 4u, 1u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
        created(obj);
        FillLevel(s, env, obj, {0u}, w, 4u, argb);
    };
    texture(red, 4u, 0xFFFF0000u);
    texture(green, 4u, 0xFF00FF00u);
    texture(two, 2u, 0xFFFF0000u); // left texel red, right texel blue
    s.ComOk(two, kTexLockRect, [&env] { return std::vector<uint32_t>{0u, env.out, 0u, 0u}; });
    s.Host([&env] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u), blue = 0xFF0000FFu;
        for (uint32_t y = 0; y < 4; ++y) env.e.WriteGuestBytes(bits + y * pitch + 4u, &blue, 4u);
    });
    s.ComOk(two, kTexUnlockRect, [] { return std::vector<uint32_t>{0u}; });
    s.ComOk(dev, kCreateCubeTexture, [&env] { return std::vector<uint32_t>{4u, 1u, 0u, kFmtA8R8G8B8, 1u, env.out, 0u}; });
    created(cube);
    static const uint32_t faces[6] = {0xFFFF00FFu, 0xFF010203u, 0xFF040506u, 0xFF070809u, 0xFF00FFFFu, 0xFF0A0B0Cu};
    for (uint32_t f = 0; f < 6; ++f) FillLevel(s, env, cube, {f, 0u}, 4u, 4u, faces[f]);

    auto rs = [&s](uint32_t state, uint32_t v) { s.ComOk(dev, kSetRenderState, [state, v] { return std::vector<uint32_t>{state, v}; }); };
    auto smp = [&s](uint32_t sampler, uint32_t type, uint32_t v) {
        s.ComOk(dev, kSetSamplerState, [sampler, type, v] { return std::vector<uint32_t>{sampler, type, v}; });
    };
    auto tex = [&s](uint32_t stage, const uint32_t& obj) { const uint32_t* o = &obj; s.ComOk(dev, kSetTexture, [stage, o] { return std::vector<uint32_t>{stage, *o}; }); };
    static const uint32_t kNone = 0;
    // One 8 x 8 quad at cell (cx, cy).
    auto draw = [&s, &env](uint32_t cx, uint32_t cy, float u, float v, float w) {
        const uint32_t off = next_quad++ * 6u * static_cast<uint32_t>(sizeof(Q));
        assert(off < 64u * 6u * sizeof(Q));
        s.Host([&env, off, cx, cy, u, v, w] { WriteQuad(env, quads + off, static_cast<float>(cx * 8u), static_cast<float>(cy * 8u), u, v, w); });
        s.ComOk(dev, kDrawPrimitiveUP, [off] { return std::vector<uint32_t>{4u, 2u, quads + off, static_cast<uint32_t>(sizeof(Q))}; });
    };
    s.ComOk(dev, kSetRenderTarget, [] { return std::vector<uint32_t>{0u, rt2}; });
    s.ComOk(dev, kBeginScene, {});
    s.ComOk(dev, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    s.ComOk(dev, kSetRenderTarget, [] { return std::vector<uint32_t>{0u, rt}; });
    s.ComOk(dev, kClear, [] { return std::vector<uint32_t>{0u, 0u, 3u, 0xFF123456u, FloatBits(1.0f), 0u}; });
    for (const auto& st : {std::pair<uint32_t, uint32_t>{7u, 0u}, {14u, 0u}, {22u, 1u}, {137u, 0u}, {27u, 0u}, {15u, 0u}, {52u, 0u}, {8u, 3u}, {195u, 0u}}) rs(st.first, st.second);
    for (const auto& ts : {std::array<uint32_t, 3>{0u, 1u, 2u}, {0u, 2u, 2u}, {0u, 4u, 2u}, {0u, 5u, 2u}, {1u, 1u, 1u}})
        s.ComOk(dev, kSetTextureStageState, [ts] { return std::vector<uint32_t>{ts[0], ts[1], ts[2]}; });
    for (uint32_t k : {0u, 8u})
        for (const auto& sm : {std::pair<uint32_t, uint32_t>{5u, 1u}, {6u, 1u}, {7u, 0u}, {1u, 3u}, {2u, 3u}}) smp(k, sm.first, sm.second);
    s.ComOk(dev, kSetFVF, [] { return std::vector<uint32_t>{0x004u | 0x100u | 0x10000u}; });

    // Row 0: cube, 2D, none, pixel shader on s8, cube, 2D, pixel shader, cube.
    tex(8, green);
    auto shader = [&s](const uint32_t& o) { const uint32_t* p = &o; s.ComOk(dev, kSetPixelShader, [p] { return std::vector<uint32_t>{*p}; }); };
    tex(0, cube); draw(0, 0, 1, 0, 0);
    tex(0, red); draw(1, 0, 0.5f, 0.5f, 0);
    tex(0, kNone); draw(2, 0, 0.5f, 0.5f, 0);
    shader(ps); draw(3, 0, 0.5f, 0.5f, 0);
    shader(kNone); tex(0, cube); draw(4, 0, 0, 0, 1);
    tex(0, red); draw(5, 0, 0.5f, 0.5f, 0);
    shader(ps); draw(6, 0, 0.5f, 0.5f, 0);
    shader(kNone); tex(0, cube); draw(7, 0, 1, 0, 0);
    // Row 1: one texture, only the sampler changes: clamp, wrap, clamp; point, linear, point.
    tex(0, two);
    draw(0, 1, 1.25f, 0.5f, 0);
    smp(0, 1, 1); draw(1, 1, 1.25f, 0.5f, 0);
    smp(0, 1, 3); draw(2, 1, 1.25f, 0.5f, 0);
    draw(3, 1, 0.5f, 0.5f, 0);
    smp(0, 5, 2); smp(0, 6, 2); draw(4, 1, 0.5f, 0.5f, 0);
    smp(0, 5, 1); smp(0, 6, 1); draw(5, 1, 0.5f, 0.5f, 0);
    // Row 2: a texture created, drawn and destroyed per draw.
    static const uint32_t colors[8] = {0xFF102030u, 0xFF405060u, 0xFF708090u, 0xFFA0B0C0u, 0xFFD0E0F0u, 0xFF0F1E2Du, 0xFF3C4B5Au, 0xFF697887u};
    for (uint32_t k = 0; k < 8; ++k) {
        texture(tmp, 4u, colors[k]);
        tex(0, tmp); draw(k, 2, 0.5f, 0.5f, 0);
        tex(0, kNone);
        s.Com(tmp, kRelease, {}, [](uint32_t rc) { assert(rc == 0u); });
    }
    // Row 3: fill mode solid, wireframe, solid.
    tex(0, red);
    draw(0, 3, 0.5f, 0.5f, 0);
    rs(8, 2); draw(1, 3, 0.5f, 0.5f, 0);
    rs(8, 3); draw(2, 3, 0.5f, 0.5f, 0);
    // Row 4: depth bias (LESS). Cell 0: equal depth fails, biased passes. Cell 1: bias back to 0
    // (depth 0.5), then -0.005 passes: it would not over a stale -0.01.
    rs(7, 1); rs(14, 1); rs(23, 2);
    const auto bias = [&rs](float v) { rs(195, FloatBits(v)); };
    draw(0, 4, 0.5f, 0.5f, 0);
    tex(0, green); draw(0, 4, 0.5f, 0.5f, 0);
    draw(2, 4, 0.5f, 0.5f, 0);
    bias(-0.01f); tex(0, cube); draw(0, 4, 1, 0, 0);
    bias(0.0f); tex(0, red); draw(1, 4, 0.5f, 0.5f, 0);
    bias(-0.005f); tex(0, green); draw(1, 4, 0.5f, 0.5f, 0);
    bias(0.0f); rs(7, 0); rs(14, 0);
    // Row 5: wireframe, texture, sampler and no change of state across two changes of encoder.
    tex(0, two); smp(0, 1, 1); rs(8, 2);
    draw(0, 5, 1.25f, 0.5f, 0);
    s.ComOk(dev, kSetRenderTarget, [] { return std::vector<uint32_t>{0u, rt2}; });
    draw(0, 0, 1.25f, 0.5f, 0);
    s.ComOk(dev, kSetRenderTarget, [] { return std::vector<uint32_t>{0u, rt}; });
    draw(1, 5, 1.25f, 0.5f, 0);
    rs(8, 3); draw(2, 5, 1.25f, 0.5f, 0);
    s.ComOk(dev, kSetRenderTarget, [] { return std::vector<uint32_t>{0u, rt2}; });
    draw(1, 0, 1.25f, 0.5f, 0);
    s.ComOk(dev, kSetRenderTarget, [] { return std::vector<uint32_t>{0u, rt}; });
    draw(3, 5, 1.25f, 0.5f, 0);
    s.ComOk(dev, kEndScene, {});

    s.ComOk(dev, kGetRenderTargetData, [] { return std::vector<uint32_t>{rt, sys}; });
    s.ComOk(sys, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, kLockReadOnly}; });
    s.Host([&env] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        for (uint32_t y = 0; y < H; ++y) env.e.ReadGuestBytes(bits + y * pitch, &px[y * W], W * 4u);
    });
    s.ComOk(sys, kSurfUnlockRect, {});
    s.Host([] {
        bool ok = true;
        // Pixel (2, 2) of the cell: inside the quad, off its edges and its diagonal (x + y = 7).
        auto expect = [&ok](const char* what, uint32_t cx, uint32_t cy, uint32_t want, int tol = 0) {
            const uint32_t got = px[(cy * 8u + 2u) * W + cx * 8u + 2u];
            if (NearArgb(got, want, tol)) return;
            std::cerr << "[test_d3d9_bridge] bind shadow, " << what << " (cell " << cx << ", " << cy << "): 0x" << std::hex << got << " want 0x" << want << std::dec << "\n";
            ok = false;
        };
        constexpr uint32_t kRed = 0xFFFF0000u, kGreen = 0xFF00FF00u, kBlue = 0xFF0000FFu, kBack = 0xFF123456u;
        expect("cube", 0, 0, faces[0]);
        expect("2D after cube", 1, 0, kRed);
        expect("no texture", 2, 0, 0xFFFFFFFFu);
        expect("pixel shader s8", 3, 0, kGreen);
        expect("cube after s8", 4, 0, faces[4]);
        expect("2D after cube", 5, 0, kRed);
        expect("pixel shader s8 after cube", 6, 0, kGreen);
        expect("cube after s8", 7, 0, faces[0]);
        expect("clamp", 0, 1, kBlue);
        expect("wrap", 1, 1, kRed);
        expect("clamp again", 2, 1, kBlue);
        expect("point", 3, 1, kBlue);
        expect("linear", 4, 1, 0xFF800080u, 2);
        expect("point again", 5, 1, kBlue);
        for (uint32_t k = 0; k < 8; ++k) expect("texture created after a destroy", k, 2, colors[k]);
        expect("solid", 0, 3, kRed);
        expect("wireframe", 1, 3, kBack);
        expect("solid again", 2, 3, kRed);
        expect("depth bias", 0, 4, faces[0]);
        expect("depth bias back to 0", 1, 4, kGreen);
        expect("wireframe, pass 1", 0, 5, kBack);
        expect("wireframe kept in a new encoder", 1, 5, kBack);
        expect("solid, wrap", 2, 5, kRed);
        expect("texture and wrap kept in a new encoder", 3, 5, kRed);
        assert(ok);
        std::cout << "[test_d3d9_bridge] N-08 bindings changed between draws of one pass on Metal OK.\n";
    });
    s.Host([] { setenv("MACKY_USE_SOFTRASTER", "1", 1); });
}

// ---- Dirty regions and native small formats (N-06) -------------------------------------------
// Directed part: the rules of Wine d3d9/tests/visual.c add_dirty_rect_test (READONLY,
// NO_DIRTY_UPDATE, AddDirtyRect, UpdateTexture, EvictManagedResources), border colour and sRGB of
// the native formats. Random part: LockRect of random rectangles and levels, many times per frame
// and across frames (renamed and reused storages), every texel read against the decoded bytes the
// game wrote.
namespace texdirty {
using texfmt::Q;
constexpr uint32_t W = 64, H = 64, kSlots = 64, kUpdateTexture = 31, kEvict = 5, kAddDirtyRect = 21, kNoDirty = 0x8000u;
uint32_t dev = 0, rt = 0, sys = 0, quads = 0, rect = 0;

struct Check { const char* what; uint32_t want; int tol; };
struct Batch {
    Script& s;
    Env& env;
    std::shared_ptr<std::vector<Check>> checks = std::make_shared<std::vector<Check>>();
    uint32_t n = 0;

    void Begin() {
        s.ComOk(dev, kBeginScene, {});
        s.ComOk(dev, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF123456u, FloatBits(1.0f), 0u}; });
    }
    // Draws one 8x8 cell that samples `tex` at (u, v, w); `want` is read when the script runs.
    void Draw(const char* what, const uint32_t& tex, float u, float v, float w, std::function<uint32_t()> want, int tol = 1) {
        assert(n < kSlots);
        const uint32_t i = n++, va_off = i * 6u * static_cast<uint32_t>(sizeof(Q));
        s.Host([this_env = &env, c = checks, what, want, tol, va_off, i, u, v, w] {
            texfmt::WriteQuad(*this_env, quads + va_off, static_cast<float>((i % 8) * 8), static_cast<float>((i / 8) * 8), u, v, w);
            c->push_back({what, want(), tol});
        });
        s.ComOk(dev, kSetTexture, [&tex] { return std::vector<uint32_t>{0u, tex}; });
        s.ComOk(dev, kDrawPrimitiveUP, [va_off] { return std::vector<uint32_t>{4u, 2u, quads + va_off, static_cast<uint32_t>(sizeof(Q))}; });
    }
    void End() {
        s.ComOk(dev, kEndScene, {});
        s.ComOk(dev, kGetRenderTargetData, [] { return std::vector<uint32_t>{rt, sys}; });
        s.ComOk(sys, kSurfLockRect, [e = &env] { return std::vector<uint32_t>{e->out, 0u, kLockReadOnly}; });
        s.Host([e = &env, c = checks] {
            const uint32_t pitch = e->U32(e->out), bits = e->U32(e->out + 4u);
            bool ok = true;
            for (size_t i = 0; i < c->size(); ++i) {
                const uint32_t x = static_cast<uint32_t>((i % 8) * 8 + 4), y = static_cast<uint32_t>((i / 8) * 8 + 4);
                const uint32_t got = e->U32(bits + y * pitch + x * 4u);
                if (texfmt::NearArgb(got, (*c)[i].want, (*c)[i].tol)) continue;
                std::cerr << "[test_d3d9_bridge] texdirty " << (*c)[i].what << " #" << i << ": 0x" << std::hex << got << " want 0x" << (*c)[i].want << std::dec << "\n";
                ok = false;
            }
            assert(ok);
            c->clear();
        });
        s.ComOk(sys, kSurfUnlockRect, {});
        n = 0;
    }
};

void Create(Script& s, Env& env, uint32_t& tex, uint32_t size, uint32_t levels, uint32_t fmt, uint32_t pool, uint32_t usage = 0) {
    s.ComOk(dev, kCreateTexture, [&env, size, levels, fmt, pool, usage] { return std::vector<uint32_t>{size, size, levels, usage, fmt, pool, env.out, 0u}; });
    s.Host([&env, &tex] { tex = env.U32(env.out); assert(tex); });
}

// Locks [x0, x1) x [y0, y1) (x1 = 0: whole level of `size`) and writes 32-bit `argb`.
void Fill(Script& s, Env& env, const uint32_t& tex, uint32_t level, uint32_t size, uint32_t argb, uint32_t flags, uint32_t x0 = 0, uint32_t y0 = 0, uint32_t x1 = 0, uint32_t y1 = 0) {
    const bool part = x1 != 0;
    s.ComOk(tex, kTexLockRect, [&env, level, flags, part, x0, y0, x1, y1] {
        const uint32_t rc[4] = {x0, y0, x1, y1};
        env.e.WriteGuestBytes(rect, rc, sizeof(rc));
        return std::vector<uint32_t>{level, env.out, part ? rect : 0u, flags};
    });
    s.Host([&env, size, argb, part, x0, y0, x1, y1] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        const std::vector<uint32_t> row(part ? x1 - x0 : size, argb);
        for (uint32_t y = 0; y < (part ? y1 - y0 : size); ++y) env.e.WriteGuestBytes(bits + y * pitch, row.data(), row.size() * 4u);
    });
    s.ComOk(tex, kTexUnlockRect, [level] { return std::vector<uint32_t>{level}; });
}

void AddDirty(Script& s, Env& env, const uint32_t& tex, bool part, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t want = kOk) {
    s.Com(tex, kAddDirtyRect, [&env, part, x0, y0, x1, y1] {
        const uint32_t rc[4] = {x0, y0, x1, y1};
        env.e.WriteGuestBytes(rect, rc, sizeof(rc));
        return std::vector<uint32_t>{part ? rect : 0u};
    }, [want](uint32_t hr) { assert(hr == want); });
}

void Update(Script& s, const uint32_t& src, const uint32_t& dst) {
    s.ComOk(dev, kUpdateTexture, [&src, &dst] { return std::vector<uint32_t>{src, dst}; });
}

void Sampler(Script& s, uint32_t state, uint32_t value) {
    s.ComOk(dev, kSetSamplerState, [state, value] { return std::vector<uint32_t>{0u, state, value}; });
}

// Random part: one 32x32 texture with 3 levels per format.
struct Rnd {
    uint32_t fmt, bytes, dim;
    uint32_t tex = 0, stage = 0;                     // stage: SYSTEMMEM twin (UpdateTexture) or 0
    std::vector<uint8_t> host[3];
};
std::vector<Rnd> rnd;

uint32_t Texel(const Rnd& r, uint32_t level, uint32_t x, uint32_t y) {
    std::vector<uint32_t> dec;
    const uint32_t n = 32u >> level;
    const macky::softraster::Texture st{n, n, r.fmt, r.host[level].data(), static_cast<uint32_t>(r.host[level].size())};
    assert(macky::softraster::DecodeTexture(st, dec));
    return dec[size_t{y} * n + x];
}
} // namespace texdirty

void BuildTextureDirtyGpuScript(Script& s, Env& env) {
    using namespace texdirty;
    s.Host([&env] {
        unsetenv("MACKY_USE_SOFTRASTER");
        const uint32_t p[14] = {W, H, kFmtX8R8G8B8, 1u, 0u, 0u, 1u, 0u, 1u, 1u, kFmtD24S8, 0u, 0u, 0u};
        env.e.WriteGuestBytes(env.pp, p, sizeof(p));
        quads = env.e.GuestAlloc(static_cast<uint32_t>(kSlots * 6u * sizeof(Q)));
        rect = env.e.GuestAlloc(32u);
        assert(quads && rect);
    });
    s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, 0x20u, env.pp, env.out}; });
    s.Host([&env] { dev = env.U32(env.out); assert(dev); });
    s.ComOk(dev, kCreateRenderTarget, [&env] { return std::vector<uint32_t>{W, H, kFmtA8R8G8B8, 0u, 0u, 0u, env.out, 0u}; });
    s.Host([&env] { rt = env.U32(env.out); assert(rt); });
    s.ComOk(dev, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{W, H, kFmtA8R8G8B8, 2u, env.out, 0u}; });
    s.Host([&env] { sys = env.U32(env.out); assert(sys); });
    s.ComOk(dev, kSetRenderTarget, [] { return std::vector<uint32_t>{0u, rt}; });
    for (const auto& rs : {std::pair<uint32_t, uint32_t>{7u, 0u}, {14u, 0u}, {22u, 1u}, {137u, 0u}, {27u, 0u}, {15u, 0u}, {52u, 0u}})
        s.ComOk(dev, kSetRenderState, [rs] { return std::vector<uint32_t>{rs.first, rs.second}; });
    for (const auto& ts : {std::array<uint32_t, 3>{0u, 1u, 2u}, {0u, 2u, 2u}, {0u, 4u, 2u}, {0u, 5u, 2u}, {1u, 1u, 1u}})
        s.ComOk(dev, kSetTextureStageState, [ts] { return std::vector<uint32_t>{ts[0], ts[1], ts[2]}; });
    for (const auto& sm : {std::pair<uint32_t, uint32_t>{5u, 1u}, {6u, 1u}, {7u, 1u}, {1u, 3u}, {2u, 3u}}) Sampler(s, sm.first, sm.second);
    s.ComOk(dev, kSetFVF, [] { return std::vector<uint32_t>{0x004u | 0x100u | 0x10000u}; });

    Batch b{s, env};
    auto is = [](uint32_t c) { return [c] { return c; }; };
    constexpr uint32_t kRed = 0xFFFF0000u, kGreen = 0xFF00FF00u, kBlue = 0xFF0000FFu, kWhite = 0xFFFFFFFFu, kPink = 0xFFFF00FFu;
    // Texel centres of a 16x16 texture: the middle (inside the part rectangle) and the corner.
    constexpr float kMid = 8.5f / 16.0f, kCorner = 0.5f / 16.0f;
    static uint32_t man = 0, red = 0, green = 0, dst = 0, dst2 = 0, dyn = 0;
    Create(s, env, man, 16u, 2u, kFmtA8R8G8B8, 1u);
    Create(s, env, red, 16u, 1u, kFmtA8R8G8B8, 2u);
    Create(s, env, green, 16u, 1u, kFmtA8R8G8B8, 2u);
    Create(s, env, dst, 16u, 1u, kFmtA8R8G8B8, 0u);
    Create(s, env, dst2, 16u, 1u, kFmtA8R8G8B8, 0u);
    Create(s, env, dyn, 16u, 1u, kFmtA8R8G8B8, 0u, 0x200u);
    b.Begin();
    // MANAGED.
    Fill(s, env, man, 0, 16, kRed, 0);
    Fill(s, env, man, 1, 8, kGreen, 0);
    b.Draw("managed first upload", man, kMid, kMid, 0, is(kRed));
    Fill(s, env, man, 0, 16, kBlue, kLockReadOnly);
    Fill(s, env, man, 1, 8, kBlue, kLockReadOnly);
    b.Draw("managed READONLY not uploaded", man, kMid, kMid, 0, is(kRed));
    Fill(s, env, man, 0, 16, kWhite, kNoDirty);
    Fill(s, env, man, 1, 8, kWhite, kNoDirty);
    b.Draw("managed NO_DIRTY_UPDATE not uploaded", man, kMid, kMid, 0, is(kRed));
    AddDirty(s, env, man, true, 6, 6, 12, 12);
    b.Draw("managed AddDirtyRect inside", man, kMid, kMid, 0, is(kWhite));
    b.Draw("managed AddDirtyRect outside", man, kCorner, kCorner, 0, is(kRed));
    Sampler(s, 9u, 1u);
    b.Draw("managed AddDirtyRect level 1 inside", man, 4.5f / 8.0f, 4.5f / 8.0f, 0, is(kWhite));
    b.Draw("managed AddDirtyRect level 1 outside", man, 0.5f / 8.0f, 0.5f / 8.0f, 0, is(kGreen));
    Sampler(s, 9u, 0u);
    AddDirty(s, env, man, false, 0, 0, 0, 0);
    b.Draw("managed AddDirtyRect(NULL)", man, kCorner, kCorner, 0, is(kWhite));
    Fill(s, env, man, 0, 16, kPink, 0, 4, 4, 12, 12);
    Fill(s, env, man, 0, 16, kGreen, 0, 0, 0, 2, 2);
    b.Draw("managed two rectangles, middle", man, kMid, kMid, 0, is(kPink));
    b.Draw("managed two rectangles, corner", man, kCorner, kCorner, 0, is(kGreen));
    b.Draw("managed two rectangles, rest", man, 15.5f / 16.0f, kCorner, 0, is(kWhite));
    Fill(s, env, man, 0, 16, kBlue, kNoDirty);
    s.ComOk(dev, kEvict, {});
    b.Draw("managed EvictManagedResources", man, kCorner, kCorner, 0, is(kBlue));
    AddDirty(s, env, man, true, 0, 0, 16, 17, kInvalidCall);
    AddDirty(s, env, man, true, 4, 4, 2, 2, kInvalidCall);
    // UpdateTexture.
    Fill(s, env, red, 0, 16, kRed, 0);
    Fill(s, env, green, 0, 16, kGreen, 0);
    Update(s, green, dst);
    Update(s, red, dst2);
    Update(s, green, dst2); // green is clean: nothing copied
    b.Draw("UpdateTexture dst", dst, kMid, kMid, 0, is(kGreen));
    b.Draw("UpdateTexture clean source", dst2, kMid, kMid, 0, is(kRed));
    AddDirty(s, env, dst2, false, 0, 0, 0, 0); // ignored on the destination
    Update(s, green, dst2);
    b.Draw("UpdateTexture AddDirtyRect on dst", dst2, kMid, kMid, 0, is(kRed));
    AddDirty(s, env, green, true, 6, 6, 12, 12);
    Update(s, green, dst2);
    b.Draw("UpdateTexture part inside", dst2, kMid, kMid, 0, is(kGreen));
    b.Draw("UpdateTexture part outside", dst2, kCorner, kCorner, 0, is(kRed));
    Fill(s, env, green, 0, 16, kBlue, kNoDirty);
    Update(s, green, dst2);
    b.Draw("UpdateTexture after NO_DIRTY_UPDATE", dst2, kMid, kMid, 0, is(kGreen));
    Fill(s, env, green, 0, 16, kPink, kLockReadOnly); // SYSTEMMEM keeps the bytes
    Update(s, green, dst2);
    b.Draw("UpdateTexture after READONLY", dst2, kMid, kMid, 0, is(kGreen));
    AddDirty(s, env, green, false, 0, 0, 0, 0);
    Update(s, green, dst2);
    b.Draw("UpdateTexture READONLY bytes after AddDirtyRect", dst2, kCorner, kCorner, 0, is(kPink));
    Fill(s, env, green, 0, 16, kWhite, 0, 4, 4, 12, 12);
    Update(s, green, dst2);
    b.Draw("UpdateTexture part lock inside", dst2, kMid, kMid, 0, is(kWhite));
    b.Draw("UpdateTexture part lock outside", dst2, kCorner, kCorner, 0, is(kPink));
    Fill(s, env, green, 0, 16, kBlue, kNoDirty);
    b.Draw("SYSTEMMEM drawn directly", green, kMid, kMid, 0, is(kBlue));
    // A dynamic DEFAULT texture ignores NO_DIRTY_UPDATE.
    Fill(s, env, dyn, 0, 16, kRed, 0);
    b.Draw("dynamic", dyn, kMid, kMid, 0, is(kRed));
    Fill(s, env, dyn, 0, 16, kGreen, kNoDirty);
    b.Draw("dynamic NO_DIRTY_UPDATE", dyn, kMid, kMid, 0, is(kGreen));
    // Native formats: border colour, sRGB and a cube face written with a rectangle.
    static uint32_t a8 = 0, a4 = 0, cube = 0;
    Create(s, env, a8, 4u, 1u, 28u, 1u);
    Create(s, env, a4, 4u, 1u, 26u, 1u);
    for (uint32_t k = 0; k < 2; ++k) {
        const uint32_t& tx = k ? a4 : a8;
        s.ComOk(tx, kTexLockRect, [&env] { return std::vector<uint32_t>{0u, env.out, 0u, 0u}; });
        s.Host([&env, k] {
            const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
            for (uint32_t y = 0; y < 4; ++y)
                for (uint32_t x = 0; x < 4; ++x) {
                    const uint8_t v[2] = {static_cast<uint8_t>(k ? 0x40 : 0x80), 0x8F};
                    env.e.WriteGuestBytes(bits + y * pitch + x * (k + 1u), v, k + 1u);
                }
        });
        s.ComOk(tx, kTexUnlockRect, [] { return std::vector<uint32_t>{0u}; });
        const uint32_t texel = k ? 0x88FF4400u : 0x80000000u;
        b.Draw("native", tx, 0.5f, 0.5f, 0, is(texel));
        if (k) {
            Sampler(s, 11u, 1u);
            b.Draw("A4R4G4B4 sRGB", tx, 0.5f, 0.5f, 0, is(0x88FF0F00u)); // 0x44 = 0.2667 -> 0.0578 = 0x0F
            Sampler(s, 11u, 0u);
        }
        Sampler(s, 1u, 4u);
        for (const uint32_t border : {0xFFFFFFFFu, 0xFF000000u, 0u}) {
            Sampler(s, 4u, border);
            b.Draw("border colour", tx, -0.5f, 0.5f, 0, is(border));
            b.Draw("inside with border", tx, 0.5f, 0.5f, 0, is(texel));
        }
        Sampler(s, 1u, 3u);
        b.Draw("after border", tx, 0.5f, 0.5f, 0, is(texel));
    }
    s.ComOk(dev, kCreateCubeTexture, [&env] { return std::vector<uint32_t>{8u, 1u, 0u, 28u, 1u, env.out, 0u}; });
    s.Host([&env] { cube = env.U32(env.out); assert(cube); });
    for (uint32_t pass = 0; pass < 2; ++pass) {
        for (uint32_t f = 0; f < (pass ? 1u : 6u); ++f) {
            s.ComOk(cube, kTexLockRect, [&env, f, pass] {
                const uint32_t rc[4] = {3, 3, 6, 6};
                env.e.WriteGuestBytes(rect, rc, sizeof(rc));
                return std::vector<uint32_t>{f, 0u, env.out, pass ? rect : 0u, 0u};
            });
            s.Host([&env, f, pass] {
                const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u), n = pass ? 3u : 8u;
                const std::vector<uint8_t> row(n, static_cast<uint8_t>(pass ? 0xF0 : 0x20 * (f + 1)));
                for (uint32_t y = 0; y < n; ++y) env.e.WriteGuestBytes(bits + y * pitch, row.data(), n);
            });
            s.ComOk(cube, kTexUnlockRect, [f] { return std::vector<uint32_t>{f, 0u}; });
        }
        b.Draw("cube A8 +X", cube, 1, 0.05f, 0.05f, is(pass ? 0xF0000000u : 0x20000000u));
        b.Draw("cube A8 +X edge", cube, 1, 0.95f, 0.95f, is(0x20000000u));
        b.Draw("cube A8 -Z", cube, 0.05f, 0.05f, -1, is(0xC0000000u));
    }
    b.End();

    // Random locks. 24 rounds of 60 draws; some rounds do not read back in the middle of the frame.
    rnd = {{21u, 4, 1}, {22u, 4, 1}, {28u, 1, 1}, {26u, 2, 1}, {20u, 3, 1}, {23u, 2, 1},
           {texfmt::kFourCcDxt1, 8, 4}, {texfmt::kFourCcDxt3, 16, 4}, {texfmt::kFourCcDxt5, 16, 4}};
    const size_t formats = rnd.size();
    for (size_t i = 0; i < formats; ++i) rnd.push_back(rnd[i]); // second half: DEFAULT fed by UpdateTexture
    uint32_t seed = 12345;
    auto next = [&seed](uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; };
    auto write = [&](size_t i, uint32_t level, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, bool whole, uint32_t sd) {
        const uint32_t& lk = i < formats ? rnd[i].tex : rnd[i].stage;
        s.ComOk(lk, kTexLockRect, [&env, level, x0, y0, x1, y1, whole] {
            const uint32_t rc[4] = {x0, y0, x1, y1};
            env.e.WriteGuestBytes(rect, rc, sizeof(rc));
            return std::vector<uint32_t>{level, env.out, whole ? 0u : rect, 0u};
        });
        s.Host([&env, i, level, x0, y0, x1, y1, sd] {
            Rnd& r = rnd[i];
            const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
            const uint32_t n = 32u >> level, hp = std::max(1u, n / r.dim) * r.bytes;
            r.host[level].resize(size_t{hp} * std::max(1u, n / r.dim));
            assert(pitch == hp);
            uint32_t q = sd;
            for (uint32_t y = y0 / r.dim; y < (y1 + r.dim - 1) / r.dim; ++y) {
                std::vector<uint8_t> row((x1 - x0 + r.dim - 1) / r.dim * r.bytes);
                for (uint8_t& v : row) { q = q * 1664525u + 1013904223u; v = static_cast<uint8_t>(q >> 16); }
                env.e.WriteGuestBytes(bits + (y - y0 / r.dim) * pitch, row.data(), row.size());
                std::memcpy(r.host[level].data() + size_t{y} * hp + x0 / r.dim * r.bytes, row.data(), row.size());
            }
        });
        s.ComOk(lk, kTexUnlockRect, [level] { return std::vector<uint32_t>{level}; });
        if (i >= formats) Update(s, rnd[i].stage, rnd[i].tex);
    };
    for (size_t i = 0; i < rnd.size(); ++i) {
        Create(s, env, rnd[i].tex, 32u, 3u, rnd[i].fmt, i < formats ? 1u : 0u);
        if (i >= formats) Create(s, env, rnd[i].stage, 32u, 3u, rnd[i].fmt, 2u);
        for (uint32_t l = 0; l < 3; ++l) write(i, l, 0, 0, 32u >> l, 32u >> l, true, next(1u << 20));
    }
    for (uint32_t round = 0; round < 24; ++round) {
        b.Begin();
        while (b.n < 60) {
            const size_t i = next(static_cast<uint32_t>(rnd.size()));
            const uint32_t level = next(3), n = 32u >> level, bd = rnd[i].dim;
            for (uint32_t k = 1 + next(3); k; --k) { // one to three locks per draw
                const uint32_t g = n / bd;
                const uint32_t ax = next(g), ay = next(g), bx = ax + 1 + next(g - ax), by = ay + 1 + next(g - ay);
                write(i, level, ax * bd, ay * bd, bx * bd, by * bd, false, next(1u << 20));
            }
            Sampler(s, 9u, level);
            for (uint32_t k = 0; k < 2; ++k) {
                const uint32_t x = next(n), y = next(n);
                b.Draw("random lock", rnd[i].tex, (static_cast<float>(x) + 0.5f) / static_cast<float>(n), (static_cast<float>(y) + 0.5f) / static_cast<float>(n), 0,
                       [i, level, x, y] { return Texel(rnd[i], level, x, y); }, rnd[i].dim == 4 ? 4 : 1);
            }
            // Another level of the same texture must not have moved.
            const uint32_t ol = (level + 1) % 3, on = 32u >> ol, ox = next(on), oy = next(on);
            Sampler(s, 9u, ol);
            b.Draw("random lock, other level", rnd[i].tex, (static_cast<float>(ox) + 0.5f) / static_cast<float>(on), (static_cast<float>(oy) + 0.5f) / static_cast<float>(on), 0,
                   [i, ol, ox, oy] { return Texel(rnd[i], ol, ox, oy); }, rnd[i].dim == 4 ? 4 : 1);
        }
        b.End();
        if (round % 3 == 2) s.ComOk(dev, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
    }
    Sampler(s, 9u, 0u);
    s.Host([] {
        std::cout << "[test_d3d9_bridge] texdirty: dirty regions, UpdateTexture, native A8 / A4R4G4B4 and random locks on Metal OK.\n";
        setenv("MACKY_USE_SOFTRASTER", "1", 1);
    });
}

// ---- Fixed function without COLOR0 and LIGHTING off (sims2-mac, Riverblossom Hills: black silo,
// light-blue barn roof drawn the same by Metal and by the reference rasterizer). D3D9 gives such
// a vertex opaque white diffuse; the material only enters the lighting equation (Wine
// glsl_shader.c: "ffp_varying_diffuse = vec4(1.0)" without a diffuse attribute). The bridge used
// Material.Diffuse, so an unlit mesh took the colour of the last SetMaterial. Here: red material,
// LIGHTING off, XYZ | NORMAL triangle -> white on both paths, not red.
namespace unlit {
constexpr uint32_t W = 64, H = 64; // vertices: ::NVtx, XYZ | NORMAL (FVF 0x12)
uint32_t tri = 0, mat = 0; // guest triangle and D3DMATERIAL9, filled when the script runs

// The frame: red material, LIGHTING off, one triangle over the top-left half, Present.
void Frame(Script& s, const uint32_t& dev) {
    for (const auto& rs : {std::pair<uint32_t, uint32_t>{7u, 0u}, {14u, 0u}, {22u, 1u}, {137u, 0u}, {27u, 0u}, {15u, 0u}, {52u, 0u}})
        s.ComOk(dev, kSetRenderState, [rs] { return std::vector<uint32_t>{rs.first, rs.second}; });
    s.ComOk(dev, kSetMaterial, [] { return std::vector<uint32_t>{mat}; });
    s.ComOk(dev, kSetTexture, [] { return std::vector<uint32_t>{0u, 0u}; });
    s.ComOk(dev, kSetTextureStageState, [] { return std::vector<uint32_t>{0u, 1u, 2u}; }); // COLOROP SELECTARG1
    s.ComOk(dev, kSetTextureStageState, [] { return std::vector<uint32_t>{0u, 2u, 0u}; }); // COLORARG1 DIFFUSE
    s.ComOk(dev, kSetFVF, [] { return std::vector<uint32_t>{0x12u}; });
    s.ComOk(dev, kBeginScene, {});
    s.ComOk(dev, kClear, [] { return std::vector<uint32_t>{0u, 0u, 1u, 0xFF000000u, FloatBits(1.0f), 0u}; });
    s.ComOk(dev, kDrawPrimitiveUP, [] { return std::vector<uint32_t>{4u, 1u, tri, 24u}; });
    s.ComOk(dev, kEndScene, {});
}

void Check(const char* path, const std::vector<uint32_t>& px) {
    const uint32_t in = px[8u * W + 8u] & 0xFFFFFFu, out = px[56u * W + 56u] & 0xFFFFFFu;
    if (in != 0xFFFFFFu || out != 0u)
        std::cerr << "[test_d3d9_bridge] unlit_no_diffuse (" << path << "): inside 0x" << std::hex << in << " (want 0xffffff), outside 0x"
                  << out << " (want 0)" << std::dec << "\n";
    assert(in == 0xFFFFFFu && out == 0u);
    std::cout << "[test_d3d9_bridge] unlit_no_diffuse (" << path << "): LIGHTING off without COLOR0 is white, not Material.Diffuse, OK.\n";
}
} // namespace unlit

void BuildUnlitNoDiffuseScript(Script& s, Env& env, bool gpu_ok) {
    using namespace unlit;
    static uint32_t dev = 0, gdev = 0, bb = 0, sys = 0;
    static std::vector<uint32_t> ref_px, gpu_px;
    static bool got_ref = false;
    // Reference rasterizer device: it draws only frames somebody observes, so a present-frame
    // callback (installed before CreateDevice) receives this one.
    s.Host([&env] {
        setenv("MACKY_USE_SOFTRASTER", "1", 1);
        tri = env.e.GuestAlloc(3u * sizeof(NVtx));
        mat = env.e.GuestAlloc(68u);
        assert(tri && mat);
        const NVtx v[3] = {{-1, 1, 0.5f, 0, 0, -1}, {1, 1, 0.5f, 0, 0, -1}, {-1, -1, 0.5f, 0, 0, -1}};
        env.e.WriteGuestBytes(tri, v, sizeof(v));
        const float m[17] = {1, 0, 0, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0}; // Diffuse / Ambient red
        env.e.WriteGuestBytes(mat, m, sizeof(m));
        const uint32_t p[14] = {W, H, kFmtX8R8G8B8, 1u, 0u, 0u, 1u, 0u, 1u, 1u, kFmtD24S8, 0u, 0u, 0u};
        env.e.WriteGuestBytes(env.pp, p, sizeof(p));
        env.e.SetPresentFrameCallback([](uint32_t w, uint32_t h, const uint32_t* px) {
            if (w != W || h != H || got_ref) return;
            ref_px.assign(px, px + size_t{W} * H);
            got_ref = true;
        });
    });
    s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, 0x20u, env.pp, env.out}; });
    s.Host([&env] { dev = env.U32(env.out); assert(dev); });
    Frame(s, dev);
    s.ComOk(dev, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
    s.Host([&env] {
        env.e.SetPresentFrameCallback(nullptr);
        assert(got_ref);
        Check("reference", ref_px);
        // The Present counters need no frame callback or readback: this frame drew, at W x H.
        const auto pc = env.e.PresentCountersNow();
        assert(pc.presents >= 1 && pc.drawn_presents >= 1 && pc.drawn_presents <= pc.presents);
        assert(pc.width == W && pc.height == H);
        std::cout << "[test_d3d9_bridge] present_counters: presents=" << pc.presents << " drawn=" << pc.drawn_presents
                  << " size=" << pc.width << "x" << pc.height << " OK.\n";
    });
    if (!gpu_ok) return;

    // Metal device: the same frame, read back with GetRenderTargetData.
    s.Host([] { unsetenv("MACKY_USE_SOFTRASTER"); });
    s.ComOk(env.d3d9, kD3d9CreateDevice, [&env] { return std::vector<uint32_t>{0u, 1u, 0u, 0x20u, env.pp, env.out}; });
    s.Host([&env] { gdev = env.U32(env.out); assert(gdev); });
    s.ComOk(gdev, kGetBackBuffer, [&env] { return std::vector<uint32_t>{0u, 0u, 0u, env.out}; });
    s.Host([&env] { bb = env.U32(env.out); assert(bb); });
    s.ComOk(gdev, kCreateOffscreenPlainSurface, [&env] { return std::vector<uint32_t>{W, H, kFmtX8R8G8B8, 2u, env.out, 0u}; });
    s.Host([&env] { sys = env.U32(env.out); assert(sys); });
    Frame(s, gdev);
    s.ComOk(gdev, kGetRenderTargetData, [] { return std::vector<uint32_t>{bb, sys}; });
    s.ComOk(sys, kSurfLockRect, [&env] { return std::vector<uint32_t>{env.out, 0u, kLockReadOnly}; });
    s.Host([&env] {
        const uint32_t pitch = env.U32(env.out), bits = env.U32(env.out + 4u);
        assert(pitch >= W * 4u && bits);
        gpu_px.assign(size_t{W} * H, 0u);
        for (uint32_t y = 0; y < H; ++y) env.e.ReadGuestBytes(bits + y * pitch, &gpu_px[y * W], W * 4u);
        Check("Metal", gpu_px);
    });
    s.ComOk(sys, kSurfUnlockRect, {});
    s.ComOk(gdev, kPresent, [] { return std::vector<uint32_t>{0u, 0u, 0u, 0u}; });
    s.Host([] { setenv("MACKY_USE_SOFTRASTER", "1", 1); });
}

int main(int argc, char** argv) {
    // Reference rasterizer for the state tests (no Metal device needed); the GPU checks run only
    // when a Metal device and the metallib are there.
    setenv("MACKY_USE_SOFTRASTER", "1", 1);
    setenv("MACKY_NO_VSYNC", "1", 1);
    setenv("MACKY_LOG_PRESENTS", "1", 1); // every Present's draw counters (the Lote 12 frame checks its own)
    bool gpu_ok = false;
    {
        const std::string metallib = (std::filesystem::absolute(argc > 0 ? argv[0] : ".").parent_path() / "macky_basic.metallib").string();
        macky::MetalBackend gpu;
        if (gpu.InitializeHeadless(metallib)) {
            gpu_ok = true;
            TestBackendSharedDepthStencil(gpu);
            TestBackendTextures(gpu);
            TestBackendDeferredClear(gpu);
            TestBackendLodBias(gpu);
            TestRingConstantsIsolation(gpu);
            TestPresentToLayer(gpu);
            TestPresentPacing(gpu);
            TestPresentSourceRect(gpu);
            TestPresentKeepAspect(gpu);
            TestBackendLightingAndPoints(gpu);
            TestBackendTexgenAndTextureTransform(gpu);
            TestBackendProjectedTexcoords(gpu);
            TestBackendMrtAndFloatTargets(gpu);
            TestBackendR32fFilterAndBlend(gpu);
            TestBackendFog(gpu);
            TestBackendClipPlanes(gpu);
            TestBackendQueries(gpu);
            TestBackendLote12(gpu);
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
    BuildQueryInterfaceScript(script, env);
    BuildBindRefScript(script, env);
    BuildContractScript(script, env);
    StderrCapture capture;
    std::string gpu_log;
    BuildStencilScript(script, env, gpu_ok, capture, gpu_log);
    BuildLote11bScript(script, env);
    BuildPresentationScript(script, env);
    if (gpu_ok) BuildLote11bGpuScript(script, env);
    pvvs::Script_(script, env, gpu_ok);
    pvvs::OutputDeclScript(script, env);
    pvvs::BatchDifferentialScript(script, env);
    if (gpu_ok) BuildCopyGpuScript(script, env);
    BuildStretchDepthQueryScript(script, env, gpu_ok);
    if (gpu_ok) BuildMsaaGpuScript(script, env);
    if (gpu_ok) BuildTextureFormatGpuScript(script, env);
    if (gpu_ok) BuildTextureDirtyGpuScript(script, env);
    if (gpu_ok) BuildBindShadowGpuScript(script, env);
    pvvs::SwvpScript(script, env);
    pvvs::FailureLogScript(script, env);
    BuildUnlitNoDiffuseScript(script, env, gpu_ok);
    BuildCreateWindowedSizeScript(script, env);

    const auto res = exec.RunFromEntry(10000000);
    if (!res.halted_cleanly) std::cerr << "[test_d3d9_bridge] run: " << res.error << "\n";
    assert(res.halted_cleanly);
    assert(script.Done());
    if (gpu_ok) {
        const bool on_metal = gpu_log.find("renderer: Metal GPU") != std::string::npos;
        const bool fell_back = gpu_log.find("fallback to reference rasterizer") != std::string::npos;
        const bool both_on_gpu = gpu_log.find("draws=2 gpu=2 cpu=0 fallbacks=0") != std::string::npos; // first Present
        // P0.4 frame (second Present): mipmapped 2D + cube through ps_2_0, on the GPU, no non2d_tex.
        const bool mip_cube_on_gpu = gpu_log.find("Present #2] draws=1 gpu=1 cpu=0 fallbacks=0") != std::string::npos;
        const bool non2d = gpu_log.find("non2d_tex") != std::string::npos;
        // Lote 4A frames: checks reached; Present #3 logged all on the GPU (later Presents are not
        // logged; no fallback anywhere is asserted above).
        const bool lock_range = gpu_log.find("lock_range: VB / IB Lock(offset, size) and READONLY on Metal OK.") != std::string::npos &&
                                gpu_log.find("Present #3] draws=9 gpu=9 cpu=0 fallbacks=0") != std::string::npos;
        const bool lock_managed = gpu_log.find("lock_managed: MANAGED DISCARD keeps contents") != std::string::npos;
        const bool lock_discard = gpu_log.find("lock_discard_nooverwrite: DISCARD / NOOVERWRITE in one frame") != std::string::npos;
        // Lote 5A frame: lit triangles + point list drawn (pixels checked) with no point list
        // fallback or dropped draw.
        const bool light_point = gpu_log.find("light_point: FFP lights + material + POINTLIST") != std::string::npos &&
                                 gpu_log.find("pointlist") == std::string::npos &&
                                 gpu_log.find("point list off the Metal path") == std::string::npos &&
                                 gpu_log.find("dropped") == std::string::npos;
        const bool p1 = gpu_log.find("p1_frame: D3DRS_FOG table fog") != std::string::npos;
        // Lote 12 frame (with the P1 draws: P1Frame has no Present) = Present #6 of the Metal
        // device: gpu > 0, cpu 0, fallbacks 0, and no per-frame fallback report anywhere.
        bool lote12 = gpu_log.find("lote12_frame: WIREFRAME, DEPTHBIAS") != std::string::npos &&
                      gpu_log.find("[x86 D3D9 fallbacks]") == std::string::npos;
        {
            const size_t at = gpu_log.find("Present #6] draws=");
            unsigned long long draws = 0, on_gpu = 0, cpu = 1, fb = 1;
            lote12 = lote12 && at != std::string::npos &&
                     std::sscanf(gpu_log.c_str() + at, "Present #6] draws=%llu gpu=%llu cpu=%llu fallbacks=%llu", &draws, &on_gpu, &cpu, &fb) == 4 &&
                     on_gpu > 0 && on_gpu == draws && cpu == 0 && fb == 0;
        }
        if (!on_metal || fell_back || !both_on_gpu || !mip_cube_on_gpu || non2d || !lock_range || !lock_discard || !lock_managed || !light_point || !p1 || !lote12)
            std::cerr << "[test_d3d9_bridge] GPU device log:\n" << gpu_log;
        assert(on_metal);
        assert(!fell_back);
        assert(both_on_gpu);
        assert(mip_cube_on_gpu);
        assert(!non2d);
        assert(lock_range);
        assert(lock_discard);
        assert(lock_managed);
        assert(light_point);
        assert(p1);
        assert(lote12);
        std::cout << "[test_d3d9_bridge] SetDepthStencilSurface + STENCILENABLE drawn on Metal, no fallback.\n";
        std::cout << "[test_d3d9_bridge] mipmapped 2D + cube texture (ps_2_0 dcl_cube) drawn on Metal, no fallback.\n";
        std::cout << "[test_d3d9_bridge] lock_range + lock_discard_nooverwrite drawn on Metal, no fallback.\n";
        std::cout << "[test_d3d9_bridge] FFP lighting + point list / point sprites drawn on Metal, no fallback.\n";
        std::cout << "[test_d3d9_bridge] Lote 12 (wireframe, depth bias, instancing, 6 stages, texgen) drawn on Metal, gpu>0 fallbacks=0.\n";
    }
    std::cout << "[test_d3d9_bridge] state blocks (ALL / PIXEL / VERTEX, Capture, Begin/End) and SetRenderTarget viewport OK.\n";
    std::cout << "[test_d3d9_bridge] CheckDeviceFormat table and honest D3DCAPS9 OK.\n";
    return 0;
}
