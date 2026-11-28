// Guest IDirect3DDevice9 bridge, Phase 1 (state recording, no Metal presentation yet).
//
// Every COM method is __stdcall: the handler pops `this` plus the declared arguments.
// Argument counts below include `this` and follow the d3d9.h vtable order exactly; a wrong
// count unbalances the guest stack, so keep the tables in sync with the SDK headers.

#include "x86_d3d9_bridge.hpp"

#include "macky/d3d9_softraster.hpp"
#include "macky/win32_system.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

namespace macky {

namespace {

using Handler = X86HybridExecutor::ImportHandler;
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
    uint32_t multisample = 0;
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
    uint64_t vram_bytes = 0; // charged against Bridge::kVramBudget (D3DPOOL_DEFAULT)
    uint32_t dbg_locks = 0, dbg_updates = 0; // capture diagnostics: how the contents arrived
};

struct DeviceState {
    uint32_t self = 0;
    GuestD3d9DeviceInit init;
    uint32_t backbuffer = 0, depth_surface = 0, swapchain = 0;
    uint32_t render_targets[4]{};
    uint32_t depth_stencil = 0;
    std::unordered_map<uint32_t, uint32_t> render_states;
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
    std::vector<float> vs_f = std::vector<float>(256 * 4, 0.0f);
    std::vector<float> ps_f = std::vector<float>(224 * 4, 0.0f);
    int32_t vs_i[16][4]{}, ps_i[16][4]{};
    uint32_t vs_b[16]{}, ps_b[16]{};
    uint32_t sw_vp = 0, cur_palette = 0, cursor_visible = 0, npatch = 0;
    bool in_scene = false;
    bool recording_stateblock = false;
    uint64_t frames = 0, draws = 0;
};

struct Bridge {
    X86HybridExecutor* exec = nullptr;
    std::unordered_map<uint32_t, Res> res;
    std::unordered_map<Kind, uint32_t> vtables;
    std::multimap<uint32_t, uint32_t> free_blocks; // size -> guest VA, reused on Release
    uint32_t created[16]{};
    // D3DPOOL_DEFAULT lives in video memory. Games probe VRAM by creating textures until
    // CreateTexture fails, so the budget must be finite and consistent with GetAvailableTextureMem.
    static constexpr uint64_t kVramBudget = macky::kMax32BitReportedVramBytes;
    uint64_t vram_used = 0;
    DeviceState dev;

    // Software capture (MACKY_DUMP_FRAMES=N): every Nth frame is drawn by the reference
    // rasterizer and the back buffer written to MACKY_DUMP_DIR/frame_<n>.png.
    uint64_t dump_every = 0;
    std::string dump_dir;
    bool capturing = false;
    bool dump_capturing = false;
    bool live_capturing = false;
    std::chrono::steady_clock::time_point last_live_present{};
    std::unordered_map<uint32_t, softraster::Target> targets; // render target surface -> pixels

    uint32_t AllocMem(uint32_t bytes) {
        bytes = (std::max(bytes, 16u) + 15u) & ~15u;
        auto it = free_blocks.find(bytes);
        if (it != free_blocks.end()) {
            const uint32_t va = it->second;
            free_blocks.erase(it);
            std::vector<uint8_t> zero(bytes, 0);
            exec->WriteGuestBytes(va, zero.data(), zero.size());
            return va;
        }
        return exec->GuestAlloc(bytes);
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

    uint32_t AddRef(uint32_t obj) {
        if (!obj) return 0;
        uint32_t rc = 0;
        exec->ReadGuestU32(obj + 4u, rc);
        exec->WriteGuestU32(obj + 4u, ++rc);
        return rc;
    }

    uint32_t Release(uint32_t obj) {
        if (!obj) return 0;
        uint32_t rc = 0;
        exec->ReadGuestU32(obj + 4u, rc);
        rc = rc ? rc - 1u : 0u;
        exec->WriteGuestU32(obj + 4u, rc);
        if (rc == 0) Destroy(obj);
        return rc;
    }

    void Destroy(uint32_t obj) {
        Res* r = Find(obj);
        if (!r || r->kind == Kind::Device) return;
        // Children (surface levels) die with their container; the device keeps its own.
        for (uint32_t c : r->children) {
            if (c) res.erase(c);
        }
        vram_used -= std::min(vram_used, r->vram_bytes);
        if (r->container == 0) {
            for (size_t i = 0; i < r->mem.size(); ++i) FreeMem(r->mem[i], SubresourceBytes(*r, static_cast<uint32_t>(i)));
        }
        res.erase(obj);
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
        const uint32_t va = AllocMem(bytes);
        if (!va) return 0;
        const auto& h = r.host[sub];
        if (!h.empty() && !(flags & 0x2000u)) exec->WriteGuestBytes(va, h.data(), std::min<size_t>(h.size(), bytes));
        r.mem[sub] = va;
        return va;
    }

    // Unlock: keep the contents on the host and give the staging block back.
    void UnlockSub(Res& r, uint32_t sub) {
        if (sub >= r.mem.size() || !r.mem[sub]) return;
        const uint32_t bytes = SubresourceBytes(r, sub);
        auto& h = r.host[sub];
        h.resize(bytes);
        exec->ReadGuestBytes(r.mem[sub], h.data(), bytes);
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
        uint32_t a[16]{};
        for (size_t i = 0; i < nargs; ++i) {
            if (!e.Pop32(cpu, a[i])) return false;
        }
        cpu.regs[0] = body(e, a);
        return true;
    };
}

Handler Ret(size_t nargs, uint32_t value) {
    return Method(nargs, [value](X86HybridExecutor&, const uint32_t*) { return value; });
}

uint32_t BuildTable(X86HybridExecutor& exec, const std::string& prefix, std::vector<Handler>& slots) {
    const uint32_t table = exec.GuestAlloc(static_cast<uint32_t>(slots.size() * 4u));
    if (!table) return 0;
    for (size_t i = 0; i < slots.size(); ++i) {
        // Unfilled slots stop the run with "<prefix>::slotN", so a missing method is named.
        Handler h = slots[i] ? slots[i] : Handler([](HybridCpuState&, X86HybridExecutor&) { return false; });
        const std::string name = prefix + "::slot" + std::to_string(i);
        // Log the first failing HRESULTs: a failure the game does not expect leaves it half-initialized.
        Handler logged = [h, name](HybridCpuState& cpu, X86HybridExecutor& e) -> bool {
            static uint32_t logged_failures = 0;
            const bool ok = h(cpu, e);
            if (ok && (cpu.regs[0] & 0x80000000u) && logged_failures < 40) {
                ++logged_failures;
                std::printf("[x86 D3D9 bridge] %s -> hr=0x%08x\n", name.c_str(), cpu.regs[0]);
            }
            return ok;
        };
        const uint32_t tramp = exec.RegisterSyntheticTrampoline(name, logged);
        exec.WriteGuestU32(table + static_cast<uint32_t>(i * 4u), tramp);
    }
    return table;
}

void WriteSurfaceDesc(X86HybridExecutor& e, uint32_t va, uint32_t fmt, uint32_t type, uint32_t usage, uint32_t pool,
                      uint32_t ms, uint32_t w, uint32_t h) {
    const uint32_t d[8] = {fmt, type, usage, pool, ms, 0u, w, h};
    e.WriteGuestBytes(va, d, sizeof(d));
}

// IUnknown (slots 0..2) and GetDevice (slot 3).
void FillUnknownSlots(std::vector<Handler>& s, const std::shared_ptr<Bridge>& b) {
    s[0] = Method(3, [](X86HybridExecutor& e, const uint32_t* a) {
        if (a[2]) e.WriteGuestU32(a[2], 0u);
        return kNoInterface;
    });
    s[1] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { return b->AddRef(a[0]); });
    s[2] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { return b->Release(a[0]); });
    s[3] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->OutRef(a[1], b->dev.self); return kOk; });
}

