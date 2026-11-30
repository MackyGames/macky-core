// d3d9_bench: performance harness for the guest IDirect3DDevice9 bridge on a real Metal GPU
// (headless, no window). It drives the device exactly as a game does: a tiny x86 guest loop calls
// every method through the guest COM vtable (same harness as tests/test_d3d9_bridge.cpp), so the
// numbers include the x86 -> host trampoline, the bridge and the Metal backend.
//
// Each frame: BeginScene, Clear, N draws (DrawPrimitive, 2-triangle strips) that alternate
// VS/PS constants (every draw), textures (every 4), vertex buffers (every 8), render and sampler
// states (every 16) and shaders (vs_2_0 + two ps_2_0, and fixed function, every 32), then
// EndScene + Present. Warmup frames (shader / pipeline creation) are not measured.
//
// Usage: d3d9_bench [--draws N] [--frames F] [--warmup W] [--verbose]
// Output: a table, then one parseable line:
//   BENCH\tdraws=..\tframes=..\t...\tus_per_draw=..\trss_mb=..
// See docs/medicion.md for how to compare two commits.

#include "macky/pe_loader.hpp"
#include "macky/x86_hybrid.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <mach/mach.h>
#include <sys/resource.h>
#include <unistd.h>

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kOk = 0u;

// .data layout used by the guest loop (same as test_d3d9_bridge.cpp).
constexpr uint32_t kArgCountVa = 0x00402000u; // n, then args[0..n-1] at 0x402004
constexpr uint32_t kResultVa = 0x00402100u;
constexpr uint32_t kIatCreate9 = 0x00403064u; // Direct3DCreate9 (MackyBenchNext is 0x403060)

// IDirect3D9 / IDirect3DDevice9 / resource vtable slots (d3d9.h order).
constexpr uint32_t kD3d9CreateDevice = 16;
enum : uint32_t {
    kPresent = 17, kCreateTexture = 23, kCreateVertexBuffer = 26, kBeginScene = 41, kEndScene = 42, kClear = 43,
    kSetRenderState = 57, kSetTexture = 65, kSetSamplerState = 69, kDrawPrimitive = 81, kSetFVF = 89,
    kCreateVertexShader = 91, kSetVertexShader = 92, kSetVertexShaderConstantF = 94, kSetStreamSource = 100,
    kCreatePixelShader = 106, kSetPixelShader = 107, kSetPixelShaderConstantF = 109,
    kDeviceSlots = 120,
};
constexpr uint32_t kBufLock = 11, kBufUnlock = 12;       // IDirect3DVertexBuffer9
constexpr uint32_t kTexLockRect = 19, kTexUnlockRect = 20; // IDirect3DTexture9
constexpr uint32_t kFmtA8R8G8B8 = 21, kFmtX8R8G8B8 = 22, kFmtD24S8 = 75;
constexpr uint32_t kFvf = 0x142u; // XYZ | DIFFUSE | TEX1
constexpr uint32_t kStride = 24u;

// Scene resources.
constexpr uint32_t kQuadsPerVb = 64, kVbCount = 4, kTexCount = 4, kTexSize = 64, kConstSlots = 64;
constexpr uint32_t kWidth = 640, kHeight = 480;

// ---- guest program --------------------------------------------------------------------------

void WriteU16(std::vector<uint8_t>& buf, size_t off, uint16_t v) { std::memcpy(buf.data() + off, &v, 2); }
void WriteU32(std::vector<uint8_t>& buf, size_t off, uint32_t v) { std::memcpy(buf.data() + off, &v, 4); }

// PE32 with .text (0x401000), .data (0x402000) and .idata importing `names` from d3d9.dll; the
// IAT slot of names[i] is at 0x403060 + 4*i (same layout as test_d3d9_bridge.cpp).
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

// loop: eax = MackyBenchNext(); if (!eax) return; push args[n-1..0]; eax = eax(...); [result] = eax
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

// ---- shader bytecode (encoders as in test_shader_translator.cpp) -----------------------------

namespace bc {
enum : uint32_t { kTemp = 0, kInput = 1, kConst = 2, kTex = 3, kRastOut = 4, kOut = 6, kColorOut = 8, kSampler = 10 };
constexpr uint32_t kEnd = 0x0000FFFFu;
uint32_t Ins(uint32_t op, uint32_t len) { return op | (len << 24); }
uint32_t Bits(uint32_t type) { return ((type & 7u) << 28) | ((type & 0x18u) << 8); }
uint32_t Dst(uint32_t type, uint32_t num, uint32_t mask = 0xF) { return 0x80000000u | Bits(type) | (mask << 16) | num; }
uint32_t Src(uint32_t type, uint32_t num, uint32_t swizzle = 0xE4) { return 0x80000000u | Bits(type) | (swizzle << 16) | num; }
uint32_t Usage(uint32_t usage) { return 0x80000000u | usage; }
constexpr uint32_t kSampler2D = 0x80000000u | (2u << 27);
} // namespace bc

