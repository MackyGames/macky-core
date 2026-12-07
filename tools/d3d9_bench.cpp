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
// Modes for what Sims 2 does and the default scene does not (docs/d3d9-brechas.md, N-01). Each
// replaces the draw loop: --pv (ProcessVertices skinning), --lock (buffer Lock / Unlock), --tex
// (textures that change), --ffp (lit fixed function), --rtsync (the GPU flush of 0x6a50c0: Clear
// of a 16x16 render target, then LockRect of it). See Usage() for their parameters.
// --runs N repeats the whole run in N fresh processes and prints median, min and max of every
// field; --against BIN alternates those runs with another d3d9_bench binary.
//
// --layer presents into a CAMetalLayer (no window) so us_present includes the drawable; with
// --slow-drawable MS and --hidden it simulates a slow display and a hidden window
// (d3d9_bench_layer.mm).
//
// Usage: d3d9_bench [--pv | --lock | --tex | --ffp | --rtsync] [--draws N] [--frames F] [--warmup W] [--runs N] [--verbose]
// Output: a table, then one parseable line:
//   BENCH\tdraws=..\tframes=..\t...\tus_per_draw=..\trss_mb=..
// See docs/medicion.md for how to compare two commits.

#include "d3d9_bench_layer.hpp"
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
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <mach-o/dyld.h>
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
    kPresent = 17, kCreateTexture = 23, kCreateVertexBuffer = 26, kCreateRenderTarget = 28, kUpdateTexture = 31,
    kSetRenderTarget = 37, kGetRenderTarget = 38, kBeginScene = 41, kEndScene = 42,
    kClear = 43, kSetTransform = 44, kSetMaterial = 49, kSetLight = 51, kLightEnable = 53, kSetRenderState = 57, kSetTexture = 65,
    kSetTextureStageState = 67, kSetSamplerState = 69, kSetSoftwareVp = 77, kDrawPrimitive = 81, kProcessVertices = 85,
    kCreateVertexDeclaration = 86, kSetVertexDeclaration = 87, kSetFVF = 89, kCreateVertexShader = 91, kSetVertexShader = 92, kSetVertexShaderConstantF = 94, kSetStreamSource = 100,
    kCreatePixelShader = 106, kSetPixelShader = 107, kSetPixelShaderConstantF = 109,
    kDeviceSlots = 120,
};
constexpr uint32_t kBufLock = 11, kBufUnlock = 12;       // IDirect3DVertexBuffer9
constexpr uint32_t kTexLockRect = 19, kTexUnlockRect = 20; // IDirect3DTexture9
constexpr uint32_t kSurfLockRect = 13, kSurfUnlockRect = 14; // IDirect3DSurface9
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

// Skinning "preprocess vertex program" like the one measured in the audit: 33 arithmetic
// instructions, three bones per vertex (position and normal), vs_1_1 / vs_2_0 / vs_3_0 (model 11,
// 20 or 30). Bone palette: three rows per bone from c10, BLENDINDICES already hold 3 * bone.
// Outputs: position, TEXCOORD0 (uv), TEXCOORD1 (normalised normal).
std::vector<uint32_t> PvVs(uint32_t model) {
    using namespace bc;
    constexpr uint32_t kAddr = 3, kBase = 10;
    std::vector<uint32_t> t;
    auto put = [&t](std::initializer_list<uint32_t> x) { t.insert(t.end(), x); };
    put({model == 11 ? 0xFFFE0101u : model == 20 ? 0xFFFE0200u : 0xFFFE0300u});
    put({Ins(31, 2), Usage(0), Dst(kInput, 0)});  // dcl_position v0
    put({Ins(31, 2), Usage(1), Dst(kInput, 1)});  // dcl_blendweight v1
    put({Ins(31, 2), Usage(2), Dst(kInput, 2)});  // dcl_blendindices v2
    put({Ins(31, 2), Usage(3), Dst(kInput, 3)});  // dcl_normal v3
    put({Ins(31, 2), Usage(5), Dst(kInput, 4)});  // dcl_texcoord0 v4
    if (model == 30) {
        put({Ins(31, 2), Usage(0), Dst(kOut, 0)});
        put({Ins(31, 2), Usage(5), Dst(kOut, 1)});
        put({Ins(31, 2), Usage(5) | (1u << 16), Dst(kOut, 2)});
    }
    const uint32_t o_pos = model == 30 ? Dst(kOut, 0) : Dst(kRastOut, 0);
    const uint32_t o_uv = model == 30 ? Dst(kOut, 1) : Dst(kOut, 0), o_n = model == 30 ? Dst(kOut, 2) : Dst(kOut, 1);
    const uint32_t swz[3] = {0x00, 0x55, 0xAA}; // .x .y .z replicated
    for (uint32_t bone = 0; bone < 3; ++bone) { // 9 instructions per bone
        put({Ins(model == 11 ? 1u : 46u, 2), Dst(kAddr, 0, 0x1), Src(kInput, 2, swz[bone])}); // mov(a) a0.x, v2.<bone>
        for (uint32_t part = 0; part < 2; ++part) { // position (dp4 v0 -> r1) and normal (dp3 v3 -> r3)
            for (uint32_t row = 0; row < 3; ++row) {
                put({Ins(part ? 8u : 9u, model == 11 ? 3u : 4u), Dst(kTemp, part ? 3 : 1, 1u << row), Src(kInput, part ? 3 : 0),
                     Src(kConst, kBase + row) | 0x2000u});
                if (model != 11) put({0xB0000000u}); // [a0.x] as its own token from vs_2_0 on
            }
            const uint32_t acc = part ? 2 : 0; // r0 / r2 accumulate
            if (bone == 0) put({Ins(5, 3), Dst(kTemp, acc, 0x7), Src(kTemp, part ? 3 : 1), Src(kInput, 1, swz[bone])});
            else put({Ins(4, 4), Dst(kTemp, acc, 0x7), Src(kTemp, part ? 3 : 1), Src(kInput, 1, swz[bone]), Src(kTemp, acc)});
        }
    }
    put({Ins(1, 2), Dst(kTemp, 0, 0x8), Src(kConst, 0, 0xFF)});              // mov r0.w, c0.w
    put({Ins(1, 2), o_pos, Src(kTemp, 0)});                                  // mov oPos, r0
    put({Ins(1, 2), o_uv, Src(kInput, 4)});                                  // mov oT0, v4
    put({Ins(8, 3), Dst(kTemp, 4, 0x1), Src(kTemp, 2), Src(kTemp, 2)});      // dp3 r4.x, r2, r2
    put({Ins(7, 2), Dst(kTemp, 4, 0x1), Src(kTemp, 4, 0x00)});               // rsq r4.x, r4.x
    put({Ins(5, 3), o_n, Src(kTemp, 2, 0xA4), Src(kTemp, 4, 0x00), kEnd});   // mul oT1, r2.xyzz, r4.x
    return t;
}

