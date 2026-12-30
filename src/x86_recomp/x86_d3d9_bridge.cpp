// Guest IDirect3DDevice9 bridge, Phase 1 (state recording, no Metal presentation yet).
//
// Every COM method is __stdcall: the handler pops `this` plus the declared arguments.
// Argument counts below include `this` and follow the d3d9.h vtable order exactly; a wrong
// count unbalances the guest stack, so keep the tables in sync with the SDK headers.

#include "x86_d3d9_bridge.hpp"

#include "macky/d3d9_shader_translator.hpp"
#include "macky/d3d9_softraster.hpp"
#include "macky/d3d9_shader_translator.hpp"
#include "macky/dev_console.hpp"
#include "macky/dxgi/dxgi_device.hpp"
#include "macky/host_cursor.hpp"
#include "macky/render_core.hpp"
#include "macky/shader_ir_interp.hpp"
#include "macky/win32_system.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <map>
#include <limits>
#include <memory>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace macky {

// Test switch (test_d3d9_bridge): ProcessVertices with a vertex shader goes one vertex at a time
// even when the shader can be batched.
extern bool g_d3d9_pv_scalar;
bool g_d3d9_pv_scalar = false;

namespace {

using Handler = X86HybridExecutor::ImportHandler;
// MACKY_TRACE_CURSOR: the device cursor calls too (USER32's side is in x86_shims_win32_ui.cpp).
bool TraceDeviceCursor() {
    static const bool on = std::getenv("MACKY_TRACE_CURSOR") != nullptr;
    return on;
}
using Body = std::function<uint32_t(X86HybridExecutor&, const uint32_t*)>;

constexpr uint32_t kOk = 0u;
constexpr uint32_t kInvalidCall = 0x8876086Cu;      // D3DERR_INVALIDCALL
constexpr uint32_t kNotFound = 0x88760866u;         // D3DERR_NOTFOUND
constexpr uint32_t kNotAvailable = 0x8876086Au;     // D3DERR_NOTAVAILABLE
constexpr uint32_t kNoInterface = 0x80004002u;      // E_NOINTERFACE
constexpr uint32_t kOutOfVideoMemory = 0x8876017Cu; // D3DERR_OUTOFVIDEOMEMORY

// D3DRESOURCETYPE
constexpr uint32_t kRtSurface = 1, kRtVolume = 2, kRtTexture = 3, kRtVolumeTexture = 4, kRtCubeTexture = 5,
                   kRtVertexBuffer = 6, kRtIndexBuffer = 7;

constexpr uint32_t kFmtX8R8G8B8 = 22u;
constexpr uint32_t kFmtVertexData = 100u;
constexpr uint32_t kFmtIndex16 = 101u;
constexpr uint32_t kUsageAutoGenMipmap = 0x400u;

constexpr uint32_t FourCC(char a, char b, char c, char d) {
    return static_cast<uint32_t>(a) | (static_cast<uint32_t>(b) << 8) | (static_cast<uint32_t>(c) << 16) |
           (static_cast<uint32_t>(d) << 24);
}

// Bytes per block and block edge (1 for uncompressed formats).
struct FormatInfo {
    uint32_t block_bytes = 4;
    uint32_t block_dim = 1;
};

FormatInfo GetFormatInfo(uint32_t fmt) {
    switch (fmt) {
        case FourCC('D', 'X', 'T', '1'): return {8, 4};
        case FourCC('D', 'X', 'T', '2'):
        case FourCC('D', 'X', 'T', '3'):
        case FourCC('D', 'X', 'T', '4'):
        case FourCC('D', 'X', 'T', '5'): return {16, 4};
        case 20: return {3, 1};                                                  // R8G8B8 (3 bytes per pixel)
        case 27: case 28: case 41: case 50: case 52: return {1, 1};            // R3G3B2, A8, P8, L8, A4L4
        case 23: case 24: case 25: case 26: case 29: case 30:                    // 16-bit RGB
        case 40: case 51: case 60: case 61: case 70: case 73: case 80: case 81: // A8P8, A8L8, V8U8, L6V5U5, D16*, D15S1, L16
        case 111: return {2, 1};                                                 // R16F
        case 36: case 110: case 113: case 115: return {8, 1};                    // A16B16G16R16, Q16W16V16U16, A16B16G16R16F, G32R32F
        case 116: return {16, 1};                                                // A32B32G32R32F
        default: return {4, 1};
    }
}

uint32_t LevelDim(uint32_t base, uint32_t level) {
    const uint32_t d = base >> level;
    return d ? d : 1u;
}

uint32_t FullMipCount(uint32_t w, uint32_t h, uint32_t d = 1) {
    uint32_t m = std::max(w, std::max(h, d));
    uint32_t n = 1;
    while (m > 1) { m >>= 1; ++n; }
    return n;
}

struct SurfaceLayout {
    uint32_t pitch = 0;
    uint32_t rows = 0;  // rows of blocks
    uint32_t bytes = 0; // one slice
};

SurfaceLayout Layout(uint32_t fmt, uint32_t w, uint32_t h) {
    const FormatInfo fi = GetFormatInfo(fmt);
    SurfaceLayout l;
    const uint32_t bw = (w + fi.block_dim - 1) / fi.block_dim;
    l.rows = (h + fi.block_dim - 1) / fi.block_dim;
    l.pitch = std::max(1u, bw) * fi.block_bytes;
    l.bytes = l.pitch * std::max(1u, l.rows);
    return l;
}

enum class Kind : uint32_t {
    Device, Surface, Texture, CubeTexture, VolumeTexture, Volume, VertexBuffer, IndexBuffer,
    VertexDecl, VertexShader, PixelShader, Query, StateBlock, SwapChain,
};

struct Res {
    Kind kind = Kind::Surface;
    uint32_t width = 0, height = 0, depth = 1, levels = 1;
    uint32_t format = 0, usage = 0, pool = 0, size = 0, fvf = 0;
    uint32_t multisample = 0, multisample_quality = 0; // D3DMULTISAMPLE_TYPE / quality (surfaces)
    // Surface/volume of a container: owning texture and its subresource.
    uint32_t container = 0, level = 0, face = 0;
    // Per subresource (face * levels + level), or index 0 for a buffer:
    // `mem` is the guest staging block while locked (0 when unlocked) and `host` keeps the
    // contents between locks, outside guest memory (VRAM is not in the process address space).
    std::vector<uint32_t> mem;
    std::vector<std::vector<uint8_t>> host;
    std::vector<uint32_t> children; // cached surface/volume objects per subresource
    std::vector<uint8_t> blob;      // shader bytecode / vertex declaration
    uint32_t query_type = 0;
    uint32_t priority = 0, lod = 0;
    // IDirect3DResource9::SetPrivateData store (RES-02), keyed by the 16 raw GUID bytes. An entry with
    // `iunknown` (D3DSPD_IUNKNOWN) holds `punk`, an IUnknown the game gave us.
    struct PrivateData {
        std::vector<uint8_t> bytes;
        bool iunknown = false;
        uint32_t punk = 0;
    };
    std::map<std::array<uint8_t, 16>, PrivateData> priv;
    uint32_t autogen_filter = 2; // SetAutoGenFilterType: D3DTEXF_LINEAR by default (RES-03)
    uint64_t vram_bytes = 0; // charged against Bridge::kVramBudget (D3DPOOL_DEFAULT)
    uint32_t dbg_locks = 0, dbg_updates = 0; // capture diagnostics: how the contents arrived
    uint64_t gen = 1; // bumped whenever `host` changes: GPU copies re-upload when stale
    // GetRenderTargetData into this (SYSTEMMEM) resource, still on the GPU: MetalBackend
    // readback ticket for subresource readback_sub, collected when the game reads it.
    uint64_t readback = 0;
    uint32_t readback_sub = 0;
    // Vertex / index buffers (LockBuffer / UnlockBuffer). While locked: the byte range the game
    // holds (union of nested locks), whether every lock was D3DLOCK_READONLY, and the
    // DISCARD / NOOVERWRITE hint. Since the GPU copy was last brought up to date: the range
    // written (empty when dirty_lo == dirty_hi), how to upload it, and the `gen` values that
    // bracket it (a partial upload is valid only if the GPU copy is at dirty_base and nothing
    // else changed `host` after dirty_gen).
    uint32_t lock_lo = 0, lock_hi = 0, lock_flags = 0;
    bool lock_readonly = false;
    // Staging block kept between locks (0 = none) and the range of it that equals `host` at
    // `kept_gen`: the last one Unlock copied back, never bytes the game may have touched since.
    uint32_t kept_va = 0, kept_lo = 0, kept_hi = 0;
    uint64_t kept_gen = 0;
    uint32_t dirty_lo = 0, dirty_hi = 0;
    MetalBackend::BufferUpdate dirty_mode = MetalBackend::BufferUpdate::Preserve;
    uint64_t dirty_base = 0, dirty_gen = 0;
    // Textures (N-06). D3D9's dirty region, in level 0 texels, one list per face: LockRect without
    // READONLY / NO_DIRTY_UPDATE, AddDirtyRect and UpdateTexture add to it; UpdateTexture clears a
    // SYSTEMMEM source's, the upload to the GPU clears the others'. It is complete only while
    // tex_gen == gen: any other write to `host` (or a new texture) means "everything is dirty".
    std::vector<std::vector<GpuTextureBox>> tex_boxes;
    std::vector<uint8_t> tex_written; // per subresource: changed since the last upload
    uint64_t tex_gen = 0;             // `gen` the region describes
    uint64_t tex_base = 0;            // `gen` of the last upload
    bool tex_hidden = false;          // `host` has bytes the game wrote without marking them dirty
    bool tex_decode = false;          // must be a 32-bit texture on the GPU (border colour or sRGB)
    struct TexLock { GpuTextureBox box; bool readonly = false, no_dirty = false; };
    std::vector<TexLock> tex_locks;   // per subresource, while locked
};

constexpr uint32_t kLockReadOnly = 0x10u, kLockNoOverwrite = 0x1000u, kLockDiscard = 0x2000u, kLockNoDirtyUpdate = 0x8000u; // D3DLOCK_*

// D3DRENDERSTATETYPE goes up to 209 (D3DRS_BLENDOPALPHA), so a flat array covers every valid
// state; `set` keeps "never written" apart from "written 0" (RsOr falls back to its default,
// GetRenderState answers 0). A game that passes an index >= 256 still round-trips via `high`.
struct RenderStates {
    std::array<uint32_t, 256> v{};
    std::bitset<256> set;
    std::unordered_map<uint32_t, uint32_t> high;

    bool Find(uint32_t state, uint32_t& out) const {
        if (state < 256) {
            if (!set[state]) return false;
            out = v[state];
            return true;
        }
        auto it = high.find(state);
        if (it == high.end()) return false;
        out = it->second;
        return true;
    }
    void Set(uint32_t state, uint32_t value) {
        if (state < 256) { v[state] = value; set[state] = true; }
        else high[state] = value;
    }
    uint32_t Or(uint32_t state, uint32_t def) const {
        uint32_t out = def;
        return Find(state, out) ? out : def;
    }
    // Copies one state from `src` (presence included: unset in src leaves it unset here).
    void CopyFrom(const RenderStates& src, uint32_t state) {
        if (state < 256) { v[state] = src.v[state]; set[state] = src.set[state]; return; }
        auto it = src.high.find(state);
        if (it == src.high.end()) high.erase(state);
        else high[state] = it->second;
    }
};

// MACKY_TRACE_STATES=1: records every render / texture stage / sampler state the game sets, once per
// distinct value (number, name, value), and prints a summary when the device closes. Off: one
// predictable branch per Set*State call.
inline bool TraceStatesOn() {
    static const bool on = [] { const char* v = std::getenv("MACKY_TRACE_STATES"); return v && *v && *v != '0'; }();
    return on;
}
const char* RsName(uint32_t s) {
    switch (s) {
        case 7: return "ZENABLE"; case 8: return "FILLMODE"; case 9: return "SHADEMODE"; case 14: return "ZWRITEENABLE";
        case 15: return "ALPHATESTENABLE"; case 16: return "LASTPIXEL"; case 19: return "SRCBLEND"; case 20: return "DESTBLEND";
        case 22: return "CULLMODE"; case 23: return "ZFUNC"; case 24: return "ALPHAREF"; case 25: return "ALPHAFUNC";
        case 26: return "DITHERENABLE"; case 27: return "ALPHABLENDENABLE"; case 28: return "FOGENABLE"; case 29: return "SPECULARENABLE";
        case 34: return "FOGCOLOR"; case 35: return "FOGTABLEMODE"; case 36: return "FOGSTART"; case 37: return "FOGEND";
        case 38: return "FOGDENSITY"; case 48: return "RANGEFOGENABLE"; case 52: return "STENCILENABLE"; case 53: return "STENCILFAIL";
        case 54: return "STENCILZFAIL"; case 55: return "STENCILPASS"; case 56: return "STENCILFUNC"; case 57: return "STENCILREF";
        case 58: return "STENCILMASK"; case 59: return "STENCILWRITEMASK"; case 60: return "TEXTUREFACTOR";
        case 128: case 129: case 130: case 131: case 132: case 133: case 134: case 135: return "WRAP0..7";
        case 136: return "CLIPPING"; case 137: return "LIGHTING"; case 139: return "AMBIENT"; case 140: return "FOGVERTEXMODE";
        case 141: return "COLORVERTEX"; case 142: return "LOCALVIEWER"; case 143: return "NORMALIZENORMALS";
        case 145: return "DIFFUSEMATERIALSOURCE"; case 146: return "SPECULARMATERIALSOURCE"; case 147: return "AMBIENTMATERIALSOURCE";
        case 148: return "EMISSIVEMATERIALSOURCE"; case 151: return "VERTEXBLEND"; case 152: return "CLIPPLANEENABLE";
        case 154: return "POINTSIZE"; case 155: return "POINTSIZE_MIN"; case 156: return "POINTSPRITEENABLE";
        case 157: return "POINTSCALEENABLE"; case 158: return "POINTSCALE_A"; case 159: return "POINTSCALE_B"; case 160: return "POINTSCALE_C";
        case 161: return "MULTISAMPLEANTIALIAS"; case 162: return "MULTISAMPLEMASK"; case 163: return "PATCHEDGESTYLE";
        case 165: return "DEBUGMONITORTOKEN"; case 166: return "POINTSIZE_MAX"; case 167: return "INDEXEDVERTEXBLENDENABLE";
        case 168: return "COLORWRITEENABLE"; case 170: return "TWEENFACTOR"; case 171: return "BLENDOP"; case 172: return "POSITIONDEGREE";
        case 173: return "NORMALDEGREE"; case 174: return "SCISSORTESTENABLE"; case 175: return "SLOPESCALEDEPTHBIAS";
        case 176: return "ANTIALIASEDLINEENABLE"; case 178: return "MINTESSELLATIONLEVEL"; case 179: return "MAXTESSELLATIONLEVEL";
        case 180: return "ADAPTIVETESS_X"; case 181: return "ADAPTIVETESS_Y"; case 182: return "ADAPTIVETESS_Z"; case 183: return "ADAPTIVETESS_W";
        case 184: return "ENABLEADAPTIVETESSELLATION"; case 185: return "TWOSIDEDSTENCILMODE"; case 186: return "CCW_STENCILFAIL";
        case 187: return "CCW_STENCILZFAIL"; case 188: return "CCW_STENCILPASS"; case 189: return "CCW_STENCILFUNC";
        case 190: return "COLORWRITEENABLE1"; case 191: return "COLORWRITEENABLE2"; case 192: return "COLORWRITEENABLE3";
        case 193: return "BLENDFACTOR"; case 194: return "SRGBWRITEENABLE"; case 195: return "DEPTHBIAS";
        case 198: case 199: case 200: case 201: case 202: case 203: case 204: case 205: return "WRAP8..15";
        case 206: return "SEPARATEALPHABLENDENABLE"; case 207: return "SRCBLENDALPHA"; case 208: return "DESTBLENDALPHA";
        case 209: return "BLENDOPALPHA";
        default: return "?";
    }
}
const char* TssName(uint32_t s) {
    static const char* const n[] = {"?", "COLOROP", "COLORARG1", "COLORARG2", "ALPHAOP", "ALPHAARG1", "ALPHAARG2", "BUMPENVMAT00",
        "BUMPENVMAT01", "BUMPENVMAT10", "BUMPENVMAT11", "TEXCOORDINDEX", "?", "?", "?", "?", "?", "?", "?", "?", "?", "?",
        "BUMPENVLSCALE", "BUMPENVLOFFSET", "TEXTURETRANSFORMFLAGS", "?", "COLORARG0", "ALPHAARG0", "RESULTARG", "?", "?", "?", "CONSTANT"};
    return s < sizeof(n) / sizeof(n[0]) ? n[s] : "?";
}
const char* SampName(uint32_t s) {
    static const char* const n[] = {"?", "ADDRESSU", "ADDRESSV", "ADDRESSW", "BORDERCOLOR", "MAGFILTER", "MINFILTER", "MIPFILTER",
        "MIPMAPLODBIAS", "MAXMIPLEVEL", "MAXANISOTROPY", "SRGBTEXTURE", "ELEMENTINDEX", "DMAPOFFSET"};
    return s < sizeof(n) / sizeof(n[0]) ? n[s] : "?";
}
struct StateTrace {
    struct Entry { uint64_t sets = 0; std::vector<uint32_t> values; uint64_t distinct = 0; };
    static constexpr size_t kMaxValues = 24; // floats (fog, point size) would otherwise flood the log
    std::map<uint32_t, Entry> e; // key: kind << 24 | stage << 16 | state   (kind 0 RS, 1 TSS, 2 sampler)
    bool printed = false;
    static const char* Name(uint32_t kind, uint32_t state) {
        return kind == 0 ? RsName(state) : kind == 1 ? TssName(state) : SampName(state);
    }
    void Note(uint32_t kind, uint32_t stage, uint32_t state, uint32_t value) {
        Entry& en = e[((kind & 0xFF) << 24) | ((stage & 0xFF) << 16) | (state & 0xFFFF)];
        ++en.sets;
        for (uint32_t x : en.values) if (x == value) return;
        ++en.distinct;
        if (en.values.size() >= kMaxValues) return;
        en.values.push_back(value);
        if (kind == 0) std::fprintf(stderr, "[x86 D3D9 estado] RS %u %s = 0x%08x (%u)\n", state, Name(kind, state), value, value);
        else std::fprintf(stderr, "[x86 D3D9 estado] %s s%u %u %s = 0x%08x (%u)\n", kind == 1 ? "TSS" : "SAMP", stage, state,
                          Name(kind, state), value, value);
    }
    void Summary() {
        if (printed || e.empty()) return;
        printed = true;
        std::fprintf(stderr, "[x86 D3D9 estado] summary at close: %zu distinct states\n", e.size());
        for (const auto& kv : e) {
            const uint32_t kind = kv.first >> 24, stage = (kv.first >> 16) & 0xFF, state = kv.first & 0xFFFF;
            if (kind == 0) std::fprintf(stderr, "[x86 D3D9 estado]   RS %u %s: sets=%llu distinct=%llu values:", state, Name(kind, state),
                                        static_cast<unsigned long long>(kv.second.sets), static_cast<unsigned long long>(kv.second.distinct));
            else std::fprintf(stderr, "[x86 D3D9 estado]   %s s%u %u %s: sets=%llu distinct=%llu values:", kind == 1 ? "TSS" : "SAMP", stage, state,
                              Name(kind, state), static_cast<unsigned long long>(kv.second.sets), static_cast<unsigned long long>(kv.second.distinct));
            for (uint32_t x : kv.second.values) std::fprintf(stderr, " 0x%x", x);
            if (kv.second.distinct > kv.second.values.size()) std::fprintf(stderr, " ...");
            std::fprintf(stderr, "\n");
        }
    }
};

struct DeviceState {
    uint32_t self = 0;
    GuestD3d9DeviceInit init;
    uint32_t backbuffer = 0, depth_surface = 0, swapchain = 0;
    uint32_t render_targets[4]{};
    uint32_t depth_stencil = 0;
    RenderStates render_states;
    std::map<uint32_t, std::array<float, 16>> transforms;
    uint32_t viewport[6]{};
    uint8_t material[68]{};
    std::unordered_map<uint32_t, std::array<uint8_t, 104>> lights;
    std::unordered_map<uint32_t, uint32_t> light_enable;
    std::array<std::array<float, 4>, 6> clip_planes{};
    uint32_t clip_status[2]{}; // D3DCLIPSTATUS9: ClipUnion, ClipIntersection
    uint32_t textures[16]{};
    std::array<std::array<uint32_t, 33>, 8> tss{};
    std::array<std::array<uint32_t, 14>, 16> sampler{};
    uint32_t scissor[4]{};
    uint32_t vdecl = 0, fvf = 0, vs = 0, ps = 0, indices = 0;
    bool use_fvf = false; // SetFVF replaces the declaration, SetVertexDeclaration the FVF
    uint32_t streams[16][3]{};
    uint32_t stream_freq[16]{};
    // Vertex shader float constants: at least c0..c255 (what the GPU path reads), grown on demand
    // up to vs_f_max registers. vs_f_max is 256, or 8192 on a device that can do software vertex
    // processing (MIXED / SOFTWARE_VERTEXPROCESSING), see VsConstFRegs.
    std::vector<float> vs_f = std::vector<float>(256 * 4, 0.0f);
    uint32_t vs_f_max = 256;
    std::vector<float> ps_f = std::vector<float>(224 * 4, 0.0f);
    int32_t vs_i[16][4]{}, ps_i[16][4]{};
    uint32_t vs_b[16]{}, ps_b[16]{};
    uint32_t sw_vp = 0, cur_palette = 0, cursor_visible = 0, npatch = 0; // npatch: float bits
    std::map<uint32_t, std::array<uint32_t, 256>> palettes; // SetPaletteEntries: PALETTEENTRY[256] per palette number
    uint32_t vtextures[4]{}; // D3DVERTEXTEXTURESAMPLER0..3 (257..260): stored, never sampled (no vertex texture fetch)
    bool in_scene = false;
    uint64_t frames = 0, draws = 0;
};

// Which states a state block holds. D3DSBT_ALL / PIXELSTATE / VERTEXSTATE fill it at creation;
// a recorded block (BeginStateBlock..EndStateBlock) holds exactly the states set while recording.
struct StateMask {
    std::bitset<256> rs;
    std::set<uint32_t> rs_high; // render state indices >= 256
    std::array<std::bitset<33>, 8> tss;
    std::array<std::bitset<14>, 16> sampler;
    std::bitset<16> textures, streams, stream_freq;
    bool indices = false;
    bool vertex_format = false; // vdecl + fvf + which one is active (SetFVF replaces the declaration)
    bool vs = false, ps = false;
    std::bitset<8192> vs_f; // up to DeviceState::vs_f_max registers
    std::bitset<224> ps_f;
    std::bitset<16> vs_i, vs_b, ps_i, ps_b;
    std::set<uint32_t> transforms, lights, light_enable;
    std::bitset<6> clip_planes;
    bool viewport = false, scissor = false, material = false;

    void Merge(const StateMask& o) {
        rs |= o.rs; rs_high.insert(o.rs_high.begin(), o.rs_high.end());
        for (size_t i = 0; i < tss.size(); ++i) tss[i] |= o.tss[i];
        for (size_t i = 0; i < sampler.size(); ++i) sampler[i] |= o.sampler[i];
        textures |= o.textures; streams |= o.streams; stream_freq |= o.stream_freq;
        indices |= o.indices; vertex_format |= o.vertex_format; vs |= o.vs; ps |= o.ps;
        vs_f |= o.vs_f; ps_f |= o.ps_f; vs_i |= o.vs_i; vs_b |= o.vs_b; ps_i |= o.ps_i; ps_b |= o.ps_b;
        transforms.insert(o.transforms.begin(), o.transforms.end());
        lights.insert(o.lights.begin(), o.lights.end());
        light_enable.insert(o.light_enable.begin(), o.light_enable.end());
        clip_planes |= o.clip_planes;
        viewport |= o.viewport; scissor |= o.scissor; material |= o.material;
    }
};

// IDirect3DStateBlock9: the masked states and their saved values (only masked fields are meaningful).
struct StateBlockData {
    StateMask mask;
    DeviceState snap;
};

// Why a draw left the Metal path this frame (P0.5: fallbacks must be visible, not silent).
// (Lote 12: wireframe, more than 4 stages and texcoord sets > 3 run on Metal: no reason left.)
enum class FallbackReason : uint32_t {
    PointList, ShaderFail, Non2dTex, FeedbackLoop, Other, Count
};
constexpr const char* kFallbackNames[] = {"pointlist", "shader_fail", "non2d_tex", "feedback_loop", "other"};
static_assert(sizeof(kFallbackNames) / sizeof(kFallbackNames[0]) == static_cast<size_t>(FallbackReason::Count),
              "one name per FallbackReason");

// Groups of device state that feed BuildGpuDraw. A setter marks its group only when the value
// really changes (games re-send the same states every draw); BuildGpuDraw rebuilds only the
// sections of its cached descriptor whose groups are dirty (RefreshDrawCache).
enum DirtyBits : uint32_t {
    kDirtyRs = 1u << 0,         // SetRenderState
    kDirtyTss = 1u << 1,        // SetTextureStageState
    kDirtySampler = 1u << 2,    // SetSamplerState
    kDirtyTextures = 1u << 3,   // SetTexture. Bound per draw (contents / LOD change without a call): no cached section
    kDirtyStreams = 1u << 4,    // SetStreamSource. Buffers are bound per draw: no cached section
    kDirtyVertexFormat = 1u << 10, // SetFVF, SetVertexDeclaration
    kDirtyShaders = 1u << 5,    // SetVertexShader, SetPixelShader
    kDirtyTransforms = 1u << 6, // SetTransform, MultiplyTransform
    kDirtyLights = 1u << 7,     // SetLight, LightEnable, SetMaterial
    kDirtyTargets = 1u << 8,    // SetDepthStencilSurface, SetViewport (SetRenderTarget: kDirtyAll)
    kDirtyClipFog = 1u << 9,    // SetClipPlane, SetScissorRect
    kDirtyAll = 0xFFFFFFFFu,    // Reset, StateBlock::Apply, an object destroyed (its id can come back)
};

// Vertex elements of the current FVF or declaration (same reading as the reference rasterizer).
struct VertexElement { uint32_t stream, offset, type, usage, index; };

// ProcessVertices with a vertex shader: what follows from the input layout, the output layout
// and the shader, worked out once (kept in SwVertexShader; found by comparing both layouts).
struct PvPlan {
    enum class Kind : uint8_t { Position, PositionT, Color, Fog, PointSize, Plain };
    struct Route { VertexElement el; int reg; Kind kind; };  // reg -1: position never written (0, 0, 0, 1)
    struct Fetch { VertexElement el; uint32_t reg; };
    std::vector<VertexElement> in_els, out_els;
    uint32_t stride = 0;
    std::vector<Route> routes;
    std::vector<Fetch> fetches;                              // shader input <- input element
    std::vector<VertexElement> copied;                       // output elements no shader output feeds
    std::string unfed;                                       // the same, for the log
    bool said[2][2] = {};                                    // logged, by [D3DPV_DONOTCOPYDATA][output declaration]
};

// The state-derived part of the GPU draw descriptor, kept between draws (see DirtyBits).
// `base` never holds per-draw fields (streams, indices, counts, textures, targets): each draw
// copies it and fills those on the copy.
struct DrawCache {
    GpuDrawDesc base;
    std::vector<VertexElement> elements; // CurrentElements, reused
    // Why the cached state cannot run on the GPU, by section (checked in BuildGpuDraw's order).
    const char* shader_err = nullptr;
    const char* stage_err = nullptr;
    const char* layout_err = nullptr;
    // Exactly which shader / vertex element made the section fail (the discard log, DiscardLog).
    std::string shader_detail, layout_detail;
    bool fill_point = false;          // D3DFILL_POINT: triangles drawn as their vertices (GpuPrimitive::Points)
    bool prog_vs = false, ps30 = false;
    uint32_t stream_mask = 0; // streams the layout reads
    const void* ps_shader = nullptr; // Bridge::GpuShader of dev.ps when translatable
};

struct Bridge {
    X86HybridExecutor* exec = nullptr;
    std::unordered_map<uint32_t, Res> res;
    std::vector<float> world_scratch; // WORLDMATRIX(0..n-1) of an indexed-blend draw (GpuDrawDesc::world_matrices)
    std::unordered_map<Kind, uint32_t> vtables;
    std::multimap<uint32_t, uint32_t> free_blocks; // size -> guest VA, reused on Release
    uint32_t created[16]{};
    // D3DPOOL_DEFAULT lives in video memory. Games probe VRAM by creating textures until
    // CreateTexture fails, so the budget must be finite and consistent with GetAvailableTextureMem.
    static constexpr uint64_t kVramBudget = macky::kMax32BitReportedVramBytes;
    uint64_t vram_used = 0;
    std::chrono::steady_clock::time_point counters_last{};  // dev console per-second counters (PublishGpuCounters)
    DeviceState dev;

    // Software capture (MACKY_DUMP_FRAMES=N): every Nth frame is drawn by the reference
    // rasterizer and the back buffer written to MACKY_DUMP_DIR/frame_<n>.png.
    uint64_t dump_every = 0;
    std::string dump_dir;
    bool capturing = false;
    bool dump_capturing = false;
    bool live_capturing = false;
    bool once_capturing = false; // a one-shot capture (RequestFrameCapture) is pending for this frame
    std::chrono::steady_clock::time_point last_live_present{};
    // Virtual vsync (PresentFrame): the virtual-clock time of the next 60 Hz refresh. A Present
    // that comes earlier sleeps its thread until then, so a loading-screen render loop does not
    // take the CPU from the threads that load. MACKY_NO_VSYNC=1 turns it off.
    uint64_t next_vsync_us = 0;
    bool no_vsync = false;
    bool log_presents = false; // MACKY_LOG_PRESENTS=1: the per-Present draw counters for every frame
    std::unordered_map<uint32_t, softraster::Target> targets; // render target surface -> pixels

    // Metal GPU path (Phase 2): fixed-function and programmable (VS / PS translated to MSL)
    // draws go straight to Metal offscreen targets; shaders that do not translate and
    // unsupported states fall back to the reference rasterizer.
    // Each GPU target keeps `targets[surface]` as its CPU mirror; the flags say which side is newer.
    struct GpuTex {
        uint64_t handle = 0, gen = 0;
        uint32_t w = 0, h = 0, depth = 1, levels = 1;
        GpuTextureFormat fmt = GpuTextureFormat::BGRA8;
        GpuTextureType type = GpuTextureType::Tex2D;
        bool autogen = false;
    };
    struct GpuBuf { uint64_t handle = 0, gen = 0; size_t size = 0; };
    // cpu_depth: the reference rasterizer wrote the mirror's depth since the last upload (only
    // then SyncToGpu uploads it: a shared depth-stencil must not be reset by another target).
    // depth_behind: the CPU mirror's colour was read back without its depth (SyncToCpu with
    // need_depth false), so the mirror's depth is older than the GPU's.
    struct GpuTarget { uint64_t handle = 0; uint32_t w = 0, h = 0, samples = 1; bool gpu_newer = false, cpu_newer = false, cpu_depth = false, depth_behind = false; };
    struct GpuDepth { uint64_t handle = 0; uint32_t w = 0, h = 0, samples = 1; }; // depth-stencil surface (D32F_S8)
    // handle 0: not translatable. cube / volume: samplers declared dcl_cube / dcl_volume.
    struct GpuShader { uint64_t handle = 0; uint32_t sampler_mask = 0, cube_mask = 0, volume_mask = 0; std::string fail_cause; };
    // SH-01 / Lote A: why draws leave the Metal path, by cause (cumulative for the process; the
    // per-frame fallbacks line keeps its own counters). `shaders`: distinct shader objects that
    // failed for this cause; `draws`: draws that fell back because of it; `example`: the first
    // full message (instruction included).
    struct DiscardCause { uint32_t shaders = 0; uint64_t draws = 0; uint64_t first_frame = 0; std::string example; };
    std::map<std::string, DiscardCause> discard_causes;
    uint32_t discard_prints = 0;
    bool discard_new = false;      // a new cause or shader since the last print
    uint64_t discard_last_frame = 0;
    uint64_t shaders_created = 0, shaders_failed = 0;
    // Draws whose render target was also bound as a texture and still ran on Metal (cumulative):
    // read it (sampled a copy) / bound on a stage that does not read it. Refused ones are the
    // "draw: feedback loop" cause.
    uint64_t feedback_copied = 0, feedback_unbound = 0;
    // Prints the summary: one header line plus one line per cause, worst first. `why`: "present"
    // (a new cause showed up, or the periodic one) or "exit".
    void PrintDiscards(const char* when) {
        uint64_t total_draws = 0;
        for (const auto& kv : discard_causes) total_draws += kv.second.draws;
        if (discard_causes.empty() && shaders_failed == 0 && feedback_copied == 0 && feedback_unbound == 0) return;
        std::fprintf(stderr, "[x86 D3D9 descartes] %s frame %llu: untranslated shaders %llu of %llu, draws outside Metal %llu, causes=%zu\n",
                     when, static_cast<unsigned long long>(dev.frames), static_cast<unsigned long long>(shaders_failed),
                     static_cast<unsigned long long>(shaders_created), static_cast<unsigned long long>(total_draws), discard_causes.size());
        if (feedback_copied || feedback_unbound) // drawn on Metal: informative, not a discard
            std::fprintf(stderr, "[x86 D3D9 descartes]   feedback loop drawn in Metal: reading the RT (prior copy)=%llu, RT bound but unread (white)=%llu\n",
                         static_cast<unsigned long long>(feedback_copied), static_cast<unsigned long long>(feedback_unbound));
        std::vector<const std::pair<const std::string, DiscardCause>*> order;
        for (const auto& kv : discard_causes) order.push_back(&kv);
        std::sort(order.begin(), order.end(), [](auto* x, auto* y) {
            return x->second.draws != y->second.draws ? x->second.draws > y->second.draws : x->second.shaders > y->second.shaders;
        });
        size_t shown = 0;
        for (auto* kv : order) {
            if (++shown > 12) { std::fprintf(stderr, "[x86 D3D9 descartes]   ... and %zu more causes\n", order.size() - 12); break; }
            std::fprintf(stderr, "[x86 D3D9 descartes]   %s: shaders=%u draws=%llu (since frame %llu)%s%s\n", kv->first.c_str(),
                         kv->second.shaders, static_cast<unsigned long long>(kv->second.draws),
                         static_cast<unsigned long long>(kv->second.first_frame), kv->second.example.empty() ? "" : " ej: ",
                         kv->second.example.c_str());
        }
        discard_new = false;
        discard_last_frame = dev.frames;
    }
    StateTrace state_trace;
    ~Bridge() { PrintDiscards("at close"); state_trace.Summary(); }
    std::unique_ptr<MetalBackend> gpu;
    void* present_layer = nullptr; // CAMetalLayer handed to gpu->SetPresentLayer (PresentToLayer)
    // SetGammaRamp (D3DGAMMARAMP: red, green, blue x 256 WORDs); identity until the game sets one.
    std::array<uint16_t, 3 * 256> gamma_ramp = [] {
        std::array<uint16_t, 3 * 256> r{};
        for (uint32_t i = 0; i < 3 * 256; ++i) r[i] = static_cast<uint16_t>((i & 255u) * 257u);
        return r;
    }();
    bool dump_gpu = false;  // MACKY_DUMP_GPU: dump frames come from the GPU instead of the reference rasterizer
    bool frame_cpu = false; // this frame is drawn by the reference rasterizer (a dump frame)
    std::unordered_map<uint32_t, GpuTex> gpu_textures;  // texture / cube / volume object -> every level
    std::unordered_map<uint32_t, GpuBuf> gpu_buffers;   // vertex / index buffer object
    std::unordered_map<uint32_t, GpuTarget> gpu_targets; // render target surface
    std::unordered_map<uint32_t, GpuDepth> gpu_depths;   // depth-stencil surface, shared by every target drawn with it
    std::unordered_map<uint32_t, GpuShader> gpu_shaders; // vertex / pixel shader object
    // A vertex shader lowered to macky::ir for ProcessVertices on the CPU (once per object).
    struct SwVertexShader {
        ir::IrProgram prog;
        TranslatedShader info;
        std::unique_ptr<ir::IrVertexRunner> runner; // null: `error` says why
        std::string error;
        uint32_t written = 0;                       // output registers the shader writes
        std::unique_ptr<ir::IrVertexBatch> batch;   // many vertices at a time; null: `runner` only
        std::vector<std::shared_ptr<PvPlan>> plans; // last input / output layouts used with it
        size_t next_plan = 0;
    };
    std::unordered_map<uint32_t, std::shared_ptr<SwVertexShader>> sw_vs;
    std::unordered_map<uint32_t, uint64_t> gpu_queries;  // EVENT / OCCLUSION query object -> backend query
    std::unordered_set<uint32_t> cpu_frame_targets;      // fell back this frame: CPU until Present
    // PRES-01 / PRES-03. The implicit swap chain (dev.swapchain) has BackBufferCount buffers:
    // buffer 0 is dev.backbuffer, buffers 1.. are bb_extra. The surface objects keep their index
    // and the contents rotate in Present (RotateChainContents), as wined3d does
    // (wined3d_swapchain_gl_rotate, swapchain.c:554): GetBackBuffer(i) is always the i-th surface.
    // Additional swap chains (CreateAdditionalSwapChain) own their buffers here.
    std::vector<uint32_t> bb_extra;
    struct AddChain { uint32_t pp[14]{}; std::vector<uint32_t> bufs; };
    std::unordered_map<uint32_t, AddChain> add_chains;
    uint64_t gpu_draws = 0, cpu_draws = 0, gpu_fallbacks = 0;
    // P0.5: per-frame counts by reason (reset in PresentFrame) and draws nothing drew at all.
    std::array<uint32_t, static_cast<size_t>(FallbackReason::Count)> fallback_counts{};
    uint32_t dropped_draws = 0;
    uint32_t fallback_frames_logged = 0, last_fallback_mask = 0;
    void CountFallback(FallbackReason r) { ++fallback_counts[static_cast<size_t>(r)]; }

    // State blocks by guest object, and the block BeginStateBlock is recording into (null: none).
    std::unordered_map<uint32_t, StateBlockData> state_blocks;
    std::unique_ptr<StateBlockData> recording;
    // Where a state setter writes: while recording, D3D9 stores the call in the block and leaves
    // the device untouched until Apply; otherwise the device itself.
    DeviceState& W() { return recording ? recording->snap : dev; }
    StateMask* Rec() { return recording ? &recording->mask : nullptr; }

    // Draw descriptor cache (DirtyBits). While recording, setters write the block, not the device.
    uint32_t dirty = kDirtyAll;
    void Dirty(uint32_t bits) { if (!recording) dirty |= bits; }
    DrawCache draw_cache;
    // Per-draw scratch reused between draws (GpuDraw): the descriptor handed to the backend,
    // transient vertex / index bytes, and expanded triangle-fan indices.
    GpuDrawDesc draw_desc;
    std::vector<std::vector<uint8_t>> draw_keep;
    std::vector<uint32_t> draw_fan;

    void ReleaseGpu(uint32_t obj) {
        targets.erase(obj);
        sw_vs.erase(obj);
        if (!gpu) return;
        if (Res* r = Find(obj); r && r->readback) { gpu->CancelReadback(r->readback); r->readback = 0; }
        if (auto it = gpu_textures.find(obj); it != gpu_textures.end()) { gpu->DestroyTexture2D(it->second.handle); gpu_textures.erase(it); }
        if (auto it = gpu_buffers.find(obj); it != gpu_buffers.end()) { gpu->DestroyBuffer(it->second.handle); gpu_buffers.erase(it); }
        if (auto it = gpu_targets.find(obj); it != gpu_targets.end()) { gpu->DestroyRenderTarget(it->second.handle); gpu_targets.erase(it); }
        if (auto it = gpu_depths.find(obj); it != gpu_depths.end()) { gpu->DestroyDepthStencil(it->second.handle); gpu_depths.erase(it); }
        gpu_shaders.erase(obj); // the backend keeps the compiled bytecode (shared by identical shaders)
        if (auto it = gpu_queries.find(obj); it != gpu_queries.end()) { gpu->DestroyQuery(it->second); gpu_queries.erase(it); }
        cpu_frame_targets.erase(obj);
    }

    // A reused staging block keeps its old bytes unless `zero`: the lock paths zero only the part
    // they do not fill from `host` (zeroing whole vertex buffers on every Lock cost Sims 2 ~29 % of
    // the emulator thread in Bridge::AllocMem, sample of sims2-mac on 2026-12-01).
    uint32_t AllocMem(uint32_t bytes, bool zero = true) {
        bytes = (std::max(bytes, 16u) + 15u) & ~15u;
        auto it = free_blocks.find(bytes);
        if (it != free_blocks.end()) {
            const uint32_t va = it->second;
            free_blocks.erase(it);
            if (zero) ZeroGuest(va, bytes);
            return va;
        }
        return exec->GuestAlloc(bytes);
    }

    void ZeroGuest(uint32_t va, uint32_t bytes) {
        static const std::vector<uint8_t> kZero(64u * 1024u, 0);
        for (uint32_t off = 0; off < bytes;) {
            const uint32_t n = std::min<uint32_t>(bytes - off, static_cast<uint32_t>(kZero.size()));
            exec->WriteGuestBytes(va + off, kZero.data(), n);
            off += n;
        }
    }

    void FreeMem(uint32_t va, uint32_t bytes) {
        if (va) free_blocks.emplace((std::max(bytes, 16u) + 15u) & ~15u, va);
    }

    uint32_t NewObject(Kind kind, Res r) {
        r.kind = kind;
        if (r.container == 0 && kind != Kind::Device && !ChargeVram(r)) return 0;
        const uint32_t obj = exec->GuestAlloc(16u);
        if (!obj) { vram_used -= std::min(vram_used, r.vram_bytes); return 0; }
        exec->WriteGuestU32(obj, vtables[kind]);
        exec->WriteGuestU32(obj + 4u, 1u);
        r.kind = kind;
        // Creation stats: a runaway count of one kind means the game keeps retrying something.
        const uint32_t n = ++created[static_cast<uint32_t>(kind)];
        if ((n & (n - 1)) == 0 && n >= 1024) {
            std::printf("[x86 D3D9 bridge] %u objects of kind %u (last %ux%u fmt=0x%x levels=%u size=%u pool=%u usage=0x%x)\n",
                        n, static_cast<uint32_t>(kind), r.width, r.height, r.format, r.levels, r.size, r.pool, r.usage);
        }
        res[obj] = std::move(r);
        return obj;
    }

    Res* Find(uint32_t obj) {
        auto it = res.find(obj);
        return it == res.end() ? nullptr : &it->second;
    }

    // A surface / volume level of a texture: its references also hold the container ("a surface level
    // keeps its texture alive", IDirect3DTexture9::GetSurfaceLevel; Wine d3d9_surface_AddRef does the
    // same). The level object itself starts at 0 references (ChildSurface): the container owns it, and
    // Release never destroys it, only the container does.
    uint32_t LevelContainer(uint32_t obj) {
        const Res* r = Find(obj);
        return (r && r->container && (r->kind == Kind::Surface || r->kind == Kind::Volume)) ? r->container : 0u;
    }

    uint32_t AddRef(uint32_t obj) {
        if (!obj) return 0;
        uint32_t rc = 0;
        exec->ReadGuestU32(obj + 4u, rc);
        exec->WriteGuestU32(obj + 4u, ++rc);
        if (const uint32_t cont = LevelContainer(obj)) AddRef(cont);
        return rc;
    }

    uint32_t Release(uint32_t obj) {
        if (!obj) return 0;
        uint32_t rc = 0;
        exec->ReadGuestU32(obj + 4u, rc);
        const uint32_t prev = rc;
        const uint32_t cont = LevelContainer(obj);
        rc = rc ? rc - 1u : 0u;
        exec->WriteGuestU32(obj + 4u, rc);
        if (cont) {
            if (prev) Release(cont); // last: may destroy the container (and this object) with it
        } else if (rc == 0) {
            Destroy(obj);
        }
        return rc;
    }

    void Destroy(uint32_t obj) {
        Res* r = Find(obj);
        if (!r || r->kind == Kind::Device) return;
        if (r->kind == Kind::SwapChain) { // an additional swap chain takes its back buffers with it
            if (auto ac = add_chains.find(obj); ac != add_chains.end()) {
                const std::vector<uint32_t> bufs = std::move(ac->second.bufs);
                add_chains.erase(ac);
                for (uint32_t surf : bufs) Release(surf);
            }
        }
        // IUnknown private data die with the resource: the references go back after it is erased.
        std::vector<uint32_t> held;
        auto take_private = [&held](Res& x) {
            for (auto& kv : x.priv)
                if (kv.second.iunknown && kv.second.punk) held.push_back(kv.second.punk);
            x.priv.clear();
        };
        take_private(*r);
        // Children (surface levels) die with their container; the device keeps its own.
        for (uint32_t c : r->children) {
            if (c) {
                if (Res* cr = Find(c)) take_private(*cr);
                ReleaseGpu(c);
                res.erase(c);
            }
        }
        ReleaseGpu(obj);
        state_blocks.erase(obj);
        dirty = kDirtyAll; // the cache may point at this object (shader, declaration), and its id is reused
        vram_used -= std::min(vram_used, r->vram_bytes);
        if (r->container == 0) {
            if (r->kept_va) { // the same block as mem[0] while locked
                FreeMem(r->kept_va, std::max(1u, r->size));
                kept_staging -= r->size;
                r->mem[0] = 0;
            }
            for (size_t i = 0; i < r->mem.size(); ++i) FreeMem(r->mem[i], SubresourceBytes(*r, static_cast<uint32_t>(i)));
        }
        res.erase(obj);
        for (uint32_t p : held) {
            if (Find(p)) Release(p); // only objects of this bridge can be released from here
        }
    }

    // A device binding slot (SetTexture, SetStreamSource, SetIndices, SetVertexDeclaration,
    // SetVertexShader, SetPixelShader, SetRenderTarget, SetDepthStencilSurface): D3D9 holds its
    // own reference on the bound object until it is unbound, so `SetTexture(0, tex);
    // tex->Release();` leaves `tex` alive. Without it Sims2EP9 freed a bound texture and then
    // QI'd it at 0x6beda2 (E_NOINTERFACE -> NULL -> crash at 0xecf754). AddRef the new object
    // before releasing the old one (rebinding the last reference must not destroy it). Only the
    // live device holds references: a slot of a recorded / captured state block is a plain copy
    // (Bind keeps it that way while recording; StateBlockApply rebalances the device).
    void BindRef(uint32_t& slot, uint32_t next) {
        if (slot == next) return;
        if (next && Find(next)) AddRef(next);
        const uint32_t old = slot;
        slot = next;
        if (old && Find(old)) Release(old);
    }
    void Bind(uint32_t& slot, uint32_t next) {
        if (recording) slot = next;
        else BindRef(slot, next);
    }

    // Output an interface pointer the COM way: the caller owns one reference.
    void OutRef(uint32_t pp, uint32_t obj) {
        if (!pp) return;
        exec->WriteGuestU32(pp, obj);
        if (obj) AddRef(obj);
    }

    uint32_t SubresourceBytes(const Res& r, uint32_t sub) const {
        if (r.kind == Kind::VertexBuffer || r.kind == Kind::IndexBuffer) return r.size;
        const uint32_t level = r.levels ? sub % r.levels : 0;
        const SurfaceLayout l = Layout(r.format, LevelDim(r.width, level), LevelDim(r.height, level));
        return l.bytes * LevelDim(r.depth, level);
    }

    uint64_t TotalBytes(const Res& r) const {
        if (r.kind == Kind::VertexBuffer || r.kind == Kind::IndexBuffer) return r.size;
        const uint32_t faces = (r.kind == Kind::CubeTexture) ? 6u : 1u;
        uint64_t total = 0;
        for (uint32_t f = 0; f < faces; ++f)
            for (uint32_t l = 0; l < std::max(1u, r.levels); ++l) total += SubresourceBytes(r, f * std::max(1u, r.levels) + l);
        return total;
    }

    // Charges a D3DPOOL_DEFAULT resource against the VRAM budget; false = out of video memory.
    bool ChargeVram(Res& r) {
        const bool video = r.kind == Kind::Texture || r.kind == Kind::CubeTexture || r.kind == Kind::VolumeTexture ||
                           r.kind == Kind::Surface || r.kind == Kind::VertexBuffer || r.kind == Kind::IndexBuffer;
        if (r.pool != 0 || !video) return true;
        const uint64_t bytes = TotalBytes(r);
        if (vram_used + bytes > kVramBudget) return false;
        vram_used += bytes;
        r.vram_bytes = bytes;
        return true;
    }

    // Lock: guest staging block holding the current contents (unless D3DLOCK_DISCARD).
    uint32_t LockSub(Res& r, uint32_t sub, uint32_t flags) {
        ++r.dbg_locks;
        if (sub >= r.mem.size()) { r.mem.resize(sub + 1u, 0u); r.host.resize(sub + 1u); }
        if (r.mem[sub]) return r.mem[sub]; // nested lock: same block
        const uint32_t bytes = SubresourceBytes(r, sub);
        const auto& h = r.host[sub];
        const bool discard = (flags & 0x2000u) != 0;
        // Zero only when `host` does not cover the whole block (Unlock reads all of it back).
        const uint32_t va = AllocMem(bytes, discard || h.size() < bytes);
        if (!va) return 0;
        if (!h.empty() && !discard) exec->WriteGuestBytes(va, h.data(), std::min<size_t>(h.size(), bytes));
        r.mem[sub] = va;
        return va;
    }

    // A buffer locked again and again keeps its staging block (Res::kept_va), so a Lock of the range
    // it last wrote copies nothing. Past this much guest address space they share free_blocks.
    static constexpr uint32_t kKeptStagingBudget = 16u << 20;
    uint32_t kept_staging = 0;

    // Vertex / index buffer Lock(OffsetToLock, SizeToLock, Flags). The staging block spans the
    // whole buffer (a nested lock of another range points into the same block), but only the
    // locked range is copied in, and nothing under D3DLOCK_DISCARD (its contents are undefined).
    // Returns the staging base (0 = out of memory).
    uint32_t LockBuffer(Res& r, uint32_t offset, uint32_t size, uint32_t flags) {
        ++r.dbg_locks;
        // D3DLOCK_DISCARD drops the contents only in D3DPOOL_DEFAULT: MANAGED and SYSTEMMEM keep
        // them (Wine dlls/d3d9/tests/device.c, relock of MANAGED / SYSTEMMEM buffers, and
        // wined3d/buffer.c pin_sysmem; DXVK D3D9DeviceEx::LockBuffer). With READONLY or
        // NOOVERWRITE it is ignored too (DXVK). NOOVERWRITE stays a hint in every pool.
        if (r.pool != 0u || (flags & (kLockReadOnly | kLockNoOverwrite))) flags &= ~kLockDiscard;
        if (r.mem.empty()) { r.mem.assign(1, 0u); r.host.resize(1); }
        // SizeToLock 0 = to the end of the buffer (0, 0 = all of it).
        const uint32_t lo = std::min(offset, r.size);
        const uint32_t hi = size == 0 ? r.size : static_cast<uint32_t>(std::min<uint64_t>(r.size, uint64_t{offset} + size));
        const std::vector<uint8_t>& h = r.host[0];
        // Only [lock_lo, lock_hi) goes back to `host` at Unlock, so only that range is filled:
        // from `host`, and with zeros where `host` never held data (a buffer never written).
        auto copy_in = [&](uint32_t a, uint32_t z) {
            const uint32_t hz = std::min<uint32_t>(z, static_cast<uint32_t>(h.size()));
            if (hz > a) exec->WriteGuestBytes(r.mem[0] + a, h.data() + a, hz - a);
            const uint32_t za = std::max(a, hz);
            if (z > za) ZeroGuest(r.mem[0] + za, z - za);
        };
        if (!r.mem[0]) {
            const uint32_t va = r.kept_va ? r.kept_va : AllocMem(std::max(1u, r.size), false);
            if (!va) return 0;
            const bool held = r.kept_va && r.kept_gen == r.gen && r.kept_lo <= lo && hi <= r.kept_hi;
            r.mem[0] = va;
            r.lock_lo = lo;
            r.lock_hi = hi;
            r.lock_flags = flags;
            r.lock_readonly = (flags & kLockReadOnly) != 0;
            if (!held && !(flags & kLockDiscard)) copy_in(lo, hi);
            return va;
        }
        // Nested lock: the staging block grows to the union; whatever it did not hold yet
        // (including a gap between the two ranges, which Unlock copies back) comes from `host`.
        const uint32_t new_lo = std::min(lo, r.lock_lo), new_hi = std::max(hi, r.lock_hi);
        copy_in(new_lo, r.lock_lo);
        copy_in(r.lock_hi, new_hi);
        r.lock_lo = new_lo;
        r.lock_hi = new_hi;
        r.lock_flags |= flags & kLockDiscard;
        if (!(flags & kLockNoOverwrite)) r.lock_flags &= ~kLockNoOverwrite;
        r.lock_readonly = r.lock_readonly && (flags & kLockReadOnly);
        return r.mem[0];
    }

    // Unlock: only the locked range goes back to `host` (nothing for D3DLOCK_READONLY) and is
    // recorded as the range the GPU copy must take (GpuBufferFor).
    void UnlockBuffer(Res& r) {
        if (r.mem.empty() || !r.mem[0]) return;
        if (!r.lock_readonly && r.lock_hi > r.lock_lo) {
            auto& h = r.host[0];
            if (h.size() < r.size) h.resize(r.size);
            exec->ReadGuestBytes(r.mem[0] + r.lock_lo, h.data() + r.lock_lo, r.lock_hi - r.lock_lo);
            using U = MetalBackend::BufferUpdate;
            const U mode = (r.lock_flags & kLockDiscard) ? U::Discard : (r.lock_flags & kLockNoOverwrite) ? U::NoOverwrite : U::Preserve;
            if (r.dirty_lo == r.dirty_hi || r.dirty_gen != r.gen) {
                r.dirty_base = r.gen; // start of a new run of writes
                r.dirty_lo = r.lock_lo;
                r.dirty_hi = r.lock_hi;
                r.dirty_mode = mode;
            } else {
                // Several locks before the next draw: one upload of the union. DISCARD anywhere
                // allows renaming without copying; NOOVERWRITE keeps the earlier mode; a plain
                // lock needs the old contents kept unless an earlier DISCARD dropped them.
                r.dirty_lo = std::min(r.dirty_lo, r.lock_lo);
                r.dirty_hi = std::max(r.dirty_hi, r.lock_hi);
                if (mode == U::Discard) r.dirty_mode = U::Discard;
                else if (mode == U::Preserve && r.dirty_mode != U::Discard) r.dirty_mode = U::Preserve;
            }
            ++r.gen;
            r.dirty_gen = r.gen;
        }
        if (!r.kept_va && r.dbg_locks >= 3u && r.size <= kKeptStagingBudget - kept_staging) {
            r.kept_va = r.mem[0];
            kept_staging += r.size;
        }
        if (r.kept_va) {
            // A READONLY lock may leave scribbles in the block that never reach `host`.
            r.kept_gen = r.lock_readonly ? 0 : r.gen;
            r.kept_lo = r.lock_lo;
            r.kept_hi = r.lock_hi;
        } else {
            FreeMem(r.mem[0], std::max(1u, r.size));
        }
        r.mem[0] = 0;
        r.lock_lo = r.lock_hi = r.lock_flags = 0;
        r.lock_readonly = false;
    }

    static bool IsTexture(const Res& r) {
        return r.kind == Kind::Texture || r.kind == Kind::CubeTexture || r.kind == Kind::VolumeTexture;
    }
    static GpuTextureBox LevelBox(const Res& r, uint32_t level) {
        return {0, 0, 0, LevelDim(r.width, level), LevelDim(r.height, level), r.kind == Kind::VolumeTexture ? LevelDim(r.depth, level) : 1u};
    }
    static void AddTexBox(Res& r, uint32_t face, const GpuTextureBox& b) {
        if (face >= r.tex_boxes.size()) r.tex_boxes.resize(face + 1u);
        auto& list = r.tex_boxes[face];
        for (const GpuTextureBox& o : list) if (o.Covers(b)) return;
        list.push_back(b);
        if (list.size() <= 8u) return;
        GpuTextureBox all;
        for (const GpuTextureBox& o : list) all.Add(o);
        list.assign(1, all);
    }
    static void MarkWritten(Res& r, uint32_t sub) {
        if (sub >= r.tex_written.size()) r.tex_written.resize(sub + 1u, 0u);
        r.tex_written[sub] = 1;
    }
    // A box of level `level` in level 0 texels (DXVK D3D9DeviceEx::LockImage; a side on the
    // level's edge goes to level 0's edge, so odd sizes lose nothing).
    static GpuTextureBox ToLevel0(const Res& r, uint32_t level, const GpuTextureBox& b) {
        const GpuTextureBox lv = LevelBox(r, level), w = LevelBox(r, 0);
        return {b.x0 << level, b.y0 << level, b.z0 << level, b.x1 >= lv.x1 ? w.x1 : std::min(b.x1 << level, w.x1),
                b.y1 >= lv.y1 ? w.y1 : std::min(b.y1 << level, w.y1), b.z1 >= lv.z1 ? w.z1 : std::min(b.z1 << level, w.z1)};
    }
    // The other way (Wine wined3d_device_update_texture): rounded outwards, on block edges.
    static GpuTextureBox ToLevel(const Res& r, uint32_t level, const GpuTextureBox& b) {
        const GpuTextureBox lv = LevelBox(r, level);
        const uint32_t bd = GetFormatInfo(r.format).block_dim;
        auto lo = [&](uint32_t v, uint32_t n, uint32_t a) { return std::min(v >> level, n - 1u) / a * a; };
        auto hi = [&](uint32_t v, uint32_t n, uint32_t a) {
            const uint32_t c = std::max(1u, (v + (1u << level) - 1u) >> level);
            return std::min((c + a - 1u) / a * a, n);
        };
        return {lo(b.x0, lv.x1, bd), lo(b.y0, lv.y1, bd), lo(b.z0, lv.z1, 1u), hi(b.x1, lv.x1, bd), hi(b.y1, lv.y1, bd), hi(b.z1, lv.z1, 1u)};
    }
    // The GPU copy or the UpdateTexture destination has the whole region now.
    static void ClearTexDirty(Res& r) {
        for (auto& l : r.tex_boxes) l.clear();
        std::fill(r.tex_written.begin(), r.tex_written.end(), uint8_t{0});
        r.tex_gen = r.gen;
    }
    // LockRect / LockBox: `box` in texels of the level, null = all of it.
    void NoteTexLock(Res& r, uint32_t sub, const GpuTextureBox* box, uint32_t flags) {
        if (!IsTexture(r)) return;
        if (sub >= r.tex_locks.size()) r.tex_locks.resize(sub + 1u);
        Res::TexLock& k = r.tex_locks[sub];
        const GpuTextureBox whole = LevelBox(r, r.levels ? sub % r.levels : 0u);
        const bool first = k.box.Empty();
        // A rectangle outside the level locks, as in D3D9, and counts as all of it.
        k.box.Add(box && !box->Empty() && whole.Covers(*box) ? *box : whole);
        const bool ro = (flags & kLockReadOnly) != 0, nd = (flags & kLockNoDirtyUpdate) != 0;
        k.readonly = ro && (first || k.readonly);
        k.no_dirty = nd && (first || k.no_dirty);
    }
    // What an Unlock of a texture level changes for the GPU copy and for UpdateTexture (Wine
    // d3d9/tests/visual.c add_dirty_rect_test): READONLY and, outside D3DPOOL_DEFAULT,
    // NO_DIRTY_UPDATE keep the bytes without marking them.
    void NoteTexUnlock(Res& r, uint32_t sub) {
        Res::TexLock k;
        if (sub < r.tex_locks.size()) std::swap(k, r.tex_locks[sub]);
        const uint32_t level = r.levels ? sub % r.levels : 0u, face = r.levels ? sub / r.levels : 0u;
        if (k.box.Empty()) k.box = LevelBox(r, level);
        const bool known = r.tex_gen == r.gen, sysmem = r.pool >= 2u;
        const bool silent = k.readonly || (k.no_dirty && r.pool != 0u);
        if (silent && !sysmem) {
            r.tex_hidden = true;
            if (!k.readonly) MarkWritten(r, sub); // uploaded when a later dirty region covers it
            return;
        }
        ++r.gen; // a SYSTEMMEM texture drawn directly shows every write
        if (!known) return;
        r.tex_gen = r.gen;
        if (silent) return;
        AddTexBox(r, face, ToLevel0(r, level, k.box));
        MarkWritten(r, sub);
    }
    // AddDirtyRect / AddDirtyBox: `box` in level 0 texels, null = all. Nothing on D3DPOOL_DEFAULT.
    uint32_t AddDirty(Res& r, uint32_t face, const GpuTextureBox* box) {
        const GpuTextureBox whole = LevelBox(r, 0);
        if (face > (r.kind == Kind::CubeTexture ? 5u : 0u) || (box && (box->Empty() || !whole.Covers(*box)))) return kInvalidCall;
        if (r.pool == 0u) return kOk;
        const bool known = r.tex_gen == r.gen;
        if (r.pool == 1u) ++r.gen;
        if (!known) return kOk;
        r.tex_gen = r.gen;
        AddTexBox(r, face, box ? *box : whole);
        for (uint32_t l = 0; l < r.levels; ++l) MarkWritten(r, face * r.levels + l);
        return kOk;
    }

    // Unlock: keep the contents on the host and give the staging block back.
    void UnlockSub(Res& r, uint32_t sub) {
        if (sub >= r.mem.size() || !r.mem[sub]) return;
        const uint32_t bytes = SubresourceBytes(r, sub);
        auto& h = r.host[sub];
        h.resize(bytes);
        exec->ReadGuestBytes(r.mem[sub], h.data(), bytes);
        if (IsTexture(r)) NoteTexUnlock(r, sub);
        else ++r.gen;
        static int trace_unlocks = std::getenv("MACKY_TRACE_UNLOCK") ? std::atoi(std::getenv("MACKY_TRACE_UNLOCK")) : 0;
        if (trace_unlocks > 0 && r.kind == Kind::Texture) {
            --trace_unlocks;
            size_t nz = 0, alpha = 0;
            for (size_t i = 0; i < h.size(); ++i) nz += h[i] != 0;
            for (size_t i = 3; i < h.size(); i += 4) alpha += h[i] != 0;
            size_t first = h.size(), last = 0;
            for (size_t i = 0; i < h.size(); ++i) if (h[i]) { first = std::min(first, i); last = i; }
            if (first < h.size()) std::fprintf(stderr, "[unlock]   bytes %zu..%zu (row %zu col %zu .. row %zu col %zu) first px 0x%02x%02x%02x%02x\n", first, last,
                                               first / 1024, (first % 1024) / 4, last / 1024, (last % 1024) / 4, h[first | 3], h[(first & ~3u) + 2], h[(first & ~3u) + 1], h[first & ~3u]);
            std::fprintf(stderr, "[unlock] tex %ux%u fmt=%u sub=%u staging=0x%x nonzero=%zu alpha=%zu locks=%u\n", r.width, r.height, r.format, sub, r.mem[sub], nz, alpha, r.dbg_locks);
        }
        FreeMem(r.mem[sub], bytes);
        r.mem[sub] = 0;
    }
};

Handler Method(size_t nargs, Body body) {
    return [nargs, body](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        // stdcall arguments: one guest read of [esp, esp + 4n), then pop them (same as n Pop32).
        uint32_t a[16]{};
        if (nargs && !e.ReadGuestBytes(cpu.regs[4], a, nargs * 4u)) return false;
        cpu.regs[4] += static_cast<uint32_t>(nargs * 4u);
        cpu.regs[0] = body(e, a);
        return true;
    };
}

Handler Ret(size_t nargs, uint32_t value) {
    return Method(nargs, [value](X86HybridExecutor&, const uint32_t*) { return value; });
}

// ---- per-method error log and cost counters ---------------------------------------------------
// One record per COM method ("IDirect3DDevice9::slot85"), shared by every device.
struct MethodStats {
    std::string name;
    uint32_t logged_failures = 0;             // always on: the log limit is per method (N-02)
    uint64_t calls = 0, ns = 0, failures = 0; // MACKY_D3D9_STATS only
};

// MACKY_D3D9_STATS=N prints, every N Presents, calls / ms per frame of each method (see
// docs/medicion.md). Read when the vtables are built: off = the timing wrapper is not installed.
struct D3d9Stats {
    uint32_t every = 0; // 0 = off
    std::map<std::string, std::unique_ptr<MethodStats>> methods;
    uint64_t frames = 0, window_t0 = 0, draws = 0;
    uint64_t pv_vertices = 0, buf_lock_bytes = 0, buf_up_count = 0, buf_up_bytes = 0, tex_up_count = 0, tex_up_bytes = 0;

    static uint64_t Now() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
    MethodStats* Find(const std::string& name) {
        std::unique_ptr<MethodStats>& m = methods[name];
        if (!m) { m = std::make_unique<MethodStats>(); m->name = name; }
        return m.get();
    }
    void Frame(uint64_t frame_draws);
};

// Namespace scope, not a function static: reading `every` on a hot path is one load (no guard).
D3d9Stats g_d3d9_stats;

const char* MethodLabel(const std::string& name) { // the rest print their slot
    static const std::map<std::string, const char*> k = {
        {"IDirect3DDevice9::slot17", "Present"},           {"IDirect3DDevice9::slot30", "UpdateSurface"},
        {"IDirect3DDevice9::slot31", "UpdateTexture"},     {"IDirect3DDevice9::slot32", "GetRenderTargetData"},
        {"IDirect3DDevice9::slot34", "StretchRect"},       {"IDirect3DDevice9::slot37", "SetRenderTarget"},
        {"IDirect3DDevice9::slot57", "SetRenderState"},    {"IDirect3DDevice9::slot65", "SetTexture"},
        {"IDirect3DDevice9::slot67", "SetTextureStageState"}, {"IDirect3DDevice9::slot69", "SetSamplerState"},
        {"IDirect3DDevice9::slot81", "DrawPrimitive"},     {"IDirect3DDevice9::slot82", "DrawIndexedPrimitive"},
        {"IDirect3DDevice9::slot83", "DrawPrimitiveUP"},   {"IDirect3DDevice9::slot84", "DrawIndexedPrimitiveUP"},
        {"IDirect3DDevice9::slot85", "ProcessVertices"},   {"IDirect3DDevice9::slot94", "SetVertexShaderConstantF"},
        {"IDirect3DDevice9::slot109", "SetPixelShaderConstantF"},
        {"IDirect3DVertexBuffer9::slot11", "Lock"},        {"IDirect3DVertexBuffer9::slot12", "Unlock"},
        {"IDirect3DIndexBuffer9::slot11", "Lock"},         {"IDirect3DIndexBuffer9::slot12", "Unlock"},
        {"IDirect3DTexture9::slot19", "LockRect"},         {"IDirect3DTexture9::slot20", "UnlockRect"},
        {"IDirect3DSurface9::slot13", "LockRect"},         {"IDirect3DSurface9::slot14", "UnlockRect"},
    };
    const auto it = k.find(name);
    return it == k.end() ? "" : it->second;
}

void D3d9Stats::Frame(uint64_t frame_draws) {
    const uint64_t now = Now();
    if (!window_t0) { // first Present: the window starts here (device creation is not a frame)
        for (auto& [name, m] : methods) m->calls = m->ns = m->failures = 0;
        pv_vertices = buf_lock_bytes = buf_up_count = buf_up_bytes = tex_up_count = tex_up_bytes = 0;
        window_t0 = now;
        return;
    }
    draws += frame_draws; // DeviceState::draws starts again at every Present
    if (++frames < every) return;
    const double f = static_cast<double>(frames);
    std::vector<MethodStats*> top;
    uint64_t total = 0, total_calls = 0;
    for (auto& [name, m] : methods) {
        if (!m->calls) continue;
        total += m->ns;
        total_calls += m->calls;
        top.push_back(m.get());
    }
    std::sort(top.begin(), top.end(), [](const MethodStats* a, const MethodStats* b) { return a->ns > b->ns; });
    auto per = [f](uint64_t v, double unit) { return static_cast<double>(v) / unit / f; };
    std::fprintf(stderr,
                 "[x86 D3D9 stats] frames=%llu ms/frame=%.3f bridge_ms/frame=%.3f calls/frame=%.1f draws/frame=%.1f "
                 "pv_vertices/frame=%.1f buf_lock_kb/frame=%.1f buf_uploads/frame=%.1f buf_upload_kb/frame=%.1f "
                 "tex_uploads/frame=%.1f tex_upload_kb/frame=%.1f\n",
                 static_cast<unsigned long long>(frames), per(now - window_t0, 1e6), per(total, 1e6), per(total_calls, 1),
                 per(draws, 1), per(pv_vertices, 1), per(buf_lock_bytes, 1024), per(buf_up_count, 1), per(buf_up_bytes, 1024),
                 per(tex_up_count, 1), per(tex_up_bytes, 1024));
    for (size_t i = 0; i < top.size() && i < 16; ++i) {
        const MethodStats& m = *top[i];
        std::fprintf(stderr, "[x86 D3D9 stats]   %-31s %-24s calls/frame=%.1f ms/frame=%.4f us/call=%.3f failures=%llu\n", m.name.c_str(),
                     MethodLabel(m.name), per(m.calls, 1), per(m.ns, 1e6), static_cast<double>(m.ns) / 1e3 / static_cast<double>(m.calls),
                     static_cast<unsigned long long>(m.failures));
    }
    for (auto& [name, m] : methods) m->calls = m->ns = m->failures = 0;
    frames = draws = pv_vertices = buf_lock_bytes = buf_up_count = buf_up_bytes = tex_up_count = tex_up_bytes = 0;
    window_t0 = Now(); // the report itself is not a frame
}

constexpr uint32_t kLoggedFailuresPerMethod = 40;

uint32_t BuildTable(X86HybridExecutor& exec, const std::string& prefix, std::vector<Handler>& slots) {
    const uint32_t table = exec.GuestAlloc(static_cast<uint32_t>(slots.size() * 4u));
    if (!table) return 0;
    for (size_t i = 0; i < slots.size(); ++i) {
        // Unfilled slots stop the run with "<prefix>::slotN", so a missing method is named.
        Handler h = slots[i] ? slots[i] : Handler([](HybridCpuState&, X86HybridExecutor&) { return false; });
        const std::string name = prefix + "::slot" + std::to_string(i);
        // Log the first failing HRESULTs: a failure the game does not expect leaves it half-initialized.
        // The limit is per method: 38 failures of ProcessVertices used to eat a limit of 40 shared
        // by the whole of D3D9 and hid whatever failed afterwards.
        MethodStats* m = g_d3d9_stats.Find(name);
        Handler logged = [h, m](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            const bool ok = h(cpu, e);
            if (ok && (cpu.regs[0] & 0x80000000u) && m->logged_failures < kLoggedFailuresPerMethod) {
                const bool last = ++m->logged_failures == kLoggedFailuresPerMethod;
                std::printf("[x86 D3D9 bridge] %s -> hr=0x%08x%s\n", m->name.c_str(), cpu.regs[0],
                            last ? " (more failures of this method are not logged)" : "");
            }
            return ok;
        };
        if (g_d3d9_stats.every) {
            logged = [inner = logged, m](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
                const uint64_t t0 = D3d9Stats::Now();
                const bool ok = inner(cpu, e);
                m->ns += D3d9Stats::Now() - t0;
                ++m->calls;
                if (ok && (cpu.regs[0] & 0x80000000u)) ++m->failures;
                return ok;
            };
        }
        const uint32_t tramp = exec.RegisterSyntheticTrampoline(name, logged);
        exec.WriteGuestU32(table + static_cast<uint32_t>(i * 4u), tramp);
    }
    return table;
}

void WriteSurfaceDesc(X86HybridExecutor& e, uint32_t va, uint32_t fmt, uint32_t type, uint32_t usage, uint32_t pool,
                      uint32_t ms, uint32_t w, uint32_t h, uint32_t ms_quality = 0) {
    const uint32_t d[8] = {fmt, type, usage, pool, ms, ms_quality, w, h};
    e.WriteGuestBytes(va, d, sizeof(d));
}

// ---- IUnknown::QueryInterface ---------------------------------------------------------------
// GUID as it sits in guest memory (Data1 LE u32, Data2/Data3 LE u16, Data4 bytes): 16 raw bytes.
struct Iid {
    uint8_t bytes[16];
};

constexpr Iid MakeIid(uint32_t d1, uint16_t d2, uint16_t d3, uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint8_t e,
                      uint8_t f, uint8_t g, uint8_t h) {
    return Iid{{static_cast<uint8_t>(d1), static_cast<uint8_t>(d1 >> 8), static_cast<uint8_t>(d1 >> 16),
                static_cast<uint8_t>(d1 >> 24), static_cast<uint8_t>(d2), static_cast<uint8_t>(d2 >> 8),
                static_cast<uint8_t>(d3), static_cast<uint8_t>(d3 >> 8), a, b, c, d, e, f, g, h}};
}

// d3d9.h / unknwn.h IIDs. Sims2EP9 keeps IID_IDirect3DCubeTexture9 at 0x120614c and
// IID_IDirect3DTexture9 at 0x120615c (same bytes as below).
constexpr Iid kIidUnknown = MakeIid(0x00000000, 0x0000, 0x0000, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46);
constexpr Iid kIidDevice = MakeIid(0xD0223B96, 0xBF7A, 0x43FD, 0x92, 0xBD, 0xA4, 0x3B, 0x0D, 0x82, 0xB9, 0xEB);
constexpr Iid kIidResource = MakeIid(0x05EEC05D, 0x8F7D, 0x4362, 0xB9, 0x99, 0xD1, 0xBA, 0xF3, 0x57, 0xC7, 0x04);
constexpr Iid kIidBaseTexture = MakeIid(0x580CA87E, 0x1D3C, 0x4D54, 0x99, 0x1D, 0xB7, 0xD3, 0xE3, 0xC2, 0x98, 0xCE);
constexpr Iid kIidTexture = MakeIid(0x85C31227, 0x3DE5, 0x4F00, 0x9B, 0x3A, 0xF1, 0x1A, 0xC3, 0x8C, 0x18, 0xB5);
constexpr Iid kIidCubeTexture = MakeIid(0xFFF32F81, 0xD953, 0x473A, 0x92, 0x23, 0x93, 0xD6, 0x52, 0xAB, 0xA9, 0x3F);
constexpr Iid kIidVolumeTexture = MakeIid(0x2518526C, 0xE789, 0x4111, 0xA7, 0xB9, 0x47, 0xEF, 0x32, 0x8D, 0x13, 0xE6);
constexpr Iid kIidSurface = MakeIid(0x0CFBAF3A, 0x9FF6, 0x429A, 0x99, 0xB3, 0xA2, 0x79, 0x6A, 0xF8, 0xB8, 0x9B);
constexpr Iid kIidVolume = MakeIid(0x24F416E6, 0x1F67, 0x4AA7, 0xB8, 0x8E, 0xD3, 0x3F, 0x6F, 0x31, 0x28, 0xA1);
constexpr Iid kIidVertexBuffer = MakeIid(0xB64BB1B5, 0xFD70, 0x4DF6, 0xBF, 0x91, 0x19, 0xD0, 0xA1, 0x24, 0x55, 0xE3);
constexpr Iid kIidIndexBuffer = MakeIid(0x7C9DD65E, 0xD3F7, 0x4529, 0xAC, 0xEE, 0x78, 0x58, 0x30, 0xAC, 0xDE, 0x35);
constexpr Iid kIidStateBlock = MakeIid(0xB07C4FE5, 0x310D, 0x4BA8, 0xA2, 0x3C, 0x4F, 0x0F, 0x20, 0x6F, 0x21, 0x8B);
constexpr Iid kIidVertexDecl = MakeIid(0xDD13C59C, 0x36FA, 0x4098, 0xA8, 0xFB, 0xC7, 0xED, 0x39, 0xDC, 0x85, 0x46);
constexpr Iid kIidVertexShader = MakeIid(0xEFC5557E, 0x6265, 0x4613, 0x8A, 0x94, 0x43, 0x85, 0x78, 0x89, 0xEB, 0x36);
constexpr Iid kIidPixelShader = MakeIid(0x6D3BDBDC, 0x5B02, 0x4415, 0xB8, 0x52, 0xCE, 0x5E, 0x8B, 0xCC, 0xB2, 0x89);
constexpr Iid kIidQuery = MakeIid(0xD9771460, 0xA695, 0x4F26, 0xBB, 0xD3, 0x27, 0xB8, 0x40, 0xB5, 0x41, 0xCC);
constexpr Iid kIidSwapChain = MakeIid(0x794950F2, 0xADFC, 0x458A, 0x90, 0x5E, 0x10, 0xA1, 0x0B, 0x0B, 0x50, 0x3B);

// Whether an object of `kind` exposes `iid`, following the d3d9.h inheritance chain
// (IUnknown <- IDirect3DResource9 <- IDirect3DBaseTexture9 <- Texture / CubeTexture / VolumeTexture).
// IDirect3DVolume9 derives from IUnknown directly, not from IDirect3DResource9.
bool KindHasInterface(Kind kind, const Iid& iid) {
    auto is = [&iid](const Iid& x) { return std::memcmp(iid.bytes, x.bytes, sizeof(x.bytes)) == 0; };
    if (is(kIidUnknown)) return true;
    const bool resource = kind == Kind::Surface || kind == Kind::Texture || kind == Kind::CubeTexture ||
                          kind == Kind::VolumeTexture || kind == Kind::VertexBuffer || kind == Kind::IndexBuffer;
    const bool base_texture = kind == Kind::Texture || kind == Kind::CubeTexture || kind == Kind::VolumeTexture;
    if (resource && is(kIidResource)) return true;
    if (base_texture && is(kIidBaseTexture)) return true;
    switch (kind) {
        case Kind::Device: return is(kIidDevice);
        case Kind::Surface: return is(kIidSurface);
        case Kind::Texture: return is(kIidTexture);
        case Kind::CubeTexture: return is(kIidCubeTexture);
        case Kind::VolumeTexture: return is(kIidVolumeTexture);
        case Kind::Volume: return is(kIidVolume);
        case Kind::VertexBuffer: return is(kIidVertexBuffer);
        case Kind::IndexBuffer: return is(kIidIndexBuffer);
        case Kind::VertexDecl: return is(kIidVertexDecl);
        case Kind::VertexShader: return is(kIidVertexShader);
        case Kind::PixelShader: return is(kIidPixelShader);
        case Kind::Query: return is(kIidQuery);
        case Kind::StateBlock: return is(kIidStateBlock);
        case Kind::SwapChain: return is(kIidSwapChain);
    }
    return false;
}

// QueryInterface(this, riid, ppvObject) with COM semantics: on a match *ppv = this and one more
// reference (S_OK); otherwise *ppv = NULL and E_NOINTERFACE. Every bridge object is a single
// interface, so the returned pointer is always `this`.
// Sims2EP9 0x6beda2 / 0x6bed64: GetType() of a bound texture, then QI for IID_IDirect3DTexture9
// (0x120615c) or IID_IDirect3DCubeTexture9 (0x120614c), and the result goes straight into
// 0xecf730 / 0xed10f0, which dereference it without a NULL check (crash at 0xecf754 when QI
// answered E_NOINTERFACE).
uint32_t QueryInterfaceAs(Bridge& b, X86HybridExecutor& e, uint32_t self, Kind kind, uint32_t riid, uint32_t ppv) {
    constexpr uint32_t kPointer = 0x80004003u; // E_POINTER
    if (!ppv) return kPointer;
    Iid iid{};
    if (riid && e.ReadGuestBytes(riid, iid.bytes, sizeof(iid.bytes)) && KindHasInterface(kind, iid)) {
        e.WriteGuestU32(ppv, self);
        b.AddRef(self);
        return kOk;
    }
    e.WriteGuestU32(ppv, 0u);
    return kNoInterface;
}

// GetContainer(riid, ppContainer) of a surface or volume: QueryInterface of its parent texture
// (a level) or of the device (a stand-alone surface: CreateRenderTarget / CreateOffscreenPlainSurface /
// CreateDepthStencilSurface), or of the swap chain for the back buffer; the container gains one
// reference. A container that does not implement `riid` answers E_NOINTERFACE (Wine
// d3d9_surface_GetContainer returns the QueryInterface result of the container, surface.c:197-211;
// d3d9_volume_GetContainer, volume.c:106), NOT D3DERR_INVALIDCALL: Sims2EP9 probes surfaces with
// IID_IDirect3DTexture9 (0x120615c, GetContainer slot 11 between 0xdd4597 and 0xdd45dd in FUN_00dd42f7) and treats `< 0` as "not a
// texture level". INVALIDCALL is only for a NULL ppContainer (or an unknown object). Back buffer:
// Wine's container is the swap chain; the device is also accepted here (Windows answers it too).
uint32_t ContainerQuery(Bridge& b, X86HybridExecutor& e, uint32_t obj, uint32_t riid, uint32_t pp) {
    Res* r = b.Find(obj);
    if (!r || !pp) return kInvalidCall;
    uint32_t cont = b.dev.self;
    Kind kind = Kind::Device;
    if (r->container) {
        const Res* c = b.Find(r->container);
        if (!c) return kInvalidCall;
        cont = r->container;
        kind = c->kind;
    }
    if (QueryInterfaceAs(b, e, cont, kind, riid, pp) == kOk) return kOk;
    if (!r->container && obj == b.dev.backbuffer && b.dev.swapchain &&
        QueryInterfaceAs(b, e, b.dev.swapchain, Kind::SwapChain, riid, pp) == kOk)
        return kOk;
    e.WriteGuestU32(pp, 0u);
    return kNoInterface;
}

// IUnknown (slots 0..2) and GetDevice (slot 3).
void FillUnknownSlots(std::vector<Handler>& s, const std::shared_ptr<Bridge>& b) {
    s[0] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r) {
            if (a[2]) e.WriteGuestU32(a[2], 0u);
            return a[2] ? kNoInterface : 0x80004003u;
        }
        return QueryInterfaceAs(*b, e, a[0], r->kind, a[1], a[2]);
    });
    s[1] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { return b->AddRef(a[0]); });
    s[2] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { return b->Release(a[0]); });
    // GetDevice(ppDevice): "D3DERR_INVALIDCALL" when the out pointer is NULL; the device gains a reference.
    s[3] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) {
        if (!a[1]) return kInvalidCall;
        b->OutRef(a[1], b->dev.self);
        return kOk;
    });
}

// ---- SetPrivateData / GetPrivateData / FreePrivateData (RES-02) ------------------------------
// IDirect3DResource9::SetPrivateData / GetPrivateData / FreePrivateData (MSDN) and Wine
// d3d9_resource_get_private_data (referentes/wine/dlls/d3d9/d3d9_main.c): data is copied by value;
// GetPrivateData with pData NULL, or a buffer that is too small, writes the needed size to
// *pSizeOfData (too small: D3DERR_MOREDATA); an unknown GUID is D3DERR_NOTFOUND. D3DSPD_IUNKNOWN (1)
// stores an IUnknown pointer (SizeOfData must be sizeof(IUnknown*) = 4): one reference is taken
// while it is stored and GetPrivateData adds another. Deviation: the references are only counted for
// objects of this bridge (a guest object of the game cannot be AddRef'ed from a handler), and the
// stored pointer is never Release'd on a foreign object.
bool ReadGuid(X86HybridExecutor& e, uint32_t va, std::array<uint8_t, 16>& out) {
    return va && e.ReadGuestBytes(va, out.data(), out.size());
}

uint32_t PrivSet(Bridge& b, X86HybridExecutor& e, uint32_t obj, uint32_t guid_va, uint32_t data_va, uint32_t size,
                 uint32_t flags) {
    constexpr uint32_t kSpdIUnknown = 1u;
    Res* r = b.Find(obj);
    std::array<uint8_t, 16> guid{};
    if (!r || !ReadGuid(e, guid_va, guid) || !data_va || (flags & ~kSpdIUnknown)) return kInvalidCall;
    Res::PrivateData d;
    if (flags & kSpdIUnknown) {
        if (size != 4u || !e.ReadGuestU32(data_va, d.punk)) return kInvalidCall;
        d.iunknown = true;
        d.bytes.resize(4);
        std::memcpy(d.bytes.data(), &d.punk, 4);
        if (d.punk && b.Find(d.punk)) b.AddRef(d.punk);
    } else {
        d.bytes.resize(size);
        if (size && !e.ReadGuestBytes(data_va, d.bytes.data(), size)) return kInvalidCall;
    }
    r = b.Find(obj); // AddRef does not rehash, but keep the lookup honest
    uint32_t old_punk = 0;
    if (auto it = r->priv.find(guid); it != r->priv.end() && it->second.iunknown) old_punk = it->second.punk;
    r->priv[guid] = std::move(d);
    if (old_punk && b.Find(old_punk)) b.Release(old_punk);
    return kOk;
}

uint32_t PrivGet(Bridge& b, X86HybridExecutor& e, uint32_t obj, uint32_t guid_va, uint32_t data_va, uint32_t size_va) {
    Res* r = b.Find(obj);
    std::array<uint8_t, 16> guid{};
    uint32_t size_in = 0;
    if (!r || !ReadGuid(e, guid_va, guid) || !size_va || !e.ReadGuestU32(size_va, size_in)) return kInvalidCall;
    auto it = r->priv.find(guid);
    if (it == r->priv.end()) return kNotFound;
    const uint32_t need = static_cast<uint32_t>(it->second.bytes.size());
    e.WriteGuestU32(size_va, need);
    if (!data_va) return kOk;
    if (size_in < need) return 0x887600ABu; // D3DERR_MOREDATA
    if (need && !e.WriteGuestBytes(data_va, it->second.bytes.data(), need)) return kInvalidCall;
    if (it->second.iunknown && it->second.punk && b.Find(it->second.punk)) b.AddRef(it->second.punk);
    return kOk;
}

uint32_t PrivFree(Bridge& b, X86HybridExecutor& e, uint32_t obj, uint32_t guid_va) {
    Res* r = b.Find(obj);
    std::array<uint8_t, 16> guid{};
    if (!r || !ReadGuid(e, guid_va, guid)) return kInvalidCall;
    auto it = r->priv.find(guid);
    if (it == r->priv.end()) return kNotFound;
    const uint32_t punk = it->second.iunknown ? it->second.punk : 0u;
    r->priv.erase(it);
    if (punk && b.Find(punk)) b.Release(punk);
    return kOk;
}

void FillPrivateDataSlots(std::vector<Handler>& s, const std::shared_ptr<Bridge>& b) {
    s[4] = Method(5, [b](X86HybridExecutor& e, const uint32_t* a) { return PrivSet(*b, e, a[0], a[1], a[2], a[3], a[4]); });
    s[5] = Method(4, [b](X86HybridExecutor& e, const uint32_t* a) { return PrivGet(*b, e, a[0], a[1], a[2], a[3]); });
    s[6] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { return PrivFree(*b, e, a[0], a[1]); });
}

// IUnknown + IDirect3DResource9 (slots 0..10) shared by surfaces, textures and buffers.
void FillResourceSlots(std::vector<Handler>& s, const std::shared_ptr<Bridge>& b, uint32_t rtype) {
    FillUnknownSlots(s, b);
    FillPrivateDataSlots(s, b); // SetPrivateData / GetPrivateData / FreePrivateData
    // SetPriority / GetPriority: "This method returns 0 on non-managed resources" (D3DPOOL_MANAGED = 1),
    // IDirect3DResource9::SetPriority, MSDN. Priorities are only stored (there is no texture manager).
    s[7] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || r->pool != 1u) return 0u;
        const uint32_t old = r->priority;
        r->priority = a[1];
        return old;
    });
    s[8] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        return (r && r->pool == 1u) ? r->priority : 0u;
    });
    s[9] = Ret(1, kOk); // PreLoad (void)
    s[10] = Ret(1, rtype);
}

// IUnknown + GetDevice: vertex declarations, shaders, queries, state blocks, swap chains.
void FillSmallSlots(std::vector<Handler>& s, const std::shared_ptr<Bridge>& b) {
    FillUnknownSlots(s, b);
}

// A surface's pixels live in its container's subresource (texture level) or in the surface itself.
struct SubRef {
    Res* owner = nullptr;
    uint32_t sub = 0, width = 0, height = 0, format = 0, surface = 0;
};

SubRef SurfaceSub(Bridge& b, uint32_t surface);
std::vector<uint8_t>& SubHost(Bridge& b, const SubRef& s, bool write = true);
void SubCommit(Bridge& b, const SubRef& s);
void ResolveReadback(Bridge& b, Res& r, uint32_t sub);
softraster::Target& TargetFor(Bridge& b, uint32_t surface);

uint32_t LockRectAt(X86HybridExecutor& e, Bridge& b, Res& r, uint32_t sub, uint32_t locked_va, uint32_t rect_va, uint32_t flags) {
    if (!locked_va) return kInvalidCall;
    ResolveReadback(b, r, sub); // a GetRenderTargetData into it: the bytes arrive now
    static int trace_locks = std::getenv("MACKY_TRACE_UNLOCK") ? std::atoi(std::getenv("MACKY_TRACE_UNLOCK")) : 0;
    if (trace_locks > 0 && r.kind == Kind::Texture) {
        --trace_locks;
        int32_t rc[4] = {-1, -1, -1, -1};
        if (rect_va) e.ReadGuestBytes(rect_va, rc, 16);
        std::fprintf(stderr, "[lock] tex %ux%u sub=%u rect=%d,%d,%d,%d flags=0x%x ret=0x%08x\n", r.width, r.height, sub, rc[0], rc[1], rc[2], rc[3], flags, e.ImportReturnAddress());
    }
    const uint32_t level = r.levels ? sub % r.levels : 0;
    const uint32_t w = LevelDim(r.width, level), h = LevelDim(r.height, level);
    const SurfaceLayout l = Layout(r.format, w, h);
    const uint32_t mem = b.LockSub(r, sub, flags);
    if (!mem) return kOutOfVideoMemory;
    uint32_t off = 0;
    GpuTextureBox box;
    if (rect_va) {
        int32_t left = 0, top = 0;
        int32_t right = 0, bottom = 0;
        e.ReadGuestBytes(rect_va, &left, 4);
        e.ReadGuestBytes(rect_va + 4u, &top, 4);
        e.ReadGuestBytes(rect_va + 8u, &right, 4);
        e.ReadGuestBytes(rect_va + 12u, &bottom, 4);
        box = GpuTextureBox{static_cast<uint32_t>(left), static_cast<uint32_t>(top), 0u, static_cast<uint32_t>(right), static_cast<uint32_t>(bottom), 1u};
        const FormatInfo fi = GetFormatInfo(r.format);
        off = static_cast<uint32_t>(top / static_cast<int32_t>(fi.block_dim)) * l.pitch +
              static_cast<uint32_t>(left / static_cast<int32_t>(fi.block_dim)) * fi.block_bytes;
    }
    b.NoteTexLock(r, sub, rect_va ? &box : nullptr, flags);
    e.WriteGuestU32(locked_va, l.pitch);
    e.WriteGuestU32(locked_va + 4u, mem + off);
    return kOk;
}

// The surface that represents one subresource of a texture, created on first request.
uint32_t ChildSurface(Bridge& b, uint32_t tex_obj, uint32_t sub, Kind child_kind) {
    Res* t = b.Find(tex_obj);
    if (!t) return 0;
    if (sub >= t->children.size()) t->children.resize(sub + 1u, 0u);
    if (t->children[sub]) return t->children[sub];
    Res s;
    s.format = t->format; s.usage = t->usage; s.pool = t->pool;
    s.level = t->levels ? sub % t->levels : 0;
    s.face = t->levels ? sub / t->levels : 0;
    s.width = LevelDim(t->width, s.level);
    s.height = LevelDim(t->height, s.level);
    s.depth = LevelDim(t->depth, s.level);
    s.container = tex_obj;
    const uint32_t obj = b.NewObject(child_kind, s);
    t = b.Find(tex_obj); // NewObject may rehash
    if (t && obj) {
        t->children[sub] = obj;
        // The container owns the child, which starts with no references of its own: each
        // GetSurfaceLevel caller adds one (and one on the container, Bridge::AddRef).
        b.exec->WriteGuestU32(obj + 4u, 0u);
    }
    return obj;
}

// LockBox(level, pLockedVolume, pBox, Flags) of a volume texture (RES-05): pBox NULL locks the whole
// level; otherwise D3DBOX {Left, Top, Right, Bottom, Front, Back} must lie inside the level
// (Left < Right <= width, ...) or the call is D3DERR_INVALIDCALL (IDirect3DVolume9::LockBox, MSDN;
// Wine validates the box in wined3d_resource_map). pBits points at the box corner, RowPitch is one row
// of the level and SlicePitch one slice, as for a full lock.
uint32_t LockBoxAt(X86HybridExecutor& e, Bridge& b, Res& t, uint32_t level, uint32_t locked_va, uint32_t box_va, uint32_t flags) {
    if (!locked_va || level >= t.levels) return kInvalidCall;
    const uint32_t w = LevelDim(t.width, level), h = LevelDim(t.height, level), d = LevelDim(t.depth, level);
    const SurfaceLayout l = Layout(t.format, w, h);
    uint32_t off = 0;
    GpuTextureBox box;
    if (box_va) {
        uint32_t bx[6]{};
        if (!e.ReadGuestBytes(box_va, bx, sizeof(bx))) return kInvalidCall;
        if (bx[0] >= bx[2] || bx[2] > w || bx[1] >= bx[3] || bx[3] > h || bx[4] >= bx[5] || bx[5] > d) return kInvalidCall;
        const FormatInfo fi = GetFormatInfo(t.format);
        box = GpuTextureBox{bx[0], bx[1], bx[4], bx[2], bx[3], bx[5]};
        off = bx[4] * l.bytes + (bx[1] / fi.block_dim) * l.pitch + (bx[0] / fi.block_dim) * fi.block_bytes;
    }
    const uint32_t mem = b.LockSub(t, level, flags);
    if (!mem) return kOutOfVideoMemory;
    b.NoteTexLock(t, level, box_va ? &box : nullptr, flags);
    e.WriteGuestU32(locked_va, l.pitch);
    e.WriteGuestU32(locked_va + 4u, l.bytes);
    e.WriteGuestU32(locked_va + 8u, mem + off);
    return kOk;
}

void BuildSurfaceVtable(const std::shared_ptr<Bridge>& b) {
    std::vector<Handler> s(17);
    FillResourceSlots(s, b, kRtSurface);
    // 11: GetContainer(riid, ppContainer)
    s[11] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { return ContainerQuery(*b, e, a[0], a[1], a[2]); });
    // 12: GetDesc(pDesc)
    s[12] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[1]) return kInvalidCall;
        WriteSurfaceDesc(e, a[1], r->format, kRtSurface, r->usage, r->pool, r->multisample, r->width, r->height, r->multisample_quality);
        return kOk;
    });
    // 13: LockRect(pLockedRect, pRect, Flags)
    s[13] = Method(4, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r) return kInvalidCall;
        // Render target: the lock sees the rendered pixels. A GPU target may have no CPU mirror yet
        // (GPU copies and GetRenderTargetData no longer create one).
        if (b->targets.count(a[0]) || b->gpu_targets.count(a[0])) SubHost(*b, SurfaceSub(*b, a[0]));
        if (r->container) {
            Res* t = b->Find(r->container);
            if (!t) return kInvalidCall;
            return LockRectAt(e, *b, *t, r->face * t->levels + r->level, a[1], a[2], a[3]);
        }
        return LockRectAt(e, *b, *r, 0, a[1], a[2], a[3]);
    });
    s[14] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { // UnlockRect
        Res* r = b->Find(a[0]);
        if (!r) return kInvalidCall;
        if (r->container) {
            Res* t = b->Find(r->container);
            if (t) b->UnlockSub(*t, r->face * t->levels + r->level);
        } else {
            b->UnlockSub(*r, 0);
        }
        if (b->targets.count(a[0]) || b->gpu_targets.count(a[0])) { // render target: later draws start from what the game wrote
            TargetFor(*b, a[0]); // the CPU mirror SubCommit hands the bytes to the GPU through
            const SubRef sr = SurfaceSub(*b, a[0]);
            if (sr.owner && sr.sub < sr.owner->host.size()) SubCommit(*b, sr);
        }
        return kOk;
    });
    s[15] = Ret(2, kInvalidCall); // GetDC(phdc)
    s[16] = Ret(2, kOk);         // ReleaseDC(hdc)
    b->vtables[Kind::Surface] = BuildTable(*b->exec, "IDirect3DSurface9", s);
}

void BuildVolumeVtable(const std::shared_ptr<Bridge>& b) {
    // IDirect3DVolume9: 0..2 IUnknown, 3 GetDevice, 4 SetPrivateData, 5 GetPrivateData, 6 FreePrivateData,
    // 7 GetContainer, 8 GetDesc, 9 LockBox, 10 UnlockBox (no priority/preload/type).
    std::vector<Handler> s(11);
    FillUnknownSlots(s, b);
    FillPrivateDataSlots(s, b);
    s[7] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // GetContainer(riid, ppContainer)
        Res* r = b->Find(a[0]);
        if (!r || !a[2]) return kInvalidCall;
        return ContainerQuery(*b, e, a[0], a[1], a[2]);
    });
    s[8] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[1]) return kInvalidCall;
        const uint32_t d[7] = {r->format, kRtVolume, r->usage, r->pool, r->width, r->height, r->depth};
        e.WriteGuestBytes(a[1], d, sizeof(d));
        return kOk;
    });
    s[9] = Method(4, [b](X86HybridExecutor& e, const uint32_t* a) { // LockBox(pLockedVolume, pBox, Flags)
        Res* r = b->Find(a[0]);
        Res* t = r ? b->Find(r->container) : nullptr;
        if (!r || !t) return kInvalidCall;
        return LockBoxAt(e, *b, *t, r->level, a[1], a[2], a[3]);
    });
    s[10] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { // UnlockBox
        Res* r = b->Find(a[0]);
        Res* t = r ? b->Find(r->container) : nullptr;
        if (t) b->UnlockSub(*t, r->level);
        return kOk;
    });
    b->vtables[Kind::Volume] = BuildTable(*b->exec, "IDirect3DVolume9", s);
}

// IDirect3DBaseTexture9 (slots 11..16).
void FillBaseTextureSlots(std::vector<Handler>& s, const std::shared_ptr<Bridge>& b) {
    // SetLOD / GetLOD: the most detailed level of a MANAGED texture, clamped to levels - 1; "returns 0 on
    // nonmanaged textures" (IDirect3DBaseTexture9::SetLOD, MSDN). Returns the previous value.
    s[11] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || r->pool != 1u) return 0u;
        const uint32_t old = r->lod;
        r->lod = std::min(a[1], r->levels ? r->levels - 1u : 0u);
        return old;
    });
    s[12] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        return (r && r->pool == 1u) ? r->lod : 0u;
    });
    s[13] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { Res* r = b->Find(a[0]); return r ? r->levels : 0u; });
    // SetAutoGenFilterType / GetAutoGenFilterType: D3DTEXF_NONE is rejected (D3DERR_INVALIDCALL, as Wine
    // d3d9_texture_2d_SetAutoGenFilterType does); the value round-trips but the generated mips always
    // use the backend's fixed filter (RES-03: documented deviation).
    s[14] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || a[1] == 0u) return kInvalidCall;
        r->autogen_filter = a[1];
        return kOk;
    });
    s[15] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { Res* r = b->Find(a[0]); return r ? r->autogen_filter : 2u; });
    // GenerateMipSubLevels (void): mips of AUTOGENMIPMAP textures follow the base level on every upload;
    // for a texture without that usage the call has no documented effect here, so it is left a no-op.
    s[16] = Ret(1, kOk);
}

void BuildTextureVtable(const std::shared_ptr<Bridge>& b) {
    std::vector<Handler> s(22);
    FillResourceSlots(s, b, kRtTexture);
    FillBaseTextureSlots(s, b);
    // 17: GetLevelDesc(Level, pDesc)
    s[17] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[2] || a[1] >= r->levels) return kInvalidCall;
        WriteSurfaceDesc(e, a[2], r->format, kRtSurface, r->usage, r->pool, 0, LevelDim(r->width, a[1]), LevelDim(r->height, a[1]));
        return kOk;
    });
    // 18: GetSurfaceLevel(Level, ppSurfaceLevel)
    s[18] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[2] || a[1] >= r->levels) return kInvalidCall;
        b->OutRef(a[2], ChildSurface(*b, a[0], a[1], Kind::Surface));
        return kOk;
    });
    // 19: LockRect(Level, pLockedRect, pRect, Flags)
    s[19] = Method(5, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || a[1] >= r->levels) return kInvalidCall;
        return LockRectAt(e, *b, *r, a[1], a[2], a[3], a[4]);
    });
    s[20] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { // UnlockRect(Level)
        if (Res* r = b->Find(a[0])) b->UnlockSub(*r, a[1]);
        return kOk;
    });
    s[21] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { // AddDirtyRect(pDirtyRect)
        Res* r = b->Find(a[0]);
        if (!r) return kInvalidCall;
        uint32_t rc[4]{};
        if (a[1] && !e.ReadGuestBytes(a[1], rc, sizeof(rc))) return kInvalidCall;
        const GpuTextureBox box{rc[0], rc[1], 0u, rc[2], rc[3], 1u};
        return b->AddDirty(*r, 0u, a[1] ? &box : nullptr);
    });
    b->vtables[Kind::Texture] = BuildTable(*b->exec, "IDirect3DTexture9", s);
}

void BuildCubeTextureVtable(const std::shared_ptr<Bridge>& b) {
    std::vector<Handler> s(22);
    FillResourceSlots(s, b, kRtCubeTexture);
    FillBaseTextureSlots(s, b);
    s[17] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[2] || a[1] >= r->levels) return kInvalidCall;
        WriteSurfaceDesc(e, a[2], r->format, kRtSurface, r->usage, r->pool, 0, LevelDim(r->width, a[1]), LevelDim(r->width, a[1]));
        return kOk;
    });
    // 18: GetCubeMapSurface(FaceType, Level, ppCubeMapSurface)
    s[18] = Method(4, [b](X86HybridExecutor&, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[3] || a[1] > 5 || a[2] >= r->levels) return kInvalidCall;
        b->OutRef(a[3], ChildSurface(*b, a[0], a[1] * r->levels + a[2], Kind::Surface));
        return kOk;
    });
    // 19: LockRect(FaceType, Level, pLockedRect, pRect, Flags)
    s[19] = Method(6, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || a[1] > 5 || a[2] >= r->levels) return kInvalidCall;
        return LockRectAt(e, *b, *r, a[1] * r->levels + a[2], a[3], a[4], a[5]);
    });
    s[20] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { // UnlockRect(FaceType, Level)
        if (Res* r = b->Find(a[0])) b->UnlockSub(*r, a[1] * r->levels + a[2]);
        return kOk;
    });
    s[21] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // AddDirtyRect(FaceType, pDirtyRect)
        Res* r = b->Find(a[0]);
        if (!r) return kInvalidCall;
        uint32_t rc[4]{};
        if (a[2] && !e.ReadGuestBytes(a[2], rc, sizeof(rc))) return kInvalidCall;
        const GpuTextureBox box{rc[0], rc[1], 0u, rc[2], rc[3], 1u};
        return b->AddDirty(*r, a[1], a[2] ? &box : nullptr);
    });
    b->vtables[Kind::CubeTexture] = BuildTable(*b->exec, "IDirect3DCubeTexture9", s);
}

void BuildVolumeTextureVtable(const std::shared_ptr<Bridge>& b) {
    std::vector<Handler> s(22);
    FillResourceSlots(s, b, kRtVolumeTexture);
    FillBaseTextureSlots(s, b);
    s[17] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[2] || a[1] >= r->levels) return kInvalidCall;
        const uint32_t d[7] = {r->format, kRtVolume, r->usage, r->pool,
                               LevelDim(r->width, a[1]), LevelDim(r->height, a[1]), LevelDim(r->depth, a[1])};
        e.WriteGuestBytes(a[2], d, sizeof(d));
        return kOk;
    });
    s[18] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[2] || a[1] >= r->levels) return kInvalidCall;
        b->OutRef(a[2], ChildSurface(*b, a[0], a[1], Kind::Volume));
        return kOk;
    });
    // 19: LockBox(Level, pLockedVolume, pBox, Flags)
    s[19] = Method(5, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r) return kInvalidCall;
        return LockBoxAt(e, *b, *r, a[1], a[2], a[3], a[4]);
    });
    s[20] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { // UnlockBox(Level)
        if (Res* r = b->Find(a[0])) b->UnlockSub(*r, a[1]);
        return kOk;
    });
    s[21] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { // AddDirtyBox(pDirtyBox)
        Res* r = b->Find(a[0]);
        if (!r) return kInvalidCall;
        uint32_t bx[6]{};
        if (a[1] && !e.ReadGuestBytes(a[1], bx, sizeof(bx))) return kInvalidCall;
        const GpuTextureBox box{bx[0], bx[1], bx[4], bx[2], bx[3], bx[5]};
        return b->AddDirty(*r, 0u, a[1] ? &box : nullptr);
    });
    b->vtables[Kind::VolumeTexture] = BuildTable(*b->exec, "IDirect3DVolumeTexture9", s);
}

void BuildBufferVtable(const std::shared_ptr<Bridge>& b, Kind kind) {
    const bool vb = (kind == Kind::VertexBuffer);
    std::vector<Handler> s(14);
    FillResourceSlots(s, b, vb ? kRtVertexBuffer : kRtIndexBuffer);
    // 11: Lock(OffsetToLock, SizeToLock, ppbData, Flags)
    s[11] = Method(5, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[3] || a[1] > r->size) return kInvalidCall;
        const uint32_t mem = b->LockBuffer(*r, a[1], a[2], a[4]);
        if (!mem) return kOutOfVideoMemory;
        if (g_d3d9_stats.every) g_d3d9_stats.buf_lock_bytes += a[2] ? std::min(a[2], r->size - a[1]) : r->size - a[1];
        e.WriteGuestU32(a[3], mem + a[1]);
        return kOk;
    });
    s[12] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { // Unlock
        if (Res* r = b->Find(a[0])) b->UnlockBuffer(*r);
        return kOk;
    });
    // 13: GetDesc(pDesc)
    s[13] = Method(2, [b, vb](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[1]) return kInvalidCall;
        if (vb) {
            const uint32_t d[6] = {kFmtVertexData, kRtVertexBuffer, r->usage, r->pool, r->size, r->fvf};
            e.WriteGuestBytes(a[1], d, sizeof(d));
        } else {
            const uint32_t d[5] = {r->format, kRtIndexBuffer, r->usage, r->pool, r->size};
            e.WriteGuestBytes(a[1], d, sizeof(d));
        }
        return kOk;
    });
    b->vtables[kind] = BuildTable(*b->exec, vb ? "IDirect3DVertexBuffer9" : "IDirect3DIndexBuffer9", s);
}

void BuildBlobVtable(const std::shared_ptr<Bridge>& b, Kind kind, const char* name) {
    std::vector<Handler> s(5);
    FillSmallSlots(s, b);
    // 4: GetDeclaration(pElement, pNumElements) / GetFunction(pData, pSizeOfData)
    s[4] = Method(3, [b, kind](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[2]) return kInvalidCall;
        const uint32_t unit = (kind == Kind::VertexDecl) ? 8u : 1u;
        const uint32_t count = static_cast<uint32_t>(r->blob.size()) / unit;
        if (a[1]) e.WriteGuestBytes(a[1], r->blob.data(), r->blob.size());
        e.WriteGuestU32(a[2], count);
        return kOk;
    });
    b->vtables[kind] = BuildTable(*b->exec, name, s);
}

uint32_t QueryDataSize(uint32_t type) {
    switch (type) {
        case 10: return 8; // D3DQUERYTYPE_TIMESTAMP
        case 12: return 8; // TIMESTAMPFREQ
        case 4: return 16; // VCACHE: D3DDEVINFO_VCACHE (Pattern, OptMethod, CacheSize, MagicNumber)
        default: return 4; // EVENT (8), OCCLUSION (9), TIMESTAMPDISJOINT (11)...
    }
}

// Backend query of an EVENT (8) / OCCLUSION (9) query object, created on its first Issue.
// 0 = no Metal backend (reference rasterizer device) or another type: answered as before.
uint64_t GpuQueryFor(Bridge& b, uint32_t obj, const Res& r, bool create) {
    if (!b.gpu || (r.query_type != 8 && r.query_type != 9)) return 0;
    auto it = b.gpu_queries.find(obj);
    if (it != b.gpu_queries.end()) return it->second;
    if (!create) return 0;
    const uint64_t h = b.gpu->CreateQuery(r.query_type == 9 ? GpuQueryType::Occlusion : GpuQueryType::Event);
    if (h) b.gpu_queries.emplace(obj, h);
    return h;
}

void BuildQueryVtable(const std::shared_ptr<Bridge>& b) {
    std::vector<Handler> s(8);
    FillSmallSlots(s, b);
    s[4] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { Res* r = b->Find(a[0]); return r ? r->query_type : 0u; });
    s[5] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { Res* r = b->Find(a[0]); return r ? QueryDataSize(r->query_type) : 0u; });
    // 6: Issue(dwIssueFlags): D3DISSUE_BEGIN (2) starts counting an occlusion query, D3DISSUE_END
    // (1) stops it / marks an event. On Metal both are real (MetalBackend queries); draws that
    // fall back to the reference rasterizer are not counted (open).
    s[6] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r) return kInvalidCall;
        const uint64_t h = GpuQueryFor(*b, a[0], *r, true);
        if (!h) return kOk;
        if ((a[1] & 2u) && r->query_type == 9) b->gpu->BeginQuery(h);
        if (a[1] & 1u) b->gpu->EndQuery(h);
        return kOk;
    });
    // 7: GetData(pData, dwSize, dwGetDataFlags). EVENT / OCCLUSION on Metal: S_FALSE until the
    // GPU finished the work before Issue(END), then TRUE / the visible sample count. Other types
    // (and the reference rasterizer device) are always ready.
    s[7] = Method(4, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r) return kInvalidCall;
        if (const uint64_t h = GpuQueryFor(*b, a[0], *r, false)) {
            uint64_t v = 0;
            if (!b->gpu->GetQueryResult(h, &v)) return 1u; // S_FALSE
            if (a[1] && a[2] >= 4) {
                const uint32_t out = r->query_type == 8 ? 1u : static_cast<uint32_t>(std::min<uint64_t>(v, 0xFFFFFFFFu));
                std::vector<uint8_t> bytes(a[2], 0);
                std::memcpy(bytes.data(), &out, 4);
                e.WriteGuestBytes(a[1], bytes.data(), bytes.size());
            }
            return kOk;
        }
        if (a[1] && a[2]) {
            std::vector<uint8_t> out(a[2], 0);
            if (r->query_type == 8 && a[2] >= 4) out[0] = 1;                  // EVENT: TRUE
            if (r->query_type == 9 && a[2] >= 4) { uint32_t px = 1000; std::memcpy(out.data(), &px, 4); } // OCCLUSION
            if (r->query_type == 4) {
                // D3DDEVINFO_VCACHE: what DXVK answers on any adapter: Pattern 'CACH', OptMethod 1
                // (vertex cache), CacheSize 16, MagicNumber 7 (d3d9_query.cpp, D3D9Query::GetData).
                // D3DX OptimizeMesh asks for it.
                const uint32_t vc[4] = {0x48434143u, 1u, 16u, 7u};
                std::memcpy(out.data(), vc, std::min<size_t>(out.size(), sizeof(vc)));
            }
            if (r->query_type == 12 && a[2] >= 8) { uint64_t f = 1000000000ull; std::memcpy(out.data(), &f, 8); }
            if (r->query_type == 10 && a[2] >= 8) { uint64_t t = b->dev.frames * 16666667ull; std::memcpy(out.data(), &t, 8); }
            e.WriteGuestBytes(a[1], out.data(), out.size());
        }
        return kOk;
    });
    b->vtables[Kind::Query] = BuildTable(*b->exec, "IDirect3DQuery9", s);
}

uint32_t StateBlockCapture(Bridge& b, uint32_t obj);
uint32_t StateBlockApply(Bridge& b, uint32_t obj);

void BuildStateBlockVtable(const std::shared_ptr<Bridge>& b) {
    std::vector<Handler> s(6);
    FillSmallSlots(s, b);
    s[4] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { return StateBlockCapture(*b, a[0]); });
    s[5] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { return StateBlockApply(*b, a[0]); });
    b->vtables[Kind::StateBlock] = BuildTable(*b->exec, "IDirect3DStateBlock9", s);
}

softraster::Target& TargetFor(Bridge& b, uint32_t surface);
void SyncToCpu(Bridge& b, uint32_t surface, bool need_depth = true);
Bridge::GpuTarget* SyncToGpu(Bridge& b, uint32_t surface);

// Dev console counters, at most once per second from the presenting thread (never per draw); off
// costs one relaxed load. Same names as the DXGI presenter (DxgiSwapChain::Present).
// gpu.mem.budget_mib / dedicated_mib are what D3D9 tells the game, not DXGI's figures: the whole
// reported VRAM (kVramBudget, 2047 MB: the same number GetAvailableTextureMem counts down from,
// GetAvailableTextureMem = budget - vram_used), where DXGI derives them from the Mac's working
// set and RAM. used_mib is the real MTLDevice.currentAllocatedSize, as in DXGI. Pipeline numbers
// come from the D3D9 Metal backend's own counters: cache.hits/misses = pipelines created from /
// not found in the binary archive (the DXGI meaning), msl.refusals = translations skipped
// because an earlier run remembered a refusal, compile.inflight = off-thread compiles running.
void PublishGpuCounters(Bridge& b) {
    if (!macky::devconsole::CountersDue(b.counters_last)) return;
    macky::devconsole::PublishGpuMemory(macky::dxgi::MetalCurrentAllocatedSize(), Bridge::kVramBudget, Bridge::kVramBudget);
    macky::devconsole::PublishTimeCounters();   // file.*, pipeline.compile.*, upload.texture.* (accumulated ms)
    if (!b.gpu) return;
    const macky::GpuShaderCacheStats c = b.gpu->ShaderCacheStats();
    macky::devconsole::PublishCounter("pipeline.cache.hits", static_cast<double>(c.pipeline_hits));
    macky::devconsole::PublishCounter("pipeline.cache.misses", static_cast<double>(c.pipeline_misses));
    macky::devconsole::PublishCounter("pipeline.compile.inflight", static_cast<double>(b.gpu->PsoCompilesInFlight()));
    macky::devconsole::PublishCounter("pipeline.msl.refusals", static_cast<double>(c.msl_negative_hits));
}

// P0.5: one compact stderr line for a frame that had fallbacks or dropped draws, then the
// counters restart. To keep a 60 Hz log readable it prints the first 16 such frames, any frame
// whose set of reasons changed, and every 300th frame; the counts always cover this frame only.
void ReportFallbacks(Bridge& b) {
    uint32_t mask = 0;
    for (size_t i = 0; i < b.fallback_counts.size(); ++i) if (b.fallback_counts[i]) mask |= 1u << i;
    if (mask == 0 && b.dropped_draws == 0) return;
    if (b.fallback_frames_logged < 16 || mask != b.last_fallback_mask || (b.dev.frames % 300) == 0) {
        ++b.fallback_frames_logged;
        char line[320];
        int n = std::snprintf(line, sizeof(line), "[x86 D3D9 fallbacks] frame %llu:", static_cast<unsigned long long>(b.dev.frames));
        for (size_t i = 0; i < b.fallback_counts.size() && n > 0 && static_cast<size_t>(n) < sizeof(line); ++i)
            if (b.fallback_counts[i]) n += std::snprintf(line + n, sizeof(line) - n, " %s=%u", kFallbackNames[i], b.fallback_counts[i]);
        if (n > 0 && static_cast<size_t>(n) < sizeof(line)) std::snprintf(line + n, sizeof(line) - n, " dropped=%u", b.dropped_draws);
        std::fprintf(stderr, "%s\n", line);
    }
    b.last_fallback_mask = mask;
    b.fallback_counts.fill(0u);
    b.dropped_draws = 0;
}

// Direct presentation: with the window's CAMetalLayer attached (X86HybridExecutor::
// SetPresentMetalLayer) the back buffer goes to the screen on the GPU, after the frame's draws,
// with no ReadRenderTarget and no wait. A back buffer the reference rasterizer drew (fallback or
// dump frame) is uploaded first. Headless (no layer): nothing here; only captures see the frame.
bool PresentToLayer(Bridge& b) {
    if (!b.gpu || !b.dev.backbuffer) return false;
    void* layer = b.exec->PresentMetalLayer();
    if (layer != b.present_layer) {
        b.gpu->SetPresentLayer(layer);
        b.present_layer = layer;
    }
    if (!layer || !b.gpu->HasPresentLayer()) return false;
    // PresentationInterval (pp[13]) on the real display: IMMEDIATE turns vsync off, ONE /
    // DEFAULT one refresh, TWO / THREE / FOUR (2, 4, 8) that many. The virtual vsync of
    // PresentFrame paces the guest clock; this paces the screen.
    const uint32_t interval = b.dev.init.pp[13];
    b.gpu->SetPresentInterval(interval == 0x80000000u ? 0u : interval == 2u ? 2u : interval == 4u ? 3u : interval == 8u ? 4u : 1u);
    int32_t src[4];
    if (b.exec->PresentSourceRect(src)) b.gpu->SetPresentSourceRect(src[0], src[1], src[2], src[3]);
    else b.gpu->ClearPresentSourceRect();
    Bridge::GpuTarget* g = SyncToGpu(b, b.dev.backbuffer);
    return g && b.gpu->PresentRenderTargetToLayer(g->handle);
}

// ---- D3DPRESENT_PARAMETERS (PRES-01) and swap chains (PRES-03) ---------------------------------
//
// Layout (d3d9types.h, 32-bit): pp[0] BackBufferWidth, [1] Height, [2] BackBufferFormat,
// [3] BackBufferCount, [4] MultiSampleType, [5] MultiSampleQuality, [6] SwapEffect,
// [7] hDeviceWindow, [8] Windowed, [9] EnableAutoDepthStencil, [10] AutoDepthStencilFormat,
// [11] Flags, [12] FullScreen_RefreshRateInHz, [13] PresentationInterval.
constexpr uint32_t kSwapDiscard = 1u, kSwapFlip = 2u, kSwapCopy = 3u;                  // D3DSWAPEFFECT_*
constexpr uint32_t kIntervalImmediate = 0x80000000u;                                    // D3DPRESENT_INTERVAL_IMMEDIATE
constexpr uint32_t kCreateSoftwareVp = 0x20u;                                           // D3DCREATE_SOFTWARE_VERTEXPROCESSING
constexpr uint32_t kCreateMixedVp = 0x80u;                                              // D3DCREATE_MIXED_VERTEXPROCESSING

// Vertex shader float constant registers of a device. Software vertex processing has 8192
// (DXVK d3d9_caps.h MaxFloatConstantsSoftware, d3d9_device.cpp DetermineConstantLayouts: the
// whole layout on a device that CanSWVP, i.e. created MIXED or SOFTWARE_VERTEXPROCESSING);
// hardware vertex processing 256 (MaxFloatConstantsVS). Sims2EP9.exe reads the caps once with
// SetSoftwareVertexProcessing(TRUE) and once with FALSE (0x6b2b21..0x6b2bd1, MIXED device),
// clamps MaxVertexShaderConst to 1024 (0x6b0b40, DAT_01208d40 = 0x400) and validates every
// "preprocess vertex program" (the ProcessVertices skinning of the family portraits) against
// the software count (0xf38750, "too many float vertex program constants bound").
uint32_t VsConstFRegs(uint32_t behavior_flags) {
    return (behavior_flags & (kCreateSoftwareVp | kCreateMixedVp)) ? 8192u : 256u;
}

// What wined3d_swapchain_desc_from_d3d9 (Wine dlls/d3d9/device.c:303-340) rejects with
// D3DERR_INVALIDCALL, which is what native d3d9 does too (Wine dlls/d3d9/tests/device.c, the
// table at 12370-12395): SwapEffect outside DISCARD..COPY (OVERLAY and FLIPEX are D3D9Ex), more
// than 3 back buffers, more than 1 with SwapEffect COPY, and a PresentationInterval that is not
// DEFAULT, ONE, TWO, THREE, FOUR or IMMEDIATE.
bool PresentParamsValid(const uint32_t* pp) {
    if (pp[6] < kSwapDiscard || pp[6] > kSwapCopy) return false;
    if (pp[3] > 3u || (pp[6] == kSwapCopy && pp[3] > 1u)) return false;
    switch (pp[13]) {
        case 0u: case 1u: case 2u: case 4u: case 8u: case kIntervalImmediate: return true;
        default: return false;
    }
}

// The defaults d3d9 writes back into the caller's struct (Wine tests/device.c:1366-1385): a
// BackBufferCount of 0 becomes 1, an unset hDeviceWindow becomes the focus window. `cur` holds
// the values of the chain being replaced (Reset) or the implicit chain's (an additional chain),
// used for the desktop format and, when the window is not one of ours, its client size (the windows
// of the guest go through FillWindowedBackBufferSize first).
void NormalizePresentParams(uint32_t* pp, uint32_t focus_hwnd, const uint32_t* cur) {
    if (pp[3] == 0) pp[3] = 1u;
    if (pp[7] == 0) pp[7] = focus_hwnd;
    if (cur) {
        if (pp[0] == 0) pp[0] = cur[0];
        if (pp[1] == 0) pp[1] = cur[1];
    }
    if (pp[2] == 0) pp[2] = (cur && cur[2]) ? cur[2] : kFmtX8R8G8B8;
}

void LogPresentParams(const char* tag, const uint32_t* pp, uint32_t behavior_flags) {
    std::printf("[x86 D3D9 %s] pp: %ux%u fmt=%u bbcount=%u ms=%u/%u swap=%u hwnd=0x%08x windowed=%u autods=%u dsfmt=%u flags=0x%x hz=%u interval=0x%x behavior=0x%x\n",
                tag, pp[0], pp[1], pp[2], pp[3], pp[4], pp[5], pp[6], pp[7], pp[8], pp[9], pp[10], pp[11], pp[12], pp[13],
                behavior_flags);
}

// Swaps the entries of two keys of a map (missing = absent on that side).
template <class M>
void SwapMapEntries(M& m, uint32_t a, uint32_t c) {
    auto ia = m.find(a), ic = m.find(c);
    if (ia == m.end() && ic == m.end()) return;
    if (ia != m.end() && ic != m.end()) { std::swap(ia->second, ic->second); return; }
    const bool from_a = ia != m.end();
    auto node = from_a ? m.extract(ia) : m.extract(ic);
    node.key() = from_a ? c : a;
    m.insert(std::move(node));
}

// Present with BackBufferCount > 1: buffer i-1 takes buffer i's contents and the last one takes
// the old buffer 0's (wined3d_swapchain_gl_rotate, Wine dlls/wined3d/swapchain.c:554-596, for
// DISCARD and FLIP alike; COPY allows one buffer). The surface objects stay where they are, the
// Res contents and the GPU / reference mirrors move. Call it after the frame's work is flushed.
void RotateChainContents(Bridge& b, const std::vector<uint32_t>& bufs) {
    for (size_t i = 1; i < bufs.size(); ++i) {
        Res* x = b.Find(bufs[i - 1]);
        Res* y = b.Find(bufs[i]);
        if (!x || !y) continue;
        std::swap(*x, *y);
        SwapMapEntries(b.targets, bufs[i - 1], bufs[i]);
        SwapMapEntries(b.gpu_targets, bufs[i - 1], bufs[i]);
    }
    b.dirty = kDirtyAll; // cached draw state may hold a render target handle
}

// All the back buffers of the implicit swap chain, index order.
std::vector<uint32_t> ImplicitChainBuffers(const Bridge& b) {
    std::vector<uint32_t> v{b.dev.backbuffer};
    v.insert(v.end(), b.bb_extra.begin(), b.bb_extra.end());
    return v;
}

// The buffers of swap chain object `chain` (the implicit one, or an additional one); empty if unknown.
std::vector<uint32_t> ChainBuffers(const Bridge& b, uint32_t chain) {
    if (chain == b.dev.swapchain) return ImplicitChainBuffers(b);
    auto it = b.add_chains.find(chain);
    return it == b.add_chains.end() ? std::vector<uint32_t>{} : it->second.bufs;
}

// Makes the implicit chain hold exactly `count` buffers shaped like buffer 0: new ones start
// clear, surplus ones are released.
void ResizeImplicitChain(Bridge& b, uint32_t count) {
    const Res* bb0 = b.Find(b.dev.backbuffer);
    if (!bb0) return;
    while (b.bb_extra.size() + 1 > count) { b.Release(b.bb_extra.back()); b.bb_extra.pop_back(); }
    while (b.bb_extra.size() + 1 < count) {
        Res r;
        r.width = bb0->width; r.height = bb0->height; r.format = bb0->format; r.usage = bb0->usage;
        r.multisample = bb0->multisample; r.multisample_quality = bb0->multisample_quality;
        const uint32_t id = b.NewObject(Kind::Surface, r);
        if (!id) break;
        b.bb_extra.push_back(id);
    }
}

uint32_t PresentFrame(Bridge& b) {
    ++b.dev.frames;
    if (g_d3d9_stats.every) g_d3d9_stats.Frame(b.dev.draws);
    const auto now = std::chrono::steady_clock::now();
    // GPU -> CPU readback only for a capture (MACKY_DUMP_FRAMES) or the frame callback; the
    // screen itself is fed by PresentToLayer below.
    if (b.capturing && b.dev.backbuffer) {
        SyncToCpu(b, b.dev.backbuffer); // GPU-drawn frame: read the back buffer back (no-op otherwise)
        const softraster::Target& t = TargetFor(b, b.dev.backbuffer);
        if (b.dump_capturing) {
            char name[64];
            std::snprintf(name, sizeof(name), "/frame_%06llu.png", static_cast<unsigned long long>(b.dev.frames));
            const std::string path = b.dump_dir + name;
            if (softraster::WritePng(path, t.width, t.height, t.color.data()))
                std::fprintf(stderr, "[x86 D3D9 capture] %s (draws=%llu)\n", path.c_str(), static_cast<unsigned long long>(b.dev.draws));
        }
        if (b.live_capturing && b.dev.draws > 0) {
            b.exec->NotifyPresentFrame(t.width, t.height, t.color.data());
            b.last_live_present = now;
        }
        // One-shot capture (macky/guion.hpp): only a frame that drew something; otherwise it waits for the next.
        if (b.once_capturing && b.dev.draws > 0) b.exec->DeliverFrameCapture(t.width, t.height, t.color.data());
    }
    b.dump_capturing = b.dump_every && ((b.dev.frames + 1) % b.dump_every == 0);
    const bool want_live = b.exec->HasPresentFrameCallback() &&
                           (b.last_live_present.time_since_epoch().count() == 0 ||
                            std::chrono::duration_cast<std::chrono::milliseconds>(now - b.last_live_present).count() >= 33);
    b.live_capturing = want_live;
    b.once_capturing = b.exec->FrameCapturePending();
    b.capturing = b.dump_capturing || b.live_capturing || b.once_capturing;
    // Next frame: a reference dump frame is drawn entirely on the CPU (unless MACKY_DUMP_GPU).
    b.frame_cpu = b.gpu && b.dump_capturing && !b.dump_gpu;
    // Direct presentation hand-off: with the hold on, nothing reaches the layer before the first
    // frame that drew something, so the host's loading screen is never replaced by an empty one.
    const bool drew = b.dev.draws > 0;
    if (drew || !b.exec->PresentHoldUntilDrawn() || b.exec->PresentCountersNow().drawn_presents > 0) PresentToLayer(b);
    if (const Res* bbr = b.Find(b.dev.backbuffer)) b.exec->NotePresent(bbr->width, bbr->height, drew, b.dev.draws);
    b.cpu_frame_targets.clear();
    if (b.gpu) b.gpu->Flush();
    if (!b.bb_extra.empty()) RotateChainContents(b, ImplicitChainBuffers(b)); // BackBufferCount > 1
    if (b.log_presents || b.dev.frames <= 3 || (b.dev.frames % 300) == 0) {
        std::fprintf(stderr, "[x86 D3D9 Present #%llu] draws=%llu gpu=%llu cpu=%llu fallbacks=%llu t=%.3fs\n",
                     static_cast<unsigned long long>(b.dev.frames), static_cast<unsigned long long>(b.dev.draws),
                     static_cast<unsigned long long>(b.gpu_draws), static_cast<unsigned long long>(b.cpu_draws),
                     static_cast<unsigned long long>(b.gpu_fallbacks), static_cast<double>(b.exec->PeekVirtualMicros()) / 1e6);
    }
    ReportFallbacks(b);
    // New causes print at most every 120 frames (first 8 prints free); otherwise once every 3600 frames.
    if (b.discard_new ? (b.discard_prints < 8 || b.dev.frames - b.discard_last_frame >= 120)
                      : (!b.discard_causes.empty() && b.dev.frames - b.discard_last_frame >= 3600)) {
        ++b.discard_prints;
        b.PrintDiscards("frame");
    }
    macky::devconsole::PublishFrame(b.dev.draws);
    PublishGpuCounters(b);
    b.dev.draws = 0;
    b.gpu_draws = b.cpu_draws = b.gpu_fallbacks = 0;
    // Virtual vsync. D3DPRESENT_PARAMETERS.PresentationInterval (pp[13]): DEFAULT (0) and ONE (1)
    // wait one refresh, TWO (2), THREE (4) and FOUR (8) wait that many, IMMEDIATE (0x80000000) never waits. The
    // wait is SleepCurrentThread on the virtual clock: only this thread stops, the others run,
    // and if every thread is idle the scheduler jumps the clock (no wall-clock block, and the
    // run stays deterministic). The refresh cadence is fixed (next = previous refresh +
    // period), like a real display, so a slow frame does not shift the following ones.
    constexpr uint64_t kRefreshUs = 16667u; // 60 Hz
    const uint32_t interval = b.dev.init.pp[13];
    if (!b.no_vsync && interval != 0x80000000u) {
        const uint64_t frames = interval == 2u ? 2u : interval == 4u ? 3u : interval == 8u ? 4u : 1u;
        const uint64_t now_us = b.exec->PeekVirtualMicros();
        uint64_t shown_us = now_us;
        if (b.next_vsync_us > now_us) {
            shown_us = b.next_vsync_us;
            b.exec->SleepCurrentThread(b.next_vsync_us - now_us); // also requests the yield
        } else {
            b.exec->RequestYield();
        }
        b.next_vsync_us = shown_us + frames * kRefreshUs;
    } else {
        b.exec->RequestYield();
    }
    return kOk;
}

// GetRasterStatus(pRasterStatus) -> D3DRASTER_STATUS { BOOL InVBlank; UINT ScanLine; }.
// Derived from the same virtual 60 Hz refresh grid PresentFrame waits on: a refresh happens at
// every next_vsync_us - k * period (grid anchored at 0 until the first vsync wait). Scan-out
// starts at the refresh, runs over the visible lines and then sits in vertical blank until the
// next one. Visible:total keeps the 480:525 VGA ratio the DirectDraw shim already uses for
// GetScanLine / GetVerticalBlankStatus (x86_ddraw.cpp kVisibleLines / kTotalLines), so both
// APIs see the same beam. "ScanLine: if InVBlank is TRUE, ScanLine is set to zero"
// (D3DRASTER_STATUS, MSDN). The virtual clock advances with guest instructions, so a loop
// polling for InVBlank always gets there and the answer is deterministic.
uint32_t RasterStatus(Bridge& b, uint32_t out_va) {
    if (!out_va) return kInvalidCall;
    constexpr uint64_t kRefreshUs = 16667u;
    const uint64_t visible = std::max(1u, b.dev.init.pp[1]);
    const uint64_t total = visible * 525u / 480u;
    const uint64_t anchor = b.next_vsync_us % kRefreshUs;
    const uint64_t now = b.exec->PeekVirtualMicros();
    const uint64_t phase = (now + kRefreshUs - anchor) % kRefreshUs;
    const uint64_t line = phase * total / kRefreshUs;
    const uint32_t st[2] = {line >= visible ? 1u : 0u, line >= visible ? 0u : static_cast<uint32_t>(line)};
    b.exec->WriteGuestBytes(out_va, st, sizeof(st));
    return kOk;
}

// GetFrontBufferData(pDestSurface): "the destination surface must be ... D3DFMT_A8R8G8B8 and
// D3DPOOL_SYSTEMMEM" and at least as large as the front buffer (IDirect3DDevice9::
// GetFrontBufferData, MSDN). Deviation: the bridge keeps no separate front buffer (that would
// cost a GPU readback every Present), so it copies the back buffer as it is now, read back from
// the GPU when the GPU drew it. Right after Present (the screenshot / lot thumbnail case) that
// is the frame just shown. X8R8G8B8 becomes A8R8G8B8 with alpha 0xFF.
uint32_t FrontBufferData(Bridge& b, uint32_t dst_surface, uint32_t src_surface) {
    const SubRef dst = SurfaceSub(b, dst_surface);
    const SubRef src = SurfaceSub(b, src_surface);
    if (!dst.owner || !src.owner) return kInvalidCall;
    if (dst.format != 21u || dst.owner->pool != 2u) return kInvalidCall;
    if (dst.width < src.width || dst.height < src.height) return kInvalidCall;
    if (src.format != 21u && src.format != 22u) {
        std::fprintf(stderr, "[x86 D3D9] GetFrontBufferData: back buffer format %u not converted (open)\n", src.format);
        return kInvalidCall;
    }
    const std::vector<uint8_t> sp = SubHost(b, src); // SubHost reads the GPU / reference mirror back first
    std::vector<uint8_t>& dp = SubHost(b, dst);
    const SurfaceLayout ls = Layout(src.format, src.width, src.height), ld = Layout(dst.format, dst.width, dst.height);
    for (uint32_t y = 0; y < src.height; ++y) {
        const size_t so = static_cast<size_t>(y) * ls.pitch, dof = static_cast<size_t>(y) * ld.pitch;
        for (uint32_t x = 0; x < src.width; ++x) {
            if (so + x * 4u + 4u > sp.size() || dof + x * 4u + 4u > dp.size()) break;
            uint32_t px;
            std::memcpy(&px, sp.data() + so + x * 4u, 4);
            px |= 0xFF000000u;
            std::memcpy(dp.data() + dof + x * 4u, &px, 4);
        }
    }
    SubCommit(b, dst);
    return kOk;
}

// Full viewport (Z 0..1) and scissor rect of a render target: what SetRenderTarget(0, rt) and
// Reset leave set ("the viewport and scissor rectangle are reset to the full size of the new
// render target", IDirect3DDevice9::SetRenderTarget / Reset, MSDN; Wine
// wined3d_device_set_render_target / wined3d_device_reset do the same).
void FullTargetViewportScissor(DeviceState& d, uint32_t w, uint32_t h) {
    const float min_z = 0.0f, max_z = 1.0f;
    d.viewport[0] = 0u; d.viewport[1] = 0u;
    d.viewport[2] = w; d.viewport[3] = h;
    std::memcpy(&d.viewport[4], &min_z, 4);
    std::memcpy(&d.viewport[5], &max_z, 4);
    d.scissor[0] = 0u; d.scissor[1] = 0u;
    d.scissor[2] = w; d.scissor[3] = h;
}

// The device state of a new device, also what Reset brings back: every pipeline state at its
// D3D9 default, nothing bound (textures, streams, indices, shaders, declaration), identity
// transforms, no lights, render target 0 = the back buffer, depth-stencil = the automatic one.
// Kept: the device's own objects (self, back buffer, auto depth, swap chain), the creation
// parameters, the frame counter and the software vertex processing switch (a creation-time
// choice, not pipeline state).
// Drops every binding reference the live device holds (Bridge::BindRef): textures, streams,
// indices, declaration, shaders, render targets, depth-stencil. Reset must do this before it
// swaps in the default state, or each Reset leaks whatever the game had bound.
void UnbindAll(Bridge& b) {
    DeviceState& d = b.dev;
    for (uint32_t& t : d.textures) b.BindRef(t, 0u);
    for (auto& st : d.streams) b.BindRef(st[0], 0u);
    b.BindRef(d.indices, 0u);
    b.BindRef(d.vdecl, 0u);
    b.BindRef(d.vs, 0u);
    b.BindRef(d.ps, 0u);
    for (uint32_t& rt : d.render_targets) b.BindRef(rt, 0u);
    b.BindRef(d.depth_stencil, 0u);
}

void ApplyDefaultState(Bridge& b) {
    UnbindAll(b);
    DeviceState& old = b.dev;
    DeviceState d;
    d.self = old.self;
    d.init = old.init;
    d.backbuffer = old.backbuffer;
    d.depth_surface = old.depth_surface;
    d.swapchain = old.swapchain;
    d.frames = old.frames;
    d.sw_vp = old.sw_vp;
    d.vs_f_max = VsConstFRegs(d.init.behavior_flags);
    const uint32_t w = d.init.pp[0], h = d.init.pp[1];
    FullTargetViewportScissor(d, w, h);
    for (size_t st = 0; st < d.tss.size(); ++st) { // D3D9 texture stage defaults
        auto& t = d.tss[st];
        t.fill(0u);
        t[1] = st == 0 ? 4u : 1u;  // COLOROP: MODULATE / DISABLE
        t[2] = 2u; t[3] = 1u;      // COLORARG1 TEXTURE, COLORARG2 CURRENT
        t[4] = st == 0 ? 2u : 1u;  // ALPHAOP: SELECTARG1 / DISABLE
        t[5] = 2u; t[6] = 1u;      // ALPHAARG1 TEXTURE, ALPHAARG2 CURRENT
        t[11] = static_cast<uint32_t>(st); // TEXCOORDINDEX
        t[26] = t[27] = t[28] = 1u; // COLORARG0, ALPHAARG0, RESULTARG = CURRENT
    }
    for (auto& smp : d.sampler) { smp.fill(0u); smp[1] = smp[2] = smp[3] = 1u; smp[5] = smp[6] = 1u; smp[10] = 1u; } // WRAP, POINT, MAXANISOTROPY 1
    // D3DRS_ZENABLE: "D3DZB_TRUE if a depth stencil was created along with the swap chain by
    // setting EnableAutoDepthStencil, and D3DZB_FALSE otherwise" (D3DRENDERSTATETYPE, MSDN).
    d.render_states.Set(7, d.init.pp[9] ? 1u : 0u);
    d.render_states.Set(14, 1u);   // ZWRITEENABLE
    d.render_states.Set(22, 3u);   // CULLMODE = CCW
    d.render_states.Set(23, 4u);   // ZFUNC = LESSEQUAL
    d.render_states.Set(8, 3u);    // FILLMODE = SOLID
    d.render_states.Set(9, 2u);    // SHADEMODE = GOURAUD
    d.render_states.Set(19, 2u);   // SRCBLEND = ONE
    d.render_states.Set(20, 1u);   // DESTBLEND = ZERO
    d.render_states.Set(137, 1u);  // LIGHTING
    d.render_states.Set(168, 0x0000000Fu); // COLORWRITEENABLE
    d.render_states.Set(25, 8u);   // ALPHAFUNC = ALWAYS
    d.render_states.Set(171, 1u);  // BLENDOP = ADD
    d.render_states.Set(60, 0xFFFFFFFFu);  // TEXTUREFACTOR
    d.render_states.Set(193, 0xFFFFFFFFu); // BLENDFACTOR
    b.dev = std::move(d);
    // Render target 0 = the back buffer, depth-stencil = the automatic one, each with its
    // device binding reference (as CreateDevice binds them).
    b.BindRef(b.dev.render_targets[0], b.dev.backbuffer);
    b.BindRef(b.dev.depth_stencil, b.dev.depth_surface);
    b.recording.reset();
    b.dirty = kDirtyAll;
}

// GetDisplayMode (device and swap chain). D3D9 answers with the output's current mode: the
// desktop's when the chain is windowed (the windowed back buffer follows the window, not the
// display), the mode the chain switched to when it is full screen (Wine d3d9_device_GetDisplayMode
// -> wined3d_device_get_display_mode, dlls/d3d9/device.c:849-868). The host never changes the Mac
// display, so a full-screen chain reports the mode it asked for: size and refresh from
// D3DPRESENT_PARAMETERS, format = BackBufferFormat (full screen needs a concrete one). Windowed:
// the same desktop size and X8R8G8B8 / 60 Hz that IDirect3D9::GetAdapterDisplayMode answers.
void WriteDisplayMode(X86HybridExecutor& e, const uint32_t* pp, uint32_t va) {
    uint32_t m[4];
    if (pp[8]) {
        uint32_t w = 0, h = 0;
        GetHostPrimaryDisplaySize(w, h);
        m[0] = w; m[1] = h; m[2] = 60u; m[3] = kFmtX8R8G8B8;
    } else {
        m[0] = pp[0]; m[1] = pp[1]; m[2] = pp[12] ? pp[12] : 60u; m[3] = pp[2] ? pp[2] : kFmtX8R8G8B8;
    }
    e.WriteGuestBytes(va, m, sizeof(m));
}

// Present of an additional swap chain: it has no host window of its own (the host owns one
// CAMetalLayer, the implicit chain's), so nothing reaches the screen; its buffers rotate like the
// implicit chain's and the call succeeds.
uint32_t PresentAdditionalChain(Bridge& b, uint32_t chain) {
    auto it = b.add_chains.find(chain);
    if (it == b.add_chains.end()) return kInvalidCall;
    if (b.gpu) b.gpu->Flush();
    if (it->second.bufs.size() > 1) RotateChainContents(b, it->second.bufs);
    return kOk;
}

void BuildSwapChainVtable(const std::shared_ptr<Bridge>& b) {
    std::vector<Handler> s(10);
    FillSmallSlots(s, b);
    // Present(src, dst, hwnd, dirty, flags); a[0] is the swap chain object
    s[3] = Method(6, [b](X86HybridExecutor&, const uint32_t* a) {
        return a[0] == b->dev.swapchain ? PresentFrame(*b) : PresentAdditionalChain(*b, a[0]);
    });
    s[4] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { // GetFrontBufferData(pDestSurface)
        const std::vector<uint32_t> bufs = ChainBuffers(*b, a[0]);
        return bufs.empty() ? kInvalidCall : FrontBufferData(*b, a[1], bufs[0]);
    });
    // 5: GetBackBuffer(iBackBuffer, Type, ppBackBuffer). Out of range: D3DERR_INVALIDCALL and the
    // output pointer is left alone (Wine d3d9/swapchain.c:172-206 "Do not set *backbuffer = NULL").
    s[5] = Method(4, [b](X86HybridExecutor&, const uint32_t* a) {
        if (!a[3]) return kInvalidCall;
        const std::vector<uint32_t> bufs = ChainBuffers(*b, a[0]);
        if (a[1] >= bufs.size()) return kInvalidCall;
        b->OutRef(a[3], bufs[a[1]]);
        return kOk;
    });
    s[6] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { return RasterStatus(*b, a[1]); }); // GetRasterStatus(pRasterStatus)
    s[7] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { // GetDisplayMode(pMode)
        if (!a[1]) return kInvalidCall;
        if (a[0] == b->dev.swapchain) { WriteDisplayMode(e, b->dev.init.pp, a[1]); return kOk; }
        auto it = b->add_chains.find(a[0]);
        if (it == b->add_chains.end()) return kInvalidCall;
        WriteDisplayMode(e, it->second.pp, a[1]);
        return kOk;
    });
    s[8] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->OutRef(a[1], b->dev.self); return kOk; });
    s[9] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { // GetPresentParameters(pPresentationParameters)
        if (!a[1]) return kInvalidCall;
        if (a[0] == b->dev.swapchain) { e.WriteGuestBytes(a[1], b->dev.init.pp, sizeof(b->dev.init.pp)); return kOk; }
        auto it = b->add_chains.find(a[0]);
        if (it == b->add_chains.end()) return kInvalidCall;
        e.WriteGuestBytes(a[1], it->second.pp, sizeof(it->second.pp));
        return kOk;
    });
    b->vtables[Kind::SwapChain] = BuildTable(*b->exec, "IDirect3DSwapChain9", s);
}

std::array<float, 16> Identity() {
    std::array<float, 16> m{};
    m[0] = m[5] = m[10] = m[15] = 1.0f;
    return m;
}

std::array<float, 16>& Transform(DeviceState& d, uint32_t state) {
    auto it = d.transforms.find(state);
    if (it == d.transforms.end()) it = d.transforms.emplace(state, Identity()).first;
    return it->second;
}

// ---- State blocks
//
// Which states D3DSBT_PIXELSTATE and D3DSBT_VERTEXSTATE hold: the lists of "State Blocks Save
// and Restore State (Direct3D 9)" (MSDN), as Wine enumerates them in dlls/wined3d/stateblock.c
// (pixel_states_render / _texture / _sampler, vertex_states_*). Textures, streams, indices,
// transforms, viewport, scissor, material and clip planes belong to D3DSBT_ALL only.
constexpr uint32_t kSbtAll = 1u, kSbtPixelState = 2u, kSbtVertexState = 3u;
constexpr uint8_t kPixelRenderStates[] = {
    7, 8, 9, 14, 15, 16, 19, 20, 23, 24, 25, 26, 27, 36, 37, 38, 52, 53, 54, 55, 56, 57, 58, 59, 60,
    128, 129, 130, 131, 132, 133, 134, 135, 168, 171, 174, 175, 176, 185, 186, 187, 188, 189, 190,
    191, 192, 193, 194, 195, 198, 199, 200, 201, 202, 203, 204, 205, 206, 207, 208, 209};
constexpr uint8_t kVertexRenderStates[] = {
    9, 22, 28, 29, 34, 35, 36, 37, 38, 48, 136, 137, 139, 140, 141, 142, 143, 145, 146, 147, 148, 151,
    152, 154, 155, 156, 157, 158, 159, 160, 161, 162, 163, 166, 167, 170, 172, 173, 177, 178, 180, 181,
    182, 183, 184};
// D3DTEXTURESTAGESTATETYPE: color/alpha ops and args, bump env, TEXCOORDINDEX, TEXTURETRANSFORMFLAGS,
// COLORARG0, ALPHAARG0, RESULTARG, CONSTANT.
constexpr uint8_t kPixelTss[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 22, 23, 24, 26, 27, 28, 32};
constexpr uint8_t kVertexTss[] = {11, 24};
// D3DSAMPLERSTATETYPE: ADDRESSU..ELEMENTINDEX are pixel state, DMAPOFFSET (13) vertex state.
constexpr uint32_t kPixelSamplerFirst = 1, kPixelSamplerLast = 12, kVertexSampler = 13;

StateMask MaskForType(const DeviceState& d, uint32_t type) {
    StateMask m;
    const bool all = type == kSbtAll, pixel = all || type == kSbtPixelState, vertex = all || type == kSbtVertexState;
    if (all) {
        m.rs.set();
        for (const auto& kv : d.render_states.high) m.rs_high.insert(kv.first);
        for (auto& t : m.tss) t.set();
        for (auto& smp : m.sampler) smp.set();
        m.textures.set(); m.streams.set(); m.stream_freq.set();
        m.indices = m.viewport = m.scissor = m.material = true;
        m.clip_planes.set();
        for (uint32_t t : {2u, 3u, 16u, 17u, 18u, 19u, 20u, 21u, 22u, 23u}) m.transforms.insert(t); // VIEW, PROJECTION, TEXTURE0..7
        for (uint32_t t = 256; t < 512; ++t) m.transforms.insert(t);                             // WORLDMATRIX(0..255)
        for (const auto& kv : d.transforms) m.transforms.insert(kv.first);
    }
    if (pixel) {
        for (uint8_t rs : kPixelRenderStates) m.rs.set(rs);
        for (auto& t : m.tss) for (uint8_t i : kPixelTss) t.set(i);
        for (auto& smp : m.sampler) for (uint32_t i = kPixelSamplerFirst; i <= kPixelSamplerLast; ++i) smp.set(i);
        m.ps = true;
        m.ps_f.set(); m.ps_i.set(); m.ps_b.set();
    }
    if (vertex) {
        for (uint8_t rs : kVertexRenderStates) m.rs.set(rs);
        for (auto& t : m.tss) for (uint8_t i : kVertexTss) t.set(i);
        for (auto& smp : m.sampler) smp.set(kVertexSampler);
        m.vs = m.vertex_format = true;
        m.vs_f.set(); m.vs_i.set(); m.vs_b.set();
        for (const auto& kv : d.lights) m.lights.insert(kv.first);
        for (const auto& kv : d.light_enable) m.light_enable.insert(kv.first);
    }
    return m;
}

// Copies the states in `m` from `src` to `dst` (Capture: device -> block; Apply: block -> device).
void CopyMasked(const StateMask& m, const DeviceState& src, DeviceState& dst) {
    for (uint32_t i = 0; i < 256; ++i) if (m.rs[i]) dst.render_states.CopyFrom(src.render_states, i);
    for (uint32_t i : m.rs_high) dst.render_states.CopyFrom(src.render_states, i);
    for (size_t st = 0; st < m.tss.size(); ++st)
        for (size_t i = 0; i < m.tss[st].size(); ++i) if (m.tss[st][i]) dst.tss[st][i] = src.tss[st][i];
    for (size_t smp = 0; smp < m.sampler.size(); ++smp)
        for (size_t i = 0; i < m.sampler[smp].size(); ++i) if (m.sampler[smp][i]) dst.sampler[smp][i] = src.sampler[smp][i];
    for (size_t i = 0; i < 16; ++i) {
        if (m.textures[i]) dst.textures[i] = src.textures[i];
        if (m.streams[i]) std::memcpy(dst.streams[i], src.streams[i], sizeof(dst.streams[i]));
        if (m.stream_freq[i]) dst.stream_freq[i] = src.stream_freq[i];
        if (m.vs_i[i]) std::memcpy(dst.vs_i[i], src.vs_i[i], sizeof(dst.vs_i[i]));
        if (m.ps_i[i]) std::memcpy(dst.ps_i[i], src.ps_i[i], sizeof(dst.ps_i[i]));
        if (m.vs_b[i]) dst.vs_b[i] = src.vs_b[i];
        if (m.ps_b[i]) dst.ps_b[i] = src.ps_b[i];
    }
    if (m.indices) dst.indices = src.indices;
    if (m.vertex_format) { dst.vdecl = src.vdecl; dst.fvf = src.fvf; dst.use_fvf = src.use_fvf; }
    if (m.vs) dst.vs = src.vs;
    if (m.ps) dst.ps = src.ps;
    // Vertex float constants: the banks grow on demand (DeviceState::vs_f), so a register past the
    // end of `src` was never set there and is 0.
    {
        const size_t src_regs = src.vs_f.size() / 4, dst_regs = dst.vs_f.size() / 4;
        const size_t top = std::min(m.vs_f.size(), std::max(src_regs, dst_regs));
        if (dst_regs < std::min(src_regs, top)) dst.vs_f.resize(std::min(src_regs, top) * 4, 0.0f);
        for (size_t r = 0; r < top; ++r) {
            if (!m.vs_f[r]) continue;
            if (r < src_regs) std::memcpy(&dst.vs_f[r * 4], &src.vs_f[r * 4], 16);
            else std::memset(&dst.vs_f[r * 4], 0, 16);
        }
    }
    for (size_t r = 0; r < m.ps_f.size(); ++r) if (m.ps_f[r]) std::memcpy(&dst.ps_f[r * 4], &src.ps_f[r * 4], 16);
    for (uint32_t t : m.transforms) { // an unset transform is the identity
        auto it = src.transforms.find(t);
        if (it != src.transforms.end()) dst.transforms[t] = it->second;
        else dst.transforms.erase(t);
    }
    for (uint32_t l : m.lights) {
        auto it = src.lights.find(l);
        if (it != src.lights.end()) dst.lights[l] = it->second;
        else dst.lights.erase(l);
    }
    for (uint32_t l : m.light_enable) {
        auto it = src.light_enable.find(l);
        if (it != src.light_enable.end()) dst.light_enable[l] = it->second;
        else dst.light_enable.erase(l);
    }
    for (size_t i = 0; i < 6; ++i) if (m.clip_planes[i]) dst.clip_planes[i] = src.clip_planes[i];
    if (m.viewport) std::memcpy(dst.viewport, src.viewport, sizeof(dst.viewport));
    if (m.scissor) std::memcpy(dst.scissor, src.scissor, sizeof(dst.scissor));
    if (m.material) std::memcpy(dst.material, src.material, sizeof(dst.material));
}

// IDirect3DStateBlock9::Capture: refreshes the block's states from the device. D3D9 refuses it
// while a block is being recorded (D3DERR_INVALIDCALL, as Wine's d3d9_stateblock_Capture).
uint32_t StateBlockCapture(Bridge& b, uint32_t obj) {
    auto it = b.state_blocks.find(obj);
    if (it == b.state_blocks.end() || b.recording) return kInvalidCall;
    CopyMasked(it->second.mask, b.dev, it->second.snap);
    return kOk;
}

// IDirect3DStateBlock9::Apply: sets the block's states on the device (recorded too while recording).
uint32_t StateBlockApply(Bridge& b, uint32_t obj) {
    auto it = b.state_blocks.find(obj);
    if (it == b.state_blocks.end()) return kInvalidCall;
    if (b.recording) {
        CopyMasked(it->second.mask, it->second.snap, b.W());
    } else {
        // The device holds one reference per bound object (Bridge::BindRef): AddRef what the
        // block binds, then release what it replaced (unchanged slots cancel out).
        auto held = [](const DeviceState& d) {
            std::vector<uint32_t> v(d.textures, d.textures + 16);
            for (const auto& st : d.streams) v.push_back(st[0]);
            v.insert(v.end(), {d.indices, d.vdecl, d.vs, d.ps});
            return v;
        };
        const std::vector<uint32_t> before = held(b.dev);
        CopyMasked(it->second.mask, it->second.snap, b.dev);
        for (uint32_t o : held(b.dev)) if (o && b.Find(o)) b.AddRef(o);
        for (uint32_t o : before) if (o && b.Find(o)) b.Release(o);
    }
    b.Dirty(kDirtyAll);
    if (StateMask* rec = b.Rec()) rec->Merge(it->second.mask);
    return kOk;
}

// Shader bytecode ends with the D3DSIO_END token (0x0000FFFF).
std::vector<uint8_t> ReadShaderBytecode(X86HybridExecutor& e, uint32_t va) {
    std::vector<uint8_t> out;
    for (uint32_t i = 0; va && i < 65536u; ++i) {
        uint32_t tok = 0;
        if (!e.ReadGuestU32(va + i * 4u, tok)) break;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&tok);
        out.insert(out.end(), p, p + 4);
        if (tok == 0x0000FFFFu) break;
    }
    return out;
}

// D3DVERTEXELEMENT9 (8 bytes) list terminated by D3DDECL_END (Stream 0xFF).
std::vector<uint8_t> ReadVertexDecl(X86HybridExecutor& e, uint32_t va) {
    std::vector<uint8_t> out;
    for (uint32_t i = 0; va && i < 65u; ++i) {
        uint8_t el[8]{};
        if (!e.ReadGuestBytes(va + i * 8u, el, 8)) break;
        out.insert(out.end(), el, el + 8);
        if (el[0] == 0xFF) break;
    }
    return out;
}

// ---- Surface copies (UpdateSurface / UpdateTexture / StretchRect / GetRenderTargetData / ColorFill)


SubRef SurfaceSub(Bridge& b, uint32_t surface) {
    SubRef s;
    Res* r = b.Find(surface);
    if (!r) return s;
    s.surface = surface;
    s.width = r->width; s.height = r->height; s.format = r->format;
    if (r->container) {
        Res* t = b.Find(r->container);
        if (!t) return s;
        s.owner = t;
        s.sub = r->face * std::max(1u, t->levels) + r->level;
    } else {
        s.owner = r;
        s.sub = 0;
    }
    return s;
}

softraster::Target& TargetFor(Bridge& b, uint32_t surface);
void SyncToCpu(Bridge& b, uint32_t surface, bool need_depth);
void MarkCpuWrite(Bridge& b, uint32_t surface);

// Host bytes of a subresource, brought up to date with a pending lock and with the software
// render target (when the surface was rendered to by the capture rasterizer or the GPU).
// `write` false: the caller only reads (the GPU copy and the dirty region stay as they are).
// Only the colour comes back: these bytes are the surface's, the depth is not part of them.
std::vector<uint8_t>& SubHost(Bridge& b, const SubRef& s, bool write) {
    if (s.surface) SyncToCpu(b, s.surface, false);
    ResolveReadback(b, *s.owner, s.sub);
    Res& r = *s.owner;
    if (write) ++r.gen; // callers write through the returned reference
    if (s.sub >= r.host.size()) { r.host.resize(s.sub + 1u); r.mem.resize(std::max<size_t>(r.mem.size(), s.sub + 1u), 0u); }
    auto& h = r.host[s.sub];
    const uint32_t bytes = b.SubresourceBytes(r, s.sub);
    h.resize(bytes);
    if (s.sub < r.mem.size() && r.mem[s.sub]) b.exec->ReadGuestBytes(r.mem[s.sub], h.data(), bytes);
    auto t = b.targets.find(s.surface);
    if (t != b.targets.end() && (s.format == 21u || s.format == 22u) && t->second.color.size() * 4u == bytes)
        std::memcpy(h.data(), t->second.color.data(), bytes);
    return h;
}

void SubCommit(Bridge& b, const SubRef& s) {
    Res& r = *s.owner;
    auto& h = r.host[s.sub];
    if (s.sub < r.mem.size() && r.mem[s.sub]) b.exec->WriteGuestBytes(r.mem[s.sub], h.data(), h.size());
    ++r.gen;
    auto t = b.targets.find(s.surface);
    if (t != b.targets.end() && (s.format == 21u || s.format == 22u) && t->second.color.size() * 4u == h.size()) {
        std::memcpy(t->second.color.data(), h.data(), h.size());
        // A colour write (Unlock, a CPU copy): the mirror's depth stays what it was. Marking it
        // newer made the next SyncToGpu upload that stale depth snapshot into the bound
        // depth-stencil, so draws behind an object drawn after the snapshot showed through it
        // (Lote B copy_order test: yellow at z 0.15 over blue at z 0.1, Metal 3 and Metal 4).
        auto g = b.gpu_targets.find(s.surface);
        const bool depth_was_newer = g != b.gpu_targets.end() && g->second.cpu_depth;
        MarkCpuWrite(b, s.surface);
        if (g != b.gpu_targets.end()) g->second.cpu_depth = depth_was_newer;
    }
}

// GetRenderTargetData recorded on the GPU into subresource `sub` of `r`: wait for it and take
// the bytes (the target's own bytes, packed rows = the SYSTEMMEM surface's layout).
void ResolveReadback(Bridge& b, Res& r, uint32_t sub) {
    if (!r.readback || r.readback_sub != sub || !b.gpu) return;
    const uint64_t ticket = r.readback;
    r.readback = 0;
    if (sub >= r.host.size()) { r.host.resize(sub + 1u); r.mem.resize(std::max<size_t>(r.mem.size(), sub + 1u), 0u); }
    auto& h = r.host[sub];
    h.resize(b.SubresourceBytes(r, sub));
    if (!b.gpu->EndReadback(ticket, h.data(), h.size()))
        std::fprintf(stderr, "[x86 D3D9] GetRenderTargetData: GPU readback of %zu bytes failed\n", h.size());
    ++r.gen;
}

// ---- D3D9 rules of the copy methods (IDirect3DDevice9::StretchRect / ColorFill / UpdateSurface /
// UpdateTexture / GetRenderTargetData, MSDN; DXVK D3D9DeviceEx validates the same cases).

constexpr uint32_t kPoolDefault = 0u, kPoolSystemMem = 2u;
constexpr uint32_t kUsageRenderTarget = 1u, kUsageDepthStencil = 2u;

bool IsDepthFormat(uint32_t f) {
    switch (f) {
        case 70u: case 71u: case 73u: case 75u: case 77u: case 79u: case 80u: case 82u: case 83u: return true; // D3DFMT_D*
        default: return false;
    }
}

// Rect {left, top, right, bottom} within a w x h surface (empty allowed).
bool RectWithin(const int32_t r[4], uint32_t w, uint32_t h) {
    return r[0] >= 0 && r[1] >= 0 && r[2] >= r[0] && r[3] >= r[1] && r[2] <= static_cast<int32_t>(w) && r[3] <= static_cast<int32_t>(h);
}

// Format of a surface as the copy rules compare it (the implicit back buffer may carry 0).
uint32_t CopyFormat(const SubRef& s) { return s.format ? s.format : 22u; }

bool GpuOwnsTarget(const Bridge& b, uint32_t rt);
Bridge::GpuTarget* SyncToGpu(Bridge& b, uint32_t surface);
bool GpuTargetFormat(uint32_t d3dfmt, GpuTextureFormat& out);

// StretchRect / UpdateSurface / UpdateTexture on the GPU into render target surface `dst` (a
// render target or render-target texture level the GPU draws), in order with the draws (no
// wait). The source is a GPU-drawn render target, else its CPU bytes (A8R8G8B8 / X8R8G8B8)
// through a transient texture. False: not expressible here, the caller copies on the CPU.
bool GpuSurfaceCopy(Bridge& b, const SubRef& src, const int32_t sr[4], const SubRef& dst, const int32_t dr[4], uint32_t filter) {
    const Res* dres = dst.surface ? b.Find(dst.surface) : nullptr;
    GpuTextureFormat fmt = GpuTextureFormat::BGRA8;
    if (!b.gpu || !dres || !(dres->usage & kUsageRenderTarget) || !GpuOwnsTarget(b, dst.surface) || !GpuTargetFormat(CopyFormat(dst), fmt))
        return false;
    const Res* sres = src.surface ? b.Find(src.surface) : nullptr;
    const bool src_gpu = sres && (sres->usage & kUsageRenderTarget) && GpuOwnsTarget(b, src.surface) && GpuTargetFormat(CopyFormat(src), fmt);
    uint64_t sh = 0, temp = 0;
    if (src_gpu) {
        const Bridge::GpuTarget* gs = SyncToGpu(b, src.surface);
        if (!gs) return false;
        sh = gs->handle; // copied: SyncToGpu(dst) below may grow gpu_targets
    } else {
        const uint32_t f = CopyFormat(src);
        if (f != 21u && f != 22u) return false;
        const std::vector<uint8_t>& bytes = SubHost(b, src, false);
        if (bytes.size() < static_cast<size_t>(src.width) * src.height * 4u) return false;
        temp = b.gpu->CreateTexture(src.width, src.height, f == 21u ? GpuTextureFormat::BGRA8 : GpuTextureFormat::BGRX8);
        if (!temp) return false;
        b.gpu->UploadTexture(temp, bytes.data(), src.width * 4u);
        sh = temp;
    }
    Bridge::GpuTarget* gd = SyncToGpu(b, dst.surface);
    const bool ok = gd && b.gpu->StretchRenderTarget(sh, sr, gd->handle, dr, filter);
    if (ok) gd->gpu_newer = true;
    if (temp) b.gpu->DestroyTexture2D(temp); // kept alive by the GPU until the copy ran
    return ok;
}

// Copies a w x h pixel rectangle between two subresources of the same format (block-aware).
void CopyRect(Bridge& b, const SubRef& src, int32_t sx, int32_t sy, const SubRef& dst, int32_t dx, int32_t dy, int32_t w, int32_t h) {
    if (!src.owner || !dst.owner || src.format != dst.format) return;
    const FormatInfo fi = GetFormatInfo(src.format);
    const SurfaceLayout ls = Layout(src.format, src.width, src.height), ld = Layout(dst.format, dst.width, dst.height);
    std::vector<uint8_t> tmp = SubHost(b, src, false); // copy: src and dst may be the same subresource
    std::vector<uint8_t>& out = SubHost(b, dst);
    const int32_t bd = static_cast<int32_t>(fi.block_dim);
    const int32_t rows = (h + bd - 1) / bd, cols = (w + bd - 1) / bd;
    for (int32_t r = 0; r < rows; ++r) {
        const int64_t so = static_cast<int64_t>(sy / bd + r) * ls.pitch + static_cast<int64_t>(sx / bd) * fi.block_bytes;
        const int64_t dof = static_cast<int64_t>(dy / bd + r) * ld.pitch + static_cast<int64_t>(dx / bd) * fi.block_bytes;
        const int64_t n = static_cast<int64_t>(cols) * fi.block_bytes;
        if (so < 0 || dof < 0 || so + n > static_cast<int64_t>(tmp.size()) || dof + n > static_cast<int64_t>(out.size())) continue;
        std::memcpy(out.data() + dof, tmp.data() + so, static_cast<size_t>(n));
    }
    SubCommit(b, dst);
}

bool ReadRect(X86HybridExecutor& e, uint32_t va, int32_t r[4]) {
    return va && e.ReadGuestBytes(va, r, 16);
}

// ---- Software capture (reference rasterizer) -------------------------------------------

// Contents of a subresource as the game last wrote them: the staging block while locked,
// the host copy otherwise. `keep` owns any copy so the pointer stays valid for the draw.
const std::vector<uint8_t>* SubData(Bridge& b, Res& r, uint32_t sub, std::vector<std::vector<uint8_t>>& keep) {
    if ((r.kind == Kind::VertexBuffer || r.kind == Kind::IndexBuffer) && !r.mem.empty() && r.mem[0]) {
        // Locked buffer: staging holds only the locked range (LockBuffer); the rest is `host`.
        keep.emplace_back(r.size, uint8_t{0});
        std::vector<uint8_t>& out = keep.back();
        if (!r.host.empty()) std::memcpy(out.data(), r.host[0].data(), std::min<size_t>(r.host[0].size(), out.size()));
        if (r.lock_hi > r.lock_lo) b.exec->ReadGuestBytes(r.mem[0] + r.lock_lo, out.data() + r.lock_lo, r.lock_hi - r.lock_lo);
        return &out;
    }
    if (sub < r.mem.size() && r.mem[sub]) {
        keep.emplace_back(b.SubresourceBytes(r, sub));
        b.exec->ReadGuestBytes(r.mem[sub], keep.back().data(), keep.back().size());
        return &keep.back();
    }
    if (sub < r.host.size() && !r.host[sub].empty()) return &r.host[sub];
    return nullptr;
}

softraster::Target& TargetFor(Bridge& b, uint32_t surface) {
    softraster::Target& t = b.targets[surface];
    const Res* r = b.Find(surface);
    const uint32_t w = r ? r->width : 0, h = r ? r->height : 0;
    if (t.width != w || t.height != h) {
        t.width = w;
        t.height = h;
        t.color.assign(static_cast<size_t>(w) * h, 0xFF000000u);
        t.depth.clear();
    }
    if (b.dev.depth_stencil && t.depth.empty()) t.depth.assign(t.color.size(), 1.0f);
    return t;
}

// A render target that is a texture level: copy the pixels back so later draws sample them.
void WriteBackTarget(Bridge& b, uint32_t surface, const softraster::Target& t) {
    Res* r = b.Find(surface);
    if (!r || !r->container) return;
    Res* tex = b.Find(r->container);
    if (!tex || (tex->format != 21u && tex->format != 22u)) return;
    const uint32_t sub = r->face * std::max(1u, tex->levels) + r->level;
    if (sub >= tex->host.size()) { tex->host.resize(sub + 1u); tex->mem.resize(sub + 1u, 0u); }
    auto& h = tex->host[sub];
    h.resize(t.color.size() * 4u);
    std::memcpy(h.data(), t.color.data(), h.size());
    ++tex->gen;
}

// ---- Metal GPU path (Phase 2) --------------------------------------------------------------
//
// Draws are translated once into a GpuDrawDesc and recorded on Metal offscreen targets every
// frame: fixed function, and vertex / pixel shaders translated to MSL (D3D9ShaderTranslator,
// compiled once per bytecode). The reference rasterizer still draws what the GPU path cannot
// express (shaders that do not translate, wireframe, points) on capture frames, and every draw of a
// MACKY_DUMP_FRAMES frame (unless MACKY_DUMP_GPU). Pixels move between both sides only when a
// side that is behind needs them (ReadRenderTarget / WriteRenderTarget).

uint32_t VerticesFor(uint32_t prim_type, uint32_t prims);

uint32_t RsOr(const DeviceState& d, uint32_t state, uint32_t def) {
    return d.render_states.Or(state, def);
}

// Metal format of a render target surface (its own format, or its texture's for a level):
// A8R8G8B8 / X8R8G8B8 -> BGRA8, R16F, G16R16F, A16B16G16R16F, R32F, A2R10G10B10 (what
// CheckDeviceFormat accepts as D3DUSAGE_RENDERTARGET). False: not a GPU render target format.
bool GpuTargetFormat(uint32_t d3dfmt, GpuTextureFormat& out) {
    switch (d3dfmt) {
        case 21u: case 22u: out = GpuTextureFormat::BGRA8; return true;
        case 111u: out = GpuTextureFormat::R16F; return true;
        case 112u: out = GpuTextureFormat::RG16F; return true;
        case 113u: out = GpuTextureFormat::RGBA16F; return true;
        case 114u: out = GpuTextureFormat::R32F; return true;
        case 35u: out = GpuTextureFormat::RGB10A2; return true;
        default: return false;
    }
}

// GPU target for a render target surface; created (with the CPU contents) on first use.
Bridge::GpuTarget* GpuTargetFor(Bridge& b, uint32_t surface) {
    Res* r = b.Find(surface);
    if (!b.gpu || !r || !r->width || !r->height) return nullptr;
    // The format a surface was created with (a texture level: its texture's). Format 0 is the
    // implicit back buffer / a surface the bridge made itself: BGRA8 as always.
    GpuTextureFormat fmt = GpuTextureFormat::BGRA8;
    const SubRef fsr = SurfaceSub(b, surface);
    const uint32_t d3dfmt = fsr.owner ? fsr.owner->format : r->format;
    if (d3dfmt && !GpuTargetFormat(d3dfmt, fmt)) fmt = GpuTextureFormat::BGRA8;
    // FMT-01: a multisampled surface (texture levels never are) gets a multisampled target; a type
    // Metal cannot do (CreateDevice / Reset are not validated) renders with one sample.
    const uint32_t samples = r->container ? 1u : std::max(1u, D3d9SampleCount(d3dfmt, r->multisample, r->multisample_quality));
    auto it = b.gpu_targets.find(surface);
    if (it != b.gpu_targets.end() && (it->second.w != r->width || it->second.h != r->height || it->second.samples != samples)) { // Reset changed it
        b.gpu->DestroyRenderTarget(it->second.handle);
        b.gpu_targets.erase(it);
        it = b.gpu_targets.end();
    }
    if (it != b.gpu_targets.end()) return &it->second;
    Bridge::GpuTarget g;
    g.handle = b.gpu->CreateRenderTarget(r->width, r->height, fmt, samples);
    if (!g.handle && samples > 1) g.handle = b.gpu->CreateRenderTarget(r->width, r->height, fmt);
    if (!g.handle) return nullptr;
    g.w = r->width;
    g.h = r->height;
    g.samples = samples;
    // Start from what the CPU side holds: the reference target, or bytes the game wrote.
    const bool had_mirror = b.targets.count(surface) != 0;
    softraster::Target& t = TargetFor(b, surface);
    if (!had_mirror) {
        const SubRef sr = SurfaceSub(b, surface);
        if (sr.owner && (sr.format == 21u || sr.format == 22u) && sr.sub < sr.owner->host.size() &&
            sr.owner->host[sr.sub].size() == t.color.size() * 4u) {
            std::memcpy(t.color.data(), sr.owner->host[sr.sub].data(), sr.owner->host[sr.sub].size());
        }
    }
    g.cpu_newer = true;
    return &b.gpu_targets.emplace(surface, g).first->second;
}

// GPU depth-stencil of a depth-stencil surface (CreateDepthStencilSurface or the auto
// depth-stencil), created on first use. 0 = no surface / no GPU. Every render target drawn
// with the same surface uses this one resource, so they occlude each other.
uint64_t GpuDepthFor(Bridge& b, uint32_t surface) {
    Res* r = surface ? b.Find(surface) : nullptr;
    if (!b.gpu || !r || !r->width || !r->height) return 0;
    const uint32_t samples = std::max(1u, D3d9SampleCount(r->format, r->multisample, r->multisample_quality)); // FMT-01
    auto it = b.gpu_depths.find(surface);
    if (it != b.gpu_depths.end() && (it->second.w != r->width || it->second.h != r->height || it->second.samples != samples)) { // Reset changed it
        b.gpu->DestroyDepthStencil(it->second.handle);
        b.gpu_depths.erase(it);
        it = b.gpu_depths.end();
    }
    if (it != b.gpu_depths.end()) return it->second.handle;
    Bridge::GpuDepth g;
    g.handle = b.gpu->CreateDepthStencil(r->width, r->height, samples);
    if (!g.handle && samples > 1) g.handle = b.gpu->CreateDepthStencil(r->width, r->height);
    if (!g.handle) return 0;
    g.w = r->width;
    g.h = r->height;
    g.samples = samples;
    b.gpu_depths.emplace(surface, g);
    return g.handle;
}

// GPU target brought up to date with the CPU mirror (before a GPU draw / clear / sample).
Bridge::GpuTarget* SyncToGpu(Bridge& b, uint32_t surface) {
    Bridge::GpuTarget* g = GpuTargetFor(b, surface);
    if (!g || !g->cpu_newer) return g;
    softraster::Target& t = TargetFor(b, surface);
    if (t.color.size() != static_cast<size_t>(g->w) * g->h) return nullptr;
    const bool depth = g->cpu_depth && t.depth.size() == t.color.size();
    if (!b.gpu->WriteRenderTarget(g->handle, t.color.data(), depth ? t.depth.data() : nullptr, GpuDepthFor(b, b.dev.depth_stencil)))
        return nullptr;
    g->cpu_newer = false;
    g->cpu_depth = false;
    return g;
}

// CPU mirror (and the texture level it belongs to) brought up to date with the GPU.
// need_depth false (LockRect and the CPU copies read only the colour): the depth stays behind
// (depth_behind) until a caller that needs it, the reference rasterizer, asks. Without the depth
// a colour the GPU only cleared comes back with no wait (MetalBackend::ReadRenderTarget): the
// GPU flush of Sims 2 (0x6a50c0: Clear of a 16x16 target then LockRect) waited for the whole
// frame on every call (sample of the pet creator: ~340 of 2022 samples in WaitSerial).
void SyncToCpu(Bridge& b, uint32_t surface, bool need_depth) {
    auto it = b.gpu_targets.find(surface);
    if (!b.gpu || it == b.gpu_targets.end()) return;
    Bridge::GpuTarget& g = it->second;
    if (!g.gpu_newer && !(need_depth && g.depth_behind)) return;
    softraster::Target& t = TargetFor(b, surface);
    if (t.color.size() != static_cast<size_t>(g.w) * g.h) return;
    const bool has_depth = t.depth.size() == t.color.size();
    const bool depth = need_depth && has_depth;
    const uint64_t ds = GpuDepthFor(b, b.dev.depth_stencil);
    if (!g.gpu_newer) {
        // The colour is current (or newer) on the CPU: only the depth comes back.
        std::vector<uint32_t> color(t.color.size());
        if (has_depth && !b.gpu->ReadRenderTarget(g.handle, color.data(), t.depth.data(), ds)) return;
        g.depth_behind = false;
        return;
    }
    if (!b.gpu->ReadRenderTarget(g.handle, t.color.data(), depth ? t.depth.data() : nullptr, ds))
        return;
    g.gpu_newer = false;
    g.depth_behind = has_depth && !depth;
    WriteBackTarget(b, surface, t);
}

void MarkCpuWrite(Bridge& b, uint32_t surface) {
    auto it = b.gpu_targets.find(surface);
    if (it == b.gpu_targets.end()) return;
    it->second.cpu_newer = true;
    it->second.cpu_depth = !it->second.depth_behind; // a depth left behind is not newer than the GPU's
    it->second.gpu_newer = false;
}

GpuTextureType GpuTypeOf(Kind k) {
    return k == Kind::CubeTexture ? GpuTextureType::Cube : k == Kind::VolumeTexture ? GpuTextureType::Volume : GpuTextureType::Tex2D;
}

// A texture, cube texture or volume texture on the GPU with every level (6 faces of a cube, the
// depth slices of a volume) current. 0 = none: the sampler reads white, like the reference
// rasterizer. D3DUSAGE_AUTOGENMIPMAP: the game sees one level (GetLevelCount() == 1); the GPU
// copy holds the full chain, rebuilt from level 0 whenever it changes.
uint64_t GpuTextureFor(Bridge& b, uint32_t tex_obj) {
    Res* tex = tex_obj ? b.Find(tex_obj) : nullptr;
    if (!tex || (tex->kind != Kind::Texture && tex->kind != Kind::CubeTexture && tex->kind != Kind::VolumeTexture)) return 0;
    // Render-to-texture: a level 0 drawn on the GPU is sampled in place (no copy).
    if (tex->kind == Kind::Texture && !tex->children.empty() && tex->children[0] && b.gpu_targets.count(tex->children[0])) {
        Bridge::GpuTarget* g = SyncToGpu(b, tex->children[0]);
        return g ? g->handle : 0;
    }
    bool locked = false;
    for (uint32_t m : tex->mem) locked |= m != 0;
    // A8 and A4R4G4B4 are native, but Metal has no sRGB A4R4G4B4 and gives those formats another
    // border colour: a texture sampled with either stays a 32-bit one from then on.
    const bool small_format = tex->format == 28u || tex->format == 26u;
    if (small_format && !tex->tex_decode) {
        for (uint32_t s = 0; s < 16u; ++s) {
            if (b.dev.textures[s] != tex_obj) continue;
            const auto& smp = b.dev.sampler[s];
            if (smp[1] == 4u || smp[2] == 4u || smp[3] == 4u || (tex->format == 26u && smp[11])) tex->tex_decode = true;
        }
    }
    const bool native = small_format && !tex->tex_decode && !(tex->usage & kUsageAutoGenMipmap);
    Bridge::GpuTex& g = b.gpu_textures[tex_obj];
    if (g.handle && g.gen == tex->gen && !locked && !(tex->tex_decode && g.fmt != GpuTextureFormat::BGRA8)) return g.handle;

    const GpuTextureType type = GpuTypeOf(tex->kind);
    const bool volume = type == GpuTextureType::Volume;
    const uint32_t w = tex->width, h = tex->height, depth = volume ? std::max(1u, tex->depth) : 1u, fmt = tex->format;
    const uint32_t levels = std::max(1u, tex->levels), faces = type == GpuTextureType::Cube ? 6u : 1u;
    GpuTextureFormat gf = GpuTextureFormat::BGRA8;
    bool decode = false;
    const bool bc = b.gpu->SupportsBCTextures() && !volume; // volume DXTn: decoded per slice
    if (fmt == 21u) gf = GpuTextureFormat::BGRA8;
    else if (fmt == 22u) gf = GpuTextureFormat::BGRX8;
    else if (bc && fmt == FourCC('D', 'X', 'T', '1')) gf = GpuTextureFormat::BC1;
    else if (bc && (fmt == FourCC('D', 'X', 'T', '2') || fmt == FourCC('D', 'X', 'T', '3'))) gf = GpuTextureFormat::BC2;
    else if (bc && (fmt == FourCC('D', 'X', 'T', '4') || fmt == FourCC('D', 'X', 'T', '5'))) gf = GpuTextureFormat::BC3;
    else if (native) gf = fmt == 28u ? GpuTextureFormat::A8 : GpuTextureFormat::BGRA4;
    else decode = true; // other 16-bit, luminance, R8G8B8...: decoded once per change, as the reference rasterizer reads them
    const bool autogen = (tex->usage & kUsageAutoGenMipmap) && !volume && gf != GpuTextureFormat::BC1 &&
                         gf != GpuTextureFormat::BC2 && gf != GpuTextureFormat::BC3;

    std::vector<std::vector<uint8_t>> keep;
    if (!SubData(b, *tex, 0, keep)) return 0; // level 0 never written
    if (!g.handle || g.w != w || g.h != h || g.depth != depth || g.levels != levels || g.fmt != gf || g.type != type ||
        g.autogen != autogen) {
        if (g.handle) b.gpu->DestroyTexture2D(g.handle);
        g = Bridge::GpuTex{};
        GpuTextureDesc desc;
        desc.type = type;
        desc.width = w; desc.height = h; desc.depth = depth;
        desc.levels = autogen ? 0u : levels;
        desc.format = gf;
        desc.autogen_mipmaps = autogen;
        g.handle = b.gpu->CreateTexture(desc);
        if (!g.handle) return 0;
        g.w = w; g.h = h; g.depth = depth; g.levels = levels; g.fmt = gf; g.type = type; g.autogen = autogen;
    }
    // Only the dirty region, in the levels that changed, when the GPU copy is at the state the
    // region starts from; else everything.
    const bool partial = !locked && tex->pool < 2u && g.gen != 0u && g.gen == tex->tex_base && tex->tex_gen == tex->gen;
    static const std::vector<GpuTextureBox> kNone;
    const FormatInfo fi = GetFormatInfo(fmt);
    std::vector<uint8_t> packed;
    std::vector<uint32_t> decoded, px;
    for (uint32_t f = 0; f < faces; ++f) {
        for (uint32_t l = 0; l < levels; ++l) {
            const uint32_t sub = f * levels + l;
            if (partial && (sub >= tex->tex_written.size() || !tex->tex_written[sub])) continue;
            const std::vector<uint8_t>* data = SubData(b, *tex, sub, keep);
            if (!data) continue; // never written: left as it was (undefined, as in D3D9)
            const GpuTextureBox whole = Bridge::LevelBox(*tex, l);
            const SurfaceLayout lay = Layout(fmt, whole.x1, whole.y1);
            if (data->size() < static_cast<size_t>(lay.bytes) * whole.z1) continue;
            auto upload = [&](const GpuTextureBox& bx) -> bool {
                const uint32_t bw = bx.x1 - bx.x0, bh = bx.y1 - bx.y0, bd = bx.z1 - bx.z0;
                if (g_d3d9_stats.every) {
                    ++g_d3d9_stats.tex_up_count;
                    g_d3d9_stats.tex_up_bytes += decode ? uint64_t{bw} * bh * bd * 4u : uint64_t{Layout(fmt, bw, bh).bytes} * bd;
                }
                const uint8_t* first = data->data() + static_cast<size_t>(bx.z0) * lay.bytes +
                                       static_cast<size_t>(bx.y0 / fi.block_dim) * lay.pitch + static_cast<size_t>(bx.x0 / fi.block_dim) * fi.block_bytes;
                if (!decode) {
                    b.gpu->UploadTextureRegion(g.handle, l, f, bx, first, lay.pitch, lay.bytes);
                    return true;
                }
                const SurfaceLayout bl = Layout(fmt, bw, bh); // the box on its own, tightly packed
                const size_t slice_px = static_cast<size_t>(bw) * bh;
                decoded.clear();
                for (uint32_t z = 0; z < bd; ++z) {
                    const uint8_t* src = first + static_cast<size_t>(z) * lay.bytes;
                    if (bl.pitch != lay.pitch) {
                        packed.resize(bl.bytes);
                        for (uint32_t y = 0; y < bl.rows; ++y) std::memcpy(packed.data() + size_t{y} * bl.pitch, src + size_t{y} * lay.pitch, bl.pitch);
                        src = packed.data();
                    }
                    if (!softraster::DecodeTexture(softraster::Texture{bw, bh, fmt, src, bl.bytes}, px) || px.size() < slice_px) return false;
                    if (bd > 1u) decoded.insert(decoded.end(), px.begin(), px.begin() + static_cast<std::ptrdiff_t>(slice_px));
                }
                b.gpu->UploadTextureRegion(g.handle, l, f, bx, bd > 1u ? decoded.data() : px.data(), bw * 4u, static_cast<uint32_t>(slice_px * 4u));
                return true;
            };
            // The whole level when that is cheaper, unless it would show bytes the game did not mark.
            if (!partial || (!tex->tex_hidden && !b.gpu->TextureRegionIsCheap(g.handle))) {
                if (!upload(whole) && l == 0 && f == 0) return 0;
                continue;
            }
            const std::vector<GpuTextureBox>& boxes = f < tex->tex_boxes.size() ? tex->tex_boxes[f] : kNone;
            for (const GpuTextureBox& bx : boxes) upload(Bridge::ToLevel(*tex, l, bx));
        }
    }
    if (autogen) b.gpu->GenerateMipmaps(g.handle);
    g.gen = tex->gen;
    if (tex->pool < 2u) {
        if (!partial) tex->tex_hidden = false;
        Bridge::ClearTexDirty(*tex);
        tex->tex_base = tex->gen;
        if (locked) tex->tex_gen = 0; // staging bytes went up: the next Unlock uploads everything
    }
    return g.handle;
}

// D3DSAMP_* (indices 1..11) of one sampler into the GPU descriptor.
void FillSamplerState(GpuSamplerState& st, const std::array<uint32_t, 14>& smp) {
    st.address_u = smp[1]; st.address_v = smp[2]; st.address_w = smp[3];
    st.border_color = smp[4];
    st.mag_filter = smp[5]; st.min_filter = smp[6]; st.mip_filter = smp[7];
    std::memcpy(&st.lod_bias, &smp[8], sizeof(float)); // D3DSAMP_MIPMAPLODBIAS: float bits in a DWORD
    st.max_mip_level = smp[9];
    st.max_anisotropy = smp[10];
    st.srgb = smp[11];
}

// A vertex/index buffer for the GPU: persistent copy (re-uploaded when the game changed it),
// or the staging bytes while the game still holds a lock.
bool GpuBufferFor(Bridge& b, uint32_t obj, std::vector<std::vector<uint8_t>>& keep, uint64_t& handle, const void*& data, size_t& size) {
    Res* r = obj ? b.Find(obj) : nullptr;
    if (!r) return false;
    handle = 0; data = nullptr; size = 0;
    if (!r->mem.empty() && r->mem[0]) {
        const std::vector<uint8_t>* d = SubData(b, *r, 0, keep);
        if (!d) return false;
        data = d->data();
        size = d->size();
        return true;
    }
    if (r->host.empty() || r->host[0].empty()) return false;
    const std::vector<uint8_t>& h = r->host[0];
    Bridge::GpuBuf& g = b.gpu_buffers[obj];
    if (!g.handle || g.size < h.size()) {
        if (g.handle) b.gpu->DestroyBuffer(g.handle);
        g = Bridge::GpuBuf{};
        g.handle = b.gpu->CreateBuffer(h.size());
        if (!g.handle) return false;
        g.size = h.size();
    }
    if (g.gen != r->gen) {
        // Only the range locked since the last upload, with the game's DISCARD / NOOVERWRITE
        // hint; a full upload when the GPU copy is older than that run of writes.
        const bool partial = g.gen == r->dirty_base && r->gen == r->dirty_gen && r->dirty_hi > r->dirty_lo && r->dirty_hi <= h.size();
        if (g_d3d9_stats.every) {
            ++g_d3d9_stats.buf_up_count;
            g_d3d9_stats.buf_up_bytes += partial ? r->dirty_hi - r->dirty_lo : h.size();
        }
        // Every byte is new: a rename has nothing to keep, so it need not copy the old storage.
        using U = MetalBackend::BufferUpdate;
        const bool whole = partial && r->dirty_mode == U::Preserve && r->dirty_lo == 0 && r->dirty_hi == h.size();
        if (partial) b.gpu->UpdateBufferRange(g.handle, r->dirty_lo, h.data() + r->dirty_lo, r->dirty_hi - r->dirty_lo, whole ? U::Discard : r->dirty_mode);
        else b.gpu->UpdateBuffer(g.handle, h.data(), h.size());
        g.gen = r->gen;
        r->dirty_lo = r->dirty_hi = 0;
    }
    handle = g.handle;
    size = h.size();
    return true;
}

GpuVertexFormat GpuFormatFromDecl(uint32_t type) {
    switch (type) { // D3DDECLTYPE
        case 0: return GpuVertexFormat::Float1;
        case 1: return GpuVertexFormat::Float2;
        case 2: return GpuVertexFormat::Float3;
        case 3: return GpuVertexFormat::Float4;
        case 4: return GpuVertexFormat::ColorBGRA8;
        case 5: return GpuVertexFormat::UByte4;
        case 6: return GpuVertexFormat::Short2;
        case 7: return GpuVertexFormat::Short4;
        case 8: return GpuVertexFormat::UByte4N;
        case 9: return GpuVertexFormat::Short2N;
        case 10: return GpuVertexFormat::Short4N;
        case 11: return GpuVertexFormat::UShort2N;
        case 12: return GpuVertexFormat::UShort4N;
        case 13: return GpuVertexFormat::UDec3;
        case 14: return GpuVertexFormat::Dec3N;
        case 15: return GpuVertexFormat::Half2;
        case 16: return GpuVertexFormat::Half4;
        default: return GpuVertexFormat::Invalid;
    }
}

// Vertex elements of the current FVF or declaration into `out` (reused between calls).
void CurrentElements(Bridge& b, std::vector<VertexElement>& out) {
    const DeviceState& d = b.dev;
    out.clear();
    if (!(d.use_fvf || !d.vdecl)) {
        if (const Res* decl = b.Find(d.vdecl)) {
            for (size_t i = 0; i + 8 <= decl->blob.size(); i += 8) {
                const uint8_t* e = decl->blob.data() + i;
                const uint32_t stream = e[0] | (e[1] << 8);
                if (stream == 0xFF || stream == 0xFFFF) break;
                out.push_back({stream, static_cast<uint32_t>(e[2] | (e[3] << 8)), e[4], e[6], e[7]});
            }
        }
        return;
    }
    const uint32_t f = d.fvf;
    uint32_t off = 0;
    const uint32_t pos = f & 0x400Eu;
    if (pos == 0x2u) { out.push_back({0, off, 2, 0, 0}); off += 12; }                // XYZ
    else if (pos == 0x4u) { out.push_back({0, off, 3, 9, 0}); off += 16; }           // XYZRHW -> POSITIONT
    else if (pos == 0x4002u) { out.push_back({0, off, 3, 0, 0}); off += 16; }        // XYZW
    else if (pos >= 0x6u && pos <= 0xEu) { // XYZB1..B5: BLENDWEIGHT floats, the last beta may be BLENDINDICES
        out.push_back({0, off, 2, 0, 0});
        off += 12;
        const uint32_t betas = (pos - 4u) / 2u;
        const bool last_idx = (f & 0x1000u) || (f & 0x8000u); // D3DFVF_LASTBETA_UBYTE4 / LASTBETA_D3DCOLOR
        const uint32_t weights = last_idx ? betas - 1u : betas;
        if (weights > 0) out.push_back({0, off, std::min(weights, 4u) - 1u, 1, 0}); // FLOAT1..4
        off += weights * 4u;
        if (last_idx) { out.push_back({0, off, (f & 0x1000u) ? 5u : 4u, 2, 0}); off += 4; } // UBYTE4 / D3DCOLOR
    }
    if (f & 0x10u) { out.push_back({0, off, 2, 3, 0}); off += 12; } // NORMAL
    if (f & 0x20u) { out.push_back({0, off, 0, 4, 0}); off += 4; }  // PSIZE
    if (f & 0x40u) { out.push_back({0, off, 4, 10, 0}); off += 4; } // DIFFUSE
    if (f & 0x80u) { out.push_back({0, off, 4, 10, 1}); off += 4; } // SPECULAR
    const uint32_t ntex = (f >> 8) & 0xFu;
    for (uint32_t t = 0; t < ntex; ++t) {
        const uint32_t fmt = (f >> (16 + t * 2)) & 3u; // 0: 2 floats, 1: 3, 2: 4, 3: 1
        const uint32_t n = fmt == 0 ? 2u : fmt == 1 ? 3u : fmt == 2 ? 4u : 1u;
        out.push_back({0, off, n - 1u, 5, t});
        off += n * 4u;
    }
}

void MatMul4(const float* a, const float* m, float* out) { // row-major: out = a * m
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a[r * 4 + k] * m[k * 4 + c];
            out[r * 4 + c] = s;
        }
}

// ---- ProcessVertices (software vertex processing, fixed function) ---------------------------
//
// IDirect3DDevice9::ProcessVertices(SrcStartIndex, DestIndex, VertexCount, pDestBuffer,
// pVertexDecl, Flags): the bound streams go through the fixed-function geometry pipeline and
// come out as pre-transformed D3DFVF_XYZRHW / POSITIONT vertices in pDestBuffer (layout:
// pVertexDecl, or the buffer's FVF). Same order and formulas as Wine process_vertices_strided
// (dlls/wined3d/device.c): world (vertex blending: D3DRS_VERTEXBLEND weights, last weight =
// 1 - sum, D3DRS_INDEXEDVERTEXBLENDENABLE picks D3DTS_WORLDMATRIX(index); tweening with
// D3DRS_TWEENFACTOR), view, projection, then x = vp.X + (1 + x/w) * vp.Width / 2,
// y = vp.Y + (1 - y/w) * vp.Height / 2, z = vp.MinZ + z/w * (vp.MaxZ - vp.MinZ), rhw = 1/w.
// Other elements are copied (diffuse defaults to opaque white, specular to 0, as the fixed
// function pipeline does for a vertex without them) unless D3DPV_DONOTCOPYDATA.
// With a vertex shader bound see ProcessVerticesVs (CPU interpreter of macky::ir).
// Open (logged, not invented): lighting of the copied colours, texture coordinate transforms
// and generation.

uint32_t DeclTypeBytes(uint32_t type) {
    switch (type) {
        case 0: return 4; case 1: return 8; case 2: return 12; case 3: return 16;
        case 4: case 5: case 6: case 8: case 9: case 11: case 15: return 4;
        case 7: case 10: case 12: case 16: return 8;
        case 13: case 14: return 4; // UDEC3, DEC3N
        default: return 0;
    }
}

float HalfToFloatPv(uint16_t h) {
    const uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu;
    float f;
    if (exp == 0) f = std::ldexp(static_cast<float>(man), -24);
    else if (exp == 31) f = man ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
    else f = std::ldexp(static_cast<float>(man | 0x400u), static_cast<int>(exp) - 25);
    return sign ? -f : f;
}

// One D3DDECLTYPE value as a float4 with the D3D9 defaults for missing components (0, 0, 0, 1).
// D3DCOLOR reads as (R, G, B, A) from its B, G, R, A bytes.
bool ReadDeclElement(const uint8_t* p, uint32_t type, float out[4]) {
    out[0] = out[1] = out[2] = 0.0f; out[3] = 1.0f;
    auto i16 = [p](int k) { int16_t v; std::memcpy(&v, p + k * 2, 2); return v; };
    auto u16 = [p](int k) { uint16_t v; std::memcpy(&v, p + k * 2, 2); return v; };
    switch (type) {
        case 0: case 1: case 2: case 3: std::memcpy(out, p, (type + 1u) * 4u); return true;
        case 4: out[0] = p[2] / 255.0f; out[1] = p[1] / 255.0f; out[2] = p[0] / 255.0f; out[3] = p[3] / 255.0f; return true;
        case 5: for (int k = 0; k < 4; ++k) out[k] = p[k]; return true;
        case 6: out[0] = i16(0); out[1] = i16(1); return true;
        case 7: for (int k = 0; k < 4; ++k) out[k] = i16(k); return true;
        case 8: for (int k = 0; k < 4; ++k) out[k] = p[k] / 255.0f; return true;
        case 9: out[0] = std::max(-1.0f, i16(0) / 32767.0f); out[1] = std::max(-1.0f, i16(1) / 32767.0f); return true;
        case 10: for (int k = 0; k < 4; ++k) out[k] = std::max(-1.0f, i16(k) / 32767.0f); return true;
        case 11: out[0] = u16(0) / 65535.0f; out[1] = u16(1) / 65535.0f; return true;
        case 12: for (int k = 0; k < 4; ++k) out[k] = u16(k) / 65535.0f; return true;
        case 15: out[0] = HalfToFloatPv(u16(0)); out[1] = HalfToFloatPv(u16(1)); return true;
        case 16: for (int k = 0; k < 4; ++k) out[k] = HalfToFloatPv(u16(k)); return true;
        default: return false; // UDEC3, DEC3N
    }
}

uint16_t FloatToHalfPv(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t man = x & 0x7FFFFFu;
    if (((x >> 23) & 0xFFu) == 0xFFu) return static_cast<uint16_t>(sign | 0x7C00u | (man ? 0x200u : 0u)); // inf / NaN
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7C00u);                                          // overflow -> inf
    if (exp <= 0) {                                                                                       // subnormal / 0
        if (exp < -10) return static_cast<uint16_t>(sign);
        man |= 0x800000u;
        const uint32_t shift = static_cast<uint32_t>(14 - exp);
        uint32_t h = man >> shift;
        if ((man >> (shift - 1)) & 1u) ++h; // round half up
        return static_cast<uint16_t>(sign | h);
    }
    uint32_t h = sign | (static_cast<uint32_t>(exp) << 10) | (man >> 13);
    if (man & 0x1000u) ++h; // round half up (a carry into the exponent is still correct)
    return static_cast<uint16_t>(h);
}

// float4 -> any D3DDECLTYPE, the conversions of DXVK's ProcessVertices (d3d9_swvp_emu.cpp
// convertElement / packElement): FLOAT1..4 as is; D3DCOLOR / UBYTE4N clamp to 0..1 and x 255
// (D3DCOLOR stored B, G, R, A); UBYTE4 / SHORT# / UDEC3 clamp to their integer range; SHORT#N,
// USHORT#N, DEC3N clamp to -1..1 / 0..1 and scale; FLOAT16 halves. Normalized values round to
// nearest (as the D3DCOLOR path always did), integer ones truncate.
bool WriteDeclElement(uint8_t* p, uint32_t type, const float in[4]) {
    auto norm = [](float f, float lo, float scale) { return std::floor(std::clamp(f, lo, 1.0f) * scale + 0.5f); };
    auto put16 = [p](int k, int32_t v) { const uint16_t u = static_cast<uint16_t>(v); std::memcpy(p + k * 2, &u, 2); };
    switch (type) {
        case 0: case 1: case 2: case 3: std::memcpy(p, in, (type + 1u) * 4u); return true;
        case 4: {
            const uint8_t c[4] = {static_cast<uint8_t>(norm(in[2], 0, 255)), static_cast<uint8_t>(norm(in[1], 0, 255)),
                                  static_cast<uint8_t>(norm(in[0], 0, 255)), static_cast<uint8_t>(norm(in[3], 0, 255))};
            std::memcpy(p, c, 4);
            return true;
        }
        case 5: for (int k = 0; k < 4; ++k) p[k] = static_cast<uint8_t>(std::clamp(in[k], 0.0f, 255.0f)); return true;
        case 8: for (int k = 0; k < 4; ++k) p[k] = static_cast<uint8_t>(norm(in[k], 0, 255)); return true;
        case 6: case 7:
            for (int k = 0; k < (type == 6 ? 2 : 4); ++k) put16(k, static_cast<int32_t>(std::clamp(in[k], -32768.0f, 32767.0f)));
            return true;
        case 9: case 10: for (int k = 0; k < (type == 9 ? 2 : 4); ++k) put16(k, static_cast<int32_t>(norm(in[k], -1, 32767))); return true;
        case 11: case 12: for (int k = 0; k < (type == 11 ? 2 : 4); ++k) put16(k, static_cast<int32_t>(norm(in[k], 0, 65535))); return true;
        case 13: case 14: {
            uint32_t v = 0;
            for (int k = 0; k < 3; ++k) {
                const int32_t c = type == 13 ? static_cast<int32_t>(std::clamp(in[k], 0.0f, 1023.0f)) : static_cast<int32_t>(norm(in[k], -1, 511));
                v |= (static_cast<uint32_t>(c) & 0x3FFu) << (k * 10);
            }
            std::memcpy(p, &v, 4);
            return true;
        }
        case 15: case 16: for (int k = 0; k < (type == 15 ? 2 : 4); ++k) put16(k, FloatToHalfPv(in[k])); return true;
        default: return false;
    }
}

// Elements of an FVF including the blend weights (usage BLENDWEIGHT 1) and the last-beta
// blend indices (BLENDINDICES 2: UBYTE4 with D3DFVF_LASTBETA_UBYTE4, D3DCOLOR with
// D3DFVF_LASTBETA_D3DCOLOR). Returns the vertex size.
uint32_t ElementsFromFvf(uint32_t f, std::vector<VertexElement>& out) {
    out.clear();
    uint32_t off = 0;
    const uint32_t pos = f & 0x400Eu;
    if (pos == 0x2u) { out.push_back({0, off, 2, 0, 0}); off += 12; }
    else if (pos == 0x4u) { out.push_back({0, off, 3, 9, 0}); off += 16; }
    else if (pos == 0x4002u) { out.push_back({0, off, 3, 0, 0}); off += 16; }
    else if (pos >= 0x6u && pos <= 0xEu) {
        out.push_back({0, off, 2, 0, 0}); off += 12;
        uint32_t betas = (pos - 4u) / 2u;
        const bool last_ub4 = (f & 0x1000u) != 0, last_col = (f & 0x8000u) != 0;
        const uint32_t weights = (last_ub4 || last_col) ? betas - 1u : betas;
        if (weights) { out.push_back({0, off, weights - 1u, 1, 0}); off += weights * 4u; }
        if (last_ub4 || last_col) { out.push_back({0, off, last_ub4 ? 5u : 4u, 2, 0}); off += 4; }
    }
    if (f & 0x10u) { out.push_back({0, off, 2, 3, 0}); off += 12; }
    if (f & 0x20u) { out.push_back({0, off, 0, 4, 0}); off += 4; }
    if (f & 0x40u) { out.push_back({0, off, 4, 10, 0}); off += 4; }
    if (f & 0x80u) { out.push_back({0, off, 4, 10, 1}); off += 4; }
    const uint32_t ntex = (f >> 8) & 0xFu;
    for (uint32_t t = 0; t < ntex; ++t) {
        const uint32_t fmt = (f >> (16 + t * 2)) & 3u;
        const uint32_t n = fmt == 0 ? 2u : fmt == 1 ? 3u : fmt == 2 ? 4u : 1u;
        out.push_back({0, off, n - 1u, 5, t});
        off += n * 4u;
    }
    return off;
}

void ElementsFromDecl(const std::vector<uint8_t>& blob, std::vector<VertexElement>& out) {
    out.clear();
    for (size_t i = 0; i + 8 <= blob.size(); i += 8) {
        const uint8_t* e = blob.data() + i;
        const uint32_t stream = e[0] | (e[1] << 8);
        if (stream == 0xFF || stream == 0xFFFF) break;
        out.push_back({stream, static_cast<uint32_t>(e[2] | (e[3] << 8)), e[4], e[6], e[7]});
    }
}

const VertexElement* FindElement(const std::vector<VertexElement>& els, uint32_t usage, uint32_t index) {
    for (const VertexElement& el : els) if (el.usage == usage && el.index == index) return &el;
    return nullptr;
}

void LogOncePv(const char* what) {
    static std::set<std::string> said;
    if (said.insert(what).second) std::fprintf(stderr, "[x86 D3D9] ProcessVertices: %s (open)\n", what);
}

std::string ElementDescription(const VertexElement& e);

std::string ElementList(const std::vector<VertexElement>& els) {
    std::string r;
    for (const VertexElement& e : els) r += (r.empty() ? "" : "; ") + ElementDescription(e) + " @" + std::to_string(e.offset);
    return r.empty() ? "no elements" : r;
}

// Every D3DERR_INVALIDCALL of ProcessVertices says why (Sims 2 portraits: slot85 -> 0x8876086c
// twelve times with no line, a silent branch). `key` names the reason; the first 8 of each
// reason are printed with their details.
uint32_t PvFail(const std::string& key, const std::string& detail = {}) {
    static std::map<std::string, int> said;
    if (said[key]++ < 8)
        std::fprintf(stderr, "[x86 D3D9] ProcessVertices -> D3DERR_INVALIDCALL: %s%s%s\n", key.c_str(), detail.empty() ? "" : " | ",
                     detail.c_str());
    return kInvalidCall;
}

// Output layout of ProcessVertices: the declaration, else the destination buffer's FVF.
// Fixed function: the vertex must be pre-transformed (POSITIONT#0, FLOAT4, stream 0). Wine
// (process_vertices_strided) also writes the viewport-mapped x, y, z into an XYZ destination,
// while DXVK runs its fixed-function vertex shader and copies the clip-space POSITION as is:
// the two disagree, so an XYZ destination without a shader stays D3DERR_INVALIDCALL (logged).
// With a vertex shader any layout goes (DXVK d3d9_swvp_emu.cpp: POSITION#0 takes the shader
// position as is, POSITIONT#0 through w and the viewport, the rest by semantic).
struct PvLayout {
    std::vector<VertexElement> els;
    uint32_t stride = 0;
    VertexElement pos{};
};

uint32_t PvOutputLayout(Bridge& b, const Res& dst, uint32_t decl_obj, uint32_t dst_index, uint32_t count, PvLayout& L,
                        bool need_positiont) {
    const Res* decl = decl_obj ? b.Find(decl_obj) : nullptr;
    if (decl_obj && !decl) LogOncePv("output declaration not found: the destination FVF is used");
    if (decl) {
        ElementsFromDecl(decl->blob, L.els);
        for (const VertexElement& el : L.els) if (el.stream == 0) L.stride = std::max(L.stride, el.offset + DeclTypeBytes(el.type));
    } else if (dst.fvf) {
        L.stride = ElementsFromFvf(dst.fvf, L.els);
    } else {
        return PvFail("no output declaration and the destination buffer has no FVF", "dst size " + std::to_string(dst.size));
    }
    auto where = [&] { // only for the failures: this runs on every call
        return decl ? "output decl: " + ElementList(L.els) : "dst FVF " + std::to_string(dst.fvf) + ": " + ElementList(L.els);
    };
    if (need_positiont) {
        const VertexElement* p = FindElement(L.els, 9, 0); // POSITIONT
        if (!p) return PvFail("fixed function: output layout without POSITIONT#0", where());
        if (p->stream != 0) return PvFail("fixed function: output POSITIONT#0 not in stream 0", where());
        if (p->type != 3) return PvFail("fixed function: output POSITIONT#0 is not FLOAT4", where());
        L.pos = *p;
    }
    if (L.stride == 0) return PvFail("output layout with stride 0", where());
    if (uint64_t{dst_index} + count > dst.size / L.stride)
        return PvFail("destination range past the buffer",
                      "DestIndex " + std::to_string(dst_index) + " + VertexCount " + std::to_string(count) + " vertices x stride " +
                          std::to_string(L.stride) + " = " + std::to_string((uint64_t{dst_index} + count) * L.stride) + " bytes > buffer " +
                          std::to_string(dst.size) + "; " + where());
    return kOk;
}

// The bound streams as bytes (kept alive for the call) with the stream offset / stride applied.
struct PvSource {
    std::vector<std::vector<uint8_t>> keep;
    const std::vector<uint8_t>* data[16]{};
    const DeviceState* d = nullptr;

    bool Bind(Bridge& b, const std::vector<VertexElement>& els) {
        d = &b.dev;
        keep.clear();
        std::fill(std::begin(data), std::end(data), nullptr);
        keep.reserve(20); // SubData hands out pointers into `keep`: it must never reallocate
        for (const VertexElement& el : els) {
            if (el.stream >= 16 || data[el.stream]) continue;
            Res* vb = b.Find(d->streams[el.stream][0]);
            if (!vb) {
                PvFail("input stream without a vertex buffer bound", "stream " + std::to_string(el.stream) + " (" + ElementDescription(el) +
                                                                         "); input " + ElementList(els));
                return false;
            }
            data[el.stream] = SubData(b, *vb, 0, keep);
            if (!data[el.stream]) {
                PvFail("input stream buffer without data", "stream " + std::to_string(el.stream) + " size " + std::to_string(vb->size));
                return false;
            }
        }
        return true;
    }
    const uint8_t* At(const VertexElement& el, uint32_t v) const {
        if (el.stream >= 16 || !data[el.stream]) return nullptr;
        const uint64_t o = uint64_t{d->streams[el.stream][1]} + uint64_t{v} * d->streams[el.stream][2] + el.offset;
        if (o + DeclTypeBytes(el.type) > data[el.stream]->size()) return nullptr;
        return data[el.stream]->data() + o;
    }
};

// What the destination buffer holds at [dst_index, dst_index + count), the starting point of the
// output (elements nobody writes keep their bytes).
void PvStartBytes(Bridge& b, Res& dst, uint32_t dst_index, uint32_t count, uint32_t stride, std::vector<uint8_t>& out) {
    out.resize(static_cast<size_t>(count) * stride);
    size_t have = 0;
    std::vector<std::vector<uint8_t>> keep;
    if (const std::vector<uint8_t>* cur = SubData(b, dst, 0, keep)) {
        const size_t o = static_cast<size_t>(dst_index) * stride;
        if (o < cur->size()) {
            have = std::min(out.size(), cur->size() - o);
            std::memcpy(out.data(), cur->data() + o, have);
        }
    }
    if (have < out.size()) std::memset(out.data() + have, 0, out.size() - have);
}

// Copies the non-position elements of the destination layout from the source vertex (same usage
// and index), converting FLOAT / D3DCOLOR between types. Colours the source lacks default to
// opaque white / 0. `tween`: D3DVBF_TWEENING, NORMAL0 is lerped with NORMAL1 like POSITION
// (the GPU path interpolates position and normal, basic.metal kTween).
void PvCopyData(const std::vector<VertexElement>& out_els, uint32_t stride, const std::vector<VertexElement>& in_els, const PvSource& src,
                uint32_t sv, uint8_t* ov, bool tween, float tween_factor) {
    for (const VertexElement& oe : out_els) {
        if (oe.usage == 9 || oe.stream != 0) continue;
        uint8_t* op = ov + oe.offset;
        if (oe.offset + DeclTypeBytes(oe.type) > stride) continue;
        const VertexElement* ie = FindElement(in_els, oe.usage, oe.index);
        const uint8_t* ip = ie ? src.At(*ie, sv) : nullptr;
        if (tween && oe.usage == 3 && oe.index == 0 && ip && oe.type <= 3) {
            if (const VertexElement* n1 = FindElement(in_els, 3, 1)) {
                if (const uint8_t* ip1 = src.At(*n1, sv)) {
                    float na[4], nb[4];
                    if (ReadDeclElement(ip, ie->type, na) && ReadDeclElement(ip1, n1->type, nb)) {
                        for (int k = 0; k < 3; ++k) na[k] = na[k] + (nb[k] - na[k]) * tween_factor;
                        WriteDeclElement(op, oe.type, na);
                        continue;
                    }
                }
            }
        }
        if (ip && ie->type == oe.type) { std::memcpy(op, ip, DeclTypeBytes(oe.type)); continue; }
        float val[4];
        if (ip && ReadDeclElement(ip, ie->type, val)) { WriteDeclElement(op, oe.type, val); continue; }
        if (oe.usage == 10) { // COLOR0 / COLOR1 not in the input
            const float white[4] = {1, 1, 1, 1}, zero[4] = {0, 0, 0, 0};
            WriteDeclElement(op, oe.type, oe.index == 0 ? white : zero);
        }
    }
}

// Clip-space position -> POSITIONT (x, y, z, rhw) through the viewport (Wine process_vertices_strided).
// Not inlined: every caller must get the same bits, also for which of two NaNs comes out.
__attribute__((noinline)) void PvViewport(const DeviceState& d, const float clip[4], float t[4]) {
    const float vx = static_cast<float>(d.viewport[0]), vy = static_cast<float>(d.viewport[1]);
    const float vw = static_cast<float>(d.viewport[2]), vh = static_cast<float>(d.viewport[3]);
    float min_z, max_z;
    std::memcpy(&min_z, &d.viewport[4], 4);
    std::memcpy(&max_z, &d.viewport[5], 4);
    const float rhw = 1.0f / clip[3];
    t[0] = vx + (1.0f + clip[0] * rhw) * vw * 0.5f;
    t[1] = vy + (1.0f - clip[1] * rhw) * vh * 0.5f;
    t[2] = min_z + clip[2] * rhw * (max_z - min_z);
    t[3] = rhw;
}

// Into the destination buffer, recorded like an Unlock of that range (GpuBufferFor uploads it).
void PvCommit(Bridge& b, Res& dst, const std::vector<uint8_t>& out, uint32_t dst_index, uint32_t dst_stride) {
    if (dst.mem.empty()) { dst.mem.assign(1, 0u); dst.host.resize(1); }
    auto& h = dst.host[0];
    if (h.size() < dst.size) h.resize(dst.size);
    const uint32_t lo = dst_index * dst_stride, hi = lo + static_cast<uint32_t>(out.size());
    std::memcpy(h.data() + lo, out.data(), out.size());
    if (dst.mem[0]) b.exec->WriteGuestBytes(dst.mem[0] + lo, out.data(), out.size()); // locked: the game sees it too
    using U = MetalBackend::BufferUpdate;
    if (dst.dirty_lo == dst.dirty_hi || dst.dirty_gen != dst.gen) {
        dst.dirty_base = dst.gen;
        dst.dirty_lo = lo;
        dst.dirty_hi = hi;
        dst.dirty_mode = U::Preserve;
    } else {
        dst.dirty_lo = std::min(dst.dirty_lo, lo);
        dst.dirty_hi = std::max(dst.dirty_hi, hi);
        if (dst.dirty_mode != U::Discard) dst.dirty_mode = U::Preserve;
    }
    ++dst.gen;
    dst.dirty_gen = dst.gen;
}

std::vector<uint32_t> Tokens(Bridge& b, uint32_t shader);

// D3DDECLUSAGE -> the IR semantic of a shader output.
ir::IrSemantic PvUsageSemantic(uint32_t usage) {
    static const ir::IrSemantic k[] = {ir::IrSemantic::Position,  ir::IrSemantic::BlendWeight, ir::IrSemantic::BlendIndices,
                                       ir::IrSemantic::Normal,    ir::IrSemantic::PointSize,   ir::IrSemantic::TexCoord,
                                       ir::IrSemantic::Tangent,   ir::IrSemantic::Binormal,    ir::IrSemantic::TessFactor,
                                       ir::IrSemantic::PositionT, ir::IrSemantic::Color,       ir::IrSemantic::Fog,
                                       ir::IrSemantic::Depth,     ir::IrSemantic::Sample};
    return usage < 14 ? k[usage] : ir::IrSemantic::Generic;
}

constexpr const char* kPvBadInput = "vertex shader input in an unsupported declaration type (UDEC3 / DEC3N)";
constexpr const char* kPvBadOutput = "output element in an unknown declaration type";

bool SameElements(const std::vector<VertexElement>& a, const std::vector<VertexElement>& b) {
    static_assert(sizeof(VertexElement) == 5 * sizeof(uint32_t), "VertexElement compares as bytes");
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(VertexElement)) == 0);
}

// Routes, fetches and copies for this pair of layouts (the last 8 pairs of a shader are kept).
std::shared_ptr<PvPlan> PvPlanFor(Bridge::SwVertexShader& sw, const std::vector<VertexElement>& in_els, const PvLayout& L) {
    for (const std::shared_ptr<PvPlan>& p : sw.plans)
        if (p->stride == L.stride && SameElements(p->in_els, in_els) && SameElements(p->out_els, L.els)) return p;
    auto plan = std::make_shared<PvPlan>();
    plan->in_els = in_els;
    plan->out_els = L.els;
    plan->stride = L.stride;
    using Kind = PvPlan::Kind;
    for (const VertexElement& oe : L.els) {
        if (oe.stream != 0 || oe.offset + DeclTypeBytes(oe.type) > L.stride) continue;
        const bool pos = oe.index == 0 && (oe.usage == 0 || oe.usage == 9);
        const ir::IrSemantic want = PvUsageSemantic(oe.usage);
        int reg = -1;
        for (const ir::IrIoDecl& io : sw.prog.io) {
            if (io.file != ir::IrRegFile::Output || io.reg >= 16 || !(sw.written & (1u << io.reg))) continue;
            const bool match = pos ? (io.semantic_index == 0 && (io.semantic == ir::IrSemantic::Position || io.semantic == ir::IrSemantic::PositionT))
                                   : (io.semantic == want && io.semantic_index == oe.index);
            if (match) { reg = static_cast<int>(io.reg); break; }
        }
        Kind kind = Kind::Plain;
        if (pos) kind = oe.usage == 9 ? Kind::PositionT : Kind::Position;
        else if (want == ir::IrSemantic::Color) kind = Kind::Color;
        else if (want == ir::IrSemantic::Fog) kind = Kind::Fog;
        else if (want == ir::IrSemantic::PointSize) kind = Kind::PointSize;
        if (reg < 0 && !pos) {
            plan->unfed += (plan->unfed.empty() ? "" : "; ") + ElementDescription(oe);
            plan->copied.push_back(oe); // the others would be copied and then overwritten by their route
            continue;
        }
        plan->routes.push_back({oe, reg, kind});
    }
    for (const ShaderInputDecl& in : sw.info.inputs) {
        if (in.reg >= 16) continue;
        if (const VertexElement* el = FindElement(in_els, in.usage, in.usage_index)) plan->fetches.push_back({*el, in.reg});
    }
    constexpr size_t kMaxPlans = 8;
    if (sw.plans.size() < kMaxPlans) sw.plans.push_back(plan);
    else sw.plans[sw.next_plan++ % kMaxPlans] = plan;
    return plan;
}

// Shader output -> the float4 the output element stores.
inline void PvRouteValue(const DeviceState& d, PvPlan::Kind kind, const float o[4], bool clamp_colors, float val[4]) {
    switch (kind) {
        case PvPlan::Kind::PositionT: PvViewport(d, o, val); break;
        case PvPlan::Kind::Color: for (int k = 0; k < 4; ++k) val[k] = clamp_colors ? std::clamp(o[k], 0.0f, 1.0f) : o[k]; break;
        case PvPlan::Kind::Fog: val[0] = clamp_colors ? std::clamp(o[0], 0.0f, 1.0f) : o[0]; val[1] = val[2] = 0; val[3] = 1; break;
        case PvPlan::Kind::PointSize: val[0] = o[0]; val[1] = val[2] = 0; val[3] = 1; break;
        default: std::memcpy(val, o, 16); break;
    }
}

// Lanes [0, n) of a shader input from an element whose vertices sit `step` bytes apart.
void PvLoadLanes(const uint8_t* p, size_t step, uint32_t type, uint32_t n, float* const c[4]) {
    if (type <= 3) { // FLOAT1..4
        for (uint32_t k = 0; k < 4; ++k) {
            const float missing = k == 3 ? 1.0f : 0.0f;
            if (k <= type) for (uint32_t i = 0; i < n; ++i) std::memcpy(c[k] + i, p + i * step + k * 4u, 4);
            else for (uint32_t i = 0; i < n; ++i) c[k][i] = missing;
        }
        return;
    }
    for (uint32_t i = 0; i < n; ++i) {
        float v[4];
        if (!ReadDeclElement(p + i * step, type, v)) LogOncePv(kPvBadInput);
        for (uint32_t k = 0; k < 4; ++k) c[k][i] = v[k];
    }
}

// ProcessVerticesVs in batches of IrVertexBatch::kWidth, into the output bytes.
bool PvRunBatches(const DeviceState& d, Bridge::SwVertexShader& sw, const PvPlan& plan, const PvSource& src, const ir::IrInterpState& consts,
                  uint32_t src_start, uint32_t count, bool no_copy, uint8_t* out) {
    constexpr uint32_t kW = ir::IrVertexBatch::kWidth;
    ir::IrVertexBatch& batch = *sw.batch;
    const bool clamp_colors = sw.prog.model_major < 3;
    batch.Begin(consts, count);
    for (uint32_t done = 0; done < count; done += kW) {
        const uint32_t n = std::min(kW, count - done), sv = src_start + done;
        for (const PvPlan::Fetch& f : plan.fetches) {
            float* const c[4] = {batch.In(f.reg, 0), batch.In(f.reg, 1), batch.In(f.reg, 2), batch.In(f.reg, 3)};
            // A vertex past the end of its stream reads zeros. Offsets only grow with the vertex.
            const uint8_t* p = src.At(f.el, sv);
            uint32_t valid = n;
            while (valid && !src.At(f.el, sv + valid - 1u)) --valid;
            if (valid < n) {
                // Two declarations can name one register: keep what the earlier one read there.
                bool first = true;
                for (const PvPlan::Fetch& g : plan.fetches) { if (&g == &f) break; first &= g.reg != f.reg; }
                if (first) for (float* x : c) std::memset(x + valid, 0, (n - valid) * sizeof(float));
            }
            if (valid) PvLoadLanes(p, d.streams[f.el.stream][2], f.el.type, valid, c);
        }
        std::string err;
        if (!batch.Run(n, &err)) { PvFail("vertex shader failed on the CPU", err); return false; }
        uint8_t* ov = out + static_cast<size_t>(done) * plan.stride;
        if (!no_copy && !plan.copied.empty())
            for (uint32_t i = 0; i < n; ++i) PvCopyData(plan.copied, plan.stride, plan.in_els, src, sv + i, ov + size_t{i} * plan.stride, false, 0.0f);
        for (const PvPlan::Route& r : plan.routes) {
            uint8_t* op = ov + r.el.offset;
            static const std::array<float, kW> kZeros{};
            static const std::array<float, kW> kOnes = [] { std::array<float, kW> x; x.fill(1.0f); return x; }();
            const float* o[4] = {kZeros.data(), kZeros.data(), kZeros.data(), kOnes.data()}; // a position the shader never wrote
            if (r.reg >= 0) for (uint32_t k = 0; k < 4; ++k) o[k] = batch.Out(static_cast<uint32_t>(r.reg), k);
            if (r.el.type <= 3 && (r.kind == PvPlan::Kind::Plain || r.kind == PvPlan::Kind::Position)) {
                for (uint32_t k = 0; k <= r.el.type; ++k)
                    for (uint32_t i = 0; i < n; ++i) std::memcpy(op + size_t{i} * plan.stride + k * 4u, o[k] + i, 4);
                continue;
            }
            for (uint32_t i = 0; i < n; ++i) {
                const float in[4] = {o[0][i], o[1][i], o[2][i], o[3][i]};
                float val[4];
                PvRouteValue(d, r.kind, in, clamp_colors, val);
                if (!WriteDeclElement(op + size_t{i} * plan.stride, r.el.type, val)) LogOncePv(kPvBadOutput);
            }
        }
    }
    return true;
}

// ProcessVertices with a vertex shader bound: the shader runs on the CPU (macky::ir interpreter,
// the same IR the GPU path translates to MSL) over the bound streams. Each element of the output
// layout (stream 0) takes the shader output of the same semantic and index, as DXVK's
// ProcessVertices does (d3d9_device.cpp ProcessVertices + d3d9_swvp_emu.cpp ProcessElement):
// POSITION#0 and POSITIONT#0 come from the shader position; only POSITIONT gets the divide by w
// and the viewport (x = X + (1 + x/w) W/2, y = Y + (1 - y/w) H/2, z = MinZ + z/w (MaxZ - MinZ),
// rhw = 1/w), POSITION is copied as is (a skinning "preprocess vertex program" writes the
// untransformed position, plus NORMAL / TANGENT / TEXCOORD, for another shader to draw). Then
// the value is converted to the element type (WriteDeclElement). vs_1_x / vs_2_x outputs carry
// their fixed semantics (oPos, oD#, oT#, oFog, oPts) and follow the same rule; their oD# / oFog
// saturate. Elements no shader output feeds are copied from the source vertex (same usage and
// index) unless D3DPV_DONOTCOPYDATA. vs_3_0 needs an output declaration (DXVK, d3d9 docs).
// Skinning of Sims 2 portraits: bone palette in c[a0.x + n].
uint32_t ProcessVerticesVs(Bridge& b, const uint32_t* a, Res& dst) {
    DeviceState& d = b.dev;
    const uint32_t src_start = a[1], dst_index = a[2], count = a[3], decl_obj = a[5], flags = a[6];
    constexpr uint32_t kPvDoNotCopyData = 1u;

    std::shared_ptr<Bridge::SwVertexShader>& slot = b.sw_vs[d.vs];
    if (!slot) {
        slot = std::make_shared<Bridge::SwVertexShader>();
        const std::vector<uint32_t> tokens = Tokens(b, d.vs);
        std::string err;
        if (tokens.empty()) err = "no bytecode";
        // The whole constant file of the device (8192 registers with software vertex processing):
        // the bone palette of a preprocess shader can sit past c255.
        else if (!D3D9ShaderTranslator().LowerBytecode(tokens.data(), tokens.size(), &slot->prog, &slot->info, d.vs_f_max))
            err = slot->info.error;
        if (err.empty()) {
            slot->runner = std::make_unique<ir::IrVertexRunner>(slot->prog);
            err = slot->runner->Unsupported();
        }
        if (!err.empty()) { slot->runner.reset(); slot->error = err; }
        else {
            slot->written = ir::IrWrittenOutputs(slot->prog);
            slot->batch = std::make_unique<ir::IrVertexBatch>(*slot->runner);
            if (!slot->batch->Supported()) {
                std::fprintf(stderr, "[x86 D3D9] ProcessVertices: vertex shader runs one vertex at a time (%s)\n", slot->batch->Unsupported().c_str());
                slot->batch.reset();
            }
        }
    }
    if (!slot->runner) return PvFail("vertex shader cannot run on the CPU", slot->error);
    Bridge::SwVertexShader& sw = *slot;
    if (sw.prog.model_major >= 3 && !decl_obj) return PvFail("vs_3_0 without an output declaration (pVertexDecl NULL)");

    // Kept between calls (one guest thread): the layouts and the output bytes.
    static thread_local PvLayout L;
    static thread_local std::vector<VertexElement> in_els;
    static thread_local PvSource src;
    static thread_local std::vector<uint8_t> out;
    L.els.clear();
    L.stride = 0;
    if (PvOutputLayout(b, dst, decl_obj, dst_index, count, L, false) != kOk) return kInvalidCall;
    CurrentElements(b, in_els);
    if (!src.Bind(b, in_els)) return kInvalidCall;

    const std::shared_ptr<PvPlan> plan_ref = PvPlanFor(sw, in_els, L);
    PvPlan& plan = *plan_ref;
    const bool no_copy = (flags & kPvDoNotCopyData) != 0;
    if (bool& said_plan = plan.said[no_copy][decl_obj != 0]; !said_plan) {
        said_plan = true;
        // Once per shader model and layout: what the next run's log confirms (POSITION as is).
        static std::set<std::string> said;
        std::string what = "vs_" + std::to_string(sw.prog.model_major) + "_" + std::to_string(sw.prog.model_minor) + " -> " +
                           (decl_obj ? "output decl: " : "dst FVF: ") + ElementList(L.els);
        if (!plan.unfed.empty())
            what += " | not written by the shader (" + std::string(no_copy ? "left as is" : "copied from the input") + "): " + plan.unfed;
        if (said.insert(what).second) std::fprintf(stderr, "[x86 D3D9] ProcessVertices: %s\n", what.c_str());
    }
    const bool clamp_colors = sw.prog.model_major < 3; // oD# / oFog saturate in vs_1_x / vs_2_x

    PvStartBytes(b, dst, dst_index, count, L.stride, out);
    ir::IrInterpState st;
    st.const_f = d.vs_f.data();
    st.const_f_count = static_cast<uint32_t>(d.vs_f.size() / 4);
    st.const_i = d.vs_i;
    st.const_b = d.vs_b;
    if (sw.batch && !g_d3d9_pv_scalar && uint64_t{src_start} + count <= 0x100000000ull) {
        if (!PvRunBatches(d, sw, plan, src, st, src_start, count, no_copy, out.data())) return kInvalidCall;
        PvCommit(b, dst, out, dst_index, L.stride);
        return kOk;
    }
    for (uint32_t v = 0; v < count; ++v) {
        const uint32_t sv = src_start + v;
        std::memset(st.in, 0, sizeof(st.in));
        std::memset(st.out, 0, sizeof(st.out));
        for (const PvPlan::Fetch& f : plan.fetches) {
            const uint8_t* p = src.At(f.el, sv);
            if (p && !ReadDeclElement(p, f.el.type, st.in[f.reg])) LogOncePv(kPvBadInput);
        }
        std::string err;
        if (!sw.runner->Run(st, &err)) return PvFail("vertex shader failed on the CPU", err);
        uint8_t* ov = out.data() + static_cast<size_t>(v) * L.stride;
        if (!no_copy) PvCopyData(plan.copied, L.stride, in_els, src, sv, ov, false, 0.0f);
        for (const PvPlan::Route& r : plan.routes) {
            static const float kNoPos[4] = {0, 0, 0, 1};
            float val[4];
            PvRouteValue(d, r.kind, r.reg >= 0 ? st.out[r.reg] : kNoPos, clamp_colors, val);
            if (!WriteDeclElement(ov + r.el.offset, r.el.type, val)) LogOncePv(kPvBadOutput);
        }
    }
    PvCommit(b, dst, out, dst_index, L.stride);
    return kOk;
}

uint32_t ProcessVerticesImpl(Bridge& b, const uint32_t* a) {
    DeviceState& d = b.dev;
    const uint32_t src_start = a[1], dst_index = a[2], count = a[3], dst_obj = a[4], decl_obj = a[5], flags = a[6];
    constexpr uint32_t kPvDoNotCopyData = 1u;
    Res* dst = b.Find(dst_obj);
    if (!dst) return PvFail("pDestBuffer is not a known object", "object " + std::to_string(dst_obj));
    if (dst->kind != Kind::VertexBuffer) return PvFail("pDestBuffer is not a vertex buffer", "kind " + std::to_string(static_cast<int>(dst->kind)));
    if (count == 0) return kOk;
    if (d.vs) return ProcessVerticesVs(b, a, *dst);

    PvLayout L;
    if (PvOutputLayout(b, *dst, decl_obj, dst_index, count, L, true) != kOk) return kInvalidCall;

    // Input layout and stream bytes.
    std::vector<VertexElement> in_els;
    if (d.use_fvf || !d.vdecl) ElementsFromFvf(d.fvf, in_els);
    else if (const Res* decl = b.Find(d.vdecl)) ElementsFromDecl(decl->blob, in_els);
    const VertexElement* in_pos = FindElement(in_els, 0, 0);
    if (!in_pos) return PvFail("fixed function: input layout without POSITION#0", ElementList(in_els));
    PvSource src;
    if (!src.Bind(b, in_els)) return kInvalidCall;
    auto elem_ptr = [&src](const VertexElement& el, uint32_t v) { return src.At(el, v); };

    const uint32_t blend = RsOr(d, 151, 0);          // D3DRS_VERTEXBLEND
    const bool indexed = RsOr(d, 167, 0) != 0;      // D3DRS_INDEXEDVERTEXBLENDENABLE
    uint32_t tween_bits = RsOr(d, 170, 0);           // D3DRS_TWEENFACTOR (float)
    float tween = 0.0f;
    std::memcpy(&tween, &tween_bits, 4);
    const uint32_t nweights = (blend >= 1u && blend <= 3u) ? blend : 0u; // 0WEIGHTS (256): one matrix
    const VertexElement* in_w = FindElement(in_els, 1, 0);
    const VertexElement* in_i = FindElement(in_els, 2, 0);
    const VertexElement* in_pos1 = FindElement(in_els, 0, 1);
    if (blend == 255u && !in_pos1) return PvFail("fixed function: D3DVBF_TWEENING without POSITION#1 in the input", ElementList(in_els));
    if (RsOr(d, 137, 1) != 0 && (FindElement(L.els, 10, 0) || FindElement(L.els, 10, 1)) && FindElement(in_els, 3, 0))
        LogOncePv("D3DRS_LIGHTING: colours copied unlit");
    float vp_mat[16];
    MatMul4(Transform(d, 2).data(), Transform(d, 3).data(), vp_mat); // view * projection

    std::vector<uint8_t> out;
    PvStartBytes(b, *dst, dst_index, count, L.stride, out);
    for (uint32_t v = 0; v < count; ++v) {
        const uint32_t sv = src_start + v;
        const uint8_t* pp = elem_ptr(*in_pos, sv);
        if (!pp) return PvFail("fixed function: source vertex past its stream", "SrcStartIndex + " + std::to_string(v) + " = " + std::to_string(sv));
        float p[4];
        ReadDeclElement(pp, in_pos->type, p);
        if (blend == 255u) {
            float p1[4];
            const uint8_t* pp1 = elem_ptr(*in_pos1, sv);
            if (!pp1) return PvFail("fixed function: POSITION#1 past its stream", "vertex " + std::to_string(sv));
            ReadDeclElement(pp1, in_pos1->type, p1);
            for (int k = 0; k < 3; ++k) p[k] = p[k] + (p1[k] - p[k]) * tween;
        }
        float weights[4] = {0, 0, 0, 0}, idx[4] = {0, 1, 2, 3};
        if (nweights && in_w) if (const uint8_t* wp = elem_ptr(*in_w, sv)) ReadDeclElement(wp, in_w->type, weights);
        if (indexed && in_i) {
            if (const uint8_t* ip = elem_ptr(*in_i, sv)) {
                if (in_i->type == 4) { idx[0] = ip[2]; idx[1] = ip[1]; idx[2] = ip[0]; idx[3] = ip[3]; } // D3DCOLOR: R, G, B, A bytes
                else {
                    ReadDeclElement(ip, in_i->type, idx);
                    // UBYTE4N reads as 0..1: the index is that value * 255 (the GPU path scales
                    // BLENDINDICES by 255 for D3DCOLOR and UBYTE4N, metal_backend.mm misc[1]).
                    if (in_i->type == 8) for (float& f : idx) f = std::floor(f * 255.0f + 0.5f);
                }
            }
        }
        float world[4] = {0, 0, 0, 0}, last = 1.0f;
        for (uint32_t k = 0; k <= nweights; ++k) {
            const float wk = k < nweights ? weights[k] : last;
            if (k < nweights) last -= weights[k];
            const uint32_t mi = indexed ? static_cast<uint32_t>(idx[k]) : k;
            const float* m = Transform(d, 256u + mi).data();
            for (int c = 0; c < 4; ++c) world[c] += wk * (p[0] * m[c] + p[1] * m[4 + c] + p[2] * m[8 + c] + p[3] * m[12 + c]);
        }
        float clip[4];
        for (int c = 0; c < 4; ++c)
            clip[c] = world[0] * vp_mat[c] + world[1] * vp_mat[4 + c] + world[2] * vp_mat[8 + c] + world[3] * vp_mat[12 + c];
        float t[4];
        PvViewport(d, clip, t);
        uint8_t* ov = out.data() + static_cast<size_t>(v) * L.stride;
        std::memcpy(ov + L.pos.offset, t, 16);
        if (flags & kPvDoNotCopyData) continue;
        PvCopyData(L.els, L.stride, in_els, src, sv, ov, blend == 255u, tween);
    }
    PvCommit(b, *dst, out, dst_index, L.stride);
    return kOk;
}


// D3DDECLTYPE / D3DDECLUSAGE names for the discard log ("UDEC3 (13) as NORMAL#0, stream 0").
std::string ElementDescription(const VertexElement& e) {
    static const char* const kTypes[] = {"FLOAT1", "FLOAT2", "FLOAT3", "FLOAT4", "D3DCOLOR", "UBYTE4", "SHORT2", "SHORT4",
                                         "UBYTE4N", "SHORT2N", "SHORT4N", "USHORT2N", "USHORT4N", "UDEC3", "DEC3N",
                                         "FLOAT16_2", "FLOAT16_4", "UNUSED"};
    static const char* const kUsages[] = {"POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE", "TEXCOORD", "TANGENT",
                                          "BINORMAL", "TESSFACTOR", "POSITIONT", "COLOR", "FOG", "DEPTH", "SAMPLE"};
    std::string r = e.type < 18 ? kTypes[e.type] : "type?";
    r += " (" + std::to_string(e.type) + ") as ";
    r += e.usage < 14 ? kUsages[e.usage] : "usage?";
    r += "#" + std::to_string(e.index) + ", stream " + std::to_string(e.stream);
    return r;
}

// Cause recorded when the shader object failed (GpuShaderFor), for the draws that depend on it.
std::string FailedShaderCause(Bridge& b, uint32_t obj) {
    auto it = b.gpu_shaders.find(obj);
    return it == b.gpu_shaders.end() || it->second.fail_cause.empty() ? std::string("shader not translatable") : it->second.fail_cause;
}

// The shader object translated and compiled for Metal, once per object (nullptr: it stays on
// the reference rasterizer; the backend logs why once per bytecode).
const Bridge::GpuShader* GpuShaderFor(Bridge& b, uint32_t obj) {
    auto it = b.gpu_shaders.find(obj);
    if (it == b.gpu_shaders.end()) {
        Bridge::GpuShader sh;
        const std::vector<uint32_t> tokens = Tokens(b, obj);
        GpuShaderInfo info;
        if (!tokens.empty()) sh.handle = b.gpu->CreateShader(tokens.data(), tokens.size(), &info);
        sh.sampler_mask = info.sampler_mask;
        sh.cube_mask = info.sampler_cube_mask;
        sh.volume_mask = info.sampler_volume_mask;
        ++b.shaders_created;
        if (!sh.handle) {
            // SH-01: the cause, grouped as "<profile>: <what the translator rejected>"; the text after
            // " @" (opcode#index) stays in the example. The backend logs the full message once per bytecode.
            ++b.shaders_failed;
            std::string full = "empty shader bytecode";
            std::string profile = "shader";
            if (!tokens.empty()) {
                const TranslatedShader tr = D3D9ShaderTranslator().TranslateBytecode(tokens.data(), tokens.size(), "macky_probe");
                if (!tr.profile.empty()) profile = tr.profile;
                full = tr.success ? "translated but Metal compilation failed (see the [macky-core] log)" : tr.error;
            }
            const size_t at = full.find(" @");
            sh.fail_cause = profile + ": " + (at == std::string::npos ? full : full.substr(0, at));
            Bridge::DiscardCause& dc = b.discard_causes[sh.fail_cause];
            if (dc.shaders++ == 0) { dc.first_frame = b.dev.frames + 1; dc.example = full; }
            b.discard_new = true;
        }
        it = b.gpu_shaders.emplace(obj, sh).first;
    }
    return it->second.handle ? &it->second : nullptr;
}

// Rebuilds the sections of the cached draw descriptor whose state groups changed (DirtyBits).
// Each section writes every field it owns, so the result equals building it from scratch.
// Order matters: later sections read what earlier ones derived (prog_vs, lighting_enabled).
void RefreshDrawCache(Bridge& b) {
    const uint32_t m = b.dirty;
    if (!m) return;
    b.dirty = 0;
    DeviceState& d = b.dev;
    DrawCache& c = b.draw_cache;
    GpuDrawDesc& g = c.base;
    auto rs_f = [&d](uint32_t state, float def) {
        uint32_t bits = 0;
        if (!d.render_states.Find(state, bits)) return def;
        float f;
        std::memcpy(&f, &bits, 4);
        return f;
    };

    // ---- Vertex layout: the whole declaration for a vertex shader, FF attribute slots otherwise.
    // POSITIONT vertices skip the vertex shader (as the reference rasterizer draws them).
    if (m & (kDirtyVertexFormat | kDirtyShaders)) {
        CurrentElements(b, c.elements);
        bool pretransformed = false;
        for (const VertexElement& e : c.elements) pretransformed |= e.usage == 9;
        c.prog_vs = d.vs && !pretransformed;
        for (GpuVertexAttribute& at : g.attrs) at = GpuVertexAttribute{};
        for (GpuVertexElement& el : g.elements) el = GpuVertexElement{};
        g.element_count = 0;
        g.pretransformed = false;
        c.layout_err = nullptr;
        c.layout_detail.clear();
        for (const VertexElement& e : c.elements) {
            if (c.prog_vs) {
                const GpuVertexFormat f = GpuFormatFromDecl(e.type);
                if (f == GpuVertexFormat::Invalid) { c.layout_err = "vertex element type"; c.layout_detail = ElementDescription(e); break; }
                if (e.stream >= kGpuMaxStreams) { c.layout_err = "vertex stream"; c.layout_detail = ElementDescription(e); break; }
                if (g.element_count >= kGpuMaxElements) { c.layout_err = "vertex declaration size"; c.layout_detail = std::to_string(c.elements.size()) + " elements (max " + std::to_string(kGpuMaxElements) + ")"; break; }
                g.elements[g.element_count++] = {f, e.stream, e.offset, e.usage, e.index};
                continue;
            }
            int slot = -1;
            if ((e.usage == 0 || e.usage == 9) && e.index == 0) { slot = kGpuAttrPosition; if (e.usage == 9) g.pretransformed = true; }
            else if (e.usage == 10 && e.index < 2) slot = static_cast<int>(kGpuAttrColor0 + e.index);
            else if (e.usage == 5 && e.index < kGpuMaxTexCoords) slot = static_cast<int>(kGpuAttrTex0 + e.index);
            else if (e.usage == 3 && e.index == 0) slot = kGpuAttrNormal;    // D3DDECLUSAGE_NORMAL (lighting, texgen)
            else if (e.usage == 4 && e.index == 0) slot = kGpuAttrPointSize; // D3DDECLUSAGE_PSIZE
            else if (e.usage == 1 && e.index == 0) slot = kGpuAttrBlendWeight; // D3DDECLUSAGE_BLENDWEIGHT
            else if (e.usage == 2 && e.index == 0) slot = kGpuAttrBlendIndices; // D3DDECLUSAGE_BLENDINDICES
            else if (e.usage == 0 && e.index == 1) slot = kGpuAttrPosition1;    // second position (D3DVBF_TWEENING)
            else if (e.usage == 3 && e.index == 1) slot = kGpuAttrNormal1;      // second normal (D3DVBF_TWEENING)
            if (slot < 0) continue; // tangents...: not used by the FF path
            const GpuVertexFormat f = GpuFormatFromDecl(e.type);
            if (f == GpuVertexFormat::Invalid) { c.layout_err = "vertex element type"; c.layout_detail = ElementDescription(e); break; }
            if (e.stream >= kGpuMaxStreams) { c.layout_err = "vertex stream"; c.layout_detail = ElementDescription(e); break; }
            g.attrs[slot] = {f, e.stream, e.offset};
        }
        if (!c.layout_err && !c.prog_vs && g.attrs[kGpuAttrPosition].format == GpuVertexFormat::Invalid) c.layout_err = "no position";
        c.stream_mask = 0;
        for (const GpuVertexAttribute& at : g.attrs)
            if (at.format != GpuVertexFormat::Invalid && at.stream < 32) c.stream_mask |= 1u << at.stream;
        for (uint32_t e = 0; e < g.element_count; ++e) if (g.elements[e].stream < 32) c.stream_mask |= 1u << g.elements[e].stream;
    }

    // ---- Shaders (a vertex shader only runs on untransformed vertices: needs the layout).
    // The pixel shader is looked up only when the vertex shader translated, as before.
    if (m & (kDirtyVertexFormat | kDirtyShaders)) {
        c.shader_err = nullptr;
        c.shader_detail.clear();
        c.ps_shader = nullptr;
        g.vertex_shader = g.pixel_shader = 0;
        if (c.prog_vs) {
            const Bridge::GpuShader* sh = GpuShaderFor(b, d.vs);
            if (!sh) { c.shader_err = "vertex shader not translatable"; c.shader_detail = FailedShaderCause(b, d.vs); }
            else g.vertex_shader = sh->handle;
        }
        if (d.ps && !c.shader_err) {
            const Bridge::GpuShader* sh = GpuShaderFor(b, d.ps);
            if (!sh) { c.shader_err = "pixel shader not translatable"; c.shader_detail = FailedShaderCause(b, d.ps); }
            else { g.pixel_shader = sh->handle; c.ps_shader = sh; }
        }
        const Res* ps_obj = d.ps ? b.Find(d.ps) : nullptr;
        c.ps30 = ps_obj && ps_obj->blob.size() >= 4 && ps_obj->blob[1] >= 3u; // version token 0xFFFF0300: major in byte 1
    }

    // ---- Pixel shader samplers (D3DSAMP_* of the samplers it declares).
    if (m & (kDirtySampler | kDirtyShaders | kDirtyVertexFormat)) {
        const auto* sh = static_cast<const Bridge::GpuShader*>(c.ps_shader);
        for (uint32_t s = 0; s < kGpuMaxSamplers; ++s) {
            g.samplers[s] = GpuSampler{};
            if (sh && (sh->sampler_mask & (1u << s))) FillSamplerState(g.samplers[s], d.sampler[s]);
        }
    }

    // ---- Texture stages (stops at the first COLOROP DISABLE, like the reference rasterizer);
    // a pixel shader replaces them.
    if (m & (kDirtyTss | kDirtySampler | kDirtyShaders)) {
        for (GpuTextureStage& st : g.stages) st = GpuTextureStage{};
        g.stage_count = 0;
        c.stage_err = nullptr;
        uint32_t stages = 0;
        while (!d.ps && stages < kGpuMaxStages && d.tss[stages][1] > 1u) ++stages;
        g.stage_count = stages;
        auto tss_f = [](uint32_t bits) { float f; std::memcpy(&f, &bits, 4); return f; };
        for (uint32_t s = 0; s < stages; ++s) {
            const auto& t = d.tss[s];
            GpuTextureStage& st = g.stages[s];
            st.color_op = t[1]; st.color_arg1 = t[2]; st.color_arg2 = t[3]; st.color_arg0 = t[26];
            st.alpha_op = t[4]; st.alpha_arg1 = t[5]; st.alpha_arg2 = t[6]; st.alpha_arg0 = t[27];
            st.result_arg = t[28];
            st.constant = t[32]; // D3DTSS_CONSTANT
            // D3DTSS_BUMPENVMAT00 (7), 01 (8), 10 (9), 11 (10), BUMPENVLSCALE (22), BUMPENVLOFFSET (23).
            for (int k = 0; k < 4; ++k) st.bump_mat[k] = tss_f(t[7 + k]);
            st.bump_lscale = tss_f(t[22]);
            st.bump_loffset = tss_f(t[23]);
            if ((t[11] & 0xFFFFu) >= kGpuMaxTexCoords) { c.stage_err = "texcoord index > 7"; break; }
            FillSamplerState(st, d.sampler[s]);
        }
        // ps_1_x texbem / texbeml / bem read the bump environment of the stage they name even with a
        // pixel shader bound (the stage states still apply to it; "texbem - ps", D3D9 asm reference):
        // the backend hands these to MackyMisc.bump. Stages past stage_count are not drawn by the FFP.
        if (d.ps) {
            for (uint32_t s = 0; s < kGpuMaxStages; ++s) {
                const auto& t = d.tss[s];
                for (int k = 0; k < 4; ++k) g.stages[s].bump_mat[k] = tss_f(t[7 + k]);
                g.stages[s].bump_lscale = tss_f(t[22]);
                g.stages[s].bump_loffset = tss_f(t[23]);
            }
        }
    }

    // ---- Output texcoords of the fixed-function vertex stage, one per stage whatever its
    // COLOROP (a pixel shader reads them as t0..t7): D3DTSS_TEXCOORDINDEX (set | D3DTSS_TCI_*),
    // D3DTSS_TEXTURETRANSFORMFLAGS (24) and D3DTS_TEXTURE0..7 (16..23).
    if (m & (kDirtyTss | kDirtyTransforms | kDirtyShaders)) {
        for (uint32_t s = 0; s < kGpuMaxTexCoords; ++s) {
            const auto& t = d.tss[s];
            GpuTexCoordGen& tc = g.texcoords[s];
            tc.index = (t[11] & 0xFFFFu) & 7u;
            tc.gen = t[11] >> 16;
            tc.transform = t[24];
            if ((tc.transform & 0xFFu) != 0u) std::memcpy(tc.matrix, Transform(d, 16u + s).data(), 64);
        }
    }

    // ---- Render states. Fixed-function lighting and points: defaults are D3D9's
    // (D3DRENDERSTATETYPE): COLORVERTEX / LOCALVIEWER TRUE, DIFFUSEMATERIALSOURCE COLOR1,
    // SPECULARMATERIALSOURCE COLOR2, AMBIENT / EMISSIVE MATERIAL; POINTSIZE 1.0, POINTSIZE_MIN 1.0,
    // POINTSIZE_MAX 64.0, POINTSCALE_A 1.0. Fog: FOGENABLE FALSE, FOGCOLOR 0, FOGTABLEMODE /
    // FOGVERTEXMODE D3DFOG_NONE, FOGSTART 0.0, FOGEND 1.0, FOGDENSITY 1.0, RANGEFOGENABLE FALSE;
    // ps_3_0 does its own fog: the fixed-function blend is off for it.
    if (m & (kDirtyRs | kDirtyTargets | kDirtyShaders | kDirtyVertexFormat)) {
        // D3DRS_FILLMODE: SOLID 3, WIREFRAME 2 (Metal line fill), POINT 1 (Metal has no point
        // fill: the triangle vertices are drawn as a point list, see BuildGpuDraw).
        c.fill_point = RsOr(d, 8, 3) == 1;
        g.wireframe = RsOr(d, 8, 3) == 2;
        g.depth_bias = rs_f(195, 0.0f);             // D3DRS_DEPTHBIAS
        g.slope_scale_depth_bias = rs_f(175, 0.0f); // D3DRS_SLOPESCALEDEPTHBIAS
        g.srgb_write = RsOr(d, 194, 0) != 0;        // D3DRS_SRGBWRITEENABLE
        g.flat_shade = RsOr(d, 9, 2) == 1;          // D3DRS_SHADEMODE: D3DSHADE_FLAT 1, GOURAUD 2 (default)
        // D3DRS_MULTISAMPLEMASK (162) counts only on a maskable multisampled target (types 2..16; DXVK
        // d3d9_device.cpp BindMultiSampleState). D3DRS_MULTISAMPLEANTIALIAS (161) FALSE cannot be
        // expressed on Metal (the raster sample count is the attachment's): edges stay antialiased.
        const Res* ms_rt = b.Find(d.render_targets[0]);
        g.sample_mask = (ms_rt && ms_rt->multisample >= 2u) ? RsOr(d, 162, 0xFFFFFFFFu) : 0xFFFFFFFFu;
        // D3DRS_VERTEXBLEND (151): 1WEIGHTS..3WEIGHTS blend 2..4 world matrices; 0WEIGHTS (256)
        // is one matrix with weight 1 (= off). With D3DRS_INDEXEDVERTEXBLENDENABLE (167) each
        // weight's matrix is D3DTS_WORLDMATRIX(BLENDINDICES[k]) (0WEIGHTS: one matrix by index);
        // TWEENING (255) lerps POSITION0/1 and NORMAL0/1 by D3DRS_TWEENFACTOR (170, float).
        // ("Indexed Vertex Blending" / "Vertex Tweening", Direct3D 9; wined3d state_vertexblend.)
        {
            const uint32_t vbf = RsOr(d, 151, 0);
            const bool ff = !c.prog_vs && !g.pretransformed;
            g.vertex_blend = (ff && vbf >= 1u && vbf <= 3u) ? vbf : 0u;
            g.indexed_blend = ff && RsOr(d, 167, 0) != 0 && ((vbf >= 1u && vbf <= 3u) || vbf == 256u);
            g.tweening = ff && vbf == 255u;
            g.tween_factor = rs_f(170, 0.0f);
            g.world_matrices = nullptr;
            g.world_matrix_count = 0;
        }
        g.scissor_enable = RsOr(d, 174, 0) != 0;
        g.cull = RsOr(d, 22, 3);
        g.depth_test = RsOr(d, 7, 0) != 0 && d.depth_stencil != 0;
        g.depth_write = RsOr(d, 14, 1) != 0;
        g.depth_func = RsOr(d, 23, 4);
        // Stencil needs a depth-stencil surface bound (like ZENABLE); Metal draws it directly.
        g.stencil_enable = RsOr(d, 52, 0) != 0 && d.depth_stencil != 0;  // D3DRS_STENCILENABLE
        g.stencil_fail = RsOr(d, 53, 1); g.stencil_zfail = RsOr(d, 54, 1); g.stencil_pass = RsOr(d, 55, 1);
        g.stencil_func = RsOr(d, 56, 8);
        g.stencil_ref = RsOr(d, 57, 0);
        g.stencil_mask = RsOr(d, 58, 0xFFFFFFFFu); g.stencil_write_mask = RsOr(d, 59, 0xFFFFFFFFu);
        g.two_sided_stencil = RsOr(d, 185, 0) != 0;                       // D3DRS_TWOSIDEDSTENCILMODE
        g.ccw_stencil_fail = RsOr(d, 186, 1); g.ccw_stencil_zfail = RsOr(d, 187, 1);
        g.ccw_stencil_pass = RsOr(d, 188, 1); g.ccw_stencil_func = RsOr(d, 189, 8);
        g.blend = RsOr(d, 27, 0) != 0;
        g.src_blend = RsOr(d, 19, 2); g.dst_blend = RsOr(d, 20, 1); g.blend_op = RsOr(d, 171, 1);
        g.separate_alpha = RsOr(d, 206, 0) != 0;
        g.src_blend_alpha = RsOr(d, 207, 2); g.dst_blend_alpha = RsOr(d, 208, 1); g.blend_op_alpha = RsOr(d, 209, 1);
        g.blend_factor = RsOr(d, 193, 0xFFFFFFFFu);
        g.write_mask = RsOr(d, 168, 0xFu);
        // D3DRS_COLORWRITEENABLE1..3 (190..192), default 0xF.
        for (uint32_t i = 0; i < 3; ++i) g.extra_write_masks[i] = RsOr(d, 190u + i, 0xFu) & 0xFu;
        g.alpha_test = RsOr(d, 15, 0) != 0;
        g.alpha_func = RsOr(d, 25, 8);
        g.alpha_ref = RsOr(d, 24, 0) & 0xFFu;
        g.texture_factor = RsOr(d, 60, 0xFFFFFFFFu);
        g.lighting_enabled = !c.prog_vs && !g.pretransformed && RsOr(d, 137, 1) != 0; // D3DRS_LIGHTING
        g.specular_enabled = RsOr(d, 29, 0) != 0;                                     // D3DRS_SPECULARENABLE
        g.color_vertex = RsOr(d, 141, 1) != 0;                                        // D3DRS_COLORVERTEX
        g.local_viewer = RsOr(d, 142, 1) != 0;                                        // D3DRS_LOCALVIEWER
        g.normalize_normals = RsOr(d, 143, 0) != 0;                                   // D3DRS_NORMALIZENORMALS
        g.ambient_color = RsOr(d, 139, 0);                                            // D3DRS_AMBIENT
        g.diffuse_source = RsOr(d, 145, 1); g.specular_source = RsOr(d, 146, 2);
        g.ambient_source = RsOr(d, 147, 0); g.emissive_source = RsOr(d, 148, 0);
        g.point_size = rs_f(154, 1.0f);
        g.point_size_min = rs_f(155, 1.0f);
        g.point_size_max = std::min(rs_f(166, 64.0f), 64.0f); // D3DCAPS9.MaxPointSize
        g.point_sprite_enable = RsOr(d, 156, 0) != 0;
        g.point_scale_enable = RsOr(d, 157, 0) != 0;
        g.point_scale_a = rs_f(158, 1.0f); g.point_scale_b = rs_f(159, 0.0f); g.point_scale_c = rs_f(160, 0.0f);
        g.fog_enable = RsOr(d, 28, 0) != 0 && !c.ps30;  // D3DRS_FOGENABLE
        g.fog_color = RsOr(d, 34, 0);                   // D3DRS_FOGCOLOR
        g.fog_table_mode = RsOr(d, 35, 0);              // D3DRS_FOGTABLEMODE
        g.fog_vertex_mode = RsOr(d, 140, 0);            // D3DRS_FOGVERTEXMODE
        g.fog_range = RsOr(d, 48, 0) != 0;              // D3DRS_RANGEFOGENABLE
        g.fog_start = rs_f(36, 0.0f); g.fog_end = rs_f(37, 1.0f); g.fog_density = rs_f(38, 1.0f);
        // User clip planes (D3DRS_CLIPPLANEENABLE); D3DRS_CLIPPING FALSE turns clipping off altogether.
        // D3DRS_CLIPPING (136): Metal always clips against the view volume, which is what a hardware
        // vertex-processing D3D9 device does whatever CLIPPING says (Wine ddraw/tests/visual.c:1323:
        // "With hardware vertex processing, D3DRS_CLIPPING seems to be ignored"); DXVK ignores it too.
        // It does not gate the user clip planes either (CLIPPLANEENABLE alone does, as in DXVK). Only a
        // CPU-processed path (ProcessVertices) can tell clipped from clamped z: not modelled.
        g.clip_plane_enable = RsOr(d, 152, 0) & 0x3Fu;
    }

    // ---- Transforms.
    if (m & kDirtyTransforms) {
        float wv[16];
        MatMul4(Transform(d, 256).data(), Transform(d, 2).data(), wv); // WORLD * VIEW
        MatMul4(wv, Transform(d, 3).data(), g.wvp);                    // * PROJECTION
        std::memcpy(g.world, Transform(d, 256).data(), 64);
        std::memcpy(g.view, Transform(d, 2).data(), 64);
        std::memcpy(g.proj, Transform(d, 3).data(), 64);
        for (uint32_t i = 0; i < 3; ++i) std::memcpy(g.world_blend[i], Transform(d, 257u + i).data(), 64); // WORLDMATRIX(1..3)
        // Table fog depth ("Eye-Relative vs. Z-based Depth", Direct3D 9): eye-relative w when the
        // projection matrix is perspective (_34 != 0, D3DPRASTERCAPS_WFOG), else z (ZFOG).
        g.fog_wfog = Transform(d, 3)[11] != 0.0f;
    }

    // ---- Viewport.
    if (m & kDirtyTargets) {
        for (int i = 0; i < 4; ++i) g.viewport[i] = static_cast<float>(d.viewport[i]);
        std::memcpy(&g.viewport[4], &d.viewport[4], 8); // MinZ, MaxZ (floats)
    }

    // ---- Scissor rectangle and user clip planes (SetScissorRect, SetClipPlane).
    if (m & kDirtyClipFog) {
        for (int i = 0; i < 4; ++i) g.scissor[i] = static_cast<int32_t>(d.scissor[i]);
        for (uint32_t p = 0; p < kGpuMaxClipPlanes; ++p) std::memcpy(g.clip_planes[p], d.clip_planes[p].data(), 16);
    }

    // ---- Material and lights (the light list only when lighting is on).
    if (m & (kDirtyLights | kDirtyRs | kDirtyShaders | kDirtyVertexFormat)) {
        // Fixed function with no COLOR0 in the vertex: D3D9 reads opaque white (0xFFFFFFFF) when
        // LIGHTING is off; the material only feeds the lighting equation (D3DMCS_COLOR1 with no
        // COLOR0 falls back to Material.Diffuse there, ff_material_color). Wine: glsl_shader.c
        // shader_glsl_ffp_vertex_lighting, "ffp_varying_diffuse = vec4(1.0)" without
        // settings->diffuse. Using Material.Diffuse here painted unlit meshes with whatever
        // material the previous lit draw left (Sims 2 hood: black silo, blue barn roof).
        g.default_diffuse = 0xFFFFFFFFu;
        std::memcpy(&g.material, d.material, 68); // D3DMATERIAL9: Diffuse, Ambient, Specular, Emissive, Power
        for (GpuLight& gl : g.lights) gl = GpuLight{};
        g.light_count = 0;
        if (g.lighting_enabled) {
            // Enabled lights in index order, at most MaxActiveLights (8).
            uint32_t on[kGpuMaxLights];
            uint32_t n_on = 0;
            for (const auto& kv : d.light_enable) {
                if (!kv.second || !d.lights.count(kv.first)) continue;
                // Keep the kGpuMaxLights lowest indices, sorted (insertion into a small array).
                uint32_t pos = n_on;
                while (pos > 0 && on[pos - 1] > kv.first) --pos;
                if (pos >= kGpuMaxLights) continue;
                const uint32_t last = std::min<uint32_t>(n_on, kGpuMaxLights - 1);
                for (uint32_t k = last; k > pos; --k) on[k] = on[k - 1];
                on[pos] = kv.first;
                if (n_on < kGpuMaxLights) ++n_on;
            }
            for (uint32_t k = 0; k < n_on; ++k) {
                const uint8_t* l = d.lights[on[k]].data(); // D3DLIGHT9 (104 bytes)
                GpuLight& gl = g.lights[g.light_count++];
                std::memcpy(&gl.type, l, 4);
                std::memcpy(gl.diffuse, l + 4, 16);
                std::memcpy(gl.specular, l + 20, 16);
                std::memcpy(gl.ambient, l + 36, 16);
                std::memcpy(gl.position, l + 52, 12);
                std::memcpy(gl.direction, l + 64, 12);
                std::memcpy(&gl.range, l + 76, 28); // Range, Falloff, Attenuation0..2, Theta, Phi
            }
        }
    }
}

// Translates the current draw into `g`. Returns the reason it cannot run on the GPU, or nullptr.
// kind: 0 DP, 1 DIP, 2 DPUP, 3 DIPUP (args as the method got them). The state-derived part comes
// from the draw cache (RefreshDrawCache); the reasons are checked in the same order as always.
const char* BuildGpuDraw(Bridge& b, int kind, const uint32_t* a, GpuDrawDesc& g, std::vector<std::vector<uint8_t>>& keep,
                         std::vector<uint32_t>& fan) {
    DeviceState& d = b.dev;
    RefreshDrawCache(b);
    const DrawCache& c = b.draw_cache;
    g = c.base;
    if (c.shader_err) return c.shader_err;
    // Constant banks: pointers taken per draw (the vectors belong to the device state).
    if (c.prog_vs) {
        g.vs_float = d.vs_f.data(); g.vs_int = &d.vs_i[0][0]; g.vs_bool = d.vs_b;
        // The translated vertex shader reads c0..c255; a software-vertex-processing draw that set
        // constants past them would need the larger file on the GPU (only ProcessVertices has it).
        if (d.sw_vp && d.vs_f.size() > 256u * 4u) {
            static bool said = false;
            if (!said) {
                said = true;
                std::fprintf(stderr, "[x86 D3D9] vertex shader draw with software vertex processing and constants past c255: the GPU reads c0..c255 only (open)\n");
            }
        }
    }
    if (d.ps) { g.ps_float = d.ps_f.data(); g.ps_int = &d.ps_i[0][0]; g.ps_bool = d.ps_b; }
    if (g.indexed_blend) {
        // WORLDMATRIX(0..n-1) up to the last one the game set (an unset one is identity: the
        // backend adds that entry). The pointer lives in the bridge until the next draw.
        uint32_t n = 0;
        for (auto it = d.transforms.lower_bound(256u); it != d.transforms.end() && it->first < 512u; ++it) n = it->first - 256u + 1u;
        b.world_scratch.resize(static_cast<size_t>(n) * 16u);
        for (uint32_t i = 0; i < n; ++i) std::memcpy(b.world_scratch.data() + static_cast<size_t>(i) * 16u, Transform(d, 256u + i).data(), 64);
        g.world_matrices = b.world_scratch.data();
        g.world_matrix_count = n;
    }
    const uint32_t type = a[1];
    switch (type) {
        case 2: g.primitive = GpuPrimitive::Lines; break;
        case 3: g.primitive = GpuPrimitive::LineStrip; break;
        case 4: case 6: g.primitive = GpuPrimitive::Triangles; break;
        case 5: g.primitive = GpuPrimitive::TriangleStrip; break;
        case 1:
            // Translated vertex shaders always write [[point_size]] (oPts, or D3DRS_POINTSIZE in the
            // misc buffer) and translated pixel shaders read [[point_coord]] for the texcoords when
            // D3DRS_POINTSPRITEENABLE is on (SH-05).
            g.primitive = GpuPrimitive::Points;
            break;
        default: return "primitive type";
    }
    if (c.fill_point && g.primitive != GpuPrimitive::Lines && g.primitive != GpuPrimitive::LineStrip &&
        g.primitive != GpuPrimitive::Points) {
        // D3DFILL_POINT: each triangle vertex is rasterized as a point (wined3d: glPolygonMode
        // GL_POINT, which keeps D3DRS_POINTSIZE / POINTSCALE / POINTSPRITE). Lines and points
        // are unaffected. Same limits as a point list; culling does not apply (no faces).
        g.primitive = GpuPrimitive::Points;
    }
    if (c.stage_err) return c.stage_err;
    if (c.layout_err) return c.layout_err;

    // ---- Streams, indices, range
    const uint8_t* idx_src = nullptr; // index bytes for fan expansion
    size_t idx_src_size = 0;
    uint32_t prims = 0, first_index = 0;
    if (kind == 0 || kind == 1) {
        // Instancing (SetStreamSourceFreq, DrawIndexedPrimitive only): the geometry stream holds
        // D3DSTREAMSOURCE_INDEXEDDATA (1 << 30) | instance count, per-instance streams
        // D3DSTREAMSOURCE_INSTANCEDATA (2 << 30) | step ("Efficiently Drawing Multiple Instances
        // of Geometry", Direct3D 9). Other draws ignore the frequencies.
        uint32_t instances = 1;
        if (kind == 1) {
            for (uint32_t s = 0; s < kGpuMaxStreams; ++s) {
                if (d.stream_freq[s] & 0x40000000u) instances = std::max(1u, d.stream_freq[s] & 0x3FFFFFFFu);
            }
        }
        g.instance_count = instances;
        for (uint32_t s = 0; s < kGpuMaxStreams; ++s) {
            if (!(c.stream_mask & (1u << s))) continue;
            GpuVertexStream& vs = g.streams[s];
            if (!GpuBufferFor(b, d.streams[s][0], keep, vs.buffer, vs.data, vs.size)) return "vertex buffer";
            vs.offset = d.streams[s][1];
            vs.stride = d.streams[s][2];
            vs.instance_step_rate = (instances > 1 && (d.stream_freq[s] & 0x80000000u))
                                        ? std::max(1u, d.stream_freq[s] & 0x3FFFFFFFu) : 0u;
        }
    }
    switch (kind) {
        case 0: // DrawPrimitive(Type, StartVertex, PrimitiveCount)
            prims = a[3];
            g.vertex_start = a[2];
            break;
        case 1: { // DrawIndexedPrimitive(Type, BaseVertexIndex, MinIndex, NumVertices, StartIndex, PrimCount)
            prims = a[6];
            Res* ib = b.Find(d.indices);
            if (!ib) return "index buffer";
            g.indexed = true;
            g.index32 = ib->format == 102u; // D3DFMT_INDEX32
            g.base_vertex = static_cast<int32_t>(a[2]);
            first_index = a[5];
            g.index_offset = a[5] * (g.index32 ? 4u : 2u);
            if (!GpuBufferFor(b, d.indices, keep, g.index_buffer, g.index_data, g.index_size)) return "index buffer";
            if (type == 6) {
                if (g.index_buffer) { idx_src = ib->host[0].data(); idx_src_size = ib->host[0].size(); }
                else { idx_src = static_cast<const uint8_t*>(g.index_data); idx_src_size = g.index_size; }
            }
            break;
        }
        case 2: { // DrawPrimitiveUP(Type, PrimitiveCount, pData, Stride)
            prims = a[2];
            if (c.stream_mask & ~1u) return "UP draw on stream > 0";
            keep.emplace_back(static_cast<size_t>(VerticesFor(type, prims)) * a[4]);
            if (!b.exec->ReadGuestBytes(a[3], keep.back().data(), keep.back().size())) return "vertex data";
            g.streams[0] = {0, keep.back().data(), keep.back().size(), 0u, a[4]};
            break;
        }
        case 3: { // DrawIndexedPrimitiveUP(Type, MinIndex, NumVertices, PrimCount, pIndex, IndexFmt, pData, Stride)
            prims = a[4];
            if (c.stream_mask & ~1u) return "UP draw on stream > 0";
            const uint32_t isz = a[6] == 102u ? 4u : 2u;
            keep.emplace_back(static_cast<size_t>(VerticesFor(type, prims)) * isz);
            if (!b.exec->ReadGuestBytes(a[5], keep.back().data(), keep.back().size())) return "index data";
            g.indexed = true; g.index32 = isz == 4u;
            g.index_data = keep.back().data(); g.index_size = keep.back().size();
            idx_src = keep.back().data(); idx_src_size = keep.back().size();
            keep.emplace_back(static_cast<size_t>(a[2] + a[3]) * a[8]);
            if (!b.exec->ReadGuestBytes(a[7], keep.back().data(), keep.back().size())) return "vertex data";
            g.streams[0] = {0, keep.back().data(), keep.back().size(), 0u, a[8]};
            break;
        }
        default: return "draw kind";
    }
    if (prims == 0) { g.count = 0; return nullptr; }
    g.count = VerticesFor(type, prims);
    if (type == 6) {
        // Triangle fan (no Metal primitive): expanded to a list of (0, p+1, p+2).
        auto vertex_of = [&](uint32_t i) -> uint32_t {
            if (!g.indexed) return g.vertex_start + i;
            const size_t at = static_cast<size_t>(first_index) + i;
            uint32_t v = 0;
            if (g.index32) { if ((at + 1) * 4u <= idx_src_size) std::memcpy(&v, idx_src + at * 4u, 4); }
            else { uint16_t s = 0; if ((at + 1) * 2u <= idx_src_size) std::memcpy(&s, idx_src + at * 2u, 2); v = s; }
            return v;
        };
        if (g.indexed && !idx_src) return "fan indices";
        fan.clear();
        fan.reserve(static_cast<size_t>(prims) * 3u);
        for (uint32_t p = 0; p < prims; ++p) { fan.push_back(vertex_of(0)); fan.push_back(vertex_of(p + 1)); fan.push_back(vertex_of(p + 2)); }
        if (!g.indexed) g.base_vertex = 0;
        g.indexed = true; g.index32 = true;
        g.index_buffer = 0; g.index_data = fan.data(); g.index_size = fan.size() * 4u; g.index_offset = 0;
        g.count = static_cast<uint32_t>(fan.size());
    }
    return nullptr;
}

// Groups BuildGpuDraw's reasons for the per-frame fallback report.
FallbackReason ClassifyFallback(const char* why) {
    if (!std::strcmp(why, "points with a vertex shader") || !std::strcmp(why, "point sprites with a pixel shader"))
        return FallbackReason::PointList;
    if (!std::strcmp(why, "vertex shader not translatable") || !std::strcmp(why, "pixel shader not translatable"))
        return FallbackReason::ShaderFail;
    if (!std::strcmp(why, "feedback loop")) return FallbackReason::FeedbackLoop;
    return FallbackReason::Other;
}

// A bound texture of another dimension than the one the sampler reads: a volume on a
// fixed-function stage (2D and cube only, FFP-01), or a pixel shader sampler
// declared dcl_2d / dcl_cube / dcl_volume with a texture of another kind. The draw runs with
// that sampler reading white. Not a fallback, but it must show up in the report.
bool TextureKindMismatch(Bridge& b, uint32_t tex_obj, GpuTextureType want) {
    const Res* tex = tex_obj ? b.Find(tex_obj) : nullptr;
    if (!tex) return false;
    if (tex->kind != Kind::Texture && tex->kind != Kind::CubeTexture && tex->kind != Kind::VolumeTexture) return true;
    return GpuTypeOf(tex->kind) != want;
}

// D3DSAMP_MAXMIPLEVEL vs IDirect3DBaseTexture9::SetLOD (managed textures): the larger index wins.
void ApplyTextureLod(Bridge& b, uint32_t tex_obj, GpuSamplerState& st) {
    const Res* tex = tex_obj ? b.Find(tex_obj) : nullptr;
    if (tex && tex->pool == 1) st.max_mip_level = std::max(st.max_mip_level, tex->lod);
}

// Records the draw on the GPU; false = the caller falls back to the reference rasterizer.
bool GpuDraw(Bridge& b, int kind, const uint32_t* a) {
    const uint32_t rt = b.dev.render_targets[0];
    GpuDrawDesc& g = b.draw_desc;
    std::vector<std::vector<uint8_t>>& keep = b.draw_keep;
    keep.clear();
    const char* why = BuildGpuDraw(b, kind, a, g, keep, b.draw_fan);
    if (!why) {
        Bridge::GpuTarget* t = SyncToGpu(b, rt);
        g.depth_stencil = GpuDepthFor(b, b.dev.depth_stencil);
        if (!t) {
            why = "render target";
        } else if (b.dev.depth_stencil && !g.depth_stencil) {
            why = "depth stencil";
        } else {
            g.target = t->handle;
            // MRT: render targets 1..3 (D3DCAPS9.NumSimultaneousRTs 4), written by oC1..oC3.
            Bridge::GpuTarget* extra[kGpuMaxRenderTargets - 1] = {};
            for (uint32_t i = 1; i < kGpuMaxRenderTargets && !why; ++i) {
                const uint32_t surf = b.dev.render_targets[i];
                if (!surf) continue;
                extra[i - 1] = SyncToGpu(b, surf);
                if (!extra[i - 1]) why = "render target";
                else g.extra_targets[i - 1] = extra[i - 1]->handle;
            }
            // extra_write_masks (D3DRS_COLORWRITEENABLE1..3) come from the draw cache.
            // `g` starts from draw_cache.base (texture 0, Tex2D): a mismatched texture reads white.
            bool non2d = false;
            for (uint32_t s = 0; s < g.stage_count; ++s) {
                const uint32_t obj = b.dev.textures[s];
                // FFP-01: a cube map on a fixed-function stage is sampled as a cube (env maps with
                // D3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR); a volume still reads white.
                const Res* tres = obj ? b.Find(obj) : nullptr;
                const bool cube = tres && tres->kind == Kind::CubeTexture;
                if (!cube && TextureKindMismatch(b, obj, GpuTextureType::Tex2D)) { non2d = true; continue; }
                if (cube) g.stages[s].texture_type = GpuTextureType::Cube;
                g.stages[s].texture = GpuTextureFor(b, obj);
                ApplyTextureLod(b, obj, g.stages[s]);
            }
            if (g.pixel_shader) {
                const Bridge::GpuShader& sh = *static_cast<const Bridge::GpuShader*>(b.draw_cache.ps_shader);
                for (uint32_t s = 0; s < kGpuMaxSamplers; ++s) {
                    const uint32_t bit = 1u << s;
                    if (!(sh.sampler_mask & bit)) continue;
                    const GpuTextureType want = (sh.cube_mask & bit) ? GpuTextureType::Cube
                                              : (sh.volume_mask & bit) ? GpuTextureType::Volume : GpuTextureType::Tex2D;
                    const uint32_t obj = b.dev.textures[s];
                    if (TextureKindMismatch(b, obj, want)) { non2d = true; continue; }
                    g.samplers[s].texture = GpuTextureFor(b, obj);
                    ApplyTextureLod(b, obj, g.samplers[s]);
                }
            }
            if (non2d) b.CountFallback(FallbackReason::Non2dTex);
            if (!why && g.count == 0) return true;
            // Feedback loop (a render target also bound as a texture): the backend copies the
            // target when the draw reads it and refuses the draw only when that copy fails.
            const GpuFeedbackLoopStats fb0 = b.gpu->FeedbackLoopStats();
            if (!why && b.gpu->Draw(g)) {
                t->gpu_newer = true;
                for (Bridge::GpuTarget* x : extra) if (x) x->gpu_newer = true;
                ++b.gpu_draws;
                const GpuFeedbackLoopStats fb1 = b.gpu->FeedbackLoopStats();
                b.feedback_copied += fb1.copied - fb0.copied;
                b.feedback_unbound += fb1.unbound - fb0.unbound;
                return true;
            }
            if (!why && b.gpu->FeedbackLoopStats().failed != fb0.failed) why = "feedback loop";
            if (!why) why = "backend rejected the draw";
        }
    }
    static int logged = 0;
    if (logged < 24) {
        ++logged;
        std::fprintf(stderr, "[x86 D3D9 GPU] fallback to reference rasterizer: %s (frame %llu)\n", why,
                     static_cast<unsigned long long>(b.dev.frames + 1));
    }
    ++b.gpu_fallbacks;
    b.CountFallback(ClassifyFallback(why));
    {
        // SH-01: the exact cause of this draw leaving Metal (shader and element details, see DiscardCause).
        const DrawCache& dc = b.draw_cache;
        std::string key = why == dc.shader_err && !dc.shader_detail.empty() ? dc.shader_detail
                        : why == dc.layout_err && !dc.layout_detail.empty() ? std::string("draw: ") + why + ": " + dc.layout_detail
                        : std::string("draw: ") + why;
        Bridge::DiscardCause& cause = b.discard_causes[key];
        if (cause.draws++ == 0 && cause.shaders == 0) { // a draw-level cause seen for the first time
            cause.first_frame = b.dev.frames + 1;
            b.discard_new = true;
        }
    }
    return false;
}

bool GpuOwnsTarget(const Bridge& b, uint32_t rt) {
    return b.gpu && rt && !b.frame_cpu && !b.cpu_frame_targets.count(rt);
}

// Before the reference rasterizer touches `rt`: the target and any GPU-drawn texture it samples.
void PrepareCpuDraw(Bridge& b, uint32_t rt) {
    if (!b.gpu) return;
    SyncToCpu(b, rt);
    for (uint32_t s = 0; s < 16; ++s) {
        Res* tex = b.dev.textures[s] ? b.Find(b.dev.textures[s]) : nullptr;
        if (tex && tex->kind == Kind::Texture && !tex->children.empty() && tex->children[0]) SyncToCpu(b, tex->children[0]);
    }
}

std::vector<uint32_t> Tokens(Bridge& b, uint32_t shader) {
    std::vector<uint32_t> out;
    const Res* r = b.Find(shader);
    if (!r || r->blob.size() < 4) return out;
    out.resize(r->blob.size() / 4);
    std::memcpy(out.data(), r->blob.data(), out.size() * 4);
    return out;
}

uint32_t VerticesFor(uint32_t prim_type, uint32_t prims) {
    switch (prim_type) {
        case 4: return prims * 3; case 5: case 6: return prims + 2;
        case 2: return prims * 2; case 3: return prims + 1; default: return prims;
    }
}

// Draws one call with the current device state. kind: 0 DP, 1 DIP, 2 DPUP, 3 DIPUP (args as the method got them).
void CaptureDraw(Bridge& b, int kind, const uint32_t* a) {
    DeviceState& d = b.dev;
    const uint32_t rt = d.render_targets[0];
    if (!rt) return;
    std::vector<std::vector<uint8_t>> keep;
    softraster::DrawCall c;
    c.prim_type = a[1];
    for (int i = 0; i < 16; ++i) {
        if (!d.streams[i][0]) continue;
        Res* vb = b.Find(d.streams[i][0]);
        if (!vb) continue;
        if (const auto* data = SubData(b, *vb, 0, keep)) {
            c.streams[i].data = data->data();
            c.streams[i].size = data->size();
        }
        c.streams[i].offset = d.streams[i][1];
        c.streams[i].stride = d.streams[i][2];
    }
    auto use_indices = [&]() {
        Res* ib = b.Find(d.indices);
        if (!ib) return false;
        const auto* data = SubData(b, *ib, 0, keep);
        if (!data) return false;
        c.indices = data->data();
        c.index_size = data->size();
        c.index32 = ib->format == 102u; // D3DFMT_INDEX32
        return true;
    };
    switch (kind) {
        case 0: c.start = a[2]; c.prim_count = a[3]; break;
        case 1: c.indexed = use_indices(); c.base_vertex = static_cast<int32_t>(a[2]); c.start = a[5]; c.prim_count = a[6]; if (!c.indexed) return; break;
        case 2: { // DrawPrimitiveUP(Type, PrimitiveCount, pData, Stride)
            c.prim_count = a[2];
            keep.emplace_back(static_cast<size_t>(VerticesFor(a[1], a[2])) * a[4]);
            b.exec->ReadGuestBytes(a[3], keep.back().data(), keep.back().size());
            c.streams[0] = {keep.back().data(), keep.back().size(), 0u, a[4]};
            break;
        }
        case 3: { // DrawIndexedPrimitiveUP(Type, MinIndex, NumVertices, PrimCount, pIndex, IndexFmt, pData, Stride)
            c.prim_count = a[4];
            const uint32_t isz = a[6] == 102u ? 4u : 2u;
            keep.emplace_back(static_cast<size_t>(VerticesFor(a[1], a[4])) * isz);
            b.exec->ReadGuestBytes(a[5], keep.back().data(), keep.back().size());
            c.indexed = true; c.indices = keep.back().data(); c.index_size = keep.back().size(); c.index32 = isz == 4u;
            keep.emplace_back(static_cast<size_t>(a[2] + a[3]) * a[8]);
            b.exec->ReadGuestBytes(a[7], keep.back().data(), keep.back().size());
            c.streams[0] = {keep.back().data(), keep.back().size(), 0u, a[8]};
            break;
        }
        default: return;
    }
    if (d.use_fvf || !d.vdecl) c.fvf = d.fvf;
    else if (const Res* decl = b.Find(d.vdecl)) c.decl = decl->blob;
    c.vs_tokens = Tokens(b, d.vs);
    c.ps_tokens = Tokens(b, d.ps);
    c.vs_const = d.vs_f.data(); c.vs_int = &d.vs_i[0][0]; c.vs_bool = d.vs_b;
    c.ps_const = d.ps_f.data(); c.ps_int = &d.ps_i[0][0]; c.ps_bool = d.ps_b;
    std::memcpy(c.world, Transform(d, 256).data(), 64);
    std::memcpy(c.view, Transform(d, 2).data(), 64);
    std::memcpy(c.proj, Transform(d, 3).data(), 64);
    // No COLOR0 in the vertex: opaque white when unlit (D3D9 / Wine), as the GPU path. The
    // reference rasterizer has no lighting: a lit draw keeps Material.Diffuse as its stand-in.
    c.material_diffuse = 0xFFFFFFFFu;
    if (RsOr(d, 137, 1) != 0 && !d.vs) {
        float diffuse[4];
        std::memcpy(diffuse, d.material, 16);
        auto ch = [](float f) { return static_cast<uint32_t>(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f); };
        c.material_diffuse = (ch(diffuse[3]) << 24) | (ch(diffuse[0]) << 16) | (ch(diffuse[1]) << 8) | ch(diffuse[2]);
    }
    std::memcpy(c.viewport, d.viewport, sizeof(c.viewport));
    std::memcpy(c.scissor, d.scissor, sizeof(c.scissor));
    static const bool no_atest = std::getenv("MACKY_CAPTURE_NOATEST") != nullptr;
    c.render_state = [&d](uint32_t st) {
        if (no_atest && st == 15) return 0u;
        return d.render_states.Or(st, 0u);
    };
    for (int st = 0; st < 8; ++st) std::memcpy(c.tss[st], d.tss[st].data(), sizeof(c.tss[st]));
    for (int st = 0; st < 16; ++st) std::memcpy(c.sampler[st], d.sampler[st].data(), sizeof(c.sampler[st]));
    for (int st = 0; st < 16; ++st) {
        Res* tex = d.textures[st] ? b.Find(d.textures[st]) : nullptr;
        if (!tex || tex->kind != Kind::Texture) continue;
        if (const auto* data = SubData(b, *tex, 0, keep)) {
            c.textures[st] = {tex->width, tex->height, tex->format, data->data(), data->size()};
        }
    }
    softraster::Target& t = TargetFor(b, rt);
    static int debug_left = std::getenv("MACKY_CAPTURE_DEBUG") ? std::atoi(std::getenv("MACKY_CAPTURE_DEBUG")) : 0;
    if (debug_left > 0) {
        --debug_left;
        std::fprintf(stderr, "[capdbg] kind=%d prim=%u count=%u start=%u base=%d indexed=%d rt=0x%x %ux%u vp=%u,%u,%u,%u\n", kind, c.prim_type, c.prim_count,
                     c.start, c.base_vertex, c.indexed, rt, t.width, t.height, c.viewport[0], c.viewport[1], c.viewport[2], c.viewport[3]);
        std::fprintf(stderr, "[capdbg] vs:");
        for (uint32_t tok : c.vs_tokens) std::fprintf(stderr, " %08x", tok);
        std::fprintf(stderr, "\n[capdbg] c0-c7:");
        for (int i = 0; i < 32; ++i) std::fprintf(stderr, " %g", c.vs_const[i]);
        std::fprintf(stderr, "\n[capdbg] stream0 size=%zu off=%u stride=%u first bytes:", c.streams[0].size, c.streams[0].offset, c.streams[0].stride);
        for (size_t i = 0; i < 40 && c.streams[0].data && c.streams[0].offset + i < c.streams[0].size; ++i) std::fprintf(stderr, " %02x", c.streams[0].data[c.streams[0].offset + i]);
        std::fprintf(stderr, "\n[capdbg] idx:");
        for (size_t i = 0; i < 6 && c.indices && (c.start + i) * 2 + 2 <= c.index_size; ++i) { uint16_t v; std::memcpy(&v, c.indices + (c.start + i) * 2, 2); std::fprintf(stderr, " %u", v); }
        uint32_t tex0 = 0;
        if (c.textures[0].data && c.textures[0].size >= 4) std::memcpy(&tex0, c.textures[0].data, 4);
        std::fprintf(stderr, "\n[capdbg] tex0 %ux%u fmt=%u first=0x%08x | rs blend=%u src=%u dst=%u atest=%u z=%u cull=%u cwe=0x%x | tss0 %u %u %u %u %u %u\n",
                     c.textures[0].width, c.textures[0].height, c.textures[0].format, tex0, c.render_state(27), c.render_state(19), c.render_state(20),
                     c.render_state(15), c.render_state(7), c.render_state(22), c.render_state(168), c.tss[0][1], c.tss[0][2], c.tss[0][3], c.tss[0][4], c.tss[0][5], c.tss[0][6]);
    }
    std::vector<uint32_t> before;
    const bool dbg = debug_left > 0 || std::getenv("MACKY_CAPTURE_STATS");
    if (dbg) before = t.color;
    softraster::Draw(c, t);
    if (dbg) {
        size_t changed = 0, tex_alpha = 0, tex_n = 0;
        for (size_t i = 0; i < t.color.size(); ++i) changed += t.color[i] != before[i];
        std::vector<uint32_t> px;
        if (c.textures[0].data && softraster::DecodeTexture(c.textures[0], px)) { tex_n = px.size(); for (uint32_t p2 : px) tex_alpha += (p2 >> 24) != 0; }
        uint32_t aref = c.render_state(24), afunc = c.render_state(25);
        if (Res* tx = b.Find(d.textures[0])) std::fprintf(stderr, "[capstat] tex0=0x%x pool=%u usage=0x%x levels=%u locks=%u updates=%u hostlevels=%zu\n", d.textures[0], tx->pool, tx->usage, tx->levels, tx->dbg_locks, tx->dbg_updates, tx->host.size());
        std::fprintf(stderr, "[capstat] f=%llu changed=%zu tex0 alpha>0 %zu/%zu aref=%u afunc=%u stage1op=%u\n", static_cast<unsigned long long>(b.dev.frames + 1),
                     changed, tex_alpha, tex_n, aref, afunc, c.tss[1][1]);
    }
    WriteBackTarget(b, rt, t);
}

// Clear(Count, pRects, Flags, Color, Z, Stencil) rectangles. D3D9 clips them to the viewport
// ("Coordinates are clipped to the bounds of the viewport rectangle"; no rects = the whole
// viewport), IDirect3DDevice9::Clear documentation.
std::vector<int32_t> ClearRects(Bridge& b, const uint32_t* a) {
    const DeviceState& d = b.dev;
    const Res* r = b.Find(d.render_targets[0]);
    int32_t vl = static_cast<int32_t>(d.viewport[0]), vt = static_cast<int32_t>(d.viewport[1]);
    int32_t vr = vl + static_cast<int32_t>(d.viewport[2]), vb = vt + static_cast<int32_t>(d.viewport[3]);
    if (d.viewport[2] == 0 || d.viewport[3] == 0) { // no viewport set yet: the whole target
        vl = vt = 0;
        vr = r ? static_cast<int32_t>(r->width) : 0;
        vb = r ? static_cast<int32_t>(r->height) : 0;
    }
    std::vector<int32_t> in;
    if (a[1] && a[2] && a[1] < 4096) {
        in.resize(a[1] * 4u);
        b.exec->ReadGuestBytes(a[2], in.data(), in.size() * 4u);
    } else {
        in = {vl, vt, vr, vb};
    }
    std::vector<int32_t> out;
    for (size_t i = 0; i + 4 <= in.size(); i += 4) {
        const int32_t l = std::max(in[i], vl), t = std::max(in[i + 1], vt);
        const int32_t rr = std::min(in[i + 2], vr), bb = std::min(in[i + 3], vb);
        if (rr > l && bb > t) out.insert(out.end(), {l, t, rr, bb});
    }
    return out;
}

void CaptureClear(Bridge& b, const uint32_t* a, const std::vector<int32_t>& rects) {
    const uint32_t rt = b.dev.render_targets[0];
    if (!rt || rects.empty()) return;
    float z = 1.0f;
    std::memcpy(&z, &a[5], 4);
    softraster::Target& t = TargetFor(b, rt);
    softraster::Clear(t, a[3], a[4], z, rects);
    WriteBackTarget(b, rt, t);
}

void DeviceClear(Bridge& b, const uint32_t* a) {
    const uint32_t rt = b.dev.render_targets[0];
    if (!rt || !(b.capturing || GpuOwnsTarget(b, rt))) return;
    const std::vector<int32_t> rects = ClearRects(b, a);
    if (rects.empty()) return;
    float z = 1.0f;
    std::memcpy(&z, &a[5], 4);
    if (GpuOwnsTarget(b, rt)) {
        const Res* r = b.Find(rt);
        const bool whole = r && rects.size() == 4 && rects[0] <= 0 && rects[1] <= 0 &&
                           rects[2] >= static_cast<int32_t>(r->width) && rects[3] >= static_cast<int32_t>(r->height);
        Bridge::GpuTarget* g = GpuTargetFor(b, rt);
        // A whole-target clear of colour and depth replaces everything: no need to upload the CPU side
        // first. Colour alone too, when the CPU holds no newer depth (a LockRect / UnlockRect only
        // touches the colour: 0x6a50c0 clears its 16x16 target after every lock).
        if (g && whole && (a[3] & 1u) && ((a[3] & 2u) || !g->cpu_depth)) g->cpu_newer = g->cpu_depth = false;
        g = SyncToGpu(b, rt);
        const uint64_t ds = GpuDepthFor(b, b.dev.depth_stencil);
        if (g && (ds || !b.dev.depth_stencil)) {
            // ZBUFFER / STENCIL clear the bound depth-stencil surface (none bound: nothing to clear).
            const uint32_t flags = ds ? (a[3] & 7u) : (a[3] & 1u);
            if (flags) b.gpu->ClearRenderTarget(g->handle, flags, a[4], z, rects.data(), static_cast<uint32_t>(rects.size() / 4), a[6], ds);
            g->gpu_newer = true;
            // D3DCLEAR_TARGET clears every bound render target (MRT), with the same rects.
            for (uint32_t i = 1; (a[3] & 1u) && i < kGpuMaxRenderTargets; ++i) {
                const uint32_t surf = b.dev.render_targets[i];
                Bridge::GpuTarget* x = surf ? SyncToGpu(b, surf) : nullptr;
                if (!x) continue;
                b.gpu->ClearRenderTarget(x->handle, 1u, a[4], z, rects.data(), static_cast<uint32_t>(rects.size() / 4), 0u, 0);
                x->gpu_newer = true;
            }
            return;
        }
    }
    if (!b.capturing) return;
    PrepareCpuDraw(b, rt);
    CaptureClear(b, a, rects);
    MarkCpuWrite(b, rt);
}

// SH-01: why the bound shaders cannot run on this device (nullptr: they can). Only the Metal
// device decides it (a shader the translator or the Metal compiler rejects); the reference
// rasterizer device keeps answering as before. The draw cache is the same one the draws read,
// so ValidateDevice, the draw and the discard log agree on every shader.
const char* UndrawableShader(Bridge& b) {
    if (!b.gpu) return nullptr;
    RefreshDrawCache(b);
    return b.draw_cache.shader_err;
}

// IDirect3DDevice9::ValidateDevice(pNumPasses). The documented codes describe what the device
// cannot do with the current state; none names shaders, because on Windows CreateVertexShader /
// CreatePixelShader reject what the driver cannot run. Here creation succeeds and translation
// happens at first use, so a shader we cannot translate is reported as the nearest documented
// failure: pixel shader -> D3DERR_UNSUPPORTEDCOLOROPERATION (the pixel shader replaces the
// texture-blending operations that code is about), vertex shader -> D3DERR_CONFLICTINGRENDERSTATE
// (the current state cannot be rendered; Wine's wined3d_device_validate_device returns it for
// state the driver cannot draw). pNumPasses is written only on success, as in Wine. Wine and DXVK
// answer D3D_OK here (they translate everything). The Sims 2 validates each linked shader with
// this call plus a test draw (0x6b730a) and moves to another shader when either fails.
uint32_t ValidateDeviceImpl(Bridge& b, X86HybridExecutor& e, const uint32_t* a) {
    constexpr uint32_t kUnsupportedColorOperation = 0x88760819u; // D3DERR_UNSUPPORTEDCOLOROPERATION
    constexpr uint32_t kConflictingRenderState = 0x88760821u;    // D3DERR_CONFLICTINGRENDERSTATE
    if (const char* why = UndrawableShader(b)) {
        static int logged = 0;
        if (logged < 8) {
            ++logged;
            std::fprintf(stderr, "[x86 D3D9] ValidateDevice: %s (%s)\n", why, b.draw_cache.shader_detail.c_str());
        }
        return !std::strcmp(why, "pixel shader not translatable") ? kUnsupportedColorOperation : kConflictingRenderState;
    }
    if (a[1]) e.WriteGuestU32(a[1], 1u);
    return kOk;
}

// DrawPrimitive / DrawIndexedPrimitive / *UP. A draw whose bound shader this device cannot run
// (UndrawableShader) is not drawn and returns D3DERR_INVALIDCALL, the only failure these methods
// document: our driver is macky-core, and a test draw that "succeeds" without drawing hides the
// shader from the engine's own validation (SH-01). Wine and DXVK return D3D_OK (their only failure
// is a missing declaration). The GPU attempt still runs first so the discard log counts it.
uint32_t DeviceDraw(Bridge& b, int kind, const uint32_t* a) {
    const uint32_t rt = b.dev.render_targets[0];
    if (!rt) return kOk;
    const char* bad_shader = UndrawableShader(b);
    const uint32_t fail = bad_shader ? kInvalidCall : kOk;
    if (a[1] == 1u) { // D3DPT_POINTLIST: Metal only (the reference rasterizer draws no points yet, open)
        if (GpuOwnsTarget(b, rt) && GpuDraw(b, kind, a)) return kOk;
        static bool logged = false;
        if (!logged) { logged = true; std::fprintf(stderr, "[x86 D3D9] point list off the Metal path: not drawn\n"); }
        if (!GpuOwnsTarget(b, rt)) b.CountFallback(FallbackReason::PointList); // GpuDraw counted it otherwise
        ++b.dropped_draws;
        return fail;
    }
    if (GpuOwnsTarget(b, rt)) {
        if (GpuDraw(b, kind, a)) return kOk;
        // Nothing observes this frame, or the shader cannot run: skip it, as the reference
        // rasterizer path always did.
        if (!b.capturing || bad_shader) { ++b.dropped_draws; return fail; }
        // From here to Present this target is drawn by the reference rasterizer (one readback).
        b.cpu_frame_targets.insert(rt);
    } else if (bad_shader) {
        ++b.dropped_draws;
        return fail;
    }
    if (!b.capturing) return kOk;
    PrepareCpuDraw(b, rt);
    CaptureDraw(b, kind, a);
    ++b.cpu_draws;
    MarkCpuWrite(b, rt);
    return kOk;
}

void BuildDeviceVtable(const std::shared_ptr<Bridge>& b) {
    std::vector<Handler> s(119);

    s[0] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // QueryInterface(riid, ppvObj)
        return QueryInterfaceAs(*b, e, a[0], Kind::Device, a[1], a[2]);
    });
    s[1] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { return b->AddRef(a[0]); });
    s[2] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) {
        uint32_t rc = 0;
        b->exec->ReadGuestU32(a[0] + 4u, rc);
        rc = rc ? rc - 1u : 0u;
        b->exec->WriteGuestU32(a[0] + 4u, rc);
        if (rc == 0) b->state_trace.Summary();
        return rc;
    });
    s[3] = Ret(1, kOk);                          // TestCooperativeLevel
    s[4] = Method(1, [b](X86HybridExecutor&, const uint32_t*) { // GetAvailableTextureMem: budget left, rounded to MB
        const uint64_t left = Bridge::kVramBudget - std::min(Bridge::kVramBudget, b->vram_used);
        static int traced = 0;
        if (traced++ < 12) std::fprintf(stderr, "[x86 D3D9] GetAvailableTextureMem -> %llu MB (used %llu MB, live objects %zu) ret=0x%08x\n",
                                       static_cast<unsigned long long>(left >> 20), static_cast<unsigned long long>(b->vram_used >> 20), b->res.size(),
                                       b->exec->ImportReturnAddress());
        return static_cast<uint32_t>(left & ~0xFFFFFull);
    });
    s[5] = Method(1, [b](X86HybridExecutor&, const uint32_t*) { // EvictManagedResources
        // The next draw uploads managed textures again: writes made without a dirty region show up.
        for (auto& [id, r] : b->res) if (r.tex_hidden && r.pool == 1u) ++r.gen;
        return kOk;
    });
    s[6] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { // GetDirect3D(ppD3D9)
        if (!a[1]) return kInvalidCall;
        e.WriteGuestU32(a[1], b->dev.init.d3d9_self);
        b->AddRef(b->dev.init.d3d9_self);
        return kOk;
    });
    s[7] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { // GetDeviceCaps(pCaps)
        if (!a[1] || !b->dev.init.write_caps) return kInvalidCall;
        b->dev.init.write_caps(e, a[1]);
        // MaxVertexShaderConst stays 256 also under SetSoftwareVertexProcessing(TRUE), although
        // native d3d9 / DXVK say 8192 there (d3d9_device.cpp GetDeviceCaps, m_isSWVP) and the
        // device accepts that many (VsConstFRegs). Announcing 8192 (4989807) was reverted after a
        // Sims 2 slowdown in the neighbourhood (820-863M -> 120-150M steps/s, 47-56 -> 36-41 FPS,
        // dips to 2; sims2-mac, 2026-12-01), but that it was the cause is not proven: what was
        // measured is build 7c26942 (fast) against one with four more commits, fb712c9, 28bed9a,
        // a6e5bc5 and 4989807, and which of them did it was not isolated (docs/d3d9-brechas.md,
        // audit 2026-12-02, case (a)). Diagnosis only: MACKY_D3D9_SWVP_CONSTS=256..8192 is the
        // value announced while software vertex processing is on.
        if (b->dev.sw_vp && b->dev.vs_f_max > 256u) {
            if (const char* v = std::getenv("MACKY_D3D9_SWVP_CONSTS")) {
                const long n = std::strtol(v, nullptr, 10);
                if (n >= 256 && n <= static_cast<long>(b->dev.vs_f_max)) e.WriteGuestU32(a[1] + 200u, static_cast<uint32_t>(n));
            }
        }
        return kOk;
    });
    s[8] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // GetDisplayMode(iSwapChain, pMode)
        if (a[1] != 0 || !a[2]) return kInvalidCall;
        WriteDisplayMode(e, b->dev.init.pp, a[2]);
        return kOk;
    });
    s[9] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { // GetCreationParameters
        if (!a[1]) return kInvalidCall;
        const uint32_t p[4] = {b->dev.init.adapter, b->dev.init.dev_type, b->dev.init.focus_hwnd, b->dev.init.behavior_flags};
        e.WriteGuestBytes(a[1], p, sizeof(p));
        return kOk;
    });
    // SetCursorProperties(XHotSpot, YHotSpot, pCursorBitmap). The bitmap must be D3DFMT_A8R8G8B8
    // (d3d9 docs); its pixels are copied now, so later writes to the surface do not change the
    // cursor. Sims2EP9 builds it from the .cur bits (0xeb9c1b alpha 0xFF, 0xeb9cba AND mask -> 0).
    // The host shows it natively through host_cursor.hpp (macOS hardware cursor, no draw pass).
    s[10] = Method(4, [b](X86HybridExecutor&, const uint32_t* a) {
        constexpr uint32_t kFmtA8R8G8B8 = 21u;
        Res* r = b->Find(a[3]);
        if (!r || r->kind != Kind::Surface || r->format != kFmtA8R8G8B8) {
            if (TraceDeviceCursor())
                std::fprintf(stderr, "[x86 D3D9] SetCursorProperties(%u, %u, %#x) rejected: %s\n", a[1], a[2], a[3],
                             !r ? "unknown object" : r->kind != Kind::Surface ? "not a surface" : "format is not A8R8G8B8");
            return kInvalidCall;
        }
        const SubRef sub = SurfaceSub(*b, a[3]);
        if (!sub.owner) return kInvalidCall;
        const std::vector<uint8_t> pixels = SubHost(*b, sub); // copy: includes a pending lock / render
        HostCursorImage img;
        if (!HostCursorFromA8R8G8B8(pixels.data(), pixels.size(), sub.width, sub.height,
                                    Layout(sub.format, sub.width, sub.height).pitch, a[1], a[2], img))
            return kInvalidCall;
        static int traced = 0;
        if (traced++ < 8)
            std::fprintf(stderr, "[x86 D3D9] SetCursorProperties %ux%u hot (%u,%u)\n", img.width, img.height, img.hot_x, img.hot_y);
        PublishD3DCursorImage(&img);
        return kOk;
    });
    // SetCursorPosition(X, Y, Flags) (void): a no-op by design (PRES-05). The macOS pointer follows the
    // mouse and a game cannot warp it from here; the cursor image set by SetCursorProperties is what the
    // host shows. D3D9 defines no return value to report that.
    s[11] = Ret(4, kOk);
    s[12] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { // ShowCursor(bShow) -> previous
        const uint32_t prev = b->dev.cursor_visible;
        b->dev.cursor_visible = a[1] ? 1u : 0u;
        if (TraceDeviceCursor()) std::fprintf(stderr, "[x86 D3D9] ShowCursor(%u) prev=%u\n", a[1] ? 1u : 0u, prev);
        PublishD3DCursorVisibility(a[1] != 0);
        return prev;
    });
    // 13: CreateAdditionalSwapChain(pPresentationParameters, ppSwapChain). Windowed only, and only
    // while the implicit chain is windowed (Wine dlls/d3d9/device.c:974-996, tests/device.c:1450-1475
    // expect D3DERR_INVALIDCALL otherwise); the same parameter validation as CreateDevice; the
    // struct comes back with its defaults filled in. The chain owns BackBufferCount fresh surfaces.
    s[13] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1] || !a[2]) return kInvalidCall;
        uint32_t pp[14]{};
        e.ReadGuestBytes(a[1], pp, sizeof(pp));
        if (!pp[8] || !b->dev.init.pp[8]) return kInvalidCall;
        if (!PresentParamsValid(pp)) return kInvalidCall;
        // Size 0 is the window's client area, else the implicit chain's size. hDeviceWindow 0
        // becomes the focus window in the chain (GetPresentParameters, Wine tests/device.c:1378-1388)
        // but the caller's struct gets it back as 0 (tests/device.c:1373).
        const uint32_t hwnd_in = pp[7];
        FillWindowedBackBufferSize(e, pp, b->dev.init.focus_hwnd);
        NormalizePresentParams(pp, b->dev.init.focus_hwnd, b->dev.init.pp);
        LogPresentParams("CreateAdditionalSwapChain", pp, b->dev.init.behavior_flags);
        Bridge::AddChain chain;
        std::memcpy(chain.pp, pp, sizeof(pp));
        for (uint32_t i = 0; i < pp[3]; ++i) {
            Res r;
            r.width = pp[0]; r.height = pp[1]; r.format = pp[2]; r.usage = 1u; // RENDERTARGET
            r.multisample = pp[4]; r.multisample_quality = pp[5];
            const uint32_t id = b->NewObject(Kind::Surface, r);
            if (!id) {
                for (uint32_t surf : chain.bufs) b->Release(surf);
                return kOutOfVideoMemory;
            }
            chain.bufs.push_back(id);
        }
        const uint32_t obj = b->NewObject(Kind::SwapChain, Res{});
        if (!obj) {
            for (uint32_t surf : chain.bufs) b->Release(surf);
            return kOutOfVideoMemory;
        }
        b->add_chains.emplace(obj, std::move(chain));
        uint32_t out_pp[14];
        std::memcpy(out_pp, pp, sizeof(pp));
        out_pp[7] = hwnd_in;
        e.WriteGuestBytes(a[1], out_pp, sizeof(out_pp));
        e.WriteGuestU32(a[2], obj);
        return kOk;
    });
    // 14: GetSwapChain(iSwapChain, ppSwapChain): only the implicit chains, never an additional one
    // (Wine d3d9/device.c:1014-1036, tests/device.c:1442-1449); the output is NULLed on failure.
    s[14] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[2]) return kInvalidCall;
        if (a[1] != 0) { e.WriteGuestU32(a[2], 0u); return kInvalidCall; }
        b->OutRef(a[2], b->dev.swapchain);
        return kOk;
    });
    s[15] = Ret(1, 1u); // GetNumberOfSwapChains
    s[16] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { // Reset(pPresentationParameters)
        if (!a[1]) return kInvalidCall;
        uint32_t pp[14]{};
        e.ReadGuestBytes(a[1], pp, sizeof(pp));
        // Same validation as CreateDevice (wined3d_swapchain_desc_from_d3d9): an invalid struct
        // fails Reset with D3DERR_INVALIDCALL and leaves the device as it was (Wine d3d9/device.c:1138-1141).
        if (!PresentParamsValid(pp)) {
            LogPresentParams("Reset rejected", pp, b->dev.init.behavior_flags);
            return kInvalidCall;
        }
        // Release the bindings first: the auto depth-stencil below may be destroyed, and a
        // stale slot must not release a reused id later.
        UnbindAll(*b);
        uint32_t* cur = b->dev.init.pp;
        // Width / Height 0 (windowed) take the window's client area as it is now; without a window
        // they keep the current value, like BackBufferFormat 0. BackBufferCount 0 is 1, hDeviceWindow 0 is the focus window; everything
        // else is taken as given. The defaults go back into the caller's struct, as in CreateDevice.
        FillWindowedBackBufferSize(e, pp, b->dev.init.focus_hwnd);
        NormalizePresentParams(pp, b->dev.init.focus_hwnd, cur);
        std::memcpy(cur, pp, sizeof(pp));
        e.WriteGuestBytes(a[1], pp, sizeof(pp));
        LogPresentParams("Reset", pp, b->dev.init.behavior_flags);
        if (Res* bb = b->Find(b->dev.backbuffer)) {
            b->UnlockSub(*bb, 0);
            bb->width = cur[0]; bb->height = cur[1]; bb->format = cur[2]; bb->multisample = cur[4]; bb->multisample_quality = cur[5];
            for (auto& h : bb->host) h.clear(); // keep host.size() == mem.size(): LockSub / UnlockSub index both
            ++bb->gen;
        }
        // Automatic depth-stencil (EnableAutoDepthStencil / AutoDepthStencilFormat): resized to
        // the new back buffer, created if it did not exist, released if no longer asked for.
        // The GPU copy follows the size (GpuDepthFor recreates it), the reference mirror too.
        if (cur[9]) {
            if (Res* ds = b->Find(b->dev.depth_surface)) {
                b->UnlockSub(*ds, 0);
                ds->width = cur[0]; ds->height = cur[1]; ds->format = cur[10];
                ds->multisample = cur[4]; ds->multisample_quality = cur[5]; // FMT-01: same as the back buffer
                for (auto& h : ds->host) h.clear();
                ++ds->gen;
            } else {
                Res nds;
                nds.width = cur[0]; nds.height = cur[1]; nds.format = cur[10]; nds.usage = 2u; // DEPTHSTENCIL
                nds.multisample = cur[4]; nds.multisample_quality = cur[5];
                b->dev.depth_surface = b->NewObject(Kind::Surface, nds);
            }
        } else if (b->dev.depth_surface) {
            b->Destroy(b->dev.depth_surface);
            b->dev.depth_surface = 0;
        }
        // BackBufferCount may have changed: buffers 1.. are created or released, and every buffer
        // takes the new shape (contents are lost on Reset, as for buffer 0).
        ResizeImplicitChain(*b, cur[3]);
        for (uint32_t id : b->bb_extra) {
            if (Res* bx = b->Find(id)) {
                b->UnlockSub(*bx, 0);
                bx->width = cur[0]; bx->height = cur[1]; bx->format = cur[2]; bx->multisample = cur[4]; bx->multisample_quality = cur[5];
                for (auto& h : bx->host) h.clear();
                ++bx->gen;
            }
            b->targets.erase(id);
        }
        // Targets resized: the reference mirrors are rebuilt at the new size on next use.
        b->targets.erase(b->dev.backbuffer);
        if (b->dev.depth_surface) b->targets.erase(b->dev.depth_surface);
        ApplyDefaultState(*b);
        return kOk;
    });
    s[17] = Method(5, [b](X86HybridExecutor&, const uint32_t*) { return PresentFrame(*b); });
    s[18] = Method(5, [b](X86HybridExecutor&, const uint32_t* a) { // GetBackBuffer(iSwapChain, iBackBuffer, Type, pp)
        // The output is NULLed first and stays NULL on failure (Wine d3d9/device.c:1358-1387,
        // tests/device.c:1311-1319); index i is the i-th buffer of the chain, a distinct surface.
        if (!a[4]) return kInvalidCall;
        b->exec->WriteGuestU32(a[4], 0u);
        if (a[1] != 0 || a[2] >= b->bb_extra.size() + 1u) return kInvalidCall;
        b->OutRef(a[4], a[2] == 0 ? b->dev.backbuffer : b->bb_extra[a[2] - 1u]);
        return kOk;
    });
    s[19] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { // GetRasterStatus(iSwapChain, pRasterStatus)
        if (a[1] != 0) return kInvalidCall;
        return RasterStatus(*b, a[2]);
    });
    // SetDialogBoxMode(bEnableDialogs): no effect windowed. Full screen it fails (D3DERR_INVALIDCALL) unless
    // the device was created with a GDI-compatible back buffer (X1R5G5B5 / R5G6B5 / X8R8G8B8), no
    // multisampling, D3DSWAPEFFECT_DISCARD, D3DPRESENTFLAG_LOCKABLE_BACKBUFFER and without
    // D3DCREATE_ADAPTERGROUP_DEVICE, and it is not called between BeginScene and EndScene
    // (IDirect3DDevice9::SetDialogBoxMode, MSDN). pp: [2] format, [4] multisample, [6] swap effect,
    // [8] windowed, [11] flags. There are no GDI dialogs to enable: the call only validates.
    s[20] = Method(2, [b](X86HybridExecutor&, const uint32_t*) {
        const uint32_t* pp = b->dev.init.pp;
        if (pp[8]) return kOk;
        const uint32_t fmt = pp[2];
        const bool gdi_fmt = fmt == 24u || fmt == 23u || fmt == 22u;
        const bool ok = gdi_fmt && pp[4] == 0u && pp[6] == 1u && (pp[11] & 0x1u) &&
                        !(b->dev.init.behavior_flags & 0x200u) && !b->dev.in_scene;
        return ok ? kOk : kInvalidCall;
    });
    // SetGammaRamp(iSwapChain, Flags, pRamp) (void): the ramp goes to the direct presentation
    // (present_fragment maps every channel through it). D3DSGR_CALIBRATE (1) asks for a
    // calibrated ramp: there is no calibrator, the ramp is used as given (D3DCAPS2_CANCALIBRATEGAMMA off).
    s[21] = Method(4, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[3]) return kOk;
        std::array<uint16_t, 3 * 256> ramp{};
        if (!e.ReadGuestBytes(a[3], ramp.data(), sizeof(ramp))) return kOk;
        b->gamma_ramp = ramp;
        if (b->gpu) b->gpu->SetGammaRamp(ramp.data());
        return kOk;
    });
    s[22] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // GetGammaRamp: the ramp set last
        if (!a[2]) return kOk;
        e.WriteGuestBytes(a[2], b->gamma_ramp.data(), sizeof(b->gamma_ramp));
        return kOk;
    });
    // 23: CreateTexture(Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle)
    s[23] = Method(9, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[7] || !a[1] || !a[2]) return kInvalidCall;
        Res r;
        r.width = a[1]; r.height = a[2]; r.usage = a[4]; r.format = a[5]; r.pool = a[6];
        r.levels = (r.usage & kUsageAutoGenMipmap) ? 1u : (a[3] ? std::min(a[3], FullMipCount(a[1], a[2])) : FullMipCount(a[1], a[2]));
        const uint32_t obj = b->NewObject(Kind::Texture, r);
        e.WriteGuestU32(a[7], obj);
        return obj ? kOk : kOutOfVideoMemory;
    });
    // 24: CreateVolumeTexture(Width, Height, Depth, Levels, Usage, Format, Pool, pp, pShared)
    s[24] = Method(10, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[8]) return kInvalidCall;
        Res r;
        r.width = a[1]; r.height = a[2]; r.depth = a[3]; r.usage = a[5]; r.format = a[6]; r.pool = a[7];
        r.levels = a[4] ? std::min(a[4], FullMipCount(a[1], a[2], a[3])) : FullMipCount(a[1], a[2], a[3]);
        const uint32_t obj = b->NewObject(Kind::VolumeTexture, r);
        e.WriteGuestU32(a[8], obj);
        return obj ? kOk : kOutOfVideoMemory;
    });
    // 25: CreateCubeTexture(EdgeLength, Levels, Usage, Format, Pool, pp, pShared)
    s[25] = Method(8, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[6]) return kInvalidCall;
        Res r;
        r.width = r.height = a[1]; r.usage = a[3]; r.format = a[4]; r.pool = a[5];
        r.levels = (r.usage & kUsageAutoGenMipmap) ? 1u : (a[2] ? std::min(a[2], FullMipCount(a[1], a[1])) : FullMipCount(a[1], a[1]));
        const uint32_t obj = b->NewObject(Kind::CubeTexture, r);
        e.WriteGuestU32(a[6], obj);
        return obj ? kOk : kOutOfVideoMemory;
    });
    // 26: CreateVertexBuffer(Length, Usage, FVF, Pool, pp, pShared)
    s[26] = Method(7, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[5] || !a[1]) return kInvalidCall;
        Res r;
        r.size = a[1]; r.usage = a[2]; r.fvf = a[3]; r.pool = a[4]; r.format = kFmtVertexData;
        const uint32_t obj = b->NewObject(Kind::VertexBuffer, r);
        e.WriteGuestU32(a[5], obj);
        return obj ? kOk : kOutOfVideoMemory;
    });
    // 27: CreateIndexBuffer(Length, Usage, Format, Pool, pp, pShared)
    s[27] = Method(7, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[5] || !a[1]) return kInvalidCall;
        Res r;
        r.size = a[1]; r.usage = a[2]; r.format = a[3] ? a[3] : kFmtIndex16; r.pool = a[4];
        const uint32_t obj = b->NewObject(Kind::IndexBuffer, r);
        e.WriteGuestU32(a[5], obj);
        return obj ? kOk : kOutOfVideoMemory;
    });
    // 28/29: CreateRenderTarget / CreateDepthStencilSurface(Width, Height, Format, MultiSample, MSQuality, Lockable|Discard, pp, pShared)
    for (size_t idx : {size_t{28}, size_t{29}}) {
        s[idx] = Method(9, [b, idx](X86HybridExecutor& e, const uint32_t* a) {
            if (!a[7]) return kInvalidCall;
            // FMT-01: a multisample type / quality CheckDeviceMultiSampleType does not offer for
            // the format is refused (MSDN CreateRenderTarget: D3DERR_NOTAVAILABLE).
            if (a[4] && !D3d9SampleCount(a[3], a[4], a[5])) return kNotAvailable;
            Res r;
            r.width = a[1]; r.height = a[2]; r.format = a[3]; r.multisample = a[4]; r.multisample_quality = a[5];
            r.usage = (idx == 28) ? 1u : 2u; // D3DUSAGE_RENDERTARGET / D3DUSAGE_DEPTHSTENCIL
            const uint32_t obj = b->NewObject(Kind::Surface, r);
            e.WriteGuestU32(a[7], obj);
            return obj ? kOk : kOutOfVideoMemory;
        });
    }
    s[30] = Method(5, [b](X86HybridExecutor& e, const uint32_t* a) { // UpdateSurface(src, srcRect, dst, dstPoint)
        const SubRef src = SurfaceSub(*b, a[1]), dst = SurfaceSub(*b, a[3]);
        const Res* sres = b->Find(a[1]);
        const Res* dres = b->Find(a[3]);
        if (!src.owner || !dst.owner || !sres || !dres || a[1] == a[3]) return kInvalidCall;
        // "pSourceSurface ... D3DPOOL_SYSTEMMEM", "pDestinationSurface ... D3DPOOL_DEFAULT", same
        // format, no multisampling, no depth-stencil format, rects inside both surfaces (MSDN).
        if (sres->pool != kPoolSystemMem || dres->pool != kPoolDefault || CopyFormat(src) != CopyFormat(dst) || sres->multisample ||
            dres->multisample || IsDepthFormat(CopyFormat(src)))
            return kInvalidCall;
        int32_t r[4] = {0, 0, static_cast<int32_t>(src.width), static_cast<int32_t>(src.height)};
        ReadRect(e, a[2], r);
        int32_t pt[2] = {0, 0};
        if (a[4]) e.ReadGuestBytes(a[4], pt, 8);
        const int32_t dr[4] = {pt[0], pt[1], pt[0] + (r[2] - r[0]), pt[1] + (r[3] - r[1])};
        if (!RectWithin(r, src.width, src.height) || !RectWithin(dr, dst.width, dst.height)) return kInvalidCall;
        if (r[2] == r[0] || r[3] == r[1]) return kOk;
        // A render-target texture level the GPU draws: copied on the GPU (no wait for its pixels).
        if (!GpuSurfaceCopy(*b, src, r, dst, dr, 0u)) CopyRect(*b, src, r[0], r[1], dst, pt[0], pt[1], r[2] - r[0], r[3] - r[1]);
        ++dst.owner->dbg_updates;
        return kOk;
    });
    s[31] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { // UpdateTexture(src, dst): matching levels
        Res* src = b->Find(a[1]);
        Res* dst = b->Find(a[2]);
        if (!src || !dst || src->format != dst->format || src->kind != dst->kind) return kInvalidCall;
        // SYSTEMMEM -> DEFAULT; an AUTOGENMIPMAP source needs an AUTOGENMIPMAP destination (MSDN).
        if (src->pool != kPoolSystemMem || dst->pool != kPoolDefault) return kInvalidCall;
        if ((src->usage & kUsageAutoGenMipmap) && !(dst->usage & kUsageAutoGenMipmap)) return kInvalidCall;
        const uint32_t faces = (dst->kind == Kind::CubeTexture) ? 6u : 1u;
        const uint32_t sl = std::max(1u, src->levels), dl = std::max(1u, dst->levels);
        uint32_t skip = 0; // src level whose size equals dst level 0
        while (skip < sl && LevelDim(src->width, skip) > dst->width) ++skip;
        // "If the source texture has fewer levels than the destination, the method fails."
        if (skip >= sl || LevelDim(src->width, skip) != dst->width || LevelDim(src->height, skip) != dst->height || sl - skip < dl)
            return kInvalidCall;
        // Copies the source's dirty region and clears it (Wine d3d9/tests/visual.c
        // add_dirty_rect_test): with nothing dirty nothing is copied. The region belongs to level
        // 0; the other levels copy it scaled.
        if (src->readback) ResolveReadback(*b, *src, src->readback_sub);
        const bool all = src->tex_gen != src->gen;
        const std::vector<GpuTextureBox> everything{Bridge::LevelBox(*src, 0)};
        for (uint32_t f = 0; f < faces; ++f) {
            const std::vector<GpuTextureBox> boxes = all ? everything : f < src->tex_boxes.size() ? src->tex_boxes[f] : std::vector<GpuTextureBox>{};
            for (uint32_t l = 0; l < dl && skip + l < sl; ++l) {
                SubRef s1{src, f * sl + skip + l, LevelDim(src->width, skip + l), LevelDim(src->height, skip + l), src->format, 0};
                SubRef d1{dst, f * dl + l, LevelDim(dst->width, l), LevelDim(dst->height, l), dst->format, 0};
                if (dst->kind == Kind::Texture && l < dst->children.size()) d1.surface = dst->children[l];
                const GpuTextureBox level = Bridge::LevelBox(*dst, l);
                for (const GpuTextureBox& b0 : boxes) {
                    const GpuTextureBox bx = Bridge::ToLevel(*src, skip + l, b0);
                    if (!level.Covers(bx)) continue;
                    // A render-target level the GPU draws: copied on the GPU, in order with the draws.
                    const int32_t rc[4] = {static_cast<int32_t>(bx.x0), static_cast<int32_t>(bx.y0), static_cast<int32_t>(bx.x1), static_cast<int32_t>(bx.y1)};
                    if (GpuSurfaceCopy(*b, s1, rc, d1, rc, 0u)) { ++dst->dbg_updates; continue; }
                    const std::vector<uint8_t>& sh = SubHost(*b, s1, false);
                    const bool known = dst->tex_gen == dst->gen && !(dst->usage & kUsageRenderTarget);
                    std::vector<uint8_t>& dh = SubHost(*b, d1);
                    if (sh.size() != dh.size()) continue;
                    const SurfaceLayout lay = Layout(src->format, level.x1, level.y1), row = Layout(src->format, bx.x1 - bx.x0, bx.y1 - bx.y0);
                    const FormatInfo fi = GetFormatInfo(src->format);
                    for (uint32_t z = bx.z0; z < bx.z1; ++z) {
                        const size_t off = size_t{z} * lay.bytes + size_t{bx.y0 / fi.block_dim} * lay.pitch + size_t{bx.x0 / fi.block_dim} * fi.block_bytes;
                        for (uint32_t y = 0; y < row.rows; ++y)
                            std::memcpy(dh.data() + off + size_t{y} * lay.pitch, sh.data() + off + size_t{y} * lay.pitch, row.pitch);
                    }
                    SubCommit(*b, d1);
                    if (known) { // the GPU copy of the destination takes only this
                        Bridge::AddTexBox(*dst, f, Bridge::ToLevel0(*dst, l, bx));
                        Bridge::MarkWritten(*dst, d1.sub);
                        dst->tex_gen = dst->gen;
                    }
                    ++dst->dbg_updates;
                }
            }
        }
        Bridge::ClearTexDirty(*src);
        return kOk;
    });
    s[32] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { // GetRenderTargetData(rt, dst)
        const SubRef src = SurfaceSub(*b, a[1]), dst = SurfaceSub(*b, a[2]);
        const Res* sres = b->Find(a[1]);
        const Res* dres = b->Find(a[2]);
        if (!src.owner || !dst.owner || !sres || !dres) return kInvalidCall;
        // Source: a render target (or render-target texture level) in DEFAULT; destination: a
        // SYSTEMMEM surface of the same size and format; no multisampled source (MSDN).
        if (!(sres->usage & kUsageRenderTarget) || sres->pool != kPoolDefault || dres->pool != kPoolSystemMem || sres->multisample ||
            src.width != dst.width || src.height != dst.height || CopyFormat(src) != CopyFormat(dst))
            return kInvalidCall;
        // GPU-drawn target: a GPU copy into staging, submitted now; the CPU waits only when the
        // game reads the destination (Lock / a copy from it: ResolveReadback). The bytes are the
        // target's own (float formats unconverted).
        GpuTextureFormat fmt = GpuTextureFormat::BGRA8;
        if (b->gpu && GpuOwnsTarget(*b, a[1]) && GpuTargetFormat(CopyFormat(src), fmt)) {
            if (const Bridge::GpuTarget* g = SyncToGpu(*b, a[1])) {
                if (const uint64_t ticket = b->gpu->BeginReadback(g->handle)) {
                    if (dst.owner->readback) b->gpu->CancelReadback(dst.owner->readback);
                    dst.owner->readback = ticket;
                    dst.owner->readback_sub = dst.sub;
                    return kOk;
                }
            }
        }
        CopyRect(*b, src, 0, 0, dst, 0, 0, static_cast<int32_t>(src.width), static_cast<int32_t>(src.height));
        return kOk;
    });
    s[33] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { // GetFrontBufferData(iSwapChain, dst)
        if (a[1] != 0) return kInvalidCall;
        return FrontBufferData(*b, a[2], b->dev.backbuffer);
    });
    s[34] = Method(6, [b](X86HybridExecutor& e, const uint32_t* a) { // StretchRect(src, srcRect, dst, dstRect, Filter)
        const SubRef src = SurfaceSub(*b, a[1]), dst = SurfaceSub(*b, a[3]);
        const Res* sres = b->Find(a[1]);
        const Res* dres = b->Find(a[3]);
        if (!src.owner || !dst.owner || !sres || !dres) return kInvalidCall;
        // IDirect3DDevice9::StretchRect (MSDN): both surfaces in D3DPOOL_DEFAULT; Filter NONE,
        // POINT or LINEAR; rects inside the surfaces (DXVK: out of bounds = INVALIDCALL, an empty
        // rect = D3D_OK and nothing done).
        if (sres->pool != kPoolDefault || dres->pool != kPoolDefault || a[5] > 2u) return kInvalidCall;
        int32_t sr[4] = {0, 0, static_cast<int32_t>(src.width), static_cast<int32_t>(src.height)};
        int32_t dr[4] = {0, 0, static_cast<int32_t>(dst.width), static_cast<int32_t>(dst.height)};
        ReadRect(e, a[2], sr);
        ReadRect(e, a[4], dr);
        if (!RectWithin(sr, src.width, src.height) || !RectWithin(dr, dst.width, dst.height)) return kInvalidCall;
        const int32_t sw = sr[2] - sr[0], sh = sr[3] - sr[1], dw = dr[2] - dr[0], dh = dr[3] - dr[1];
        if (sw == 0 || sh == 0 || dw == 0 || dh == 0) return kOk;
        const bool stretch = sw != dw || sh != dh;
        const uint32_t sf = CopyFormat(src), df = CopyFormat(dst);
        // Depth-stencil: plain depth-stencil surfaces only, whole surface, no conversion or stretch.
        const bool sds = (sres->usage & kUsageDepthStencil) || IsDepthFormat(sf), dds = (dres->usage & kUsageDepthStencil) || IsDepthFormat(df);
        if (sds || dds) {
            const bool whole = sw == static_cast<int32_t>(src.width) && sh == static_cast<int32_t>(src.height) && dw == static_cast<int32_t>(dst.width) &&
                               dh == static_cast<int32_t>(dst.height);
            // MSDN (StretchRect): depth-stencil surfaces only between two of them, same format, the
            // whole surface (no stretch), outside BeginScene / EndScene; DXVK answers the same.
            if (!sds || !dds || sf != df || stretch || !whole || sres->container || dres->container || a[1] == a[3] || b->dev.in_scene)
                return kInvalidCall;
            // GPU: a whole-surface blit of depth and stencil, in order with the frame's draws.
            const uint64_t sd = GpuDepthFor(*b, a[1]), dd = GpuDepthFor(*b, a[3]);
            if (sd && dd && b->gpu->CopyDepthStencil(sd, dd)) return kOk;
            static bool logged = false; // no Metal device (reference rasterizer): depth surfaces have no CPU copy
            if (!logged) { logged = true; std::fprintf(stderr, "[x86 D3D9] StretchRect between depth-stencil surfaces: not copied (no GPU backend)\n"); }
            return kOk;
        }
        // Destination: a render target, a render-target texture level, or (no stretching, from an
        // off-screen plain source) an off-screen plain surface. A plain texture level never.
        const bool src_plain = !sres->container && !(sres->usage & kUsageRenderTarget);
        const bool dst_rt = (dres->usage & kUsageRenderTarget) != 0, dst_plain = !dres->container && !dst_rt;
        if (dres->container && !dst_rt) return kInvalidCall;
        if (dst_plain && (!src_plain || stretch)) return kInvalidCall;
        // "Stretching is not supported between source and destination rectangles on the same
        // surface"; no stretching of compressed surfaces.
        if (stretch && (a[1] == a[3] || GetFormatInfo(sf).block_dim > 1 || GetFormatInfo(df).block_dim > 1)) return kInvalidCall;
        // Format conversion: what CheckDeviceFormatConversion answers (x86_shims_dx.cpp
        // D3d9FormatConversion): the same format, or any two render target formats (the GPU draw
        // samples the source and writes the destination's format, floats included).
        const bool bgra_pair = (sf == 21u || sf == 22u) && (df == 21u || df == 22u);
        GpuTextureFormat conv_fmt = GpuTextureFormat::BGRA8;
        if (sf != df && !bgra_pair && !(GpuTargetFormat(sf, conv_fmt) && GpuTargetFormat(df, conv_fmt))) return kInvalidCall;
        // GPU-drawn destination: a blit or a filtered draw, in order with the frame's draws.
        if (GpuSurfaceCopy(*b, src, sr, dst, dr, a[5])) return kOk;
        // CPU (reference rasterizer frames, CPU-only surfaces).
        if (!stretch && sf == df) {
            CopyRect(*b, src, sr[0], sr[1], dst, dr[0], dr[1], sw, sh);
            return kOk;
        }
        // Scaling / A8R8G8B8 <-> X8R8G8B8 on the CPU: 32-bit formats only; D3DTEXF_LINEAR is a
        // bilinear filter like the GPU's (texel centres, neighbours clamped to the surface, not
        // to the rect); NONE / POINT take the nearest texel.
        if (!bgra_pair) return kInvalidCall;
        const std::vector<uint8_t> sp = SubHost(*b, src);
        std::vector<uint8_t>& dp = SubHost(*b, dst);
        const bool linear = a[5] == 2u && stretch;
        const auto texel = [&](int32_t x, int32_t y, uint8_t out[4]) {
            x = std::clamp(x, 0, static_cast<int32_t>(src.width) - 1);
            y = std::clamp(y, 0, static_cast<int32_t>(src.height) - 1);
            const size_t so = (static_cast<size_t>(y) * src.width + x) * 4u;
            if (so + 4 <= sp.size()) std::memcpy(out, sp.data() + so, 4);
        };
        for (int32_t y = 0; y < dh; ++y) {
            for (int32_t x = 0; x < dw; ++x) {
                uint8_t px[4] = {0, 0, 0, 0};
                if (linear) {
                    const float fx = sr[0] + (x + 0.5f) * static_cast<float>(sw) / static_cast<float>(dw) - 0.5f;
                    const float fy = sr[1] + (y + 0.5f) * static_cast<float>(sh) / static_cast<float>(dh) - 0.5f;
                    const int32_t x0 = static_cast<int32_t>(std::floor(fx)), y0 = static_cast<int32_t>(std::floor(fy));
                    const float tx = fx - static_cast<float>(x0), ty = fy - static_cast<float>(y0);
                    uint8_t t00[4], t10[4], t01[4], t11[4];
                    texel(x0, y0, t00); texel(x0 + 1, y0, t10); texel(x0, y0 + 1, t01); texel(x0 + 1, y0 + 1, t11);
                    for (int c = 0; c < 4; ++c) {
                        const float top = t00[c] + (t10[c] - t00[c]) * tx, bot = t01[c] + (t11[c] - t01[c]) * tx;
                        px[c] = static_cast<uint8_t>(std::lround(top + (bot - top) * ty));
                    }
                } else {
                    texel(sr[0] + x * sw / dw, sr[1] + y * sh / dh, px);
                }
                if (sf == 22u && df == 21u) px[3] = 0xFFu; // X8R8G8B8 -> A8R8G8B8: opaque
                const size_t dof = (static_cast<size_t>(dr[1] + y) * dst.width + dr[0] + x) * 4u;
                if (dof + 4 <= dp.size()) std::memcpy(dp.data() + dof, px, 4);
            }
        }
        SubCommit(*b, dst);
        return kOk;
    });
    s[35] = Method(4, [b](X86HybridExecutor& e, const uint32_t* a) { // ColorFill(surface, rect, color)
        const SubRef dst = SurfaceSub(*b, a[1]);
        const Res* dres = b->Find(a[1]);
        if (!dst.owner || !dres) return kInvalidCall;
        // "a render target, a render-target texture surface, or an off-screen plain surface with
        // a pool type of D3DPOOL_DEFAULT" (MSDN).
        const bool rt = (dres->usage & kUsageRenderTarget) != 0;
        if (dres->pool != kPoolDefault || (dres->usage & kUsageDepthStencil) || IsDepthFormat(CopyFormat(dst)) || (dres->container && !rt))
            return kInvalidCall;
        int32_t r[4] = {0, 0, static_cast<int32_t>(dst.width), static_cast<int32_t>(dst.height)};
        ReadRect(e, a[2], r);
        r[0] = std::max(0, r[0]); r[1] = std::max(0, r[1]);
        r[2] = std::min<int32_t>(r[2], static_cast<int32_t>(dst.width)); r[3] = std::min<int32_t>(r[3], static_cast<int32_t>(dst.height));
        if (r[2] <= r[0] || r[3] <= r[1]) return kOk;
        // GPU-drawn target: a colour-only clear of the rect (any target format; the D3DCOLOR is
        // converted like Clear's), in order with the draws, no readback.
        GpuTextureFormat fmt = GpuTextureFormat::BGRA8;
        if (rt && b->gpu && GpuOwnsTarget(*b, a[1]) && GpuTargetFormat(CopyFormat(dst), fmt)) {
            Bridge::GpuTarget* g = GpuTargetFor(*b, a[1]);
            const bool whole = r[0] == 0 && r[1] == 0 && r[2] == static_cast<int32_t>(dst.width) && r[3] == static_cast<int32_t>(dst.height);
            if (g && whole && !g->cpu_depth) g->cpu_newer = false; // every colour pixel is replaced: no upload first
            g = SyncToGpu(*b, a[1]);
            if (g) {
                b->gpu->ClearRenderTarget(g->handle, 1u, a[3], 1.0f, r, 1u, 0u, 0u);
                g->gpu_newer = true;
                return kOk;
            }
        }
        const uint32_t f = CopyFormat(dst);
        uint32_t bpp = 4u, v = a[3];
        const uint32_t c = a[3], cr = (c >> 16) & 0xFFu, cg = (c >> 8) & 0xFFu, cb = c & 0xFFu;
        if (f == 23u) { bpp = 2u; v = ((cr >> 3) << 11) | ((cg >> 2) << 5) | (cb >> 3); }                              // R5G6B5
        else if (f == 24u || f == 25u) { bpp = 2u; v = ((c >> 31) << 15) | ((cr >> 3) << 10) | ((cg >> 3) << 5) | (cb >> 3); } // X1R5G5B5 / A1R5G5B5
        else if (f != 21u && f != 22u) {
            static bool logged = false;
            if (!logged) { logged = true; std::fprintf(stderr, "[x86 D3D9] ColorFill: format %u on the CPU not converted (open)\n", f); }
            return kOk;
        }
        std::vector<uint8_t>& dp = SubHost(*b, dst);
        const size_t pitch = static_cast<size_t>(dst.width) * bpp;
        for (int32_t y = r[1]; y < r[3]; ++y)
            for (int32_t x = r[0]; x < r[2]; ++x) {
                const size_t o = static_cast<size_t>(y) * pitch + static_cast<size_t>(x) * bpp;
                if (o + bpp <= dp.size()) std::memcpy(dp.data() + o, &v, bpp);
            }
        SubCommit(*b, dst);
        return kOk;
    });
    // 36: CreateOffscreenPlainSurface(Width, Height, Format, Pool, pp, pShared)
    s[36] = Method(7, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[5]) return kInvalidCall;
        Res r;
        r.width = a[1]; r.height = a[2]; r.format = a[3]; r.pool = a[4];
        const uint32_t obj = b->NewObject(Kind::Surface, r);
        e.WriteGuestU32(a[5], obj);
        return obj ? kOk : kOutOfVideoMemory;
    });
    s[37] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { // SetRenderTarget(Index, pRenderTarget)
        if (a[1] >= 4 || (a[1] == 0 && !a[2])) return kInvalidCall;
        b->BindRef(b->dev.render_targets[a[1]], a[2]);
        b->dirty = kDirtyAll;
        // "Setting a new render target will cause the viewport to be set to the full size of the
        // new render target" (IDirect3DDevice9::SetRenderTarget, MSDN): only for index 0.
        // Same for the scissor rectangle (Wine wined3d_device_set_render_target: "Render target 0
        // ... the scissor rect is reset to the full size of the new render target").
        if (a[1] == 0) {
            if (const Res* rt = b->Find(a[2])) FullTargetViewportScissor(b->dev, rt->width, rt->height);
        }
        return kOk;
    });
    s[38] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { // GetRenderTarget(Index, pp)
        if (a[1] >= 4) return kInvalidCall;
        const uint32_t rt = b->dev.render_targets[a[1]];
        if (!rt) { if (a[2]) b->exec->WriteGuestU32(a[2], 0u); return kNotFound; }
        b->OutRef(a[2], rt);
        return kOk;
    });
    s[39] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { // SetDepthStencilSurface
        if (b->dev.depth_stencil != a[1]) { b->BindRef(b->dev.depth_stencil, a[1]); b->dirty |= kDirtyTargets; }
        return kOk;
    });
    s[40] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) {
        if (!b->dev.depth_stencil) { if (a[1]) b->exec->WriteGuestU32(a[1], 0u); return kNotFound; }
        b->OutRef(a[1], b->dev.depth_stencil);
        return kOk;
    });
    s[41] = Method(1, [b](X86HybridExecutor&, const uint32_t*) {
        if (b->dev.in_scene) return kInvalidCall;
        b->dev.in_scene = true;
        return kOk;
    });
    s[42] = Method(1, [b](X86HybridExecutor&, const uint32_t*) {
        if (!b->dev.in_scene) return kInvalidCall;
        b->dev.in_scene = false;
        return kOk;
    });
    s[43] = Method(7, [b](X86HybridExecutor&, const uint32_t* a) { // Clear(Count, pRects, Flags, Color, Z, Stencil)
        DeviceClear(*b, a);
        return kOk;
    });
    s[44] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // SetTransform(State, pMatrix)
        if (!a[2]) return kInvalidCall;
        e.ReadGuestBytes(a[2], Transform(b->W(), a[1]).data(), 64);
        b->Dirty(kDirtyTransforms);
        if (StateMask* m = b->Rec()) m->transforms.insert(a[1]);
        return kOk;
    });
    s[45] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // GetTransform(State, pMatrix)
        if (!a[2]) return kInvalidCall;
        e.WriteGuestBytes(a[2], Transform(b->dev, a[1]).data(), 64);
        return kOk;
    });
    s[46] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // MultiplyTransform: M = M * arg
        if (!a[2]) return kInvalidCall;
        std::array<float, 16> rhs{};
        e.ReadGuestBytes(a[2], rhs.data(), 64);
        // While recording, the left operand is the matrix already recorded, else the device's.
        StateMask* rec = b->Rec();
        const std::array<float, 16> m = (rec && !rec->transforms.count(a[1])) ? Transform(b->dev, a[1]) : Transform(b->W(), a[1]);
        std::array<float, 16> out{};
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                for (int k = 0; k < 4; ++k) out[r * 4 + c] += m[r * 4 + k] * rhs[k * 4 + c];
        Transform(b->W(), a[1]) = out;
        b->Dirty(kDirtyTransforms);
        if (rec) rec->transforms.insert(a[1]);
        return kOk;
    });
    s[47] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kOk;
        e.ReadGuestBytes(a[1], b->W().viewport, 24);
        b->Dirty(kDirtyTargets);
        if (StateMask* m = b->Rec()) m->viewport = true;
        return kOk;
    });
    s[48] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.WriteGuestBytes(a[1], b->dev.viewport, 24); return kOk; });
    s[49] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kOk;
        e.ReadGuestBytes(a[1], b->W().material, 68);
        b->Dirty(kDirtyLights);
        if (StateMask* m = b->Rec()) m->material = true;
        return kOk;
    });
    s[50] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.WriteGuestBytes(a[1], b->dev.material, 68); return kOk; });
    s[51] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // SetLight(Index, pLight)
        if (!a[2]) return kInvalidCall;
        e.ReadGuestBytes(a[2], b->W().lights[a[1]].data(), 104);
        b->Dirty(kDirtyLights);
        if (StateMask* m = b->Rec()) m->lights.insert(a[1]);
        return kOk;
    });
    s[52] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        auto it = b->dev.lights.find(a[1]);
        if (it == b->dev.lights.end() || !a[2]) return kInvalidCall;
        e.WriteGuestBytes(a[2], it->second.data(), 104);
        return kOk;
    });
    s[53] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) {
        DeviceState& d = b->W();
        if (!d.lights.count(a[1])) {
            // Enabling an unset light creates the default light (IDirect3DDevice9::LightEnable):
            // DIRECTIONAL, Diffuse (1, 1, 1, 0), Direction (0, 0, 1), everything else 0.
            std::array<uint8_t, 104>& l = d.lights[a[1]];
            l.fill(0);
            const uint32_t type = 3u;
            const float white[4] = {1.0f, 1.0f, 1.0f, 0.0f}, dir[3] = {0.0f, 0.0f, 1.0f};
            std::memcpy(l.data(), &type, 4);
            std::memcpy(l.data() + 4, white, 16);
            std::memcpy(l.data() + 64, dir, 12);
            if (StateMask* m = b->Rec()) m->lights.insert(a[1]);
        }
        d.light_enable[a[1]] = a[2] ? 1u : 0u;
        b->Dirty(kDirtyLights);
        if (StateMask* m = b->Rec()) m->light_enable.insert(a[1]);
        return kOk;
    });
    s[54] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        auto it = b->dev.light_enable.find(a[1]);
        if (it == b->dev.light_enable.end() || !a[2]) return kInvalidCall;
        e.WriteGuestU32(a[2], it->second);
        return kOk;
    });
    s[55] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (a[1] >= 6 || !a[2]) return kInvalidCall;
        e.ReadGuestBytes(a[2], b->W().clip_planes[a[1]].data(), 16);
        b->Dirty(kDirtyClipFog);
        if (StateMask* m = b->Rec()) m->clip_planes.set(a[1]);
        return kOk;
    });
    s[56] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (a[1] >= 6 || !a[2]) return kInvalidCall;
        e.WriteGuestBytes(a[2], b->dev.clip_planes[a[1]].data(), 16);
        return kOk;
    });
    s[57] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { // SetRenderState(State, Value)
        // The same value again changes nothing ("never set" vs "set" still counts as a change).
        if (TraceStatesOn()) b->state_trace.Note(0, 0, a[1], a[2]);
        RenderStates& rs = b->W().render_states;
        uint32_t old = 0;
        if (!rs.Find(a[1], old) || old != a[2]) { rs.Set(a[1], a[2]); b->Dirty(kDirtyRs); }
        if (StateMask* m = b->Rec()) { if (a[1] < 256) m->rs.set(a[1]); else m->rs_high.insert(a[1]); }
        return kOk;
    });
    s[58] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // GetRenderState(State, pValue)
        if (!a[2]) return kInvalidCall;
        e.WriteGuestU32(a[2], b->dev.render_states.Or(a[1], 0u));
        return kOk;
    });
    s[59] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // CreateStateBlock(Type, pp)
        if (!a[2] || b->recording || a[1] < kSbtAll || a[1] > kSbtVertexState) return kInvalidCall;
        const uint32_t obj = b->NewObject(Kind::StateBlock, Res{});
        e.WriteGuestU32(a[2], obj);
        if (!obj) return kOutOfVideoMemory;
        StateBlockData& sb = b->state_blocks[obj];
        sb.mask = MaskForType(b->dev, a[1]);
        CopyMasked(sb.mask, b->dev, sb.snap); // the block starts with the current state
        return kOk;
    });
    s[60] = Method(1, [b](X86HybridExecutor&, const uint32_t*) { // BeginStateBlock
        if (b->recording) return kInvalidCall;
        b->recording = std::make_unique<StateBlockData>();
        // Fields a recorded call touches only partly (vdecl vs FVF) keep the device's values.
        b->recording->snap = b->dev;
        return kOk;
    });
    s[61] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { // EndStateBlock(ppSB)
        if (!b->recording || !a[1]) return kInvalidCall;
        std::unique_ptr<StateBlockData> rec = std::move(b->recording);
        const uint32_t obj = b->NewObject(Kind::StateBlock, Res{});
        e.WriteGuestU32(a[1], obj);
        if (!obj) return kOutOfVideoMemory;
        b->state_blocks[obj] = std::move(*rec);
        return kOk;
    });
    // SetClipStatus / GetClipStatus(pClipStatus): D3DERR_INVALIDCALL for a NULL pointer (Wine
    // wined3d_device_set_clip_status does the same). The value round-trips; no draw updates ClipUnion /
    // ClipIntersection (D3DCAPS2 does not advertise clip status), a game reads back what it set.
    s[62] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1] || !e.ReadGuestBytes(a[1], b->dev.clip_status, 8)) return kInvalidCall;
        return kOk;
    });
    s[63] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1] || !e.WriteGuestBytes(a[1], b->dev.clip_status, 8)) return kInvalidCall;
        return kOk;
    });
    s[64] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // GetTexture(Stage, pp)
        if (!a[2]) return kInvalidCall;
        const uint32_t t = a[1] < 16 ? b->dev.textures[a[1]] : (a[1] >= 257u && a[1] <= 260u) ? b->dev.vtextures[a[1] - 257u] : 0u;
        e.WriteGuestU32(a[2], t);
        if (t) b->AddRef(t);
        return kOk;
    });
    s[65] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { // SetTexture(Stage, pTexture)
        // D3DVERTEXTEXTURESAMPLER0..3 (257..260) have their own slots: they used to alias pixel stages 0..3
        // and overwrote their textures (DEV-09). No vertex texture fetch is advertised, so the binding is
        // kept for GetTexture only (not part of state blocks) and never sampled.
        if (a[1] >= 257u && a[1] <= 260u) { if (!b->recording) b->BindRef(b->dev.vtextures[a[1] - 257u], a[2]); return kOk; }
        const uint32_t stage = a[1];
        if (stage < 16) {
            uint32_t& t = b->W().textures[stage];
            if (t != a[2]) { b->Bind(t, a[2]); b->Dirty(kDirtyTextures); }
            if (StateMask* m = b->Rec()) m->textures.set(stage);
        }
        return kOk;
    });
    s[66] = Method(4, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[3]) return kInvalidCall;
        e.WriteGuestU32(a[3], (a[1] < 8 && a[2] < 33) ? b->dev.tss[a[1]][a[2]] : 0u);
        return kOk;
    });
    s[67] = Method(4, [b](X86HybridExecutor&, const uint32_t* a) {
        if (TraceStatesOn()) b->state_trace.Note(1, a[1], a[2], a[3]);
        if (a[1] < 8 && a[2] < 33) {
            uint32_t& v = b->W().tss[a[1]][a[2]];
            if (v != a[3]) { v = a[3]; b->Dirty(kDirtyTss); }
            if (StateMask* m = b->Rec()) m->tss[a[1]].set(a[2]);
        }
        return kOk;
    });
    s[68] = Method(4, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[3]) return kInvalidCall;
        const uint32_t smp = (a[1] >= 257u) ? (a[1] - 257u + 12u) : a[1];
        e.WriteGuestU32(a[3], (smp < 16 && a[2] < 14) ? b->dev.sampler[smp][a[2]] : 0u);
        return kOk;
    });
    s[69] = Method(4, [b](X86HybridExecutor&, const uint32_t* a) {
        const uint32_t smp = (a[1] >= 257u) ? (a[1] - 257u + 12u) : a[1];
        if (TraceStatesOn()) b->state_trace.Note(2, a[1] >= 257u ? a[1] - 257u + 16u : a[1], a[2], a[3]);
        if (smp < 16 && a[2] < 14) {
            uint32_t& v = b->W().sampler[smp][a[2]];
            if (v != a[3]) { v = a[3]; b->Dirty(kDirtySampler); }
            if (StateMask* m = b->Rec()) m->sampler[smp].set(a[2]);
        }
        return kOk;
    });
    s[70] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { return ValidateDeviceImpl(*b, e, a); }); // SH-01
    // SetPaletteEntries / GetPaletteEntries(PaletteNumber, pEntries): 256 PALETTEENTRY (4 bytes) per palette;
    // they round-trip. Nothing samples them: P8 / A8P8 and D3DPTEXTURECAPS_ALPHAPALETTE are not advertised
    // (CheckDeviceFormat rejects them, TextureCaps has no ALPHAPALETTE), so a game cannot create a palettized
    // texture here. A palette never set reads back as zeros. NULL pointer: D3DERR_INVALIDCALL.
    s[71] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        std::array<uint32_t, 256> pal{};
        if (!a[2] || !e.ReadGuestBytes(a[2], pal.data(), sizeof(pal))) return kInvalidCall;
        b->dev.palettes[a[1]] = pal;
        return kOk;
    });
    s[72] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[2]) return kInvalidCall;
        std::array<uint32_t, 256> pal{};
        if (auto it = b->dev.palettes.find(a[1]); it != b->dev.palettes.end()) pal = it->second;
        return e.WriteGuestBytes(a[2], pal.data(), sizeof(pal)) ? kOk : kInvalidCall;
    });
    s[73] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->dev.cur_palette = a[1]; return kOk; });
    s[74] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.WriteGuestU32(a[1], b->dev.cur_palette); return kOk; });
    s[75] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kOk;
        e.ReadGuestBytes(a[1], b->W().scissor, 16);
        b->Dirty(kDirtyClipFog);
        if (StateMask* m = b->Rec()) m->scissor = true;
        return kOk;
    });
    s[76] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.WriteGuestBytes(a[1], b->dev.scissor, 16); return kOk; });
    // SetSoftwareVertexProcessing(bSoftware) / GetSoftwareVertexProcessing. Native d3d9 only honours
    // the switch on a MIXED device; Wine accepts it on any device and just stores the BOOL
    // (dlls/d3d9/device.c:3052-3078, wined3d_device_set_software_vertex_processing), and so do we: a
    // game that toggles it on a hardware or software device keeps working. The value starts from the
    // BehaviorFlags (SOFTWARE_VERTEXPROCESSING: TRUE; HARDWARE and MIXED: FALSE), see CreateGuestD3d9Device.
    s[77] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->dev.sw_vp = a[1]; return kOk; });
    s[78] = Method(1, [b](X86HybridExecutor&, const uint32_t*) { return b->dev.sw_vp; });
    // SetNPatchMode(float nSegments) / GetNPatchMode: N-patches are OFF and declared so (DevCaps has no
    // D3DDEVCAPS_NPATCHES / RTPATCHES / QUINTICRTPATCHES; "less than 1.0 disables N-patches", MSDN). The value
    // round-trips and tessellates nothing. GetNPatchMode returns a float: ST(0) gets it (x87 callers read it)
    // and EAX carries the same bits for the rare caller that does not.
    s[79] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->dev.npatch = a[1]; return kOk; });
    s[80] = [b](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
        uint32_t self = 0;
        if (!e.Pop32(cpu, self)) return false;
        float f = 0.0f;
        std::memcpy(&f, &b->dev.npatch, sizeof(f));
        cpu.top = (cpu.top - 1) & 7;
        cpu.st[cpu.top] = static_cast<double>(f);
        cpu.regs[0] = b->dev.npatch;
        return true;
    };
    // MACKY_TRACE_DRAWS=N: describe every draw of frames 1, N, 2N... (pipeline choice, inputs).
    static const uint64_t trace_every = [] {
        const char* v = std::getenv("MACKY_TRACE_DRAWS");
        return v ? std::max<uint64_t>(1, std::strtoull(v, nullptr, 0)) : 0;
    }();
    auto shader_version = [b](uint32_t obj) -> uint32_t {
        auto it = b->res.find(obj);
        if (it == b->res.end() || it->second.blob.size() < 4) return 0;
        uint32_t v = 0;
        std::memcpy(&v, it->second.blob.data(), 4);
        return v;
    };
    auto trace_draw = [b, shader_version](const char* kind, const uint32_t* a, int n) {
        if (!trace_every || (b->dev.frames + 1) % trace_every != 1 % trace_every) return;
        const DeviceState& d = b->dev;
        std::string decl;
        if (auto it = b->res.find(d.vdecl); d.vdecl && it != b->res.end()) {
            for (size_t i = 0; i + 8 <= it->second.blob.size() && it->second.blob[i] != 0xFF; i += 8) {
                const uint8_t* el = it->second.blob.data() + i;
                char buf[40];
                std::snprintf(buf, sizeof(buf), " s%u+%u:t%u/u%u.%u", el[0] | (el[1] << 8), el[2] | (el[3] << 8), el[4], el[6], el[7]);
                decl += buf;
            }
        }
        uint32_t tw = 0, th = 0, tf = 0;
        if (auto it = b->res.find(d.textures[0]); d.textures[0] && it != b->res.end()) { tw = it->second.width; th = it->second.height; tf = it->second.format; }
        std::fprintf(stderr, "[draw] f=%llu %s args=", static_cast<unsigned long long>(d.frames + 1), kind);
        for (int i = 1; i < n; ++i) std::fprintf(stderr, "%u%s", a[i], i + 1 < n ? "," : "");
        std::fprintf(stderr, " vs=%08x ps=%08x fvf=0x%x decl=[%s] s0=0x%x+%u/%u ib=0x%x tex0=%ux%u fmt=0x%x rt0=0x%x",
                     shader_version(d.vs), shader_version(d.ps), d.fvf, decl.c_str(), d.streams[0][0], d.streams[0][1],
                     d.streams[0][2], d.indices, tw, th, tf, d.render_targets[0]);
        // Fog (FOGENABLE 28, FOGCOLOR 34, FOGTABLEMODE 35, FOGVERTEXMODE 140) and stage 0/1
        // D3DTSS_TEXCOORDINDEX (TCI in the high word) / D3DTSS_TEXTURETRANSFORMFLAGS.
        std::fprintf(stderr, " fog_en=%u fog_col=0x%08x fog_tbl=%u fog_vtx=%u tci0=0x%x ttff0=0x%x tci1=0x%x ttff1=0x%x\n",
                     RsOr(d, 28, 0), RsOr(d, 34, 0), RsOr(d, 35, 0), RsOr(d, 140, 0), d.tss[0][11], d.tss[0][24],
                     d.tss[1][11], d.tss[1][24]);
    };
    s[81] = Method(4, [b, trace_draw](X86HybridExecutor&, const uint32_t* a) { ++b->dev.draws; trace_draw("DP", a, 4); return DeviceDraw(*b, 0, a); });
    s[82] = Method(7, [b, trace_draw](X86HybridExecutor&, const uint32_t* a) { ++b->dev.draws; trace_draw("DIP", a, 7); return DeviceDraw(*b, 1, a); });
    s[83] = Method(5, [b, trace_draw](X86HybridExecutor&, const uint32_t* a) { ++b->dev.draws; trace_draw("DPUP", a, 5); return DeviceDraw(*b, 2, a); });
    s[84] = Method(9, [b, trace_draw](X86HybridExecutor&, const uint32_t* a) { ++b->dev.draws; trace_draw("DIPUP", a, 9); return DeviceDraw(*b, 3, a); });
    s[85] = Method(7, [b](X86HybridExecutor&, const uint32_t* a) {
        if (g_d3d9_stats.every) g_d3d9_stats.pv_vertices += a[3];
        return ProcessVerticesImpl(*b, a);
    }); // ProcessVertices(SrcStart, DestIndex, VertexCount, pDestBuffer, pDecl, Flags)
    s[86] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // CreateVertexDeclaration(pElements, pp)
        if (!a[1] || !a[2]) return kInvalidCall;
        Res r;
        r.blob = ReadVertexDecl(e, a[1]);
        const uint32_t obj = b->NewObject(Kind::VertexDecl, r);
        e.WriteGuestU32(a[2], obj);
        return obj ? kOk : kOutOfVideoMemory;
    });
    s[87] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) {
        DeviceState& d = b->W();
        if (d.vdecl != a[1] || d.use_fvf) { b->Bind(d.vdecl, a[1]); d.use_fvf = false; b->Dirty(kDirtyVertexFormat); }
        if (StateMask* m = b->Rec()) m->vertex_format = true;
        return kOk;
    });
    s[88] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kInvalidCall;
        e.WriteGuestU32(a[1], b->dev.vdecl);
        if (b->dev.vdecl) b->AddRef(b->dev.vdecl);
        return kOk;
    });
    s[89] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) {
        DeviceState& d = b->W();
        if (d.fvf != a[1] || !d.use_fvf) { d.fvf = a[1]; d.use_fvf = true; b->Dirty(kDirtyVertexFormat); }
        if (StateMask* m = b->Rec()) m->vertex_format = true;
        return kOk;
    });
    s[90] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.WriteGuestU32(a[1], b->dev.fvf); return kOk; });
    // 91/106: CreateVertexShader / CreatePixelShader(pFunction, pp)
    for (size_t idx : {size_t{91}, size_t{106}}) {
        s[idx] = Method(3, [b, idx](X86HybridExecutor& e, const uint32_t* a) {
            if (!a[1] || !a[2]) return kInvalidCall;
            Res r;
            r.blob = ReadShaderBytecode(e, a[1]);
            const uint32_t obj = b->NewObject(idx == 91 ? Kind::VertexShader : Kind::PixelShader, r);
            e.WriteGuestU32(a[2], obj);
            return obj ? kOk : kOutOfVideoMemory;
        });
    }
    s[92] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) {
        uint32_t& vs = b->W().vs;
        if (vs != a[1]) { b->Bind(vs, a[1]); b->Dirty(kDirtyShaders); }
        if (StateMask* m = b->Rec()) m->vs = true;
        return kOk;
    });
    s[93] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kInvalidCall;
        e.WriteGuestU32(a[1], b->dev.vs);
        if (b->dev.vs) b->AddRef(b->dev.vs);
        return kOk;
    });
    s[107] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) {
        uint32_t& ps = b->W().ps;
        if (ps != a[1]) { b->Bind(ps, a[1]); b->Dirty(kDirtyShaders); }
        if (StateMask* m = b->Rec()) m->ps = true;
        return kOk;
    });
    s[108] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kInvalidCall;
        e.WriteGuestU32(a[1], b->dev.ps);
        if (b->dev.ps) b->AddRef(b->dev.ps);
        return kOk;
    });
    // Shader constants: Set/Get(StartRegister, pData, Count). F = float4, I = int4, B = BOOL.
    auto const_f = [b](bool vs, bool set) {
        return Method(4, [b, vs, set](X86HybridExecutor& e, const uint32_t* a) {
            DeviceState& d = set ? b->W() : b->dev;
            std::vector<float>& bank = vs ? d.vs_f : d.ps_f;
            // The vertex bank grows on demand up to vs_f_max (8192 with software vertex
            // processing, VsConstFRegs); a register never set reads 0.
            const uint32_t regs = vs ? d.vs_f_max : static_cast<uint32_t>(bank.size() / 4);
            if (!a[2] || a[1] >= regs) return kInvalidCall;
            const uint32_t n = std::min(a[3], regs - a[1]);
            if (set) {
                if (size_t{a[1] + n} * 4u > bank.size()) bank.resize(size_t{a[1] + n} * 4u, 0.0f);
                e.ReadGuestBytes(a[2], bank.data() + a[1] * 4, n * 16u);
            } else {
                std::vector<float> out(size_t{n} * 4u, 0.0f);
                const size_t have = bank.size() / 4;
                if (a[1] < have) std::memcpy(out.data(), bank.data() + a[1] * 4, std::min<size_t>(n, have - a[1]) * 16u);
                e.WriteGuestBytes(a[2], out.data(), n * 16u);
            }
            if (StateMask* m = set ? b->Rec() : nullptr)
                for (uint32_t r = a[1]; r < a[1] + n; ++r) { if (vs) m->vs_f.set(r); else m->ps_f.set(r); }
            return kOk;
        });
    };
    auto const_i = [b](bool vs, bool set) {
        return Method(4, [b, vs, set](X86HybridExecutor& e, const uint32_t* a) {
            DeviceState& d = set ? b->W() : b->dev;
            int32_t (*bank)[4] = vs ? d.vs_i : d.ps_i;
            if (!a[2] || a[1] >= 16) return kInvalidCall;
            const uint32_t n = std::min(a[3], 16u - a[1]);
            if (set) e.ReadGuestBytes(a[2], bank[a[1]], n * 16u);
            else e.WriteGuestBytes(a[2], bank[a[1]], n * 16u);
            if (StateMask* m = set ? b->Rec() : nullptr)
                for (uint32_t r = a[1]; r < a[1] + n; ++r) { if (vs) m->vs_i.set(r); else m->ps_i.set(r); }
            return kOk;
        });
    };
    auto const_b = [b](bool vs, bool set) {
        return Method(4, [b, vs, set](X86HybridExecutor& e, const uint32_t* a) {
            DeviceState& d = set ? b->W() : b->dev;
            uint32_t* bank = vs ? d.vs_b : d.ps_b;
            if (!a[2] || a[1] >= 16) return kInvalidCall;
            const uint32_t n = std::min(a[3], 16u - a[1]);
            if (set) e.ReadGuestBytes(a[2], bank + a[1], n * 4u);
            else e.WriteGuestBytes(a[2], bank + a[1], n * 4u);
            if (StateMask* m = set ? b->Rec() : nullptr)
                for (uint32_t r = a[1]; r < a[1] + n; ++r) { if (vs) m->vs_b.set(r); else m->ps_b.set(r); }
            return kOk;
        });
    };
    s[94] = const_f(true, true);   s[95] = const_f(true, false);
    s[96] = const_i(true, true);   s[97] = const_i(true, false);
    s[98] = const_b(true, true);   s[99] = const_b(true, false);
    s[109] = const_f(false, true); s[110] = const_f(false, false);
    s[111] = const_i(false, true); s[112] = const_i(false, false);
    s[113] = const_b(false, true); s[114] = const_b(false, false);
    s[100] = Method(5, [b](X86HybridExecutor&, const uint32_t* a) { // SetStreamSource(Stream, pData, Offset, Stride)
        if (a[1] >= 16) return kInvalidCall;
        DeviceState& d = b->W();
        uint32_t* st = d.streams[a[1]];
        if (st[0] != a[2] || st[1] != a[3] || st[2] != a[4]) {
            b->Bind(st[0], a[2]); st[1] = a[3]; st[2] = a[4];
            b->Dirty(kDirtyStreams);
        }
        if (StateMask* m = b->Rec()) m->streams.set(a[1]);
        return kOk;
    });
    s[101] = Method(5, [b](X86HybridExecutor& e, const uint32_t* a) { // GetStreamSource(Stream, ppData, pOffset, pStride)
        if (a[1] >= 16) return kInvalidCall;
        const uint32_t vb = b->dev.streams[a[1]][0];
        if (a[2]) { e.WriteGuestU32(a[2], vb); if (vb) b->AddRef(vb); }
        if (a[3]) e.WriteGuestU32(a[3], b->dev.streams[a[1]][1]);
        if (a[4]) e.WriteGuestU32(a[4], b->dev.streams[a[1]][2]);
        return kOk;
    });
    s[102] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) {
        if (a[1] < 16) {
            b->W().stream_freq[a[1]] = a[2];
            if (StateMask* m = b->Rec()) m->stream_freq.set(a[1]);
        }
        return kOk;
    });
    s[103] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (a[1] >= 16 || !a[2]) return kInvalidCall;
        e.WriteGuestU32(a[2], b->dev.stream_freq[a[1]] ? b->dev.stream_freq[a[1]] : 1u);
        return kOk;
    });
    s[104] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) {
        b->Bind(b->W().indices, a[1]);
        if (StateMask* m = b->Rec()) m->indices = true;
        return kOk;
    });
    s[105] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kInvalidCall;
        e.WriteGuestU32(a[1], b->dev.indices);
        if (b->dev.indices) b->AddRef(b->dev.indices);
        return kOk;
    });
    // DrawRectPatch / DrawTriPatch / DeletePatch (DEV-08): higher-order surfaces are not supported
    // (D3DDEVCAPS_RTPATCHES off), and the documented failure is D3DERR_INVALIDCALL; answering S_OK would
    // make the surface vanish without telling the game (Wine returns S_OK for Draw*, INVALIDCALL for Delete).
    s[115] = Ret(4, kInvalidCall); // DrawRectPatch(Handle, pNumSegs, pRectPatchInfo)
    s[116] = Ret(4, kInvalidCall); // DrawTriPatch(Handle, pNumSegs, pTriPatchInfo)
    s[117] = Ret(2, kInvalidCall); // DeletePatch(Handle)
    // 118: CreateQuery(Type, ppQuery). NULL ppQuery asks whether the type is supported.
    s[118] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        const uint32_t type = a[1];
        const bool supported = (type == 4 || type == 8 || type == 9 || type == 10 || type == 11 || type == 12);
        if (!supported) return kNotAvailable;
        if (!a[2]) return kOk;
        Res r;
        r.query_type = type;
        const uint32_t obj = b->NewObject(Kind::Query, r);
        e.WriteGuestU32(a[2], obj);
        return obj ? kOk : kOutOfVideoMemory;
    });
    b->vtables[Kind::Device] = BuildTable(*b->exec, "IDirect3DDevice9", s);
}

} // namespace

uint32_t D3d9SampleCount(uint32_t d3dfmt, uint32_t type, uint32_t quality, uint32_t* quality_levels) {
    if (quality_levels) *quality_levels = 0;
    // Depth-stencil formats CheckDeviceFormat accepts (D24S8, D24X8, D16, D32): one Metal
    // Depth32Float_Stencil8. Colour: the render-target formats (format 0 = the back buffer).
    const bool depth = d3dfmt == 75u || d3dfmt == 77u || d3dfmt == 80u || d3dfmt == 71u;
    GpuTextureFormat fmt = GpuTextureFormat::BGRA8;
    if (!depth && d3dfmt && !GpuTargetFormat(d3dfmt, fmt)) return type == 0u && quality == 0u ? 1u : 0u;
    auto supported = [depth, fmt](uint32_t n) {
        return depth ? MetalBackend::SupportsDepthSampleCount(n) : MetalBackend::SupportsSampleCount(fmt, n);
    };
    if (type == 0u) { // D3DMULTISAMPLE_NONE
        if (quality_levels) *quality_levels = 1;
        return quality == 0u ? 1u : 0u;
    }
    if (type == 1u) { // D3DMULTISAMPLE_NONMASKABLE: quality q = the q-th supported count
        uint32_t levels = 0, samples = 0;
        for (uint32_t n = 2; n <= 16; n *= 2) {
            if (!supported(n)) continue;
            if (levels == quality) samples = n;
            ++levels;
        }
        if (quality_levels) *quality_levels = levels;
        return samples;
    }
    if (type > 16u || !supported(type)) return 0; // 3, 5, 6 ... samples: no Metal count
    if (quality_levels) *quality_levels = 1;
    return quality == 0u ? type : 0u;
}

void FillWindowedBackBufferSize(X86HybridExecutor& exec, uint32_t* pp, uint32_t focus_hwnd) {
    if (!pp[8] || (pp[0] && pp[1])) return;
    const uint32_t hwnd = pp[7] ? pp[7] : focus_hwnd;
    uint32_t w = 0, h = 0;
    if (hwnd == 0x00010004u) { // GetDesktopWindow (kDesktopHwnd, x86_shims_win32_wnd.cpp)
        GetHostPrimaryDisplaySize(w, h);
    } else {
        win32wnd::Window win;
        if (!exec.Windows().Snapshot(hwnd, &win)) return;
        w = static_cast<uint32_t>(std::max(win.ClientW(), 0));
        h = static_cast<uint32_t>(std::max(win.ClientH(), 0));
    }
    if (pp[0] == 0) pp[0] = w ? w : 8u;
    if (pp[1] == 0) pp[1] = h ? h : 8u;
}

uint32_t CreateGuestD3d9Device(X86HybridExecutor& exec, const GuestD3d9DeviceInit& init) {
    auto b = std::make_shared<Bridge>();
    b->exec = &exec;
    b->dev.init = init;
    // Before the vtables: BuildTable installs the timing wrapper only when this is on.
    if (const char* st = std::getenv("MACKY_D3D9_STATS")) g_d3d9_stats.every = static_cast<uint32_t>(std::max(0, std::atoi(st)));

    BuildSurfaceVtable(b);
    BuildVolumeVtable(b);
    BuildTextureVtable(b);
    BuildCubeTextureVtable(b);
    BuildVolumeTextureVtable(b);
    BuildBufferVtable(b, Kind::VertexBuffer);
    BuildBufferVtable(b, Kind::IndexBuffer);
    BuildBlobVtable(b, Kind::VertexDecl, "IDirect3DVertexDeclaration9");
    BuildBlobVtable(b, Kind::VertexShader, "IDirect3DVertexShader9");
    BuildBlobVtable(b, Kind::PixelShader, "IDirect3DPixelShader9");
    BuildQueryVtable(b);
    BuildStateBlockVtable(b);
    BuildSwapChainVtable(b);
    BuildDeviceVtable(b);

    Res dev_res;
    const uint32_t dev = b->NewObject(Kind::Device, dev_res);
    if (!dev) return 0;
    b->dev.self = dev;

    const uint32_t w = init.pp[0], h = init.pp[1];
    Res bb;
    bb.width = w; bb.height = h; bb.format = init.pp[2] ? init.pp[2] : kFmtX8R8G8B8; bb.usage = 1u; // RENDERTARGET
    bb.multisample = init.pp[4];
    bb.multisample_quality = init.pp[5];
    b->dev.backbuffer = b->NewObject(Kind::Surface, bb);
    b->BindRef(b->dev.render_targets[0], b->dev.backbuffer); // swap chain ref + device binding ref
    if (init.pp[9]) { // EnableAutoDepthStencil
        Res ds;
        ds.width = w; ds.height = h; ds.format = init.pp[10]; ds.usage = 2u; // DEPTHSTENCIL
        ds.multisample = init.pp[4]; ds.multisample_quality = init.pp[5]; // FMT-01: same as the back buffer
        b->dev.depth_surface = b->NewObject(Kind::Surface, ds);
        b->BindRef(b->dev.depth_stencil, b->dev.depth_surface); // device ref + binding ref
    }
    b->dev.swapchain = b->NewObject(Kind::SwapChain, Res{});
    // BackBufferCount (pp[3], 1..3 after validation): buffers 1.. of the implicit chain.
    ResizeImplicitChain(*b, std::max(1u, std::min(init.pp[3], 3u)));
    // GetSoftwareVertexProcessing starts as the creation flags say (wined3d_device_create:
    // softwareVertexProcessing = flags & SOFTWARE_VERTEXPROCESSING).
    b->dev.sw_vp = (init.behavior_flags & kCreateSoftwareVp) ? 1u : 0u;
    ApplyDefaultState(*b);
    if (const char* every = std::getenv("MACKY_DUMP_FRAMES")) {
        b->dump_every = std::max<uint64_t>(1, std::strtoull(every, nullptr, 0));
        const char* dir = std::getenv("MACKY_DUMP_DIR");
        b->dump_dir = dir ? dir : ".";
        b->dump_capturing = b->dump_every == 1;
    }
    b->live_capturing = b->exec->HasPresentFrameCallback();
    b->capturing = b->dump_capturing || b->live_capturing;
    if (const char* nv = std::getenv("MACKY_NO_VSYNC")) b->no_vsync = nv[0] != '\0' && nv[0] != '0';
    if (const char* lp = std::getenv("MACKY_LOG_PRESENTS")) b->log_presents = lp[0] != '\0' && lp[0] != '0';

    // Metal GPU path unless MACKY_USE_SOFTRASTER (or no Metal device / metallib): then the
    // reference rasterizer draws capture frames only, as before.
    const char* soft = std::getenv("MACKY_USE_SOFTRASTER");
    if (!(soft && *soft && std::strcmp(soft, "0") != 0)) {
#ifdef MACKY_METALLIB_PATH
        const std::string metallib = MACKY_METALLIB_PATH;
#else
        const std::string metallib;
#endif
        auto gpu = std::make_unique<MetalBackend>();
        if (gpu->InitializeHeadless(metallib)) b->gpu = std::move(gpu);
    }
    const char* dump_gpu = std::getenv("MACKY_DUMP_GPU");
    b->dump_gpu = dump_gpu && *dump_gpu && std::strcmp(dump_gpu, "0") != 0;
    b->frame_cpu = b->gpu && b->dump_capturing && !b->dump_gpu;
    std::printf("[x86 D3D9 bridge] renderer: %s\n", b->gpu ? ("Metal GPU (" + b->gpu->DeviceName() + ")").c_str() : "reference rasterizer");

    // The bridge lives as long as its trampolines (they hold the shared_ptr).
    std::printf("[x86 D3D9 bridge] device=0x%08x backbuffer=%ux%u fmt=%u depth=%u\n", dev, w, h, bb.format, init.pp[10]);
    return dev;
}

} // namespace macky