// vs_2_0: oPos = v0 * c0..c3 (m4x4), oT0 = v1.
std::vector<uint32_t> BenchVs() {
    using namespace bc;
    return {0xFFFE0200u,
            Ins(31, 2), Usage(0), Dst(kInput, 0),                          // dcl_position v0
            Ins(31, 2), Usage(5), Dst(kInput, 1),                          // dcl_texcoord v1
            Ins(20, 3), Dst(kRastOut, 0), Src(kInput, 0), Src(kConst, 0),  // m4x4 oPos, v0, c0
            Ins(1, 2), Dst(kOut, 0), Src(kInput, 1),                       // mov oT0, v1
            kEnd};
}

// ps_2_0: oC0 = tex2D(s0, t0) (op) c0, op = mul (opcode 5) or add (opcode 2).
std::vector<uint32_t> BenchPs(uint32_t op) {
    using namespace bc;
    return {0xFFFF0200u,
            Ins(31, 2), 0x80000000u, Dst(kTex, 0, 0x3),                    // dcl t0.xy
            Ins(31, 2), kSampler2D, Dst(kSampler, 0),                      // dcl_2d s0
            Ins(66, 3), Dst(kTemp, 0), Src(kTex, 0), Src(kSampler, 0),     // texld r0, t0, s0
            Ins(op, 3), Dst(kTemp, 0), Src(kTemp, 0), Src(kConst, 0),      // mul/add r0, r0, c0
            Ins(1, 2), Dst(kColorOut, 0), Src(kTemp, 0),                   // mov oC0, r0
            kEnd};
}

uint32_t FloatBits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }

// ---- measurement helpers --------------------------------------------------------------------

double ThreadCpuMs() {
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<double>(ts.tv_sec) * 1e3 + static_cast<double>(ts.tv_nsec) / 1e6;
}

struct ProcCpu { double user_ms = 0, sys_ms = 0; };
ProcCpu ProcessCpu() {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    auto ms = [](const timeval& tv) { return static_cast<double>(tv.tv_sec) * 1e3 + static_cast<double>(tv.tv_usec) / 1e3; };
    return {ms(ru.ru_utime), ms(ru.ru_stime)};
}

double PeakRssMb() {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    return static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0); // bytes on macOS
}

// phys_footprint: what Activity Monitor calls "Memory" (dirty + compressed, includes GPU-shared
// allocations charged to the process).
double FootprintMb() {
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return 0.0;
    return static_cast<double>(info.phys_footprint) / (1024.0 * 1024.0);
}

// stdout + stderr redirected to a file while the bridge runs: it logs its renderer, the first
// Presents (draws / gpu / cpu / fallbacks) and every fallback there.
struct OutputCapture {
    int saved_out = -1, saved_err = -1;
    std::string path;
    bool active = false;
    bool Begin() {
        path = (std::filesystem::temp_directory_path() / ("d3d9_bench_" + std::to_string(getpid()) + ".log")).string();
        std::fflush(stdout);
        std::fflush(stderr);
        const int fd = open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
        if (fd < 0) return false;
        saved_out = dup(1);
        saved_err = dup(2);
        dup2(fd, 1);
        dup2(fd, 2);
        close(fd);
        active = true;
        return true;
    }
    std::string End() {
        if (!active) return {};
        std::fflush(stdout);
        std::fflush(stderr);
        dup2(saved_out, 1);
        dup2(saved_err, 2);
        close(saved_out);
        close(saved_err);
        active = false;
        std::ifstream in(path);
        std::stringstream ss;
        ss << in.rdbuf();
        std::error_code ec;
        std::filesystem::remove(path, ec);
        return ss.str();
    }
};

// ---- the bench ------------------------------------------------------------------------------

enum Cat : int { kCatDraw, kCatConst, kCatTexture, kCatStream, kCatState, kCatShader, kCatScene, kCatPresent, kCatSetup, kCatCount };
const char* const kCatName[kCatCount] = {"DrawPrimitive", "Set*ShaderConstantF", "SetTexture", "SetStreamSource",
                                         "Set{Render,Sampler}State", "Set{Vertex,Pixel}Shader", "Begin/EndScene+Clear",
                                         "Present", "setup"};