// vs_2_0 / ps_1_1 pair (24 % of the draws of the audit): oPos = v0 * c0..c3, oD0 = c4, oT0 = v2;
// r0 = tex(t0) * v0.
std::vector<uint32_t> Ps11PairVs() {
    using namespace bc;
    return {0xFFFE0200u,
            Ins(31, 2), Usage(0), Dst(kInput, 0),
            Ins(31, 2), Usage(5), Dst(kInput, 1),
            Ins(20, 3), Dst(kRastOut, 0), Src(kInput, 0), Src(kConst, 0),
            Ins(1, 2), Dst(5, 0), Src(kConst, 4),
            Ins(1, 2), Dst(kOut, 0), Src(kInput, 1),
            kEnd};
}
std::vector<uint32_t> Ps11() {
    using namespace bc;
    return {0xFFFF0101u, Ins(66, 1), Dst(kTex, 0), Ins(5, 3), Dst(kTemp, 0), Src(kTex, 0), Src(kInput, 0), kEnd};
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

enum Cat : int { kCatDraw, kCatConst, kCatTexture, kCatStream, kCatState, kCatShader, kCatScene, kCatPresent, kCatPv, kCatLock, kCatUnlock, kCatUpdateTex, kCatSetup, kCatCount };
const char* const kCatName[kCatCount] = {"DrawPrimitive", "Set*ShaderConstantF", "SetTexture", "SetStreamSource",
                                         "Set{Render,Sampler}State", "Set{Vertex,Pixel}Shader", "Begin/EndScene+Clear",
                                         "Present", "ProcessVertices", "Lock / LockRect", "Unlock / UnlockRect", "UpdateTexture", "setup"};
// Field names of the BENCH line in the modes (us per call).
const char* const kCatField[kCatCount] = {"us_draw", "us_const", "us_settexture", "us_stream", "us_state", "us_shader", "us_scene",
                                          "us_present", "us_pv", "us_lock", "us_unlock", "us_updatetexture", "us_setup"};

enum class Mode : uint32_t { Default, Pv, Lock, Tex, Ffp, RtSync };
const char* const kModeName[] = {"default", "pv", "lock", "tex", "ffp", "rtsync"};

// What the host does when the call returns, as the game would: write what it locked.
enum class Post : uint8_t { None, FillBuffer, FillTexture, CheckPixel };

struct Call {
    uint32_t fn = 0;
    uint32_t argc = 0;
    uint32_t args[8] = {};
    Cat cat = kCatSetup;
    Post post = Post::None;
    uint32_t p0 = 0, p1 = 0; // FillBuffer: bytes; FillTexture: row bytes, rows
};

struct Options {
    uint32_t draws = 5000, frames = 3, warmup = 1;
    bool verbose = false;
    Mode mode = Mode::Default;
    // --pv
    uint32_t pv_verts = 500, pv_vs = 11, pv_bones = 60;
    bool pv_post = false, pv_probe = false, pv_nodraw = false;
    // --lock
    uint32_t lock_size = 65536, lock_range = 0, lock_flags = 0, lock_buffers = 8;
    // --tex
    uint32_t tex_size = 256, tex_levels = 4, tex_dirty = 0, tex_count = 16;
    std::string tex_format = "mix";
    bool tex_update = false;
    // --ffp
    uint32_t ffp_stages = 2, ffp_ps11 = 0, ffp_projected = 0;
    // --rtsync
    uint32_t sync_every = 50, sync_draw = 0;
    // repetition
    uint32_t runs = 1;
    std::string against;
    // --layer: direct presentation into a CAMetalLayer
    bool layer = false, hidden = false;
    uint32_t interval = 0, slow_ms = 0; // interval: 0 IMMEDIATE, 1..4 refreshes
};

struct TexFormat { const char* name; uint32_t fmt, block_dim, block_bytes; };
const TexFormat kTexFormats[] = {{"a8", 28u, 1, 1},        {"a4r4g4b4", 26u, 1, 2},    {"r8g8b8", 20u, 1, 3},
                                 {"a8r8g8b8", 21u, 1, 4},  {"dxt1", 0x31545844u, 4, 8}, {"dxt3", 0x33545844u, 4, 16}};
const TexFormat* FindTexFormat(const std::string& name) {
    for (const TexFormat& f : kTexFormats) if (name == f.name) return &f;
    return nullptr;
}
// "mix": stage 0 formats of the audit (A8 5117, DXT3 5047, A8R8G8B8 4624, DXT1 1103, A4R4G4B4 99)
// over 16 textures.
const char* const kTexMix[16] = {"a8", "dxt3", "a8r8g8b8", "a8", "dxt3", "a8r8g8b8", "a8", "dxt3",
                                 "a8r8g8b8", "a8", "dxt3", "dxt1", "a8", "dxt3", "a8r8g8b8", "a4r4g4b4"};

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
            if (post_ != Post::None) RunPost(hr);
            else if (after_) {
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
        post_ = c.post;
        p0_ = c.p0;
        p1_ = c.p1;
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
    // The game writes what it locked (outside the timed call; inside the frame time).
    void RunPost(uint32_t hr) {
        const Post p = post_;
        post_ = Post::None;
        if (hr != kOk) { Error("lock in a frame returned hr=" + Hex(hr)); return; }
        if (p == Post::CheckPixel) { // --rtsync: the lock sees the colour just cleared
            const uint32_t px = U32(U32(out_ + 4u));
            if (px != p0_) Error("--rtsync: LockRect read " + Hex(px) + ", the clear wrote " + Hex(p0_));
            return;
        }
        if (fill_.empty()) fill_.resize(size_t{1} << 22, 0x5Au);
        fill_[fill_next_++ % 64u] ^= 0xFFu; // the bytes change every time
        if (p == Post::FillBuffer) {
            e_.WriteGuestBytes(U32(out_), fill_.data(), std::min<size_t>(p0_, fill_.size()));
        } else {
            const uint32_t pitch = U32(out_), bits = U32(out_ + 4u);
            for (uint32_t y = 0; y < p1_; ++y) e_.WriteGuestBytes(bits + y * pitch, fill_.data() + (y % 16u), p0_);
        }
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
                // --interval n: D3DPRESENT_INTERVAL_ONE / TWO / THREE / FOUR = 1, 2, 4, 8.
                const uint32_t interval = o_.interval == 0u ? 0x80000000u : 1u << (o_.interval - 1u);
                const uint32_t p[14] = {kWidth, kHeight, kFmtX8R8G8B8, 1u, 0u, 0u, 1u, 0u, 1u, 1u, kFmtD24S8, 0u, 0u, interval};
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
        add([this] { return Com(d3d9_, kD3d9CreateDevice, kCatSetup, {0u, 1u, 0u, o_.mode == Mode::Default ? 0x20u : 0x180u, pp_, out_}); }, // modes: Sims 2 (MIXED + DISABLE_DRIVER_MANAGEMENT)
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

    // --- modes: extra setup

    uint32_t Put(const void* data, size_t n) {
        const uint32_t va = Alloc(static_cast<uint32_t>(n));
        if (va) e_.WriteGuestBytes(va, data, n);
        return va;
    }
    void Do(std::function<Call()> m, const char* what) {
        setup_.push_back({std::move(m), [this, what](uint32_t hr) { Expect(hr, what); }});
    }
    void Host(std::function<void()> f) { // no call of its own: runs after a harmless SetFVF
        setup_.push_back({[this] { return Dev(kSetFVF, kCatSetup, {kFvf}); }, [f](uint32_t) { f(); }});
    }
    void CreateTo(uint32_t slot, std::function<uint32_t()> mem, uint32_t* dst, const char* what) {
        setup_.push_back({[this, slot, mem] { return Dev(slot, kCatSetup, {mem(), out_}); },
                          [this, dst, what](uint32_t hr) { Expect(hr, what); *dst = U32(out_); }});
    }
    // Sims 2 buffers: MANAGED, usage SOFTWAREPROCESSING (0x10). `bytes` is the first content.
    void CreateVb(uint32_t size, std::vector<uint8_t> bytes, uint32_t* dst) {
        setup_.push_back({[this, size] { return Dev(kCreateVertexBuffer, kCatSetup, {size, 0x10u, 0u, 1u, out_, 0u}); },
                          [this, dst](uint32_t hr) { Expect(hr, "CreateVertexBuffer"); *dst = U32(out_); }});
        setup_.push_back({[this, dst] { return Com(*dst, kBufLock, kCatSetup, {0u, 0u, out_, 0u}); },
                          [this, bytes = std::move(bytes)](uint32_t hr) { Expect(hr, "VB Lock"); e_.WriteGuestBytes(U32(out_), bytes.data(), bytes.size()); }});
        Do([this, dst] { return Com(*dst, kBufUnlock, kCatSetup, {}); }, "VB Unlock");
    }
    void CreateShaderTo(uint32_t slot, const std::vector<uint32_t>& tokens, uint32_t* dst) {
        CreateTo(slot, [this, tokens] { return Put(tokens.data(), tokens.size() * 4u); }, dst, "Create*Shader");
    }
    template <typename T> static std::vector<uint8_t> Bytes(const std::vector<T>& v) {
        std::vector<uint8_t> b(v.size() * sizeof(T));
        std::memcpy(b.data(), v.data(), b.size());
        return b;
    }

    struct PvIn { float p[3], w[3]; uint8_t idx[4]; float n[3], uv[2]; }; // 48 bytes
    static constexpr uint32_t kPvConsts = 10u; // the palette starts at c10

    void SetupPv() {
        pv_out_stride_ = (o_.pv_post ? 16u : 12u) + 8u + 12u;
        std::vector<PvIn> in(o_.pv_verts);
        for (uint32_t i = 0; i < o_.pv_verts; ++i) {
            const uint32_t t = i / 3u, c = i % 3u; // small triangles over the screen
            const float x = -0.9f + 0.06f * static_cast<float>(t % 30u), y = 0.9f - 0.06f * static_cast<float>((t / 30u) % 30u);
            in[i] = {{x + (c == 1 ? 0.05f : 0.0f), y - (c == 2 ? 0.05f : 0.0f), 0.5f}, {0.5f, 0.3f, 0.2f},
                     {static_cast<uint8_t>(3u * (i % o_.pv_bones)), static_cast<uint8_t>(3u * ((i + 7u) % o_.pv_bones)),
                      static_cast<uint8_t>(3u * ((i + 13u) % o_.pv_bones)), 0},
                     {0, 0, 1}, {0.5f, 0.5f}};
        }
        CreateVb(static_cast<uint32_t>(in.size() * sizeof(PvIn)), Bytes(in), &pv_src_);
        // The probe of 0x6b8370 uses a 0x400 byte destination; otherwise it holds every vertex.
        pv_dst_bytes_ = o_.pv_probe ? 0x400u : o_.pv_verts * pv_out_stride_;
        CreateVb(pv_dst_bytes_, std::vector<uint8_t>(pv_dst_bytes_, 0u), &pv_dst_);
        CreateTo(kCreateVertexDeclaration, [this] {
            const uint8_t d[6][8] = {{0, 0, 0, 0, 2, 0, 0, 0},  {0, 0, 12, 0, 2, 0, 1, 0}, {0, 0, 24, 0, 5, 0, 2, 0},
                                     {0, 0, 28, 0, 2, 0, 3, 0}, {0, 0, 40, 0, 1, 0, 5, 0}, {0xFF, 0, 0, 0, 17, 0, 0, 0}};
            return Put(d, sizeof(d));
        }, &pv_in_decl_, "CreateVertexDeclaration (in)");
        CreateTo(kCreateVertexDeclaration, [this] {
            const uint8_t w = o_.pv_post ? 16 : 12;
            const uint8_t d[4][8] = {{0, 0, 0, 0, static_cast<uint8_t>(o_.pv_post ? 3 : 2), 0, static_cast<uint8_t>(o_.pv_post ? 9 : 0), 0},
                                     {0, 0, w, 0, 1, 0, 5, 0}, {0, 0, static_cast<uint8_t>(w + 8), 0, 2, 0, 5, 1}, {0xFF, 0, 0, 0, 17, 0, 0, 0}};
            return Put(d, sizeof(d));
        }, &pv_out_decl_, "CreateVertexDeclaration (out)");
        CreateShaderTo(kCreateVertexShader, PvVs(o_.pv_vs), &pv_vs_);
        Host([this] {
            std::vector<float> c(size_t{kPvConsts + 3u * o_.pv_bones} * 4u, 0.0f);
            c[3] = 1.0f; // c0.w
            for (uint32_t b = 0; b < o_.pv_bones; ++b) {
                for (uint32_t r = 0; r < 3; ++r) c[(size_t{kPvConsts} + 3u * b + r) * 4u + r] = 1.0f; // identity, tiny shift
                c[(size_t{kPvConsts} + 3u * b) * 4u + 3u] = 0.0002f * static_cast<float>(b);
            }
            pv_consts_ = Put(c.data(), c.size() * 4u);
        });
        Do([this] { return Dev(kSetSoftwareVp, kCatSetup, {1u}); }, "SetSoftwareVertexProcessing");
    }
    // One "preprocess" as 0x6a48b0: palette, shader, source, ProcessVertices; then a draw of the result.
    void QueuePv() {
        Push(Dev(kSetVertexDeclaration, kCatShader, {pv_in_decl_}));
        Push(Dev(kSetVertexShader, kCatShader, {pv_vs_}));
        Push(Dev(kSetVertexShaderConstantF, kCatConst, {0u, pv_consts_, kPvConsts + 3u * o_.pv_bones}));
        Push(Dev(kSetStreamSource, kCatStream, {0u, pv_src_, 0u, static_cast<uint32_t>(sizeof(PvIn))}));
        if (o_.pv_probe) {
            Push(Dev(kProcessVertices, kCatPv, {0u, 0u, 1u, pv_dst_, pv_out_decl_, 0u}));
            return;
        }
        Push(Dev(kProcessVertices, kCatPv, {0u, 0u, o_.pv_verts, pv_dst_, pv_out_decl_, 0u}));
        if (o_.pv_nodraw || o_.pv_verts < 3u) return;
        Push(Dev(kSetVertexShader, kCatShader, {0u}));
        Push(Dev(kSetVertexDeclaration, kCatShader, {pv_out_decl_}));
        Push(Dev(kSetStreamSource, kCatStream, {0u, pv_dst_, 0u, pv_out_stride_}));
        Push(Dev(kDrawPrimitive, kCatDraw, {4u, 0u, o_.pv_verts / 3u})); // TRIANGLELIST
    }

    void SetupLock() {
        lock_vbs_.resize(o_.lock_buffers);
        for (uint32_t i = 0; i < o_.lock_buffers; ++i) CreateVb(o_.lock_size, std::vector<uint8_t>(o_.lock_size, 0u), &lock_vbs_[i]);
        Do([this] { return Dev(kSetFVF, kCatSetup, {kFvf}); }, "SetFVF");
    }
    void QueueLock(uint32_t i) {
        const uint32_t vb = lock_vbs_[i % o_.lock_buffers];
        const uint32_t range = o_.lock_range ? std::min(o_.lock_range, o_.lock_size) : o_.lock_size;
        // A ring of ranges over each buffer, as a dynamic buffer is filled.
        const uint32_t slots = std::max(1u, o_.lock_size / range);
        const uint32_t off = o_.lock_range ? ((i / o_.lock_buffers) % slots) * range : 0u;
        Call c = Com(vb, kBufLock, kCatLock, {off, o_.lock_range ? range : 0u, out_, o_.lock_flags});
        if (!(o_.lock_flags & 0x10u)) { c.post = Post::FillBuffer; c.p0 = range; } // READONLY: nothing written
        Push(c);
        Push(Com(vb, kBufUnlock, kCatUnlock, {}));
        Push(Dev(kSetStreamSource, kCatStream, {0u, vb, 0u, kStride}));
        Push(Dev(kDrawPrimitive, kCatDraw, {5u, off / kStride, 2u}));
    }

    const TexFormat& TexFmt(uint32_t t) const { return *FindTexFormat(o_.tex_format == "mix" ? kTexMix[t % 16u] : o_.tex_format); }
    static uint32_t LevelDim(uint32_t v, uint32_t l) { return std::max(1u, v >> l); }
    Call LockTex(uint32_t t, uint32_t level, uint32_t dirty, Cat cat) {
        const TexFormat& f = TexFmt(t);
        uint32_t w = LevelDim(o_.tex_size, level), rect = 0;
        if (dirty && dirty < w) { w = dirty; rect = tex_rect_; }
        const uint32_t blocks = (w + f.block_dim - 1u) / f.block_dim;
        Call c = Com(o_.tex_update ? tex_sys_[t] : tex_[t], kTexLockRect, cat, {level, out_, rect, 0u});
        c.post = Post::FillTexture;
        c.p0 = blocks * f.block_bytes;
        c.p1 = blocks;
        return c;
    }
    void SetupTex() {
        tex_.resize(o_.tex_count);
        tex_sys_.resize(o_.tex_count);
        Host([this] {
            const uint32_t rc[4] = {0, 0, o_.tex_dirty, o_.tex_dirty};
            tex_rect_ = Put(rc, sizeof(rc));
        });
        for (uint32_t t = 0; t < o_.tex_count; ++t) {
            auto create = [this, t](uint32_t pool, uint32_t* dst) {
                setup_.push_back({[this, t, pool] { return Dev(kCreateTexture, kCatSetup, {o_.tex_size, o_.tex_size, o_.tex_levels, 0u, TexFmt(t).fmt, pool, out_, 0u}); },
                                  [this, dst](uint32_t hr) { Expect(hr, "CreateTexture"); *dst = U32(out_); }});
            };
            create(o_.tex_update ? 0u : 1u, &tex_[t]); // DEFAULT fed by UpdateTexture, or MANAGED
            if (o_.tex_update) create(2u, &tex_sys_[t]);
            for (uint32_t l = 0; l < o_.tex_levels; ++l) {
                setup_.push_back({[this, t, l] { return LockTex(t, l, 0u, kCatSetup); }, nullptr});
                Do([this, t, l] { return Com(o_.tex_update ? tex_sys_[t] : tex_[t], kTexUnlockRect, kCatSetup, {l}); }, "UnlockRect");
            }
            if (o_.tex_update) Do([this, t] { return Dev(kUpdateTexture, kCatSetup, {tex_sys_[t], tex_[t]}); }, "UpdateTexture");
        }
        Do([this] { return Dev(kSetFVF, kCatSetup, {kFvf}); }, "SetFVF");
        Do([this] { return Dev(kSetStreamSource, kCatSetup, {0u, vbs_[0], 0u, kStride}); }, "SetStreamSource");
        Do([this] { return Dev(kSetSamplerState, kCatSetup, {0u, 7u, 2u}); }, "SetSamplerState"); // MIPFILTER LINEAR
    }
    // Level 0 changes (all of it, or --tex-dirty R: an R x R corner); the draw makes the upload.
    void QueueTex(uint32_t i) {
        const uint32_t t = i % o_.tex_count;
        Push(LockTex(t, 0u, o_.tex_dirty, kCatLock));
        Push(Com(o_.tex_update ? tex_sys_[t] : tex_[t], kTexUnlockRect, kCatUnlock, {0u}));
        if (o_.tex_update) Push(Dev(kUpdateTexture, kCatUpdateTex, {tex_sys_[t], tex_[t]}));
        Push(Dev(kSetTexture, kCatTexture, {0u, tex_[t]}));
        Push(Dev(kDrawPrimitive, kCatDraw, {5u, (i % kQuadsPerVb) * 4u, 2u}));
    }

    static constexpr uint32_t kFfpFvf = 0x112u, kFfpStride = 32u; // XYZ | NORMAL | TEX1 (no vertex colour, as in the game)
    void SetupFfp() {
        struct V { float p[3], n[3], uv[2]; };
        std::vector<V> v;
        for (uint32_t q = 0; q < kQuadsPerVb; ++q) {
            const float x = -1.0f + 0.25f * static_cast<float>(q % 8), y = 1.0f - 0.25f * static_cast<float>(q / 8), z = 0.1f + 0.012f * static_cast<float>(q);
            for (uint32_t c = 0; c < 4; ++c)
                v.push_back({{x + (c & 1 ? 0.25f : 0.0f), y - (c & 2 ? 0.25f : 0.0f), z}, {0, 0, -1}, {c & 1 ? 1.0f : 0.0f, c & 2 ? 1.0f : 0.0f}});
        }
        CreateVb(static_cast<uint32_t>(v.size() * sizeof(V)), Bytes(v), &ffp_vb_);
        Host([this] {
            const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            ffp_mtx_ = Put(ident, sizeof(ident));
            float mat[17] = {};
            for (int k = 0; k < 8; ++k) mat[k] = 0.8f; // diffuse, ambient
            for (int k = 8; k < 12; ++k) mat[k] = 0.3f; // specular
            mat[16] = 8.0f;
            ffp_mat_ = Put(mat, sizeof(mat));
            for (uint32_t l = 0; l < 2; ++l) { // 0: directional, 1: point
                uint32_t w[26] = {};
                w[0] = l == 0 ? 3u : 1u;
                for (uint32_t k = 1; k < 9; ++k) w[k] = FloatBits(0.6f); // diffuse, specular
                for (uint32_t k = 9; k < 13; ++k) w[k] = FloatBits(0.2f);
                w[15] = FloatBits(-1.0f); // position z
                w[18] = FloatBits(1.0f);  // direction z
                w[19] = FloatBits(100.0f);
                w[21] = FloatBits(1.0f);
                w[22] = FloatBits(0.1f);
                ffp_light_[l] = Put(w, sizeof(w));
            }
            const float c4[4] = {1.0f, 0.9f, 0.8f, 1.0f};
            ffp_c4_ = Put(c4, sizeof(c4));
        });
        for (uint32_t t : {2u, 3u, 256u, 16u, 17u}) Do([this, t] { return Dev(kSetTransform, kCatSetup, {t, ffp_mtx_}); }, "SetTransform");
        Do([this] { return Dev(kSetMaterial, kCatSetup, {ffp_mat_}); }, "SetMaterial");
        for (uint32_t l = 0; l < 2; ++l) {
            Do([this, l] { return Dev(kSetLight, kCatSetup, {l, ffp_light_[l]}); }, "SetLight");
            Do([this, l] { return Dev(kLightEnable, kCatSetup, {l, 1u}); }, "LightEnable");
        }
        CreateShaderTo(kCreateVertexShader, Ps11PairVs(), &ffp_vs_);
        CreateShaderTo(kCreatePixelShader, Ps11(), &ffp_ps_);
        Do([this] { return Dev(kSetVertexShaderConstantF, kCatSetup, {0u, vs_consts_, 4u}); }, "SetVertexShaderConstantF");
        Do([this] { return Dev(kSetVertexShaderConstantF, kCatSetup, {4u, ffp_c4_, 1u}); }, "SetVertexShaderConstantF");
        Do([this] { return Dev(kSetFVF, kCatSetup, {kFfpFvf}); }, "SetFVF");
        Do([this] { return Dev(kSetStreamSource, kCatSetup, {0u, ffp_vb_, 0u, kFfpStride}); }, "SetStreamSource");
        for (uint32_t st = 0; st < o_.ffp_stages; ++st) {
            auto tss = [this, st](uint32_t state, uint32_t value) { Do([this, st, state, value] { return Dev(kSetTextureStageState, kCatSetup, {st, state, value}); }, "SetTextureStageState"); };
            tss(1u, st == 0 ? 4u : 7u); // COLOROP MODULATE, then ADD
            tss(2u, 2u);                // COLORARG1 TEXTURE
            tss(3u, st == 0 ? 0u : 1u); // COLORARG2 DIFFUSE / CURRENT
            tss(4u, 2u);                // ALPHAOP SELECTARG1
            tss(5u, st == 0 ? 2u : 1u); // ALPHAARG1
            // Stage 1 takes camera space position with a transform, as the game's 0x20000 passes.
            tss(11u, st == 1 ? 0x20000u : 0u);
            tss(24u, st == 1 ? (o_.ffp_projected ? 0x103u : 2u) : 0u);
        }
        if (o_.ffp_stages < 8u) Do([this] { return Dev(kSetTextureStageState, kCatSetup, {o_.ffp_stages, 1u, 1u}); }, "SetTextureStageState"); // DISABLE
    }
    // LIGHTING on / off every 4 draws, SPECULAR / NORMALIZENORMALS every 8, textures every 4; with
    // --ffp-ps11 1, every other group of 32 draws is the vs_2_0 + ps_1_1 pair.
    void QueueFfp(uint32_t i) {
        if (i % 32u == 0) {
            const bool ps11 = o_.ffp_ps11 && ((i / 32u) & 1u);
            Push(Dev(kSetVertexShader, kCatShader, {ps11 ? ffp_vs_ : 0u}));
            Push(Dev(kSetPixelShader, kCatShader, {ps11 ? ffp_ps_ : 0u}));
        }
        if (i % 4u == 0) {
            const uint32_t g = i / 4u;
            Push(Dev(kSetRenderState, kCatState, {137u, (g & 3u) ? 1u : 0u})); // LIGHTING, on 3 of 4
            for (uint32_t st = 0; st < o_.ffp_stages; ++st) Push(Dev(kSetTexture, kCatTexture, {st, texs_[(g + st) % kTexCount]}));
        }
        if (i % 8u == 0) {
            const uint32_t g = i / 8u;
            Push(Dev(kSetRenderState, kCatState, {29u, g & 1u}));          // SPECULARENABLE
            Push(Dev(kSetRenderState, kCatState, {143u, (g >> 1) & 1u}));  // NORMALIZENORMALS
        }
        if (i % 16u == 0) Push(Dev(kSetTransform, kCatState, {256u, ffp_mtx_}));
        Push(Dev(kDrawPrimitive, kCatDraw, {5u, (i % kQuadsPerVb) * 4u, 2u}));
    }

    // --rtsync: the fallback of 0x6a50c0 when the game keeps no EVENT query (sims2-mac re,
    // sims2-decomp-full.c): a 16x16 render target (0x6a6890, CreateRenderTarget), then per call
    // SetRenderTarget to it (0x6b5690), Clear(TARGET) with a colour that changes by 0x08080808,
    // LockRect(NOSYSLOCK 0x800), read one byte, UnlockRect, render target back (0x6b3850).
    void SetupRtSync() {
        Do([this] { return Dev(kGetRenderTarget, kCatSetup, {0u, out_}); }, "GetRenderTarget");
        Host([this] { sync_bb_ = U32(out_); });
        setup_.push_back({[this] { return Dev(kCreateRenderTarget, kCatSetup, {16u, 16u, kFmtX8R8G8B8, 0u, 0u, 1u, out_, 0u}); },
                          [this](uint32_t hr) { Expect(hr, "CreateRenderTarget"); sync_rt_ = U32(out_); }});
    }
    void QueueRtSync(uint32_t i) {
        QueueDraw(i);
        if (i % o_.sync_every != o_.sync_every - 1u) return;
        sync_color_ += 0x08080808u;
        Push(Dev(kSetRenderTarget, kCatState, {0u, sync_rt_}));
        if (o_.sync_draw) Push(Dev(kDrawPrimitive, kCatDraw, {5u, 0u, 2u})); // the target was drawn: a real wait
        else Push(Dev(kClear, kCatScene, {0u, 0u, 1u, sync_color_, 0u, 0u}));
        Call lock = Com(sync_rt_, kSurfLockRect, kCatLock, {out_, 0u, 0x800u});
        if (!o_.sync_draw) { lock.post = Post::CheckPixel; lock.p0 = sync_color_; }
        Push(lock);
        Push(Com(sync_rt_, kSurfUnlockRect, kCatUnlock, {}));
        Push(Dev(kSetRenderTarget, kCatState, {0u, sync_bb_}));
    }

    void BuildModeSetup() {
        switch (o_.mode) {
            case Mode::Pv: SetupPv(); break;
            case Mode::Lock: SetupLock(); break;
            case Mode::Tex: SetupTex(); break;
            case Mode::Ffp: SetupFfp(); break;
            case Mode::RtSync: SetupRtSync(); break;
            case Mode::Default: break;
        }
    }
    void Push(const Call& c) {
        if (qn_ < sizeof(q_) / sizeof(q_[0])) q_[qn_++] = c;
        else Error("call queue overflow");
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
        if (!setup_built_) { BuildSetup(); BuildModeSetup(); setup_built_ = true; }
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
            switch (o_.mode) {
                case Mode::Default: QueueDraw(draw_); break;
                case Mode::Pv: QueuePv(); break;
                case Mode::Lock: QueueLock(draw_); break;
                case Mode::Tex: QueueTex(draw_); break;
                case Mode::Ffp: QueueFfp(draw_); break;
                case Mode::RtSync: QueueRtSync(draw_); break;
            }
            ++draw_;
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

    // modes
    uint32_t pv_src_ = 0, pv_dst_ = 0, pv_in_decl_ = 0, pv_out_decl_ = 0, pv_vs_ = 0, pv_consts_ = 0, pv_out_stride_ = 0, pv_dst_bytes_ = 0;
    std::vector<uint32_t> lock_vbs_, tex_, tex_sys_;
    uint32_t tex_rect_ = 0;
    uint32_t sync_rt_ = 0, sync_bb_ = 0, sync_color_ = 0;
    uint32_t ffp_vb_ = 0, ffp_mtx_ = 0, ffp_mat_ = 0, ffp_light_[2] = {}, ffp_c4_ = 0, ffp_vs_ = 0, ffp_ps_ = 0;
    std::vector<uint8_t> fill_;
    uint32_t fill_next_ = 0, p0_ = 0, p1_ = 0;
    Post post_ = Post::None;

    Call q_[32];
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
    std::printf("usage: %s [--pv | --lock | --tex | --ffp | --rtsync] [options]\n"
                "  --draws N    draws per frame (default 5000); in a mode, operations per frame\n"
                "  --frames F   measured frames (default 3; modes 60)\n"
                "  --warmup W   unmeasured frames first: shader / pipeline creation (default 1, modes 5; 0 allowed)\n"
                "  --runs N     repeat in N new processes: median, min and max of every field\n"
                "  --against B  with --runs: alternate every run with the d3d9_bench binary B and compare\n"
                "  --verbose    leave the bridge log on the terminal instead of capturing it\n"
                "  --layer      present into a CAMetalLayer (us_present includes the drawable)\n"
                "  --interval N PresentationInterval: 0 IMMEDIATE (default), 1..4 ONE..FOUR\n"
                "  --slow-drawable MS  with --layer: every nextDrawable takes MS more\n"
                "  --hidden     with --layer: window never shown; nextDrawable blocks (250 ms or --slow-drawable) and gives nil\n"
                "--pv: ProcessVertices with a skinning vertex shader, then a draw of the result (20 per frame)\n"
                "  --pv-verts N   vertices per call (500)      --pv-vs 11|20|30  shader model (11)\n"
                "  --pv-bones N   bones in the palette, 1..80 (60)\n"
                "  --pv-post      output POSITIONT (viewport) instead of POSITION\n"
                "  --pv-probe     the game's test call: 1 vertex into a 0x400 byte buffer, no draw\n"
                "  --pv-nodraw    only ProcessVertices\n"
                "--lock: Lock, write, Unlock, draw of MANAGED buffers (200 per frame)\n"
                "  --lock-size B  buffer bytes (65536)         --lock-range B    locked bytes, 0 = whole buffer (0)\n"
                "  --lock-flags F 0 plain, 16 READONLY, 4096 NOOVERWRITE, 8192 DISCARD (0)\n"
                "  --lock-buffers N (8)\n"
                "--tex: LockRect of level 0, write, UnlockRect, draw (20 per frame)\n"
                "  --tex-format mix|a8|a4r4g4b4|r8g8b8|a8r8g8b8|dxt1|dxt3 (mix: proportions of the audit)\n"
                "  --tex-size N (256)  --tex-levels L (4)  --tex-count N textures (16)\n"
                "  --tex-dirty R  lock only an R x R corner, 0 = the whole level (0)\n"
                "  --tex-update   SYSTEMMEM texture + UpdateTexture into a DEFAULT one\n"
                "--ffp: lit fixed function, two lights, changing states (2000 draws per frame)\n"
                "  --ffp-stages N 1..4 (2)   --ffp-ps11 0|1 half of the draws vs_2_0 + ps_1_1 (0)\n"
                "  --ffp-projected 0|1 projected texture transform in stage 1 (0)\n"
                "--rtsync: default draws with the GPU flush of 0x6a50c0 (Clear of a 16x16 target, LockRect) (200 per frame)\n"
                "  --sync-every N  one flush every N draws (50)\n"
                "  --sync-draw     draw into the 16x16 target instead of clearing it (the lock has to wait)\n",
                argv0);
}

// --- repetition: every run is a new process, so caches, driver state and peak RSS start equal.

using Fields = std::vector<std::pair<std::string, double>>;

bool RunChild(const std::string& binary, const std::vector<std::string>& args, Fields& out) {
    std::string cmd;
    for (size_t i = 0; i <= args.size(); ++i) {
        std::string q = i == 0 ? binary : args[i - 1], esc = "'";
        for (char c : q) esc += c == '\'' ? std::string("'\\''") : std::string(1, c);
        cmd += (i ? " " : "") + esc + "'";
    }
    cmd += " 2>/dev/null"; // the backend's closing line; a failed run is reported below with its command
    FILE* f = popen(cmd.c_str(), "r");
    if (!f) return false;
    std::string line, bench;
    char buf[4096];
    while (std::fgets(buf, sizeof(buf), f)) {
        line = buf;
        if (line.rfind("BENCH\t", 0) == 0) bench = line;
    }
    const int rc = pclose(f);
    if (rc != 0 || bench.empty()) { std::fprintf(stderr, "d3d9_bench: a run failed (status %d): %s\n", rc, cmd.c_str()); return false; }
    out.clear();
    std::istringstream in(bench);
    std::string tok;
    while (std::getline(in, tok, '\t')) {
        const size_t eq = tok.find('=');
        if (eq == std::string::npos) continue;
        char* end = nullptr;
        const double v = std::strtod(tok.c_str() + eq + 1, &end);
        if (end != tok.c_str() + eq + 1) out.push_back({tok.substr(0, eq), v}); // text fields (mode=) are skipped
    }
    return true;
}

struct Stat { double median = 0, lo = 0, hi = 0; };
Stat Summary(std::vector<double> v) {
    if (v.empty()) return {};
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return {n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]), v.front(), v.back()};
}

int RunMany(const Options& o, const std::vector<std::string>& child_args) {
    char self[4096];
    uint32_t self_n = sizeof(self);
    if (_NSGetExecutablePath(self, &self_n) != 0) return 1;
    std::vector<std::string> order;
    std::map<std::string, std::vector<double>> mine, other;
    double load0[3] = {}, load1[3] = {};
    getloadavg(load0, 3);
    for (uint32_t r = 0; r < o.runs; ++r) {
        // Alternate, and swap who goes first every round.
        for (uint32_t k = 0; k < (o.against.empty() ? 1u : 2u); ++k) {
            const bool is_other = !o.against.empty() && ((r + k) % 2u == 0);
            Fields f;
            if (!RunChild(is_other ? o.against : std::string(self), child_args, f)) return 1;
            for (const auto& [name, v] : f) {
                if (!is_other && mine.find(name) == mine.end()) order.push_back(name);
                (is_other ? other : mine)[name].push_back(v);
            }
        }
    }
    getloadavg(load1, 3);
    std::printf("runs %u  load average (1 min) %.2f -> %.2f\n", o.runs, load0[0], load1[0]);
    std::printf("%-26s %12s %12s %12s", "field", "median", "min", "max");
    if (!o.against.empty()) std::printf("   %12s %12s %12s %9s", "against", "min", "max", "diff %");
    std::printf("\n");
    std::string line = "BENCHSTAT\truns=" + std::to_string(o.runs);
    for (const std::string& name : order) {
        const Stat s = Summary(mine[name]);
        std::printf("%-26s %12.3f %12.3f %12.3f", name.c_str(), s.median, s.lo, s.hi);
        char b[160];
        std::snprintf(b, sizeof(b), "\t%s=%.3f(%.3f-%.3f)", name.c_str(), s.median, s.lo, s.hi);
        line += b;
        if (!o.against.empty() && other.count(name)) {
            const Stat t = Summary(other[name]);
            std::printf("   %12.3f %12.3f %12.3f %+9.2f", t.median, t.lo, t.hi, t.median != 0 ? 100.0 * (s.median / t.median - 1.0) : 0.0);
        }
        std::printf("\n");
    }
    std::printf("%s\n", line.c_str());
    return 0;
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
    bool draws_set = false, frames_set = false, warmup_set = false;
    std::vector<std::string> child_args;
    for (int i = 1; i < argc; ++i) {
        const int first = i;
        const std::string a = argv[i];
        auto value = [&](uint32_t& dst, bool allow_zero) {
            if (i + 1 >= argc) return false;
            const char* v = argv[++i];
            if (allow_zero && std::strcmp(v, "0") == 0) { dst = 0; return true; }
            return ParseU32(v, dst);
        };
        bool ok = true;
        auto text = [&](std::string& dst) {
            if (i + 1 >= argc) return false;
            dst = argv[++i];
            return true;
        };
        auto mode = [&](Mode m) { const bool first_mode = o.mode == Mode::Default; o.mode = m; return first_mode; };
        bool child = true;
        if (a == "--draws") { ok = value(o.draws, false); draws_set = true; }
        else if (a == "--frames") { ok = value(o.frames, false); frames_set = true; }
        else if (a == "--warmup") { ok = value(o.warmup, true); warmup_set = true; }
        else if (a == "--verbose") o.verbose = true;
        else if (a == "--runs") { ok = value(o.runs, false); child = false; }
        else if (a == "--against") { ok = text(o.against); child = false; }
        else if (a == "--layer") o.layer = true;
        else if (a == "--interval") ok = value(o.interval, true) && o.interval <= 4u;
        else if (a == "--slow-drawable") ok = value(o.slow_ms, true) && o.slow_ms <= 2000u;
        else if (a == "--hidden") o.hidden = true;
        else if (a == "--pv") ok = mode(Mode::Pv);
        else if (a == "--lock") ok = mode(Mode::Lock);
        else if (a == "--tex") ok = mode(Mode::Tex);
        else if (a == "--ffp") ok = mode(Mode::Ffp);
        else if (a == "--rtsync") ok = mode(Mode::RtSync);
        else if (a == "--pv-verts") ok = value(o.pv_verts, false);
        else if (a == "--pv-vs") ok = value(o.pv_vs, false) && (o.pv_vs == 11 || o.pv_vs == 20 || o.pv_vs == 30);
        else if (a == "--pv-bones") ok = value(o.pv_bones, false) && o.pv_bones <= 80u;
        else if (a == "--pv-post") o.pv_post = true;
        else if (a == "--pv-probe") o.pv_probe = true;
        else if (a == "--pv-nodraw") o.pv_nodraw = true;
        else if (a == "--lock-size") ok = value(o.lock_size, false) && o.lock_size >= 4u * kStride && o.lock_size <= (1u << 22);
        else if (a == "--lock-range") ok = value(o.lock_range, true);
        else if (a == "--lock-flags") ok = value(o.lock_flags, true);
        else if (a == "--lock-buffers") ok = value(o.lock_buffers, false) && o.lock_buffers <= 1024u;
        else if (a == "--tex-format") ok = text(o.tex_format) && (o.tex_format == "mix" || FindTexFormat(o.tex_format));
        else if (a == "--tex-size") ok = value(o.tex_size, false) && o.tex_size <= 2048u;
        else if (a == "--tex-levels") ok = value(o.tex_levels, false) && o.tex_levels <= 12u;
        else if (a == "--tex-count") ok = value(o.tex_count, false) && o.tex_count <= 1024u;
        else if (a == "--tex-dirty") ok = value(o.tex_dirty, true) && o.tex_dirty % 4u == 0;
        else if (a == "--tex-update") o.tex_update = true;
        else if (a == "--ffp-stages") ok = value(o.ffp_stages, false) && o.ffp_stages <= 4u;
        else if (a == "--ffp-ps11") ok = value(o.ffp_ps11, true);
        else if (a == "--ffp-projected") ok = value(o.ffp_projected, true);
        else if (a == "--sync-every") ok = value(o.sync_every, false);
        else if (a == "--sync-draw") o.sync_draw = 1;
        else if (a == "-h" || a == "--help") { Usage(argv[0]); return 0; }
        else ok = false;
        if (!ok) { std::fprintf(stderr, "d3d9_bench: bad argument '%s'\n", a.c_str()); Usage(argv[0]); return 64; }
        if (child) for (int k = first; k <= i; ++k) child_args.push_back(argv[k]);
    }
    if (o.mode == Mode::Tex && (o.tex_size >> (o.tex_levels - 1u)) == 0u) {
        std::fprintf(stderr, "d3d9_bench: --tex-levels %u is more than a %u texture has\n", o.tex_levels, o.tex_size);
        return 64;
    }
    if (o.mode == Mode::Lock && o.lock_range && (o.lock_range < 4u * kStride || o.lock_range > o.lock_size)) {
        std::fprintf(stderr, "d3d9_bench: --lock-range must be between %u and --lock-size\n", 4u * kStride);
        return 64;
    }
    if (o.mode != Mode::Default) {
        if (!draws_set) o.draws = o.mode == Mode::Lock || o.mode == Mode::RtSync ? 200u : o.mode == Mode::Ffp ? 2000u : 20u;
        if (!frames_set) o.frames = 60u;
        if (!warmup_set) o.warmup = 5u;
    }
    if (o.pv_probe) o.pv_verts = 1u;
    if ((o.slow_ms || o.hidden) && !o.layer) {
        std::fprintf(stderr, "d3d9_bench: --slow-drawable and --hidden need --layer\n");
        return 64;
    }
    if (o.runs > 1u || !o.against.empty()) return RunMany(o, child_args);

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
    if (o.layer) exec.SetPresentMetalLayer(BenchCreateLayer(kWidth, kHeight, BenchLayerOptions{o.slow_ms, o.hidden}));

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

    std::printf("d3d9_bench  mode=%s  %s/frame=%u  frames=%u  warmup=%u  %ux%u\n", kModeName[static_cast<uint32_t>(o.mode)],
                o.mode == Mode::Default || o.mode == Mode::Ffp ? "draws" : "operations", o.draws, o.frames, o.warmup, kWidth, kHeight);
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

    std::string extra;
    if (o.layer && o.mode == Mode::Default && bench.calls_[kCatPresent]) {
        char b[64];
        std::snprintf(b, sizeof(b), "\tus_present=%.3f", static_cast<double>(bench.ns_[kCatPresent]) / 1000.0 / static_cast<double>(bench.calls_[kCatPresent]));
        extra = b;
    }
    if (o.mode != Mode::Default) {
        char b[128];
        std::snprintf(b, sizeof(b), "\tmode=%s", kModeName[static_cast<uint32_t>(o.mode)]);
        extra = b;
        for (int c = 0; c < kCatSetup; ++c) {
            if (!bench.calls_[c]) continue;
            std::snprintf(b, sizeof(b), "\t%s=%.3f", kCatField[c], static_cast<double>(bench.ns_[c]) / 1000.0 / static_cast<double>(bench.calls_[c]));
            extra += b;
        }
        if (o.mode == Mode::Pv && bench.calls_[kCatPv]) {
            const double per_vertex = static_cast<double>(bench.ns_[kCatPv]) / (static_cast<double>(bench.calls_[kCatPv]) * o.pv_verts);
            std::snprintf(b, sizeof(b), "\tns_per_vertex=%.1f", per_vertex);
            extra += b;
            std::printf("%-34s %12.1f\n", "ns per vertex (ProcessVertices)", per_vertex);
        }
    }

    std::printf("BENCH\tdraws=%u\tframes=%u\twarmup=%u\ttotal_ms=%.3f\tms_per_frame=%.3f\tmax_frame_ms=%.3f\tfps=%.1f"
                "\tus_per_draw=%.3f\tus_draw_call=%.3f\tthread_cpu_ms_per_frame=%.3f\tcpu_ms_per_frame=%.3f"
                "\trss_mb=%.1f\tfootprint_mb=%.1f\tgpu=%d%s\n",
                o.draws, o.frames, o.warmup, bench.wall_ms, ms_frame, max_ms, fps, us_per_draw, us_draw_call, thread_ms_frame,
                cpu_ms_frame, bench.rss_peak_mb, bench.footprint_mb, o.verbose ? -1 : (gpu_ok ? 1 : 0), extra.c_str());
    return (o.verbose || gpu_ok) ? 0 : 2;
}