// IUnknown + IDirect3DResource9 (slots 0..10) shared by surfaces, textures and buffers.
void FillResourceSlots(std::vector<Handler>& s, const std::shared_ptr<Bridge>& b, uint32_t rtype) {
    FillUnknownSlots(s, b);
    s[4] = Ret(5, kOk);       // SetPrivateData(refguid, pData, SizeOfData, Flags)
    s[5] = Ret(4, kNotFound); // GetPrivateData(refguid, pData, pSizeOfData)
    s[6] = Ret(2, kOk);       // FreePrivateData(refguid)
    s[7] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r) return 0u;
        const uint32_t old = r->priority;
        r->priority = a[1];
        return old;
    });
    s[8] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { Res* r = b->Find(a[0]); return r ? r->priority : 0u; });
    s[9] = Ret(1, kOk); // PreLoad (void)
    s[10] = Ret(1, rtype);
}

// IUnknown + GetDevice: vertex declarations, shaders, queries, state blocks, swap chains.
void FillSmallSlots(std::vector<Handler>& s, const std::shared_ptr<Bridge>& b) {
    FillUnknownSlots(s, b);
}

uint32_t LockRectAt(X86HybridExecutor& e, Bridge& b, Res& r, uint32_t sub, uint32_t locked_va, uint32_t rect_va, uint32_t flags) {
    if (!locked_va) return kInvalidCall;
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
    if (rect_va) {
        int32_t left = 0, top = 0;
        e.ReadGuestBytes(rect_va, &left, 4);
        e.ReadGuestBytes(rect_va + 4u, &top, 4);
        const FormatInfo fi = GetFormatInfo(r.format);
        off = static_cast<uint32_t>(top / static_cast<int32_t>(fi.block_dim)) * l.pitch +
              static_cast<uint32_t>(left / static_cast<int32_t>(fi.block_dim)) * fi.block_bytes;
    }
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
        // The container holds the child; a GetSurfaceLevel caller adds its own reference.
    }
    return obj;
}

void BuildSurfaceVtable(const std::shared_ptr<Bridge>& b) {
    std::vector<Handler> s(17);
    FillResourceSlots(s, b, kRtSurface);
    // 11: GetContainer(riid, ppContainer)
    s[11] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        b->OutRef(a[2], (r && r->container) ? r->container : b->dev.self);
        return kOk;
    });
    // 12: GetDesc(pDesc)
    s[12] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[1]) return kInvalidCall;
        WriteSurfaceDesc(e, a[1], r->format, kRtSurface, r->usage, r->pool, r->multisample, r->width, r->height);
        return kOk;
    });
    // 13: LockRect(pLockedRect, pRect, Flags)
    s[13] = Method(4, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r) return kInvalidCall;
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
    s[4] = Ret(5, kOk);
    s[5] = Ret(4, kNotFound);
    s[6] = Ret(2, kOk);
    s[7] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        b->OutRef(a[2], (r && r->container) ? r->container : b->dev.self);
        return kOk;
    });
    s[8] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[1]) return kInvalidCall;
        const uint32_t d[7] = {r->format, kRtVolume, r->usage, r->pool, r->width, r->height, r->depth};
        e.WriteGuestBytes(a[1], d, sizeof(d));
        return kOk;
    });
    s[9] = Method(4, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        Res* t = r ? b->Find(r->container) : nullptr;
        if (!r || !t || !a[1]) return kInvalidCall;
        const SurfaceLayout l = Layout(t->format, r->width, r->height);
        e.WriteGuestU32(a[1], l.pitch);
        e.WriteGuestU32(a[1] + 4u, l.bytes);
        const uint32_t mem = b->LockSub(*t, r->level, a[3]);
        if (!mem) return kOutOfVideoMemory;
        e.WriteGuestU32(a[1] + 8u, mem);
        return kOk;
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
    s[11] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r) return 0u;
        const uint32_t old = r->lod;
        r->lod = a[1];
        return old;
    });
    s[12] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { Res* r = b->Find(a[0]); return r ? r->lod : 0u; });
    s[13] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { Res* r = b->Find(a[0]); return r ? r->levels : 0u; });
    s[14] = Ret(2, kOk);
    s[15] = Ret(1, 2u); // D3DTEXF_LINEAR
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
        if (!r || a[1] >= r->levels) return kInvalidCall;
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
    s[21] = Ret(2, kOk); // AddDirtyRect(pDirtyRect)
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
        if (!r || a[1] > 5 || a[2] >= r->levels) return kInvalidCall;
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
    s[21] = Ret(3, kOk); // AddDirtyRect(FaceType, pDirtyRect)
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
        if (!r || a[1] >= r->levels) return kInvalidCall;
        b->OutRef(a[2], ChildSurface(*b, a[0], a[1], Kind::Volume));
        return kOk;
    });
    // 19: LockBox(Level, pLockedVolume, pBox, Flags)
    s[19] = Method(5, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r || !a[2] || a[1] >= r->levels) return kInvalidCall;
        const SurfaceLayout l = Layout(r->format, LevelDim(r->width, a[1]), LevelDim(r->height, a[1]));
        e.WriteGuestU32(a[2], l.pitch);
        e.WriteGuestU32(a[2] + 4u, l.bytes);
        const uint32_t mem = b->LockSub(*r, a[1], a[4]);
        if (!mem) return kOutOfVideoMemory;
        e.WriteGuestU32(a[2] + 8u, mem);
        return kOk;
    });
    s[20] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { // UnlockBox(Level)
        if (Res* r = b->Find(a[0])) b->UnlockSub(*r, a[1]);
        return kOk;
    });
    s[21] = Ret(2, kOk);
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
        const uint32_t mem = b->LockSub(*r, 0, a[4]);
        if (!mem) return kOutOfVideoMemory;
        e.WriteGuestU32(a[3], mem + a[1]);
        return kOk;
    });
    s[12] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { // Unlock
        if (Res* r = b->Find(a[0])) b->UnlockSub(*r, 0);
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
        default: return 4; // EVENT (8), OCCLUSION (9), TIMESTAMPDISJOINT (11)...
    }
}