struct Call {
    uint32_t fn = 0;
    uint32_t argc = 0;
    uint32_t args[8] = {};
    Cat cat = kCatSetup;
};

struct Options {
    uint32_t draws = 5000, frames = 3, warmup = 1;
    bool verbose = false;
};

class Bench {
public:
    Bench(macky::X86HybridExecutor& e, const Options& o) : e_(e), o_(o) {}

    // MackyBenchNext(): accounts the call that just returned, then hands the guest the next one.
    uint32_t Next() {
        const Clock::time_point now = Clock::now();
        if (in_flight_) {
            in_flight_ = false;
            uint32_t hr = 0;
            e_.ReadGuestU32(kResultVa, hr);
            if (measuring_) {
                ns_[cur_cat_] += std::chrono::duration_cast<std::chrono::nanoseconds>(now - issued_).count();
                calls_[cur_cat_]++;
            }
            if (after_) {
                auto f = std::move(after_);
                after_ = nullptr;
                f(hr);
            } else if (hr != kOk) {
                Error("slot call in category " + std::string(kCatName[cur_cat_]) + " returned hr=" + Hex(hr));
            }
            if (cur_cat_ == kCatPresent) EndFrame(now);
        }
        if (failed_) return 0;

        Call c;
        if (!Produce(c)) return 0;
        e_.WriteGuestU32(kArgCountVa, c.argc);
        for (uint32_t i = 0; i < c.argc; ++i) e_.WriteGuestU32(kArgCountVa + 4u + i * 4u, c.args[i]);
        cur_cat_ = c.cat;
        in_flight_ = true;
        issued_ = Clock::now();
        return c.fn;
    }

    bool Failed() const { return failed_; }
    const std::vector<std::string>& Errors() const { return errors_; }
    bool Finished() const { return done_; }

    // Results of the measured frames.
    std::vector<double> frame_ms;
    double wall_ms = 0, thread_cpu_ms = 0;
    ProcCpu cpu{};
    double rss_peak_mb = 0, footprint_mb = 0;
    int64_t ns_[kCatCount] = {};
    uint64_t calls_[kCatCount] = {};

private:
    static std::string Hex(uint32_t v) { char b[16]; std::snprintf(b, sizeof(b), "0x%08X", v); return b; }

    void Error(const std::string& what) {
        if (errors_.size() < 16) errors_.push_back(what);
        failed_ = true;
    }

    // --- guest helpers
    uint32_t U32(uint32_t va) const { uint32_t v = 0; e_.ReadGuestU32(va, v); return v; }
    uint32_t Slot(uint32_t obj, uint32_t slot) const { return U32(U32(obj) + slot * 4u); }
    uint32_t Alloc(uint32_t n) {
        const uint32_t va = e_.GuestAlloc(n);
        if (!va) Error("GuestAlloc(" + std::to_string(n) + ") failed");
        return va;
    }

    static Call Make(uint32_t fn, Cat cat, std::initializer_list<uint32_t> args) {
        Call c;
        c.fn = fn;
        c.cat = cat;
        for (uint32_t a : args) c.args[c.argc++] = a;
        return c;
    }
    Call Com(uint32_t obj, uint32_t slot, Cat cat, std::initializer_list<uint32_t> args) {
        Call c = Make(Slot(obj, slot), cat, {});
        c.args[c.argc++] = obj;
        for (uint32_t a : args) c.args[c.argc++] = a;
        return c;
    }
    // Device calls during frames: the vtable is cached once the device exists.
    Call Dev(uint32_t slot, Cat cat, std::initializer_list<uint32_t> args) {
        Call c = Make(dev_vt_[slot], cat, {});
        c.args[c.argc++] = dev_;
        for (uint32_t a : args) c.args[c.argc++] = a;
        return c;
    }

    // --- setup script: a list of steps, each one call plus what to do with its result.
    struct Step {
        std::function<Call()> make;
        std::function<void(uint32_t hr)> after;
    };

    void Expect(uint32_t hr, const char* what) { if (hr != kOk) Error(std::string(what) + " returned hr=" + Hex(hr)); }

    void BuildSetup() {
        auto add = [this](std::function<Call()> m, std::function<void(uint32_t)> a) { setup_.push_back({std::move(m), std::move(a)}); };

        // Direct3DCreate9(D3D_SDK_VERSION) then the guest scratch memory.
        add([this] { return Make(U32(kIatCreate9), kCatSetup, {32u}); },
            [this](uint32_t obj) {
                if (!obj) { Error("Direct3DCreate9 returned NULL"); return; }
                d3d9_ = obj;
                out_ = Alloc(64u);
                pp_ = Alloc(56u);
                vs_consts_ = Alloc(kConstSlots * 64u);
                ps_consts_ = Alloc(kConstSlots * 16u);
                if (failed_) return;
                // Windowed, auto D24S8, PresentationInterval IMMEDIATE (no virtual vsync wait).
                const uint32_t p[14] = {kWidth, kHeight, kFmtX8R8G8B8, 1u, 0u, 0u, 1u, 0u, 1u, 1u, kFmtD24S8, 0u, 0u, 0x80000000u};
                e_.WriteGuestBytes(pp_, p, sizeof(p));
                // Constant pool: slot k = a translation of the whole grid (rows of a 4x4) and a tint.
                for (uint32_t k = 0; k < kConstSlots; ++k) {
                    const float dx = 0.002f * static_cast<float>(k % 8), dy = 0.002f * static_cast<float>(k / 8);
                    const float m[16] = {1, 0, 0, dx, 0, 1, 0, dy, 0, 0, 1, 0, 0, 0, 0, 1};
                    e_.WriteGuestBytes(vs_consts_ + k * 64u, m, sizeof(m));
                    const float t[4] = {0.5f + 0.5f * static_cast<float>(k & 1), 0.75f, 0.25f + 0.01f * static_cast<float>(k), 1.0f};
                    e_.WriteGuestBytes(ps_consts_ + k * 16u, t, sizeof(t));
                }
            });
        // CreateDevice(0, HAL, 0, SOFTWARE_VERTEXPROCESSING, &pp, &dev) as test_d3d9_bridge.
        add([this] { return Com(d3d9_, kD3d9CreateDevice, kCatSetup, {0u, 1u, 0u, 0x20u, pp_, out_}); },
            [this](uint32_t hr) {
                Expect(hr, "CreateDevice");
                dev_ = U32(out_);
                if (!dev_) { Error("CreateDevice gave no device"); return; }
                const uint32_t vt = U32(dev_);
                for (uint32_t i = 0; i < kDeviceSlots; ++i) dev_vt_[i] = U32(vt + i * 4u);
            });

        // Vertex buffers: kQuadsPerVb quads in an 8x8 clip-space grid (strips TL, TR, BL, BR).
        for (uint32_t v = 0; v < kVbCount; ++v) {
            add([this] { return Dev(kCreateVertexBuffer, kCatSetup, {kQuadsPerVb * 4u * kStride, 0x8u, kFvf, 0u, out_, 0u}); },
                [this](uint32_t hr) { Expect(hr, "CreateVertexBuffer"); vbs_.push_back(U32(out_)); });
            add([this, v] { return Com(vbs_[v], kBufLock, kCatSetup, {0u, 0u, out_, 0u}); },
                [this, v](uint32_t hr) {
                    Expect(hr, "VB Lock");
                    struct V { float x, y, z; uint32_t c; float u, t; };
                    std::vector<V> verts;
                    verts.reserve(kQuadsPerVb * 4u);
                    for (uint32_t q = 0; q < kQuadsPerVb; ++q) {
                        const float x0 = -1.0f + 0.25f * static_cast<float>(q % 8), y0 = 1.0f - 0.25f * static_cast<float>(q / 8);
                        const float z = 0.1f + 0.8f * static_cast<float>((q * 7u + v) % kQuadsPerVb) / kQuadsPerVb;
                        const uint32_t c = 0xC0000000u | ((q * 37u + v * 91u) & 0xFFFFFFu);
                        verts.push_back({x0, y0, z, c, 0, 0});
                        verts.push_back({x0 + 0.25f, y0, z, c, 1, 0});
                        verts.push_back({x0, y0 - 0.25f, z, c, 0, 1});
                        verts.push_back({x0 + 0.25f, y0 - 0.25f, z, c, 1, 1});
                    }
                    e_.WriteGuestBytes(U32(out_), verts.data(), verts.size() * sizeof(V));
                });
            add([this, v] { return Com(vbs_[v], kBufUnlock, kCatSetup, {}); }, [this](uint32_t hr) { Expect(hr, "VB Unlock"); });
        }

        // Textures: kTexSize^2 A8R8G8B8, one level, managed, each with its own pattern.
        for (uint32_t t = 0; t < kTexCount; ++t) {
            add([this] { return Dev(kCreateTexture, kCatSetup, {kTexSize, kTexSize, 1u, 0u, kFmtA8R8G8B8, 1u, out_, 0u}); },
                [this](uint32_t hr) { Expect(hr, "CreateTexture"); texs_.push_back(U32(out_)); });
            add([this, t] { return Com(texs_[t], kTexLockRect, kCatSetup, {0u, out_, 0u, 0u}); },
                [this, t](uint32_t hr) {
                    Expect(hr, "Texture LockRect");
                    const uint32_t pitch = U32(out_), bits = U32(out_ + 4u);
                    std::vector<uint32_t> row(kTexSize);
                    for (uint32_t y = 0; y < kTexSize; ++y) {
                        for (uint32_t x = 0; x < kTexSize; ++x)
                            row[x] = 0xFF000000u | ((((x >> (t + 1)) ^ (y >> (t + 1))) & 1u) ? 0xFFFFFFu : (0x204060u << t));
                        e_.WriteGuestBytes(bits + y * pitch, row.data(), kTexSize * 4u);
                    }
                });
            add([this, t] { return Com(texs_[t], kTexUnlockRect, kCatSetup, {0u}); }, [this](uint32_t hr) { Expect(hr, "Texture UnlockRect"); });
        }

        // Shaders: one vs_2_0 and two ps_2_0.
        auto make_shader = [this, add](uint32_t slot, std::vector<uint32_t> tokens, uint32_t* dst) {
            add([this, slot, tokens] {
                    const uint32_t code = Alloc(static_cast<uint32_t>(tokens.size() * 4u));
                    if (code) e_.WriteGuestBytes(code, tokens.data(), tokens.size() * 4u);
                    return Dev(slot, kCatSetup, {code, out_});
                },
                [this, dst](uint32_t hr) { Expect(hr, "Create*Shader"); *dst = U32(out_); });
        };
        make_shader(kCreateVertexShader, BenchVs(), &vs_);
        make_shader(kCreatePixelShader, BenchPs(5u), &ps_[0]);
        make_shader(kCreatePixelShader, BenchPs(2u), &ps_[1]);

        // Fixed state: FVF, no lighting / culling, blend factors, depth test LESSEQUAL with writes.
        add([this] { return Dev(kSetFVF, kCatSetup, {kFvf}); }, [this](uint32_t hr) { Expect(hr, "SetFVF"); });
        for (const auto& st : {std::pair<uint32_t, uint32_t>{137u, 0u}, {22u, 1u}, {19u, 5u}, {20u, 6u}, {23u, 4u}, {14u, 1u}}) {
            add([this, st] { return Dev(kSetRenderState, kCatSetup, {st.first, st.second}); }, [this](uint32_t hr) { Expect(hr, "SetRenderState"); });
        }
    }