void BuildQueryVtable(const std::shared_ptr<Bridge>& b) {
    std::vector<Handler> s(8);
    FillSmallSlots(s, b);
    s[4] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { Res* r = b->Find(a[0]); return r ? r->query_type : 0u; });
    s[5] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { Res* r = b->Find(a[0]); return r ? QueryDataSize(r->query_type) : 0u; });
    s[6] = Ret(2, kOk); // Issue(dwIssueFlags)
    // 7: GetData(pData, dwSize, dwGetDataFlags): results are always ready.
    s[7] = Method(4, [b](X86HybridExecutor& e, const uint32_t* a) {
        Res* r = b->Find(a[0]);
        if (!r) return kInvalidCall;
        if (a[1] && a[2]) {
            std::vector<uint8_t> out(a[2], 0);
            if (r->query_type == 8 && a[2] >= 4) out[0] = 1;                  // EVENT: TRUE
            if (r->query_type == 9 && a[2] >= 4) { uint32_t px = 1000; std::memcpy(out.data(), &px, 4); } // OCCLUSION
            if (r->query_type == 12 && a[2] >= 8) { uint64_t f = 1000000000ull; std::memcpy(out.data(), &f, 8); }
            if (r->query_type == 10 && a[2] >= 8) { uint64_t t = b->dev.frames * 16666667ull; std::memcpy(out.data(), &t, 8); }
            e.WriteGuestBytes(a[1], out.data(), out.size());
        }
        return kOk;
    });
    b->vtables[Kind::Query] = BuildTable(*b->exec, "IDirect3DQuery9", s);
}

void BuildStateBlockVtable(const std::shared_ptr<Bridge>& b) {
    std::vector<Handler> s(6);
    FillSmallSlots(s, b);
    s[4] = Ret(1, kOk); // Capture
    s[5] = Ret(1, kOk); // Apply
    b->vtables[Kind::StateBlock] = BuildTable(*b->exec, "IDirect3DStateBlock9", s);
}

softraster::Target& TargetFor(Bridge& b, uint32_t surface);

uint32_t PresentFrame(Bridge& b) {
    ++b.dev.frames;
    const auto now = std::chrono::steady_clock::now();
    if (b.capturing && b.dev.backbuffer) {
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
    }
    b.dump_capturing = b.dump_every && ((b.dev.frames + 1) % b.dump_every == 0);
    const bool want_live = b.exec->HasPresentFrameCallback() &&
                           (b.last_live_present.time_since_epoch().count() == 0 ||
                            std::chrono::duration_cast<std::chrono::milliseconds>(now - b.last_live_present).count() >= 33);
    b.live_capturing = want_live;
    b.capturing = b.dump_capturing || b.live_capturing;
    if (b.dev.frames <= 3 || (b.dev.frames % 300) == 0) {
        std::fprintf(stderr, "[x86 D3D9 Present #%llu] draws=%llu t=%.3fs\n", static_cast<unsigned long long>(b.dev.frames),
                     static_cast<unsigned long long>(b.dev.draws), static_cast<double>(b.exec->PeekVirtualMicros()) / 1e6);
    }
    b.dev.draws = 0;
    b.exec->RequestYield();
    return kOk;
}

void WriteDisplayMode(X86HybridExecutor& e, const Bridge& b, uint32_t va) {
    const uint32_t m[4] = {b.dev.init.pp[0], b.dev.init.pp[1], b.dev.init.pp[12] ? b.dev.init.pp[12] : 60u, kFmtX8R8G8B8};
    e.WriteGuestBytes(va, m, sizeof(m));
}

void BuildSwapChainVtable(const std::shared_ptr<Bridge>& b) {
    std::vector<Handler> s(10);
    FillSmallSlots(s, b);
    s[3] = Method(6, [b](X86HybridExecutor&, const uint32_t*) { return PresentFrame(*b); }); // Present(src, dst, hwnd, dirty, flags)
    s[4] = Ret(2, kOk);                                                                       // GetFrontBufferData(pDestSurface)
    // 5: GetBackBuffer(iBackBuffer, Type, ppBackBuffer)
    s[5] = Method(4, [b](X86HybridExecutor&, const uint32_t* a) { b->OutRef(a[3], b->dev.backbuffer); return kOk; });
    s[6] = Method(2, [](X86HybridExecutor& e, const uint32_t* a) {
        if (a[1]) { e.WriteGuestU32(a[1], 0u); e.WriteGuestU32(a[1] + 4u, 0u); }
        return kOk;
    });
    s[7] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) WriteDisplayMode(e, *b, a[1]); return kOk; });
    s[8] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->OutRef(a[1], b->dev.self); return kOk; });
    s[9] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (a[1]) e.WriteGuestBytes(a[1], b->dev.init.pp, sizeof(b->dev.init.pp));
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