    // --- per-frame generation (no allocation: a small queue refilled per draw)

    void QueueDraw(uint32_t i) {
        const uint32_t k = i % kConstSlots;
        // Shaders every 32 draws: group % 4 = 0,1 -> vs + ps A, 2 -> vs + ps B, 3 -> fixed function.
        if (i % 32u == 0) {
            const uint32_t mode = (i / 32u) % 4u;
            q_[qn_++] = Dev(kSetVertexShader, kCatShader, {mode == 3 ? 0u : vs_});
            q_[qn_++] = Dev(kSetPixelShader, kCatShader, {mode == 3 ? 0u : ps_[mode == 2 ? 1 : 0]});
        }
        // Render / sampler states every 16 draws.
        if (i % 16u == 0) {
            const uint32_t g = i / 16u;
            q_[qn_++] = Dev(kSetRenderState, kCatState, {27u, g & 1u});                // ALPHABLENDENABLE
            q_[qn_++] = Dev(kSetRenderState, kCatState, {20u, (g & 2u) ? 2u : 6u});    // DESTBLEND ONE / INVSRCALPHA
            q_[qn_++] = Dev(kSetRenderState, kCatState, {7u, (g & 4u) ? 0u : 1u});     // ZENABLE
            q_[qn_++] = Dev(kSetSamplerState, kCatState, {0u, 6u, (g & 1u) ? 2u : 1u}); // MINFILTER LINEAR / POINT
        }
        if (i % 8u == 0) q_[qn_++] = Dev(kSetStreamSource, kCatStream, {0u, vbs_[(i / 8u) % kVbCount], 0u, kStride});
        if (i % 4u == 0) q_[qn_++] = Dev(kSetTexture, kCatTexture, {0u, texs_[(i / 4u) % kTexCount]});
        q_[qn_++] = Dev(kSetVertexShaderConstantF, kCatConst, {0u, vs_consts_ + k * 64u, 4u});
        q_[qn_++] = Dev(kSetPixelShaderConstantF, kCatConst, {0u, ps_consts_ + k * 16u, 1u});
        q_[qn_++] = Dev(kDrawPrimitive, kCatDraw, {5u, (i % kQuadsPerVb) * 4u, 2u});  // TRIANGLESTRIP, 2 prims
    }

    bool Produce(Call& c) {
        if (!setup_built_) { BuildSetup(); setup_built_ = true; }
        if (setup_next_ < setup_.size()) {
            Step& s = setup_[setup_next_++];
            c = s.make();
            after_ = s.after;
            return !failed_;
        }
        if (qi_ < qn_) { c = q_[qi_++]; return true; }
        qi_ = qn_ = 0;
        const uint32_t total_frames = o_.warmup + o_.frames;
        if (frame_ >= total_frames) { done_ = true; return false; }
        if (draw_ == 0 && !frame_open_) {
            if (frame_ == o_.warmup) StartMeasuring();
            frame_open_ = true;
            q_[qn_++] = Dev(kBeginScene, kCatScene, {});
            q_[qn_++] = Dev(kClear, kCatScene, {0u, 0u, 3u, 0xFF101820u, FloatBits(1.0f), 0u}); // TARGET | ZBUFFER
        } else if (draw_ < o_.draws) {
            QueueDraw(draw_++);
        } else {
            q_[qn_++] = Dev(kEndScene, kCatScene, {});
            q_[qn_++] = Dev(kPresent, kCatPresent, {0u, 0u, 0u, 0u});
            draw_ = 0;
            frame_open_ = false;
            ++frame_;
        }
        c = q_[qi_++];
        return true;
    }

    void StartMeasuring() {
        measuring_ = true;
        std::fill(std::begin(ns_), std::end(ns_), 0);
        std::fill(std::begin(calls_), std::end(calls_), 0);
        t0_ = Clock::now();
        frame_t0_ = t0_;
        cpu0_ = ProcessCpu();
        thread0_ = ThreadCpuMs();
    }

    void EndFrame(Clock::time_point now) {
        if (!measuring_) return;
        frame_ms.push_back(std::chrono::duration<double, std::milli>(now - frame_t0_).count());
        frame_t0_ = now;
        if (frame_ms.size() == o_.frames) {
            wall_ms = std::chrono::duration<double, std::milli>(now - t0_).count();
            thread_cpu_ms = ThreadCpuMs() - thread0_;
            const ProcCpu c1 = ProcessCpu();
            cpu = {c1.user_ms - cpu0_.user_ms, c1.sys_ms - cpu0_.sys_ms};
            rss_peak_mb = PeakRssMb();
            footprint_mb = FootprintMb();
            measuring_ = false;
        }
    }

    macky::X86HybridExecutor& e_;
    Options o_;

    std::vector<Step> setup_;
    size_t setup_next_ = 0;
    bool setup_built_ = false;
    std::function<void(uint32_t)> after_;

    uint32_t d3d9_ = 0, dev_ = 0, out_ = 0, pp_ = 0, vs_consts_ = 0, ps_consts_ = 0, vs_ = 0, ps_[2] = {};
    uint32_t dev_vt_[kDeviceSlots] = {};
    std::vector<uint32_t> vbs_, texs_;

    Call q_[16];
    uint32_t qn_ = 0, qi_ = 0;
    uint32_t frame_ = 0, draw_ = 0;
    bool frame_open_ = false;

    bool in_flight_ = false, measuring_ = false, failed_ = false, done_ = false;
    Cat cur_cat_ = kCatSetup;
    Clock::time_point issued_, t0_, frame_t0_;
    ProcCpu cpu0_{};
    double thread0_ = 0;
    std::vector<std::string> errors_;
};

// ---- bridge log ------------------------------------------------------------------------------

struct LogSummary {
    bool on_metal = false;
    std::string renderer;
    uint64_t logged_cpu_draws = 0, logged_fallbacks = 0;
    uint64_t fallback_lines = 0;
};