// A surface's pixels live in its container's subresource (texture level) or in the surface itself.
struct SubRef {
    Res* owner = nullptr;
    uint32_t sub = 0, width = 0, height = 0, format = 0, surface = 0;
};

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

// Host bytes of a subresource, brought up to date with a pending lock and with the software
// render target (when the surface was rendered to by the capture rasterizer).
std::vector<uint8_t>& SubHost(Bridge& b, const SubRef& s) {
    Res& r = *s.owner;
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
    auto t = b.targets.find(s.surface);
    if (t != b.targets.end() && (s.format == 21u || s.format == 22u) && t->second.color.size() * 4u == h.size())
        std::memcpy(t->second.color.data(), h.data(), h.size());
}

// Copies a w x h pixel rectangle between two subresources of the same format (block-aware).
void CopyRect(Bridge& b, const SubRef& src, int32_t sx, int32_t sy, const SubRef& dst, int32_t dx, int32_t dy, int32_t w, int32_t h) {
    if (!src.owner || !dst.owner || src.format != dst.format) return;
    const FormatInfo fi = GetFormatInfo(src.format);
    const SurfaceLayout ls = Layout(src.format, src.width, src.height), ld = Layout(dst.format, dst.width, dst.height);
    std::vector<uint8_t> tmp = SubHost(b, src); // copy: src and dst may be the same subresource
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
    float diffuse[4];
    std::memcpy(diffuse, d.material, 16);
    auto ch = [](float f) { return static_cast<uint32_t>(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f); };
    c.material_diffuse = (ch(diffuse[3]) << 24) | (ch(diffuse[0]) << 16) | (ch(diffuse[1]) << 8) | ch(diffuse[2]);
    std::memcpy(c.viewport, d.viewport, sizeof(c.viewport));
    std::memcpy(c.scissor, d.scissor, sizeof(c.scissor));
    static const bool no_atest = std::getenv("MACKY_CAPTURE_NOATEST") != nullptr;
    c.render_state = [&d](uint32_t st) {
        if (no_atest && st == 15) return 0u;
        auto it = d.render_states.find(st);
        return it == d.render_states.end() ? 0u : it->second;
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

void CaptureClear(Bridge& b, const uint32_t* a) { // Clear(Count, pRects, Flags, Color, Z, Stencil)
    const uint32_t rt = b.dev.render_targets[0];
    if (!rt) return;
    std::vector<int32_t> rects;
    if (a[1] && a[2] && a[1] < 4096) {
        rects.resize(a[1] * 4u);
        b.exec->ReadGuestBytes(a[2], rects.data(), rects.size() * 4u);
    }
    float z = 1.0f;
    std::memcpy(&z, &a[5], 4);
    softraster::Target& t = TargetFor(b, rt);
    softraster::Clear(t, a[3], a[4], z, rects);
    WriteBackTarget(b, rt, t);
}

void BuildDeviceVtable(const std::shared_ptr<Bridge>& b) {
    std::vector<Handler> s(119);

    s[0] = Method(3, [](X86HybridExecutor& e, const uint32_t* a) {
        if (a[2]) e.WriteGuestU32(a[2], a[0]);
        return kOk;
    });
    s[1] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) { return b->AddRef(a[0]); });
    s[2] = Method(1, [b](X86HybridExecutor&, const uint32_t* a) {
        uint32_t rc = 0;
        b->exec->ReadGuestU32(a[0] + 4u, rc);
        rc = rc ? rc - 1u : 0u;
        b->exec->WriteGuestU32(a[0] + 4u, rc);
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
    s[5] = Ret(1, kOk);                          // EvictManagedResources
    s[6] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { // GetDirect3D(ppD3D9)
        if (!a[1]) return kInvalidCall;
        e.WriteGuestU32(a[1], b->dev.init.d3d9_self);
        b->AddRef(b->dev.init.d3d9_self);
        return kOk;
    });
    s[7] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { // GetDeviceCaps(pCaps)
        if (!a[1] || !b->dev.init.write_caps) return kInvalidCall;
        b->dev.init.write_caps(e, a[1]);
        return kOk;
    });
    s[8] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[2]) WriteDisplayMode(e, *b, a[2]); return kOk; });
    s[9] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { // GetCreationParameters
        if (!a[1]) return kInvalidCall;
        const uint32_t p[4] = {b->dev.init.adapter, b->dev.init.dev_type, b->dev.init.focus_hwnd, b->dev.init.behavior_flags};
        e.WriteGuestBytes(a[1], p, sizeof(p));
        return kOk;
    });
    s[10] = Ret(4, kOk); // SetCursorProperties(X, Y, pCursorBitmap)
    s[11] = Ret(4, kOk); // SetCursorPosition(X, Y, Flags) (void)
    s[12] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { // ShowCursor(bShow) -> previous
        const uint32_t prev = b->dev.cursor_visible;
        b->dev.cursor_visible = a[1];
        return prev;
    });
    s[13] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { b->OutRef(a[2], b->dev.swapchain); return kOk; });
    s[14] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) {
        if (a[1] != 0) return kInvalidCall;
        b->OutRef(a[2], b->dev.swapchain);
        return kOk;
    });
    s[15] = Ret(1, 1u); // GetNumberOfSwapChains
    s[16] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { // Reset(pPresentationParameters)
        if (a[1]) {
            uint32_t pp[14]{};
            e.ReadGuestBytes(a[1], pp, sizeof(pp));
            if (pp[0]) b->dev.init.pp[0] = pp[0];
            if (pp[1]) b->dev.init.pp[1] = pp[1];
            if (Res* bb = b->Find(b->dev.backbuffer)) { b->UnlockSub(*bb, 0); bb->width = b->dev.init.pp[0]; bb->height = b->dev.init.pp[1]; bb->host.clear(); }
            std::printf("[x86 D3D9 Reset] %ux%u windowed=%u\n", b->dev.init.pp[0], b->dev.init.pp[1], pp[8]);
        }
        return kOk;
    });
    s[17] = Method(5, [b](X86HybridExecutor&, const uint32_t*) { return PresentFrame(*b); });
    s[18] = Method(5, [b](X86HybridExecutor&, const uint32_t* a) { // GetBackBuffer(iSwapChain, iBackBuffer, Type, pp)
        b->OutRef(a[4], b->dev.backbuffer);
        return kOk;
    });
    s[19] = Method(3, [](X86HybridExecutor& e, const uint32_t* a) {
        if (a[2]) { e.WriteGuestU32(a[2], 0u); e.WriteGuestU32(a[2] + 4u, 0u); }
        return kOk;
    });
    s[20] = Ret(2, kOk); // SetDialogBoxMode
    s[21] = Ret(4, kOk); // SetGammaRamp(iSwapChain, Flags, pRamp) (void)
    s[22] = Method(3, [](X86HybridExecutor& e, const uint32_t* a) { // GetGammaRamp: identity
        if (!a[2]) return kOk;
        uint16_t ramp[3 * 256];
        for (uint32_t i = 0; i < 256; ++i) ramp[i] = ramp[256 + i] = ramp[512 + i] = static_cast<uint16_t>(i * 257u);
        e.WriteGuestBytes(a[2], ramp, sizeof(ramp));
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
            Res r;
            r.width = a[1]; r.height = a[2]; r.format = a[3]; r.multisample = a[4];
            r.usage = (idx == 28) ? 1u : 2u; // D3DUSAGE_RENDERTARGET / D3DUSAGE_DEPTHSTENCIL
            const uint32_t obj = b->NewObject(Kind::Surface, r);
            e.WriteGuestU32(a[7], obj);
            return obj ? kOk : kOutOfVideoMemory;
        });
    }
    s[30] = Method(5, [b](X86HybridExecutor& e, const uint32_t* a) { // UpdateSurface(src, srcRect, dst, dstPoint)
        const SubRef src = SurfaceSub(*b, a[1]), dst = SurfaceSub(*b, a[3]);
        if (!src.owner || !dst.owner) return kInvalidCall;
        int32_t r[4] = {0, 0, static_cast<int32_t>(src.width), static_cast<int32_t>(src.height)};
        ReadRect(e, a[2], r);
        int32_t pt[2] = {0, 0};
        if (a[4]) e.ReadGuestBytes(a[4], pt, 8);
        CopyRect(*b, src, r[0], r[1], dst, pt[0], pt[1], r[2] - r[0], r[3] - r[1]);
        ++dst.owner->dbg_updates;
        return kOk;
    });
    s[31] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { // UpdateTexture(src, dst): matching levels
        Res* src = b->Find(a[1]);
        Res* dst = b->Find(a[2]);
        if (!src || !dst || src->format != dst->format) return kInvalidCall;
        const uint32_t faces = (dst->kind == Kind::CubeTexture) ? 6u : 1u;
        const uint32_t sl = std::max(1u, src->levels), dl = std::max(1u, dst->levels);
        uint32_t skip = 0; // src level whose size equals dst level 0
        while (skip < sl && LevelDim(src->width, skip) > dst->width) ++skip;
        for (uint32_t f = 0; f < faces; ++f) {
            for (uint32_t l = 0; l < dl && skip + l < sl; ++l) {
                SubRef s1{src, f * sl + skip + l, LevelDim(src->width, skip + l), LevelDim(src->height, skip + l), src->format, 0};
                SubRef d1{dst, f * dl + l, LevelDim(dst->width, l), LevelDim(dst->height, l), dst->format, 0};
                if (dst->kind == Kind::Texture && l < dst->children.size()) d1.surface = dst->children[l];
                const std::vector<uint8_t>& sh = SubHost(*b, s1);
                std::vector<uint8_t>& dh = SubHost(*b, d1);
                if (sh.size() == dh.size()) { dh = sh; SubCommit(*b, d1); ++dst->dbg_updates; }
            }
        }
        return kOk;
    });
    s[32] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { // GetRenderTargetData(rt, dst)
        const SubRef src = SurfaceSub(*b, a[1]), dst = SurfaceSub(*b, a[2]);
        if (!src.owner || !dst.owner) return kInvalidCall;
        CopyRect(*b, src, 0, 0, dst, 0, 0, static_cast<int32_t>(src.width), static_cast<int32_t>(src.height));
        return kOk;
    });
    s[33] = Ret(3, kOk); // GetFrontBufferData(iSwapChain, dst)
    s[34] = Method(6, [b](X86HybridExecutor& e, const uint32_t* a) { // StretchRect(src, srcRect, dst, dstRect, Filter)
        const SubRef src = SurfaceSub(*b, a[1]), dst = SurfaceSub(*b, a[3]);
        if (!src.owner || !dst.owner) return kInvalidCall;
        int32_t sr[4] = {0, 0, static_cast<int32_t>(src.width), static_cast<int32_t>(src.height)};
        int32_t dr[4] = {0, 0, static_cast<int32_t>(dst.width), static_cast<int32_t>(dst.height)};
        ReadRect(e, a[2], sr);
        ReadRect(e, a[4], dr);
        const int32_t sw = sr[2] - sr[0], sh = sr[3] - sr[1], dw = dr[2] - dr[0], dh = dr[3] - dr[1];
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return kOk;
        if (sw == dw && sh == dh && src.format == dst.format) {
            CopyRect(*b, src, sr[0], sr[1], dst, dr[0], dr[1], sw, sh);
            return kOk;
        }
        // Scaling: nearest, 32-bit formats only.
        const bool c32 = (src.format == 21u || src.format == 22u) && (dst.format == 21u || dst.format == 22u);
        if (!c32) return kOk;
        const std::vector<uint8_t> sp = SubHost(*b, src);
        std::vector<uint8_t>& dp = SubHost(*b, dst);
        for (int32_t y = 0; y < dh; ++y) {
            for (int32_t x = 0; x < dw; ++x) {
                const int32_t sx = sr[0] + x * sw / dw, sy = sr[1] + y * sh / dh;
                const size_t so = (static_cast<size_t>(sy) * src.width + sx) * 4u, dof = (static_cast<size_t>(dr[1] + y) * dst.width + dr[0] + x) * 4u;
                if (so + 4 <= sp.size() && dof + 4 <= dp.size()) std::memcpy(dp.data() + dof, sp.data() + so, 4);
            }
        }
        SubCommit(*b, dst);
        return kOk;
    });
    s[35] = Method(4, [b](X86HybridExecutor& e, const uint32_t* a) { // ColorFill(surface, rect, color)
        const SubRef dst = SurfaceSub(*b, a[1]);
        if (!dst.owner || (dst.format != 21u && dst.format != 22u)) return kOk;
        int32_t r[4] = {0, 0, static_cast<int32_t>(dst.width), static_cast<int32_t>(dst.height)};
        ReadRect(e, a[2], r);
        std::vector<uint8_t>& dp = SubHost(*b, dst);
        for (int32_t y = std::max(0, r[1]); y < std::min<int32_t>(r[3], static_cast<int32_t>(dst.height)); ++y)
            for (int32_t x = std::max(0, r[0]); x < std::min<int32_t>(r[2], static_cast<int32_t>(dst.width)); ++x) {
                const size_t o = (static_cast<size_t>(y) * dst.width + x) * 4u;
                if (o + 4 <= dp.size()) std::memcpy(dp.data() + o, &a[3], 4);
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
        b->dev.render_targets[a[1]] = a[2];
        return kOk;
    });
    s[38] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { // GetRenderTarget(Index, pp)
        if (a[1] >= 4) return kInvalidCall;
        const uint32_t rt = b->dev.render_targets[a[1]];
        if (!rt) { if (a[2]) b->exec->WriteGuestU32(a[2], 0u); return kNotFound; }
        b->OutRef(a[2], rt);
        return kOk;
    });
    s[39] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->dev.depth_stencil = a[1]; return kOk; });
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
        if (b->capturing) CaptureClear(*b, a);
        return kOk;
    });
    s[44] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // SetTransform(State, pMatrix)
        if (!a[2]) return kInvalidCall;
        e.ReadGuestBytes(a[2], Transform(b->dev, a[1]).data(), 64);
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
        auto& m = Transform(b->dev, a[1]);
        std::array<float, 16> out{};
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                for (int k = 0; k < 4; ++k) out[r * 4 + c] += m[r * 4 + k] * rhs[k * 4 + c];
        m = out;
        return kOk;
    });
    s[47] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.ReadGuestBytes(a[1], b->dev.viewport, 24); return kOk; });
    s[48] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.WriteGuestBytes(a[1], b->dev.viewport, 24); return kOk; });
    s[49] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.ReadGuestBytes(a[1], b->dev.material, 68); return kOk; });
    s[50] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.WriteGuestBytes(a[1], b->dev.material, 68); return kOk; });
    s[51] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // SetLight(Index, pLight)
        if (!a[2]) return kInvalidCall;
        e.ReadGuestBytes(a[2], b->dev.lights[a[1]].data(), 104);
        return kOk;
    });
    s[52] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        auto it = b->dev.lights.find(a[1]);
        if (it == b->dev.lights.end() || !a[2]) return kInvalidCall;
        e.WriteGuestBytes(a[2], it->second.data(), 104);
        return kOk;
    });
    s[53] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) {
        b->dev.lights[a[1]]; // enabling an unset light creates the default light
        b->dev.light_enable[a[1]] = a[2] ? 1u : 0u;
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
        e.ReadGuestBytes(a[2], b->dev.clip_planes[a[1]].data(), 16);
        return kOk;
    });
    s[56] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (a[1] >= 6 || !a[2]) return kInvalidCall;
        e.WriteGuestBytes(a[2], b->dev.clip_planes[a[1]].data(), 16);
        return kOk;
    });
    s[57] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { b->dev.render_states[a[1]] = a[2]; return kOk; });
    s[58] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[2]) return kInvalidCall;
        auto it = b->dev.render_states.find(a[1]);
        e.WriteGuestU32(a[2], it == b->dev.render_states.end() ? 0u : it->second);
        return kOk;
    });
    s[59] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // CreateStateBlock(Type, pp)
        if (!a[2]) return kInvalidCall;
        const uint32_t obj = b->NewObject(Kind::StateBlock, Res{});
        e.WriteGuestU32(a[2], obj);
        return obj ? kOk : kOutOfVideoMemory;
    });
    s[60] = Method(1, [b](X86HybridExecutor&, const uint32_t*) {
        if (b->dev.recording_stateblock) return kInvalidCall;
        b->dev.recording_stateblock = true;
        return kOk;
    });
    s[61] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!b->dev.recording_stateblock || !a[1]) return kInvalidCall;
        b->dev.recording_stateblock = false;
        const uint32_t obj = b->NewObject(Kind::StateBlock, Res{});
        e.WriteGuestU32(a[1], obj);
        return obj ? kOk : kOutOfVideoMemory;
    });
    s[62] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.ReadGuestBytes(a[1], b->dev.clip_status, 8); return kOk; });
    s[63] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.WriteGuestBytes(a[1], b->dev.clip_status, 8); return kOk; });
    s[64] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // GetTexture(Stage, pp)
        if (!a[2]) return kInvalidCall;
        const uint32_t t = a[1] < 16 ? b->dev.textures[a[1]] : 0u;
        e.WriteGuestU32(a[2], t);
        if (t) b->AddRef(t);
        return kOk;
    });
    s[65] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { // SetTexture(Stage, pTexture)
        const uint32_t stage = (a[1] >= 257u) ? (a[1] - 257u) : a[1]; // D3DVERTEXTEXTURESAMPLER0..3
        if (stage < 16) b->dev.textures[stage] = a[2];
        return kOk;
    });
    s[66] = Method(4, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[3]) return kInvalidCall;
        e.WriteGuestU32(a[3], (a[1] < 8 && a[2] < 33) ? b->dev.tss[a[1]][a[2]] : 0u);
        return kOk;
    });
    s[67] = Method(4, [b](X86HybridExecutor&, const uint32_t* a) {
        if (a[1] < 8 && a[2] < 33) b->dev.tss[a[1]][a[2]] = a[3];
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
        if (smp < 16 && a[2] < 14) b->dev.sampler[smp][a[2]] = a[3];
        return kOk;
    });
    s[70] = Method(2, [](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.WriteGuestU32(a[1], 1u); return kOk; });
    s[71] = Ret(3, kOk); // SetPaletteEntries(PaletteNumber, pEntries)
    s[72] = Method(3, [](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[2]) return kInvalidCall;
        std::vector<uint8_t> z(1024, 0);
        e.WriteGuestBytes(a[2], z.data(), z.size());
        return kOk;
    });
    s[73] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->dev.cur_palette = a[1]; return kOk; });
    s[74] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.WriteGuestU32(a[1], b->dev.cur_palette); return kOk; });
    s[75] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.ReadGuestBytes(a[1], b->dev.scissor, 16); return kOk; });
    s[76] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) { if (a[1]) e.WriteGuestBytes(a[1], b->dev.scissor, 16); return kOk; });
    s[77] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->dev.sw_vp = a[1]; return kOk; });
    s[78] = Method(1, [b](X86HybridExecutor&, const uint32_t*) { return b->dev.sw_vp; });
    s[79] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->dev.npatch = a[1]; return kOk; });
    // 80: GetNPatchMode returns a float; x87 callers read ST(0), which this bridge cannot set: 0.0 in EAX.
    s[80] = Method(1, [b](X86HybridExecutor&, const uint32_t*) { return b->dev.npatch; });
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
        std::fprintf(stderr, " vs=%08x ps=%08x fvf=0x%x decl=[%s] s0=0x%x+%u/%u ib=0x%x tex0=%ux%u fmt=0x%x rt0=0x%x\n",
                     shader_version(d.vs), shader_version(d.ps), d.fvf, decl.c_str(), d.streams[0][0], d.streams[0][1],
                     d.streams[0][2], d.indices, tw, th, tf, d.render_targets[0]);
    };
    s[81] = Method(4, [b, trace_draw](X86HybridExecutor&, const uint32_t* a) { ++b->dev.draws; trace_draw("DP", a, 4); if (b->capturing) CaptureDraw(*b, 0, a); return kOk; });
    s[82] = Method(7, [b, trace_draw](X86HybridExecutor&, const uint32_t* a) { ++b->dev.draws; trace_draw("DIP", a, 7); if (b->capturing) CaptureDraw(*b, 1, a); return kOk; });
    s[83] = Method(5, [b, trace_draw](X86HybridExecutor&, const uint32_t* a) { ++b->dev.draws; trace_draw("DPUP", a, 5); if (b->capturing) CaptureDraw(*b, 2, a); return kOk; });
    s[84] = Method(9, [b, trace_draw](X86HybridExecutor&, const uint32_t* a) { ++b->dev.draws; trace_draw("DIPUP", a, 9); if (b->capturing) CaptureDraw(*b, 3, a); return kOk; });
    s[85] = Ret(7, kOk);            // ProcessVertices(SrcStart, DestIndex, VertexCount, pDestBuffer, pDecl, Flags)
    s[86] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) { // CreateVertexDeclaration(pElements, pp)
        if (!a[1] || !a[2]) return kInvalidCall;
        Res r;
        r.blob = ReadVertexDecl(e, a[1]);
        const uint32_t obj = b->NewObject(Kind::VertexDecl, r);
        e.WriteGuestU32(a[2], obj);
        return obj ? kOk : kOutOfVideoMemory;
    });
    s[87] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->dev.vdecl = a[1]; b->dev.use_fvf = false; return kOk; });
    s[88] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kInvalidCall;
        e.WriteGuestU32(a[1], b->dev.vdecl);
        if (b->dev.vdecl) b->AddRef(b->dev.vdecl);
        return kOk;
    });
    s[89] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->dev.fvf = a[1]; b->dev.use_fvf = true; return kOk; });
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
    s[92] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->dev.vs = a[1]; return kOk; });
    s[93] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kInvalidCall;
        e.WriteGuestU32(a[1], b->dev.vs);
        if (b->dev.vs) b->AddRef(b->dev.vs);
        return kOk;
    });
    s[107] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->dev.ps = a[1]; return kOk; });
    s[108] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kInvalidCall;
        e.WriteGuestU32(a[1], b->dev.ps);
        if (b->dev.ps) b->AddRef(b->dev.ps);
        return kOk;
    });
    // Shader constants: Set/Get(StartRegister, pData, Count). F = float4, I = int4, B = BOOL.
    auto const_f = [b](bool vs, bool set) {
        return Method(4, [b, vs, set](X86HybridExecutor& e, const uint32_t* a) {
            std::vector<float>& bank = vs ? b->dev.vs_f : b->dev.ps_f;
            const uint32_t regs = static_cast<uint32_t>(bank.size() / 4);
            if (!a[2] || a[1] >= regs) return kInvalidCall;
            const uint32_t n = std::min(a[3], regs - a[1]);
            if (set) e.ReadGuestBytes(a[2], bank.data() + a[1] * 4, n * 16u);
            else e.WriteGuestBytes(a[2], bank.data() + a[1] * 4, n * 16u);
            return kOk;
        });
    };
    auto const_i = [b](bool vs, bool set) {
        return Method(4, [b, vs, set](X86HybridExecutor& e, const uint32_t* a) {
            int32_t (*bank)[4] = vs ? b->dev.vs_i : b->dev.ps_i;
            if (!a[2] || a[1] >= 16) return kInvalidCall;
            const uint32_t n = std::min(a[3], 16u - a[1]);
            if (set) e.ReadGuestBytes(a[2], bank[a[1]], n * 16u);
            else e.WriteGuestBytes(a[2], bank[a[1]], n * 16u);
            return kOk;
        });
    };
    auto const_b = [b](bool vs, bool set) {
        return Method(4, [b, vs, set](X86HybridExecutor& e, const uint32_t* a) {
            uint32_t* bank = vs ? b->dev.vs_b : b->dev.ps_b;
            if (!a[2] || a[1] >= 16) return kInvalidCall;
            const uint32_t n = std::min(a[3], 16u - a[1]);
            if (set) e.ReadGuestBytes(a[2], bank + a[1], n * 4u);
            else e.WriteGuestBytes(a[2], bank + a[1], n * 4u);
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
        b->dev.streams[a[1]][0] = a[2]; b->dev.streams[a[1]][1] = a[3]; b->dev.streams[a[1]][2] = a[4];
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
    s[102] = Method(3, [b](X86HybridExecutor&, const uint32_t* a) { if (a[1] < 16) b->dev.stream_freq[a[1]] = a[2]; return kOk; });
    s[103] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (a[1] >= 16 || !a[2]) return kInvalidCall;
        e.WriteGuestU32(a[2], b->dev.stream_freq[a[1]] ? b->dev.stream_freq[a[1]] : 1u);
        return kOk;
    });
    s[104] = Method(2, [b](X86HybridExecutor&, const uint32_t* a) { b->dev.indices = a[1]; return kOk; });
    s[105] = Method(2, [b](X86HybridExecutor& e, const uint32_t* a) {
        if (!a[1]) return kInvalidCall;
        e.WriteGuestU32(a[1], b->dev.indices);
        if (b->dev.indices) b->AddRef(b->dev.indices);
        return kOk;
    });
    s[115] = Ret(4, kOk); // DrawRectPatch(Handle, pNumSegs, pRectPatchInfo)
    s[116] = Ret(4, kOk); // DrawTriPatch(Handle, pNumSegs, pTriPatchInfo)
    s[117] = Ret(2, kOk); // DeletePatch(Handle)
    // 118: CreateQuery(Type, ppQuery). NULL ppQuery asks whether the type is supported.
    s[118] = Method(3, [b](X86HybridExecutor& e, const uint32_t* a) {
        const uint32_t type = a[1];
        const bool supported = (type == 8 || type == 9 || type == 10 || type == 11 || type == 12);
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

uint32_t CreateGuestD3d9Device(X86HybridExecutor& exec, const GuestD3d9DeviceInit& init) {
    auto b = std::make_shared<Bridge>();
    b->exec = &exec;
    b->dev.init = init;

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
    b->dev.backbuffer = b->NewObject(Kind::Surface, bb);
    b->dev.render_targets[0] = b->dev.backbuffer;
    if (init.pp[9]) { // EnableAutoDepthStencil
        Res ds;
        ds.width = w; ds.height = h; ds.format = init.pp[10]; ds.usage = 2u; // DEPTHSTENCIL
        b->dev.depth_surface = b->NewObject(Kind::Surface, ds);
        b->dev.depth_stencil = b->dev.depth_surface;
    }
    b->dev.swapchain = b->NewObject(Kind::SwapChain, Res{});
    b->dev.viewport[2] = w;
    b->dev.viewport[3] = h;
    const float max_z = 1.0f;
    std::memcpy(&b->dev.viewport[5], &max_z, 4);
    for (size_t st = 0; st < b->dev.tss.size(); ++st) { // D3D9 texture stage defaults
        auto& t = b->dev.tss[st];
        t.fill(0u);
        t[1] = st == 0 ? 4u : 1u;  // COLOROP: MODULATE / DISABLE
        t[2] = 2u; t[3] = 1u;      // COLORARG1 TEXTURE, COLORARG2 CURRENT
        t[4] = st == 0 ? 2u : 1u;  // ALPHAOP: SELECTARG1 / DISABLE
        t[5] = 2u; t[6] = 1u;      // ALPHAARG1 TEXTURE, ALPHAARG2 CURRENT
        t[11] = static_cast<uint32_t>(st); // TEXCOORDINDEX
        t[26] = t[27] = t[28] = 1u; // COLORARG0, ALPHAARG0, RESULTARG = CURRENT
    }
    for (auto& smp : b->dev.sampler) { smp.fill(0u); smp[1] = smp[2] = smp[3] = 1u; smp[5] = smp[6] = 1u; } // WRAP, POINT
    b->dev.render_states[7] = 1u;    // D3DRS_ZENABLE (auto depth)
    b->dev.render_states[14] = 1u;   // ZWRITEENABLE
    b->dev.render_states[22] = 3u;   // CULLMODE = CCW
    b->dev.render_states[23] = 4u;   // ZFUNC = LESSEQUAL
    b->dev.render_states[8] = 3u;    // FILLMODE = SOLID
    b->dev.render_states[9] = 2u;    // SHADEMODE = GOURAUD
    b->dev.render_states[19] = 2u;   // SRCBLEND = ONE
    b->dev.render_states[20] = 1u;   // DESTBLEND = ZERO
    b->dev.render_states[137] = 1u;  // LIGHTING
    b->dev.render_states[168] = 0x0000000Fu; // COLORWRITEENABLE
    b->dev.render_states[25] = 8u;   // ALPHAFUNC = ALWAYS
    b->dev.render_states[171] = 1u;  // BLENDOP = ADD
    b->dev.render_states[60] = 0xFFFFFFFFu;  // TEXTUREFACTOR
    b->dev.render_states[193] = 0xFFFFFFFFu; // BLENDFACTOR
    if (const char* every = std::getenv("MACKY_DUMP_FRAMES")) {
        b->dump_every = std::max<uint64_t>(1, std::strtoull(every, nullptr, 0));
        const char* dir = std::getenv("MACKY_DUMP_DIR");
        b->dump_dir = dir ? dir : ".";
        b->dump_capturing = b->dump_every == 1;
    }
    b->live_capturing = b->exec->HasPresentFrameCallback();
    b->capturing = b->dump_capturing || b->live_capturing;

    // The bridge lives as long as its trampolines (they hold the shared_ptr).
    std::printf("[x86 D3D9 bridge] device=0x%08x backbuffer=%ux%u fmt=%u depth=%u\n", dev, w, h, bb.format, init.pp[10]);
    return dev;
}

} // namespace macky