LogSummary ParseLog(const std::string& log) {
    LogSummary s;
    std::istringstream in(log);
    std::string line;
    while (std::getline(in, line)) {
        const size_t r = line.find("renderer: ");
        if (r != std::string::npos) {
            s.renderer = line.substr(r + 10);
            s.on_metal = line.find("renderer: Metal GPU") != std::string::npos;
        }
        if (line.find("[x86 D3D9 Present #") != std::string::npos) {
            unsigned long long cpu = 0, fb = 0;
            const size_t c = line.find(" cpu="), f = line.find(" fallbacks=");
            if (c != std::string::npos) cpu = std::strtoull(line.c_str() + c + 5, nullptr, 10);
            if (f != std::string::npos) fb = std::strtoull(line.c_str() + f + 11, nullptr, 10);
            s.logged_cpu_draws += cpu;
            s.logged_fallbacks += fb;
        } else if (line.find("fallback") != std::string::npos) {
            ++s.fallback_lines;
        }
    }
    return s;
}

bool ParseU32(const char* s, uint32_t& out) {
    char* end = nullptr;
    const unsigned long v = std::strtoul(s, &end, 10);
    if (!end || *end != '\0' || v == 0 || v > 10000000ul) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

void Usage(const char* argv0) {
    std::printf("usage: %s [--draws N] [--frames F] [--warmup W] [--verbose]\n"
                "  --draws N    draws per frame (default 5000)\n"
                "  --frames F   measured frames (default 3)\n"
                "  --warmup W   unmeasured frames first: shader / pipeline creation (default 1, 0 allowed)\n"
                "  --verbose    leave the bridge log on the terminal instead of capturing it\n",
                argv0);
}

double Percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const size_t idx = std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size() - 1) + 0.5));
    return v[idx];
}

} // namespace

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&](uint32_t& dst, bool allow_zero) {
            if (i + 1 >= argc) return false;
            const char* v = argv[++i];
            if (allow_zero && std::strcmp(v, "0") == 0) { dst = 0; return true; }
            return ParseU32(v, dst);
        };
        bool ok = true;
        if (a == "--draws") ok = value(o.draws, false);
        else if (a == "--frames") ok = value(o.frames, false);
        else if (a == "--warmup") ok = value(o.warmup, true);
        else if (a == "--verbose") o.verbose = true;
        else if (a == "-h" || a == "--help") { Usage(argv[0]); return 0; }
        else ok = false;
        if (!ok) { std::fprintf(stderr, "d3d9_bench: bad argument '%s'\n", a.c_str()); Usage(argv[0]); return 64; }
    }

    // Real GPU, no virtual vsync, no reference-rasterizer capture frames.
    unsetenv("MACKY_USE_SOFTRASTER");
    unsetenv("MACKY_DUMP_FRAMES");
    setenv("MACKY_NO_VSYNC", "1", 1);

    const std::vector<uint8_t> bytes = BuildImportPe32(kGuestLoop, {"MackyBenchNext", "Direct3DCreate9"});
    macky::PeImage pe;
    if (!pe.LoadFromBytes(bytes)) { std::fprintf(stderr, "d3d9_bench: could not build the guest PE\n"); return 1; }
    // The executor constructor registers the Win32 and DirectX shims (RegisterDirectXShims):
    // Direct3DCreate9 resolves to the guest IDirect3D9 bridge.
    macky::X86HybridExecutor exec;
    Bench bench(exec, o);
    exec.RegisterImportHandler("MackyBenchNext", [&bench](macky::HybridCpuState& cpu, macky::X86HybridExecutor&) -> bool {
        cpu.regs[0] = bench.Next();
        return true;
    });
    if (!exec.LoadPe(pe)) { std::fprintf(stderr, "d3d9_bench: LoadPe failed\n"); return 1; }

    OutputCapture cap;
    if (!o.verbose) cap.Begin();
    const macky::HybridRunResult res = exec.RunFromEntry(0); // 0: no step limit
    const std::string log = cap.End();
    const LogSummary ls = o.verbose ? LogSummary{true, "(see log above)", 0, 0, 0} : ParseLog(log);

    if (!res.halted_cleanly || bench.Failed() || !bench.Finished() || bench.frame_ms.size() != o.frames) {
        std::fprintf(stderr, "d3d9_bench: run failed%s%s\n", res.error.empty() ? "" : ": ", res.error.c_str());
        for (const std::string& err : bench.Errors()) std::fprintf(stderr, "  %s\n", err.c_str());
        if (!o.verbose && !log.empty()) std::fprintf(stderr, "--- bridge log ---\n%s", log.c_str());
        return 1;
    }

    const double total_draws = static_cast<double>(o.draws) * o.frames;
    const double ms_frame = bench.wall_ms / o.frames;
    const double fps = ms_frame > 0 ? 1000.0 / ms_frame : 0;
    const double us_per_draw = bench.wall_ms * 1000.0 / total_draws;
    const double us_draw_call = bench.calls_[kCatDraw] ? static_cast<double>(bench.ns_[kCatDraw]) / 1000.0 / bench.calls_[kCatDraw] : 0;
    const double cpu_ms_frame = (bench.cpu.user_ms + bench.cpu.sys_ms) / o.frames;
    const double thread_ms_frame = bench.thread_cpu_ms / o.frames;
    const double min_ms = *std::min_element(bench.frame_ms.begin(), bench.frame_ms.end());
    const double max_ms = *std::max_element(bench.frame_ms.begin(), bench.frame_ms.end());
    const double p99_ms = Percentile(bench.frame_ms, 0.99);
    const bool gpu_ok = ls.on_metal && ls.logged_cpu_draws == 0 && ls.logged_fallbacks == 0;

    std::printf("d3d9_bench  draws/frame=%u  frames=%u  warmup=%u  %ux%u\n", o.draws, o.frames, o.warmup, kWidth, kHeight);
    std::printf("renderer    %s\n", ls.renderer.empty() ? "(not logged)" : ls.renderer.c_str());
    std::printf("------------------------------------------------------------\n");
    std::printf("%-34s %12.3f\n", "total (ms)", bench.wall_ms);
    std::printf("%-34s %12.3f\n", "per frame, average (ms)", ms_frame);
    std::printf("%-34s %12.3f / %.3f\n", "per frame, min / max (ms)", min_ms, max_ms);
    if (o.frames >= 100) std::printf("%-34s %12.3f\n", "per frame, p99 (ms)", p99_ms);
    std::printf("%-34s %12.1f\n", "equivalent FPS", fps);
    std::printf("%-34s %12.3f\n", "us per draw (whole frame / draws)", us_per_draw);
    std::printf("%-34s %12.3f\n", "us per DrawPrimitive call", us_draw_call);
    std::printf("%-34s %12.3f\n", "game thread CPU per frame (ms)", thread_ms_frame);
    std::printf("%-34s %12.3f / %.3f\n", "process CPU user / sys (ms)", bench.cpu.user_ms, bench.cpu.sys_ms);
    std::printf("%-34s %12.3f\n", "process CPU per frame (ms)", cpu_ms_frame);
    std::printf("%-34s %12.1f\n", "peak RSS (MB)", bench.rss_peak_mb);
    std::printf("%-34s %12.1f\n", "phys footprint at end (MB)", bench.footprint_mb);
    std::printf("------------------------------------------------------------\n");
    std::printf("%-26s %10s %12s %10s\n", "calls (measured frames)", "count", "total ms", "avg us");
    for (int c = 0; c < kCatSetup; ++c) {
        if (!bench.calls_[c]) continue;
        const double tot = static_cast<double>(bench.ns_[c]) / 1e6;
        std::printf("%-26s %10llu %12.3f %10.3f\n", kCatName[c], static_cast<unsigned long long>(bench.calls_[c]), tot,
                    tot * 1000.0 / static_cast<double>(bench.calls_[c]));
    }
    std::printf("------------------------------------------------------------\n");
    if (!o.verbose && !gpu_ok)
        std::printf("WARNING: not all draws on the Metal GPU (renderer=%s, cpu draws=%llu, fallbacks=%llu in logged Presents).\n"
                    "         These numbers do not measure the GPU path. Run with --verbose to see the bridge log.\n",
                    ls.renderer.c_str(), static_cast<unsigned long long>(ls.logged_cpu_draws),
                    static_cast<unsigned long long>(ls.logged_fallbacks));

    std::printf("BENCH\tdraws=%u\tframes=%u\twarmup=%u\ttotal_ms=%.3f\tms_per_frame=%.3f\tmax_frame_ms=%.3f\tfps=%.1f"
                "\tus_per_draw=%.3f\tus_draw_call=%.3f\tthread_cpu_ms_per_frame=%.3f\tcpu_ms_per_frame=%.3f"
                "\trss_mb=%.1f\tfootprint_mb=%.1f\tgpu=%d\n",
                o.draws, o.frames, o.warmup, bench.wall_ms, ms_frame, max_ms, fps, us_per_draw, us_draw_call, thread_ms_frame,
                cpu_ms_frame, bench.rss_peak_mb, bench.footprint_mb, o.verbose ? -1 : (gpu_ok ? 1 : 0));
    return (o.verbose || gpu_ok) ? 0 : 2;
}
