#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <SDL2/SDL.h>

#include "macky/render_core.hpp"
#include "macky/d3d9_shader_translator.hpp"
#include "macky/dev_console.hpp"
#include "macky/pipeline_key.hpp"
#include "macky/present_fit.hpp"
#include "macky/shader_prep.hpp"
#include "macky/win32_system.hpp"
#include "drawable_source.hpp"

#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <ctime>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <fstream>
#include <map>
#include <iostream>
#include <sstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace macky {

// D3D9 depth-stencil surface: Depth32Float_Stencil8, its own resource so several render
// targets can share it (SetDepthStencilSurface) and occlude each other.
struct GpuDepthStencil {
    id<MTLTexture> texture = nil;
    uint32_t width = 0, height = 0;
    uint32_t samples = 1;         // > 1: multisampled (D3DMULTISAMPLE_*), drawn only with such targets
    // Pending load-action clears (applied when the next pass that uses it begins).
    bool clear_depth = true, clear_stencil = true;
    double clear_z = 1.0;
    uint32_t clear_s = 0;
};

struct GpuRenderTarget {
    id<MTLTexture> color = nil;
    GpuTextureFormat format = GpuTextureFormat::BGRA8;
    uint64_t own_ds = 0;          // depth-stencil used when a draw / clear names none
    id<MTLBuffer> readback = nil; // colour then depth, CPU-visible (ReadRenderTarget)
    uint32_t width = 0, height = 0;
    // Multisampled target (samples > 1): passes draw into msaa_color and resolve into `color` when
    // they end (StoreAndMultisampleResolve); `color` is what everything else reads. msaa_stale:
    // `color` was written outside a pass (WriteRenderTarget), the samples must be refreshed from it.
    id<MTLTexture> msaa_color = nil;
    uint32_t samples = 1;
    bool msaa_stale = false;
    // Pending load-action clear (applied when the next pass on this target begins).
    bool clear_color = true;
    MTLClearColor clear_rgba = MTLClearColorMake(0, 0, 0, 1);
    uint32_t clear_argb = 0xFF000000u; // the D3DCOLOR of clear_rgba (what a BGRA8 target reads back)
};

// A D3D9 shader translated to MSL (one per unique bytecode). Vertex shaders compile one
// function per integer-input variant (MACKY_V<N>_UINT / _SINT macros); key 0 = all float.
struct GpuShaderEntry {
    TranslatedShader info;
    bool failed = false;
    // key: (uint | sint << 16 | float RT mask << 32, udec3 | dec3n << 16)
    uint64_t msl_hash = 0; // bytes of the MSL (identity of the pipelines built from it)
    std::map<std::pair<uint64_t, uint32_t>, id<MTLFunction>> fns;
};

// ---- On-disk shader cache ------------------------------------------------------------------
//
// <root>/bytecode_msl/<hash>.msl: the translated MSL of one D3D9 bytecode plus everything the
// backend reads from TranslatedShader, keyed by HashBytecode and checked against the token
// count, the translator identity (prep::D3D9TranslatorIdentity: kTranslatorVersion plus a hash of
// the translator sources, so an edit nobody versioned still misses) and the hash again (a stale or
// foreign file is a miss and gets rewritten). The GPU binaries of the render pipelines live in <root>/pso_archive/ (see
// "Pipeline archive store" in Impl) so a later launch skips the backend compile (the step that
// stutters). Files are written to a unique .tmp, fsync'ed and renamed over the old one: a
// crash leaves either the old file or the new one, never half of one. Failed translations go to
// <root>/negative_msl.tsv with their reason (prep::NegativeCache, reset by a new translator).
namespace shader_cache {

constexpr const char* kMagic = "MACKYMSL";
constexpr uint32_t kFormat = 2; // 2: translator identity string instead of kTranslatorVersion

const std::string& TranslatorId() {
    static const std::string id = prep::D3D9TranslatorIdentity();
    return id;
}

// Tokens up to and including D3DSIO_END (what HashBytecode covers).
size_t BytecodeLength(const uint32_t* t, size_t count) {
    for (size_t i = 1; t && i < count; ++i) if (t[i] == 0x0000FFFFu) return i + 1;
    return count;
}

bool WriteAtomic(const std::string& path, const std::string& data) {
    const std::string tmp = path + ".tmp." + std::to_string(::getpid());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    size_t done = 0;
    while (done < data.size()) {
        const ssize_t n = ::write(fd, data.data() + done, data.size() - done);
        if (n <= 0) { ::close(fd); ::unlink(tmp.c_str()); return false; }
        done += static_cast<size_t>(n);
    }
    const bool synced = ::fsync(fd) == 0;
    ::close(fd);
    if (!synced || ::rename(tmp.c_str(), path.c_str()) != 0) { ::unlink(tmp.c_str()); return false; }
    return true;
}

std::string Serialize(const TranslatedShader& s, size_t tokens) {
    std::ostringstream o;
    o << kMagic << ' ' << kFormat << ' ' << TranslatorId() << '\n'
      << "hash " << std::hex << s.source_hash << std::dec << " tokens " << tokens << '\n'
      << "stage " << static_cast<int>(s.stage) << " version " << std::hex << s.version << " samplers " << s.sampler_mask
      << " cube " << s.sampler_cube_mask << " volume " << s.sampler_volume_mask << " texcoords " << s.texcoord_mask << std::dec << " consts " << s.float_const_count << " depth " << (s.writes_depth ? 1 : 0)
      << " colors " << s.color_out_mask << '\n'
      << "profile " << s.profile << '\n'
      << "entry " << s.entry_name << '\n'
      << "inputs " << s.inputs.size();
    for (const ShaderInputDecl& in : s.inputs) o << ' ' << in.reg << ' ' << in.usage << ' ' << in.usage_index;
    o << "\ndefs " << s.default_constants.size() << std::hex;
    for (const ShaderConstantDef& d : s.default_constants) {
        uint32_t bits[4];
        std::memcpy(bits, d.value, 16);
        o << ' ' << d.reg_index << ' ' << bits[0] << ' ' << bits[1] << ' ' << bits[2] << ' ' << bits[3];
    }
    o << std::dec << "\nmsl " << s.msl_source.size() << '\n' << s.msl_source;
    return o.str();
}

// False = miss (absent, other translator identity, other bytecode, truncated). tokens 0 = do not check the length.
bool Deserialize(const std::string& data, uint64_t hash, size_t tokens, TranslatedShader* out) {
    std::istringstream in(data);
    std::string magic, key, version;
    uint32_t format = 0;
    in >> magic >> format >> version;
    if (!in || magic != kMagic || format != kFormat || version != TranslatorId()) return false;
    TranslatedShader s;
    size_t ntok = 0;
    int stage = 0, depth = 0;
    uint32_t colors = 0;
    in >> key >> std::hex >> s.source_hash >> std::dec;
    if (key != "hash") return false;
    in >> key >> ntok;
    if (key != "tokens" || s.source_hash != hash || (tokens != 0 && ntok != tokens)) return false; // tokens 0: any length (prepare step)
    in >> key >> stage >> key >> std::hex >> s.version >> key >> s.sampler_mask >> key >> s.sampler_cube_mask >> key
       >> s.sampler_volume_mask >> key >> s.texcoord_mask >> std::dec >> key
       >> s.float_const_count >> key >> depth >> key >> colors;
    if (!in || key != "colors" || stage < 1 || stage > 2 || colors > 0xFu) return false;
    s.stage = static_cast<ShaderStage>(stage);
    s.writes_depth = depth != 0;
    s.color_out_mask = colors;
    in >> key >> s.profile >> key >> s.entry_name;
    size_t n = 0;
    in >> key >> n;
    if (!in || key != "inputs" || n > 16) return false;
    for (size_t i = 0; i < n; ++i) {
        ShaderInputDecl d;
        in >> d.reg >> d.usage >> d.usage_index;
        s.inputs.push_back(d);
    }
    in >> key >> n;
    if (!in || key != "defs" || n > 256) return false;
    in >> std::hex;
    for (size_t i = 0; i < n; ++i) {
        ShaderConstantDef d;
        uint32_t bits[4];
        in >> d.reg_index >> bits[0] >> bits[1] >> bits[2] >> bits[3];
        std::memcpy(d.value, bits, 16);
        s.default_constants.push_back(d);
    }
    in >> std::dec >> key >> n;
    if (!in || key != "msl") return false;
    in.get(); // '\n'
    const size_t at = static_cast<size_t>(in.tellg());
    if (!in || at + n != data.size()) return false;
    s.msl_source = data.substr(at, n);
    s.success = true;
    *out = std::move(s);
    return true;
}

bool ReadFile(const std::string& path, std::string* out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    *out = ss.str();
    return true;
}

std::string HashName(uint64_t hash) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(hash));
    return buf;
}

// $MACKY_SHADER_CACHE_DIR, else ~/Library/Application Support/MackyGames/<CFBundleName>/shader_cache
// when running from an .app (AGENTS.md: caches in Application Support, never in the bundle).
// Outside a bundle (tests, tools) there is no default: SetShaderCacheDir turns it on.
std::string DefaultRoot() {
    if (const char* env = std::getenv("MACKY_SHADER_CACHE_DIR"); env && *env) return env;
    NSBundle* b = [NSBundle mainBundle];
    if (![b.bundlePath.pathExtension isEqualToString:@"app"]) return "";
    NSString* name = [b objectForInfoDictionaryKey:@"CFBundleName"];
    if (name.length == 0) name = b.bundlePath.lastPathComponent.stringByDeletingPathExtension;
    NSArray<NSString*>* dirs = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES);
    if (dirs.count == 0) return "";
    return std::string(dirs[0].UTF8String) + "/MackyGames/" + name.UTF8String + "/shader_cache";
}

bool Disabled() {
    const char* env = std::getenv("MACKY_NO_SHADER_CACHE");
    return env && *env && std::strcmp(env, "0") != 0;
}

} // namespace shader_cache

// ---- GpuRingBuffer: per-frame upload memory (constants, DrawPrimitiveUP data, transient
// indices, target writes). Blocks of kRingBlockBytes in MTLStorageModeShared; allocations are
// 256-byte aligned (Metal's constant-buffer offset rule on every GPU) and bound with
// set*Buffer:offset:, so a draw never creates an MTLBuffer nor stages through a std::vector.
// Every block used by a command buffer is retired with it and goes back to the free list in its
// completion handler: a block is never rewritten while the GPU may still read it.
constexpr size_t kRingBlockBytes = 4u << 20;
constexpr size_t kRingAlign = 256;
constexpr size_t kRingFreeMax = 16; // blocks kept for reuse (64 MB); more are released

class GpuRingBuffer {
public:
    // Metal 4 only: blocks enter the residency set when created and leave it when released.
    using BufferHook = std::function<void(id<MTLBuffer>)>;
    void SetResidencyHooks(BufferHook on_new, BufferHook on_drop) {
        on_new_ = std::move(on_new);
        std::lock_guard<std::mutex> lock(shared_->mu);
        shared_->on_drop = std::move(on_drop);
    }

    // Changes whenever the memory handed out so far may be recycled (Reset / Detach): an
    // allocation made under the current generation stays intact and readable until it changes.
    uint64_t Generation() const { return generation_; }

    void Reset(id<MTLDevice> device) {
        device_ = device;
        ++generation_;
        in_use_.clear();
        block_ = nil;
        used_ = 0;
        std::lock_guard<std::mutex> lock(shared_->mu);
        shared_->free.clear();
    }

    // Writable CPU pointer to `bytes` of GPU-visible memory (nullptr = out of memory).
    void* Allocate(size_t bytes, id<MTLBuffer>* out, NSUInteger* offset) {
        if (bytes == 0 || !device_) return nullptr;
        const size_t aligned = (bytes + kRingAlign - 1u) & ~(kRingAlign - 1u);
        if (aligned > kRingBlockBytes) {
            // Larger than a block (a full-target WriteRenderTarget): its own buffer, not recycled.
            id<MTLBuffer> big = [device_ newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            if (!big) return nullptr;
            if (on_new_) on_new_(big);
            in_use_.push_back(big);
            *out = big;
            *offset = 0;
            return big.contents;
        }
        if (!block_ || used_ + aligned > kRingBlockBytes) {
            block_ = nil;
            {
                std::lock_guard<std::mutex> lock(shared_->mu);
                if (!shared_->free.empty()) {
                    block_ = shared_->free.back();
                    shared_->free.pop_back();
                }
            }
            if (!block_) {
                block_ = [device_ newBufferWithLength:kRingBlockBytes options:MTLResourceStorageModeShared];
                if (block_ && on_new_) on_new_(block_);
            }
            if (!block_) return nullptr;
            in_use_.push_back(block_);
            used_ = 0;
        }
        void* p = static_cast<uint8_t*>(block_.contents) + used_;
        *out = block_;
        *offset = used_;
        used_ += aligned;
        return p;
    }

    // The blocks used so far belong to `cmd`: recycled when it completes.
    void Retire(id<MTLCommandBuffer> cmd) {
        std::function<void()> recycle = Detach();
        if (!recycle) return;
        [cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
            recycle();
        }];
    }

    // The blocks used so far, detached from the ring: the returned function recycles them and
    // must run only once the GPU is done with them (empty = nothing was used). Metal 4 runs it
    // when the timeline event passes the command buffer's value.
    std::function<void()> Detach() {
        ++generation_;
        if (in_use_.empty()) return {};
        std::shared_ptr<Shared> shared = shared_;
        std::vector<id<MTLBuffer>> used;
        used.swap(in_use_);
        block_ = nil;
        used_ = 0;
        return [shared, used]() {
            std::lock_guard<std::mutex> lock(shared->mu);
            for (id<MTLBuffer> b : used) {
                if (b.length == kRingBlockBytes && shared->free.size() < kRingFreeMax) shared->free.push_back(b);
                else if (shared->on_drop) shared->on_drop(b);
            }
        };
    }

private:
    struct Shared {
        std::mutex mu;
        std::vector<id<MTLBuffer>> free;
        BufferHook on_drop;
    };
    BufferHook on_new_;
    id<MTLDevice> device_ = nil;
    std::shared_ptr<Shared> shared_ = std::make_shared<Shared>();
    std::vector<id<MTLBuffer>> in_use_;
    id<MTLBuffer> block_ = nil;
    size_t used_ = 0;
    uint64_t generation_ = 1;
};

// ---- Pipeline cache key: plain bytes (no padding, zero-initialised), compared with memcmp and
// hashed with splitmix64 over 64-bit words. Replaces the std::string the key used to be built
// in byte by byte: no heap allocation per Draw.
constexpr uint32_t kKeyMaxAttrs = kPsoKeyMaxAttrs;
constexpr uint32_t kKeyZeroFormat = kPsoKeyZeroFormat; // attribute fed by the zero stream (no element)
// PipelineKey / PipelineKeyHash live in macky/pipeline_key.hpp (shared with the on-disk pipeline list).

// Compile options of every translated D3D9 shader: IEEE-safe maths. The default (fast maths)
// lets the compiler fuse mul + add into fma and reassociate, which moves the last bit of
// positions: a mesh drawn again in a later pass with D3DCMP_EQUAL / LESSEQUAL z-fights where
// D3D9 matched exactly (DXMT's d3d11.defuseFma, docs/dxmt-metal4-estudio.md A3).
MTLCompileOptions* NewMslCompileOptions() {
    MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
    if (@available(macOS 15.0, *)) {
        opts.mathMode = MTLMathModeSafe;
    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        opts.fastMathEnabled = NO;
#pragma clang diagnostic pop
    }
    return opts;
}

// ---- Metal 4 path (macOS 26+; MACKY_GPU_LEGACY=1 keeps the Metal 3 path below untouched).
// Same pattern as render_core/gpu/gpu_metal4.mm (docs/dxmt-metal4-estudio.md, step 6):
// - One MTL4CommandQueue and kAllocators MTL4CommandAllocators; each command buffer takes the
//   next allocator, reset once the command buffer that used it last has completed.
// - One MTLSharedEvent as the only timeline: command buffer serial N signals value N. It replaces
//   addCompletedHandler / waitUntilCompleted: ring blocks, visibility blocks and released
//   resources are recycled from `on_complete` once the event passes their serial.
// - One MTLResidencySet on the queue: every buffer, texture, render target, depth-stencil, ring
//   and visibility block enters when created and leaves after the GPU is done with it (Metal 4
//   command buffers neither make resources resident nor retain them). The present layer's
//   residencySet joins the queue when the layer is attached.
// - MTL4ArgumentTable per stage (vertex, fragment), snapshotted by every draw. Static vertex
//   strides (the pipeline's MTLVertexDescriptor), so the vertex table has no attribute strides.
// - Metal 4 does not track hazards: every encoder opens with a conservative queue barrier (all
//   earlier work -> this encoder's stages). Blits are MTL4ComputeCommandEncoder copies.
// The file is built without -mmacosx-version-min=26.0: every Metal 4 symbol stays behind
// API_AVAILABLE / @available, and `use_metal4` is only set once @available passed.
struct API_AVAILABLE(macos(26.0)) Metal4State {
    static constexpr uint32_t kAllocators = 3;
    static constexpr MTLStages kAllWork = MTLStageVertex | MTLStageFragment | MTLStageDispatch | MTLStageBlit;
    id<MTL4CommandQueue> queue = nil;
    id<MTL4CommandAllocator> allocators[kAllocators] = {nil, nil, nil};
    uint64_t allocator_serial[kAllocators] = {}; // last command buffer recorded with each allocator
    uint32_t slot = 0;
    id<MTL4CommandBuffer> cb = nil;               // open command buffer (serial = Impl::cmd_serial)
    id<MTL4RenderCommandEncoder> render = nil;    // open render pass
    id<MTL4ArgumentTable> vtable = nil, ftable = nil;
    id<MTLSharedEvent> event = nil;
    id<MTLResidencySet> residency = nil;
    bool residency_dirty = false;
    MTL4CommitOptions* commit_options = nil;      // logs GPU errors of every commit
    id<CAMetalDrawable> drawable = nil;           // presented by the next Commit
    double drawable_min_duration = 0.0;           // presentAfterMinimumDuration (interval >= 2)
    CAMetalLayer* resident_layer = nil;           // layer whose residencySet is on the queue
    std::deque<std::pair<uint64_t, std::function<void()>>> on_complete; // serial -> run once done
};

// `MACKY_IF_M4(impl) { ... }`: runs the block only on the Metal 4 path (the @available is for
// the compiler; use_metal4 already implies it). Never followed by `else`.
#define MACKY_IF_M4(impl) if ((impl).use_metal4) if (@available(macOS 26.0, *))

struct MetalBackend::Impl {
    // Metal 4 (Metal4State, opaque here so this struct needs no availability annotation).
    bool use_metal4 = false;
    void* m4 = nullptr;
    API_AVAILABLE(macos(26.0)) Metal4State& M4() const { return *static_cast<Metal4State*>(m4); }

    id<MTLDevice> device = nil;
    id<MTLCommandQueue> command_queue = nil;
    id<MTLRenderPipelineState> pipeline = nil;
    id<MTLSamplerState> sampler = nil;
    id<MTLTexture> fallback_white_tex = nil;
    id<MTLTexture> fallback_white_cube = nil, fallback_white_3d = nil; // unbound / mismatched cube and volume samplers
    CAMetalLayer* metal_layer = nil;
    SDL_MetalView metal_view = nullptr;

    id<CAMetalDrawable> current_drawable = nil;
    id<MTLCommandBuffer> current_cmd_buffer = nil;
    id<MTLRenderCommandEncoder> current_encoder = nil;

    uint64_t next_tex_id = 1;
    std::unordered_map<uint64_t, id<MTLTexture>> textures;
    uint64_t bound_textures[8]{};

    // ---- Offscreen D3D9 path
    id<MTLLibrary> library = nil;
    std::unordered_map<uint64_t, id<MTLBuffer>> buffers;
    std::unordered_map<uint64_t, GpuRenderTarget> targets;
    std::unordered_map<uint64_t, GpuDepthStencil> depth_stencils;
    std::unordered_map<uint32_t, id<MTLFunction>> ff_vertex_fns; // function-constant bits -> function
    id<MTLFunction> ff_fragment_fn = nil;
    id<MTLFunction> ff_fragment_flat_fn = nil; // D3DSHADE_FLAT variant (colours not interpolated)
    std::unordered_map<PipelineKey, id<MTLRenderPipelineState>, PipelineKeyHash> pipelines;
    // Draw fast path: consecutive draws usually share the pipeline, so the last key is compared
    // (memcmp) before hashing it into `pipelines`. Cleared with `pipelines`.
    PipelineKey last_pipeline_key;
    id<MTLRenderPipelineState> last_pipeline = nil;
    std::unordered_set<PipelineKey, PipelineKeyHash> failed_pipelines; // logged once, never retried
    std::unordered_map<uint64_t, GpuShaderEntry> shaders; // CreateShader handle (bytecode hash) -> entry
    id<MTLBuffer> zero_stream = nil; // vertex shader inputs no element provides read 0
    std::unordered_map<uint64_t, id<MTLDepthStencilState>> depth_states; // DepthStencilKey -> state
    std::unordered_map<uint64_t, id<MTLSamplerState>> samplers; // SamplerKey -> state
    id<MTLFunction> clear_vs = nil, clear_fs = nil;
    // Clear pipelines by colour format: MTLPixelFormat << 1 | writes colour.
    std::unordered_map<uint32_t, id<MTLRenderPipelineState>> clear_pipelines;
    id<MTLDepthStencilState> clear_depth_states[4] = {nil, nil, nil, nil}; // [writes depth | writes stencil << 1]
    id<MTLCommandBuffer> off_cmd = nil;
    id<MTLRenderCommandEncoder> off_encoder = nil;
    uint64_t off_targets[kGpuMaxRenderTargets] = {}; // colour attachments of the open pass
    uint64_t off_ds = 0;

    // ---- Surface copies (StretchRenderTarget / BeginReadback). Stretch pipelines by colour
    // format (MTLPixelFormat), built from kStretchMsl on first use; nearest / linear samplers.
    id<MTLFunction> stretch_vs = nil, stretch_fs = nil;
    bool stretch_tried = false;
    std::unordered_map<uint32_t, id<MTLRenderPipelineState>> stretch_pipelines;
    GpuFeedbackLoopStats feedback; // Draw: render targets also sampled by the draw
    id<MTLSamplerState> stretch_samplers[2] = {nil, nil};
    // Readbacks recorded but not collected: the staging buffer, the command buffer serial that
    // fills it (Metal 4 timeline) and, on Metal 3, that command buffer itself.
    struct Readback {
        id<MTLBuffer> buf = nil;
        size_t bytes = 0;
        uint64_t serial = 0;
        id<MTLCommandBuffer> cb3 = nil;
    };
    std::unordered_map<uint64_t, Readback> readbacks;

    // ---- Queries. Occlusion counts with the pass's visibility result buffer: one block per
    // command buffer (attached to every pass once an occlusion query exists), one 8-byte slot per
    // (query, pass) it counted in. When the command buffer completes, its slots are added to their
    // queries and the block is recycled.
    struct QueryState {
        std::atomic<uint64_t> samples{0};
        std::atomic<uint32_t> pending{0}; // slots whose command buffer has not completed
    };
    struct GpuQuery {
        GpuQueryType type = GpuQueryType::Event;
        std::shared_ptr<QueryState> state = std::make_shared<QueryState>();
        bool issued = false;     // EndQuery called since the last BeginQuery
        uint64_t end_serial = 0; // command buffer EndQuery was recorded in
    };
    static constexpr NSUInteger kVisSlots = 4096; // 32 KB per command buffer with queries
    std::unordered_map<uint64_t, GpuQuery> queries;
    uint64_t active_occlusion = 0;
    bool vis_enabled = false;      // an occlusion query was created: passes carry a visibility buffer
    bool pass_has_vis = false;     // the open pass has one
    bool counting = false;         // the open encoder is in MTLVisibilityResultModeCounting
    id<MTLBuffer> vis_block = nil; // the open command buffer's block
    NSUInteger vis_used = 0;
    std::vector<std::pair<std::shared_ptr<QueryState>, NSUInteger>> vis_slots; // slot owners in vis_block
    struct VisShared {
        std::mutex mu;
        std::vector<id<MTLBuffer>> free;
    };
    std::shared_ptr<VisShared> vis_shared = std::make_shared<VisShared>();

    // Resource hazards: a texture/buffer last used by command buffer `serial` is rewritten in
    // place only once that buffer completed; otherwise it is renamed (fresh storage, like
    // D3DLOCK_DISCARD) so earlier draws keep the contents they were recorded with.
    std::unordered_map<uint64_t, GpuTextureFormat> tex_formats;
    std::unordered_map<uint64_t, GpuTextureDesc> tex_descs; // sampled textures (CreateTexture): levels resolved
    // D3DSAMP_SRGBTEXTURE: an sRGB view (BGRA8Unorm_sRGB, BCn_RGBA_sRGB) of the texture, so Metal
    // decodes sRGB -> linear on sample, before filtering, as D3D9 hardware does. Rebuilt when the
    // storage behind the handle is renamed.
    struct SrgbView { id<MTLTexture> base = nil, view = nil; };
    std::unordered_map<uint64_t, SrgbView> srgb_views;

    // Old storages of sampled textures that change again and again. An upload to a texture the GPU
    // still reads takes one the GPU is done with and brings only its stale boxes up to date,
    // instead of creating a storage and copying every level.
    struct SpareStorage {
        id<MTLTexture> tex = nil;
        uint64_t serial = 0;              // last command buffer that reads it
        std::vector<GpuTextureBox> stale; // per face * levels + level: what it misses
    };
    struct SpareSet {
        std::vector<SpareStorage> list;
        uint32_t renames = 0;
    };
    static constexpr size_t kSparesPerTexture = 4;
    static constexpr uint64_t kSpareBudget = 8ull << 20; // bytes, all textures
    static constexpr uint64_t kSpareAge = 512;            // command buffers without being used
    std::unordered_map<uint64_t, SpareSet> spares;
    uint64_t spare_bytes = 0;
    uint32_t spare_tick = 0;

    bool SerialBusy(uint64_t serial) {
        if (serial <= completed->load()) return false;
        RefreshCompleted();
        return serial > completed->load();
    }
    // Index of a spare the GPU is done with, -1 = none.
    int FreeSpare(uint64_t handle) {
        auto it = spares.find(handle);
        if (it == spares.end()) return -1;
        for (size_t i = 0; i < it->second.list.size(); ++i)
            if (!SerialBusy(it->second.list[i].serial)) return static_cast<int>(i);
        return -1;
    }
    void DropSpares(uint64_t handle) {
        auto it = spares.find(handle);
        if (it == spares.end()) return;
        for (SpareStorage& s : it->second.list) { spare_bytes -= s.tex.allocatedSize; Retire(s.tex); }
        spares.erase(it);
    }
    // Textures that stopped changing give their spares back.
    void AgeSpares() {
        if (++spare_tick % 64u) return;
        const uint64_t now = CurrentSerial();
        for (auto& [h, set] : spares) {
            for (size_t i = 0; i < set.list.size();) {
                if (set.list[i].serial + kSpareAge >= now) { ++i; continue; }
                spare_bytes -= set.list[i].tex.allocatedSize;
                Retire(set.list[i].tex);
                set.list.erase(set.list.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
    }
    std::unordered_map<uint64_t, uint64_t> last_use;
    uint64_t cmd_serial = 0, next_serial = 1;
    std::shared_ptr<std::atomic<uint64_t>> completed = std::make_shared<std::atomic<uint64_t>>(0);
    GpuRingBuffer ring; // per-command-buffer upload memory

    // ---- Direct presentation (SetPresentLayer / PresentRenderTargetToLayer)
    CAMetalLayer* present_layer = nil;
    present::DrawableSource drawables;   // nextDrawable off the game thread, hidden window, interval
    id<MTLRenderPipelineState> present_pipeline = nil;
    MTLPixelFormat present_format = MTLPixelFormatInvalid;
    id<MTLSamplerState> present_nearest = nil, present_linear = nil;
    // SetGammaRamp: 256 x 1 RGBA16Unorm LUT read by present_fragment (identity until set).
    id<MTLTexture> gamma_lut = nil;
    uint16_t gamma_ramp[3 * 256] = {};
    bool gamma_custom = false;
    bool present_readback = false;       // SetPresentReadback (tests)
    bool present_has_src = false;        // SetPresentSourceRect (x, y, w, h in target pixels)
    int32_t present_src[4] = {0, 0, 0, 0};
    int present_keep_aspect = -1;        // SetPresentKeepAspect: -1 native full screen, 0 never, 1 always
    int present_shown_state = -1;        // last present.fullscreen / present.bars published (bit 0 / bit 1)
    uint32_t present_counter_tick = 0;

    // Viewport / scissor of the presentation pass. `plain` = whole target over the whole drawable
    // (no source rectangle, no bars: the pass keeps the default viewport, exactly as before).
    // Otherwise the viewport maps the whole target so that the source rectangle fills the
    // destination (the drawable, or with `fit` the largest rectangle of the source's shape,
    // present_fit.hpp), and the scissor keeps it inside (the fragment's uv is the same
    // interpolation as the shader's: pixel center over the viewport). `bars`: the destination
    // does not cover the drawable, the pass clears it to black first.
    struct PresentGeometry {
        bool plain = true;
        MTLViewport viewport{};
        MTLScissorRect scissor{};
        bool scaled = false;    // the shown area is resampled (linear) instead of 1:1 (nearest)
        bool bars = false;
    };
    bool PresentKeepsAspect() const {
        return present_keep_aspect > 0 || (present_keep_aspect < 0 && drawables.Fullscreen());
    }
    PresentGeometry ComputePresentGeometry(uint32_t tw, uint32_t th, uint32_t dw, uint32_t dh, bool fit = false) const {
        PresentGeometry g;
        int64_t sx = 0, sy = 0, sw = tw, sh = th;
        if (present_has_src) {
            const int64_t x0 = std::clamp<int64_t>(present_src[0], 0, tw), y0 = std::clamp<int64_t>(present_src[1], 0, th);
            const int64_t x1 = std::clamp<int64_t>(int64_t(present_src[0]) + present_src[2], 0, tw);
            const int64_t y1 = std::clamp<int64_t>(int64_t(present_src[1]) + present_src[3], 0, th);
            if (x1 > x0 && y1 > y0) { sx = x0; sy = y0; sw = x1 - x0; sh = y1 - y0; }
        }
        // The rectangle fills the drawable, or with `fit` keeps its shape inside it.
        const present::PixelRect dst = fit ? present::AspectFitRect(sw, sh, dw, dh) : present::PixelRect{0, 0, dw, dh};
        const int64_t ox = dst.x, oy = dst.y, ow = dst.w, oh = dst.h;
        g.scaled = ow != sw || oh != sh;
        g.bars = ox != 0 || oy != 0 || ow != int64_t(dw) || oh != int64_t(dh);
        const bool full_src = sx == 0 && sy == 0 && sw == int64_t(tw) && sh == int64_t(th);
        if (full_src && !g.bars) return g; // identical to the old path
        // Viewport of the whole target so that [sx, sx + sw) x [sy, sy + sh) maps onto the destination.
        const double kx = double(ow) / double(sw), ky = double(oh) / double(sh);
        g.viewport = {double(ox) - double(sx) * kx, double(oy) - double(sy) * ky, double(tw) * kx, double(th) * ky, 0.0, 1.0};
        if (std::fabs(g.viewport.originX) > 16000.0 || std::fabs(g.viewport.originY) > 16000.0 ||
            g.viewport.width > 16000.0 || g.viewport.height > 16000.0) {
            // Beyond the viewport limit (a source rect of a few pixels): show the area stretched
            // over the destination without cropping instead of a broken frame.
            g.viewport = {double(ox), double(oy), double(ow), double(oh), 0.0, 1.0};
        }
        g.scissor = {NSUInteger(ox), NSUInteger(oy), NSUInteger(ow), NSUInteger(oh)};
        g.plain = false;
        return g;
    }
    id<MTLTexture> last_present = nil;   // the last presented drawable's texture while present_readback

    // Builds a new LUT texture from `gamma_ramp` (or identity) and retires the old one: a present
    // already recorded keeps reading the ramp it was recorded with.
    bool RebuildGammaLut() {
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Unorm
                                                                                      width:256
                                                                                     height:1
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> lut = [device newTextureWithDescriptor:td];
        if (!lut) return false;
        uint16_t texels[256 * 4];
        for (uint32_t i = 0; i < 256; ++i) {
            const uint16_t id = static_cast<uint16_t>(i * 257u);
            texels[i * 4 + 0] = gamma_custom ? gamma_ramp[i] : id;
            texels[i * 4 + 1] = gamma_custom ? gamma_ramp[256 + i] : id;
            texels[i * 4 + 2] = gamma_custom ? gamma_ramp[512 + i] : id;
            texels[i * 4 + 3] = 0xFFFFu;
        }
        [lut replaceRegion:MTLRegionMake2D(0, 0, 256, 1) mipmapLevel:0 withBytes:texels bytesPerRow:sizeof(texels)];
        Track(lut);
        if (gamma_lut) Retire(gamma_lut);
        gamma_lut = lut;
        return true;
    }

    // ---- On-disk shader cache (see namespace shader_cache)
    bool cache_resolved = false;
    std::string cache_root; // "" = off
    GpuShaderCacheStats cache_stats;

    // Closing summary of the shader / pipeline caches (one stderr line, if anything was asked).
    ~Impl() {
        if (lock_fd >= 0) ::close(lock_fd);
        const GpuShaderCacheStats& c = cache_stats;
        const uint64_t asked = static_cast<uint64_t>(c.msl_mem_hits) + c.msl_hits + c.msl_misses + c.msl_compiles + c.pso_hits +
                               c.pso_misses + c.pipeline_hits + c.pipeline_misses;
        if (asked == 0) return;
        std::fprintf(stderr,
                     "[macky-core] shader cache: msl_mem_hits=%u msl_disk_hits=%u msl_disk_misses=%u msl_compiles=%u "
                     "pso_hits=%llu pso_misses=%u archive_hits=%u archive_misses=%u archive_saves=%u msl_refusals_cached=%u "
                     "pso_refused=%u crashes_recovered=%u pso_async=%u put_off=%u timeouts=%u\n",
                     c.msl_mem_hits, c.msl_hits, c.msl_misses, c.msl_compiles, static_cast<unsigned long long>(c.pso_hits),
                     c.pso_misses, c.pipeline_hits, c.pipeline_misses, c.archive_saves, c.msl_negative_hits, c.pso_negative_skips,
                     c.crash_recovered, c.pso_async_compiles, c.pso_put_off, c.pso_timeouts);
    }

    const std::string& CacheRoot() {
        if (!cache_resolved) {
            cache_resolved = true;
            cache_root = shader_cache::Disabled() ? "" : shader_cache::DefaultRoot();
        }
        return cache_root;
    }

    std::string MslPath(uint64_t hash) {
        const std::string& root = CacheRoot();
        return root.empty() ? "" : root + "/bytecode_msl/" + shader_cache::HashName(hash) + ".msl";
    }

    // ---- Pipeline archive store (NX2Apple design, see macky/pipeline_key.hpp and Prepare())
    //
    // - <root>/pso_user.tsv: every pipeline ever built, one key per line, append-only. It is the
    //   source of truth; archives are a cache that can always be rebuilt from it. A key names
    //   shaders by the hash of their ORIGINAL D3D9 bytecode plus the normalized fixed state, so it
    //   survives translator changes and can be committed as a seed.
    // - <root>/bytecode/<hash>.bin: the bytecode itself, seen while playing (local cache, never in
    //   the repo), so the prepare step can translate again after a translator change.
    // - <root>/pso_archive/NNNNN-<count>.binarchive + .keys: one MTLBinaryArchive per flush with an
    //   index of the pipelines inside it (identity digests, one per line, behind a stamp of the
    //   macOS build and GPU that wrote it). A lookup asks ONLY the file whose index holds the
    //   pipeline (pd.binaryArchives = @[that]); a pipeline no index holds asks none: Metal queries
    //   every archive attached to a descriptor (MacNativeGames: 102 new pipelines against 142
    //   attached files took 3.1 s).
    // - A pipeline's identity digests its PipelineKey and the bytes of the MSL of both functions
    //   (not kTranslatorVersion): a translator change drops only the pipelines whose MSL changed.
    // - A MTLBinaryArchive serializes ONCE ("Failed to generate machO ... expecting 'fragment'
    //   stage in pipeline no. '1'", macOS 27.2): every flush is a fresh archive object written
    //   once. Compaction recompiles from the original functions (importing through lookup archives
    //   crashed Metal for NX2Apple), small files (< kPerFile pipelines) are packed into files of
    //   kPerFile because memory grows almost with the square of the pipelines per archive, and
    //   serializing never overlaps another thread compiling (crashes Metal).
    static constexpr uint32_t kPerFile = 8;        // target pipelines per archive file
    static constexpr uint32_t kMaxSmallFiles = 8;  // more small files than this are compacted
    static constexpr uint32_t kOversize = 32;      // a file past this (a long session's flush) is split
    struct ArchFile {
        std::string path;                 // .binarchive (index: path + ".keys")
        std::vector<uint64_t> ids;
        id<MTLBinaryArchive> ar = nil;    // opened on first lookup
        bool open_failed = false, dead = false;
        bool touched = false;             // mtime set to "now" this session (= last use, for pruning)
    };
    std::vector<ArchFile> arch_files;
    std::unordered_map<uint64_t, size_t> arch_of; // identity -> arch_files index
    bool arch_loaded = false;
    uint32_t arch_seq = 0;
    uint64_t metallib_hash = 0;
    std::vector<uint64_t> archive_ids; // identities added to `archive` this session

    std::string ArchiveDir() {
        const std::string& root = CacheRoot();
        return root.empty() ? "" : root + "/pso_archive";
    }

    // macOS build + GPU: Metal opens an archive only on the system that wrote it. The translator
    // identity too: a new translator starts the archives over (the identities already digest the
    // MSL bytes, so this only costs one cold prepare after an update, and it keeps a translator
    // change that alters what the MSL means without altering its bytes from ever reusing a file).
    static std::string ArchiveStamp(id<MTLDevice> dev) {
        NSString* os = [NSProcessInfo processInfo].operatingSystemVersionString;
        return std::string("# macky-pso-archive 2 ") + os.UTF8String + " | " + dev.name.UTF8String + " | tr " +
               shader_cache::TranslatorId();
    }

    static uint64_t HashBytes(const void* p, size_t n, uint64_t h = 0xCBF29CE484222325ull) {
        const unsigned char* b = static_cast<const unsigned char*>(p);
        for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 0x100000001B3ull; }
        return h;
    }

    uint64_t MslHash(GpuShaderEntry& sh) {
        if (!sh.msl_hash) sh.msl_hash = HashBytes(sh.info.msl_source.data(), sh.info.msl_source.size()) | 1u;
        return sh.msl_hash;
    }

    // Digest of a pipeline: its key plus the MSL bytes of its functions (the metallib's for the
    // fixed-function stages).
    uint64_t Identity(const PipelineKey& k, uint64_t vmsl, uint64_t fmsl) const {
        uint64_t h = HashBytes(&k, sizeof(k));
        h = HashBytes(&vmsl, sizeof(vmsl), h);
        h = HashBytes(&fmsl, sizeof(fmsl), h);
        if (!vmsl || !fmsl) h = HashBytes(&metallib_hash, sizeof(metallib_hash), h);
        return h;
    }

    // Header of a fat binary (what Metal writes): a file that is not one crashes
    // -[MTLDevice newBinaryArchiveWithDescriptor:] inside Metal, so it never gets that far.
    static bool ArchiveFileOk(const std::string& path) {
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        if (!f) return false;
        const uint64_t size = static_cast<uint64_t>(f.tellg());
        unsigned char hdr[8];
        f.seekg(0);
        if (size < 28 || !f.read(reinterpret_cast<char*>(hdr), 8)) return false;
        const uint32_t magic = (hdr[0] << 24) | (hdr[1] << 16) | (hdr[2] << 8) | hdr[3];
        const uint32_t narch = (hdr[4] << 24) | (hdr[5] << 16) | (hdr[6] << 8) | hdr[7];
        // Metal writes 0xCBFEBABE (its own fat magic, 20-byte entries like FAT_MAGIC 0xCAFEBABE).
        const bool wide = magic == 0xCAFEBABFu;
        if ((magic != 0xCBFEBABEu && magic != 0xCAFEBABEu && !wide) || narch == 0 || narch > 8) return false;
        const uint32_t entry = wide ? 32u : 20u;
        for (uint32_t i = 0; i < narch; ++i) {
            unsigned char a[32];
            if (!f.read(reinterpret_cast<char*>(a), entry)) return false;
            auto be = [&a](int o) { return (static_cast<uint64_t>(a[o]) << 24) | (static_cast<uint64_t>(a[o + 1]) << 16) | (static_cast<uint64_t>(a[o + 2]) << 8) | a[o + 3]; };
            const uint64_t off = wide ? ((be(8) << 32) | be(12)) : be(8);
            const uint64_t len = wide ? ((be(16) << 32) | be(20)) : be(12);
            if (off + len > size || len == 0) return false;
        }
        return true;
    }

    static void RemoveArchiveFile(const std::string& path) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(path + ".keys", ec);
    }

    // Reads every index in pso_archive/. Files without a valid index, with another stamp, that are
    // not a Mach-O, and leftovers (.tmp, an index with no archive) are removed; the pipelines they
    // held come back through the list. The pre-index segments (metal_pipelines_v<N>*.binarchive in
    // the root) have no index and no list line: they go too.
    void LoadArchiveIndex() {
        if (arch_loaded) return;
        arch_loaded = true;
        const std::string dir = ArchiveDir();
        if (dir.empty()) return;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::vector<std::filesystem::path> legacy;
        for (const auto& e : std::filesystem::directory_iterator(CacheRoot(), ec)) {
            if (e.path().filename().string().rfind("metal_pipelines_v", 0) == 0) legacy.push_back(e.path());
        }
        for (const auto& p : legacy) {
            std::filesystem::remove(p, ec);
            std::cerr << "[macky-core] pipeline cache: removed pre-index segment " << p.filename().string() << "\n";
        }
        const std::string stamp = ArchiveStamp(device);
        std::vector<std::string> names;
        for (const auto& e : std::filesystem::directory_iterator(dir, ec)) names.push_back(e.path().filename().string());
        std::sort(names.begin(), names.end());
        for (const std::string& n : names) {
            const std::string path = dir + "/" + n;
            const auto ends = [&n](const char* suf) { const size_t l = std::strlen(suf); return n.size() >= l && n.compare(n.size() - l, l, suf) == 0; };
            if (ends(".binarchive.keys")) {
                if (!std::filesystem::exists(path.substr(0, path.size() - 5))) std::filesystem::remove(path, ec);
                continue;
            }
            if (!ends(".binarchive")) { std::filesystem::remove(path, ec); continue; } // .tmp and strangers
            ArchFile af;
            af.path = path;
            std::ifstream idx(path + ".keys");
            std::string line;
            bool ok = idx && std::getline(idx, line) && line == stamp;
            while (ok && std::getline(idx, line)) {
                if (line.empty()) continue;
                char* end = nullptr;
                const uint64_t id = std::strtoull(line.c_str(), &end, 16);
                if (end == line.c_str() || *end != '\0') { ok = false; break; }
                af.ids.push_back(id);
            }
            if (ok && af.ids.empty()) ok = false;
            if (ok && !ArchiveFileOk(path)) ok = false;
            if (!ok) { RemoveArchiveFile(path); continue; }
            arch_seq = std::max(arch_seq, static_cast<uint32_t>(std::strtoul(n.c_str(), nullptr, 10)) + 1u);
            const size_t at = arch_files.size();
            for (uint64_t id : af.ids) arch_of[id] = at;
            arch_files.push_back(std::move(af));
        }
    }

    // The archive object of file `i` (nil: damaged; Metal rejected it, so it is removed).
    id<MTLBinaryArchive> OpenArchive(size_t i) {
        ArchFile& af = arch_files[i];
        if (af.ar || af.open_failed || af.dead) return af.ar;
        MTLBinaryArchiveDescriptor* ad = [[MTLBinaryArchiveDescriptor alloc] init];
        ad.url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:af.path.c_str()]];
        NSError* error = nil;
        af.ar = [device newBinaryArchiveWithDescriptor:ad error:&error];
        if (!af.ar) {
            af.open_failed = true;
            std::cerr << "[macky-core] pipeline archive " << af.path << " rejected by Metal ("
                      << (error ? error.localizedDescription.UTF8String : "unknown") << "), deleting it\n";
        }
        return af.ar;
    }

    // Drops a file (and its index) and every identity that pointed at it.
    void KillArchive(size_t i) {
        ArchFile& af = arch_files[i];
        if (af.dead) return;
        for (uint64_t id : af.ids) { auto it = arch_of.find(id); if (it != arch_of.end() && it->second == i) arch_of.erase(it); }
        RemoveArchiveFile(af.path);
        af.dead = true;
        af.ar = nil;
    }

    // A file that served a pipeline is in use: its mtime moves to "now" when it is over a day old
    // (at most once per session), so the age cap of PruneArchives counts from its last use and a
    // fresh file is never written to again.
    void TouchArchive(size_t i) {
        ArchFile& af = arch_files[i];
        if (af.touched || af.dead) return;
        af.touched = true;
        std::error_code ec;
        const auto now = std::filesystem::file_time_type::clock::now();
        const auto mtime = std::filesystem::last_write_time(af.path, ec);
        if (!ec && now - mtime > std::chrono::hours(24)) std::filesystem::last_write_time(af.path, now, ec);
    }

    // Files no key of the lists reached in this prepare (their pipelines' MSL changed, or their
    // shaders are not available yet) go once unused for kPruneAge, then oldest first while the
    // folder is over MACKY_PSO_ARCHIVE_MAX_MB (default 1024). NX2Apple moves out files no pipeline
    // was taken from; the age keeps a file whose shader this run could not load.
    static constexpr std::chrono::hours kPruneAge{24 * 14};
    uint32_t PruneArchives(const std::unordered_set<size_t>& referenced) {
        uint64_t max_bytes = 1024ull << 20;
        if (const char* e = std::getenv("MACKY_PSO_ARCHIVE_MAX_MB"); e && std::atoll(e) > 0) max_bytes = static_cast<uint64_t>(std::atoll(e)) << 20;
        const auto now = std::filesystem::file_time_type::clock::now();
        struct Cand { size_t i; std::filesystem::file_time_type mtime; uint64_t size; };
        std::vector<Cand> cands;
        uint64_t total = 0;
        for (size_t i = 0; i < arch_files.size(); ++i) {
            const ArchFile& af = arch_files[i];
            if (af.dead) continue;
            std::error_code ec;
            const uint64_t size = std::filesystem::file_size(af.path, ec) + std::filesystem::file_size(af.path + ".keys", ec);
            total += size;
            if (referenced.count(i) || af.touched) continue;
            cands.push_back({i, std::filesystem::last_write_time(af.path, ec), size});
        }
        std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.mtime < b.mtime; });
        uint32_t removed = 0;
        for (const Cand& c : cands) {
            if (now - c.mtime <= kPruneAge && total <= max_bytes) continue;
            KillArchive(c.i);
            total -= std::min(total, c.size);
            ++removed;
        }
        return removed;
    }

    // Serializes a finished (write-once) archive as the next file and indexes it. No other thread
    // may be compiling. False: nothing written.
    bool WriteArchiveFile(id<MTLBinaryArchive> ar, const std::vector<uint64_t>& ids) {
        if (!ar || ids.empty()) return false;
        const std::string dir = ArchiveDir();
        if (dir.empty()) return false;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        char name[48];
        std::snprintf(name, sizeof(name), "%05u-%zu.binarchive", arch_seq++, ids.size());
        const std::string path = dir + "/" + name, tmp = path + ".tmp";
        NSError* error = nil;
        ::unlink(tmp.c_str());
        if (![ar serializeToURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:tmp.c_str()]] error:&error]) {
            std::cerr << "[macky-core] pipeline archive: could not write " << path << " ("
                      << (error ? error.localizedDescription.UTF8String : "unknown") << "); its pipelines stay in the list\n";
            ::unlink(tmp.c_str());
            return false;
        }
        const int fd = ::open(tmp.c_str(), O_RDONLY);
        if (fd >= 0) { ::fcntl(fd, F_FULLFSYNC); ::close(fd); }
        if (::rename(tmp.c_str(), path.c_str()) != 0) { ::unlink(tmp.c_str()); return false; }
        std::string index = ArchiveStamp(device) + "\n";
        char buf[24];
        for (uint64_t id : ids) { std::snprintf(buf, sizeof(buf), "%016llx\n", static_cast<unsigned long long>(id)); index += buf; }
        if (!shader_cache::WriteAtomic(path + ".keys", index)) { std::filesystem::remove(path, ec); return false; }
        ArchFile af;
        af.path = path;
        af.ids = ids;
        const size_t at = arch_files.size();
        for (uint64_t id : ids) arch_of[id] = at; // the newest file wins a duplicate
        arch_files.push_back(std::move(af));
        ++cache_stats.archive_saves;
        return true;
    }

    // The write-once archive that collects this run's new pipelines.
    id<MTLBinaryArchive> archive = nil;
    uint32_t archive_unsaved = 0;
    std::chrono::steady_clock::time_point archive_saved_at = std::chrono::steady_clock::now();

    id<MTLBinaryArchive> Archive() {
        if (archive) return archive;
        if (ArchiveDir().empty()) return nil;
        MTLBinaryArchiveDescriptor* ad = [[MTLBinaryArchiveDescriptor alloc] init];
        NSError* error = nil;
        archive = [device newBinaryArchiveWithDescriptor:ad error:&error];
        return archive;
    }

    // Only complete vertex+fragment pipelines that write colour are archivable: a descriptor
    // without a fragment stage is accepted by addRenderPipelineFunctionsWithDescriptor: but then
    // fails the whole serialize ("expecting 'fragment' stage"); a fragment that writes no colour
    // (every attachment Invalid or writeMask None) is stripped by Metal the same way. Such
    // pipelines still build; they just compile each run.
    static bool Archivable(MTLRenderPipelineDescriptor* pd) {
        if (!pd.vertexFunction || pd.vertexFunction.functionType != MTLFunctionTypeVertex || !pd.fragmentFunction ||
            pd.fragmentFunction.functionType != MTLFunctionTypeFragment) {
            return false;
        }
        for (NSUInteger i = 0; i < 8; ++i) {
            MTLRenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[i];
            if (ca.pixelFormat != MTLPixelFormatInvalid && ca.writeMask != MTLColorWriteMaskNone) return true;
        }
        return false;
    }

    // A pipeline compiled while playing joins this session's archive.
    void AddToArchive(id<MTLBinaryArchive> ar, MTLRenderPipelineDescriptor* pd, uint64_t identity) {
        if (!Archivable(pd)) return;
        NSError* add_error = nil;
        if ([ar addRenderPipelineFunctionsWithDescriptor:pd error:&add_error]) {
            ++archive_unsaved;
            archive_ids.push_back(identity);
        }
    }

    // Writes this session's new pipelines as one indexed file (never an empty write). The archive
    // object is dropped afterwards: it cannot be serialized a second time. The draw thread is the
    // only compiler while playing.
    // wait=false (Flush): with an async compile in flight nothing is written now (serializing while
    // Metal compiles crashes Metal); a later Flush or Shutdown writes it.
    void SaveArchive(bool wait = true) {
        if (!archive || archive_unsaved == 0) return;
        if (async_inflight->load() > 0) {
            if (!wait) return;
            WaitAsyncInflight();
        }
        if (!WriteArchiveFile(archive, archive_ids)) std::cerr << "[macky-core] shader cache: dropping this batch\n";
        archive = nil;
        archive_unsaved = 0;
        archive_ids.clear();
        archive_saved_at = std::chrono::steady_clock::now();
    }

    void ResetArchiveStore() {
        WaitAsyncIdle();
        msl_negative.reset();
        pso_negative.reset();
        pso_guard.reset();
        archive = nil;
        archive_unsaved = 0;
        archive_ids.clear();
        arch_files.clear();
        arch_of.clear();
        arch_loaded = false;
        arch_seq = 0;
    }

    // ---- Pipeline list (pso_user.tsv) and prepare step (definition below, next to Draw)
    PsoList pso_list;
    bool pso_list_open = false;
    std::string prepared_root;
    MetalBackend::PrepareProgressFn prepare_progress;

    std::string ListPath() {
        const std::string& root = CacheRoot();
        return root.empty() ? "" : root + "/pso_user.tsv";
    }
    // $MACKY_PSO_SEED, else Resources/pso_manifest.tsv of the .app (keys only, no copyrighted data).
    std::string SeedPath() {
        if (const char* env = std::getenv("MACKY_PSO_SEED"); env && *env) return env;
        NSString* p = [[NSBundle mainBundle] pathForResource:@"pso_manifest" ofType:@"tsv"];
        return p ? std::string(p.UTF8String) : std::string();
    }
    PsoList& List() {
        if (!pso_list_open) {
            pso_list_open = true;
            pso_list.Open(ListPath(), SeedPath());
        }
        return pso_list;
    }
    // A pipeline this run built that the list does not name yet joins it (one appended line).
    void RecordPipeline(const PipelineKey& key) {
        if (ListPath().empty()) return;
        if (List().Add(key)) ++cache_stats.list_added;
    }
    void Prepare();
    void CleanGpuArchiverFolders();
    int lock_fd = -1;

    // ---- Negative cache and crash memory (macky/shader_prep.hpp)
    // <root>/negative_msl.tsv: translations that failed, with their reason (reset by a new
    // translator identity). <root>/pso_guard/: a marker on disk around every pipeline compile; a
    // marker left by a dead process becomes a "crash" verdict for this macOS build, and that
    // pipeline is skipped (the reference rasterizer draws it) instead of crashing every start
    // (VIvid disk.rs / gfx.rs, NX2Apple prebuild_failed.tsv).
    std::unique_ptr<prep::NegativeCache> msl_negative, pso_negative;
    std::unique_ptr<prep::CompileGuard> pso_guard;
    prep::NegativeCache* MslNegative() {
        if (!msl_negative && !CacheRoot().empty()) {
            msl_negative = std::make_unique<prep::NegativeCache>();
            msl_negative->Open(CacheRoot() + "/negative_msl.tsv", shader_cache::TranslatorId(), "none");
        }
        return msl_negative.get();
    }
    prep::CompileGuard* Guard() {
        if (!pso_guard && !CacheRoot().empty()) {
            pso_negative = std::make_unique<prep::NegativeCache>();
            pso_negative->Open(CacheRoot() + "/pso_guard/negative.tsv", shader_cache::TranslatorId(), "metal");
            pso_guard = std::make_unique<prep::CompileGuard>(CacheRoot() + "/pso_guard", pso_negative.get());
            cache_stats.crash_recovered += static_cast<uint32_t>(pso_guard->RecoverCrashes().size());
        }
        return pso_guard.get();
    }
    static std::string GuardKey(uint64_t identity) { return prep::Hex64(identity); }
    // A pipeline Metal refused (newRenderPipelineState... returned nil with an error): remembered
    // with its reason for this macOS build (another OS build or a new translator identity retries),
    // so the next start neither prepares nor compiles it again; the reference rasterizer draws it.
    static void RecordPipelineRefusal(prep::CompileGuard* g, uint64_t identity, const std::string& error) {
        if (g && g->Negative()) g->Negative()->Add(GuardKey(identity), prep::NegativeKind::Failed, "metal pipeline: " + error, prep::OsBuild());
    }
    static std::string GuardStages(const PipelineKey& k) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "vs:%016llx ps:%016llx ff:%08x", static_cast<unsigned long long>(k.vertex_shader),
                      static_cast<unsigned long long>(k.pixel_shader), k.ff_bits);
        return buf;
    }

    // ---- MACKY_PSO_ASYNC=1: pipelines compiled off the render thread (VIvid metal.rs L624-676,
    // glue.rs L1724-1748). A draw whose pipeline is not ready waits for it at most kAsyncWait, and
    // only until one draw of the frame has been put off; past that the draw is skipped ("put
    // off", counted) and a later frame draws it. A compile past prep::CompileGuard::kCapSeconds is
    // dropped and recorded as a "timeout" verdict. Default off: the prepare step already builds
    // every listed pipeline, so a miss while playing is rare.
    struct AsyncPso {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        id<MTLRenderPipelineState> state = nil;
        std::string error;
        prep::CompileGuard::Scope scope; // its marker, removed by the completion handler
    };
    struct PendingPso {
        std::shared_ptr<AsyncPso> st;
        MTLRenderPipelineDescriptor* pd = nil;
        uint64_t identity = 0;
        bool archive = false; // joins this session's archive once ready
        std::chrono::steady_clock::time_point start;
    };
    enum class AsyncResult { Ready, PutOff, Failed };
    bool pso_async = [] { const char* e = std::getenv("MACKY_PSO_ASYNC"); return e && std::strcmp(e, "1") == 0; }();
    std::chrono::microseconds async_wait{[] {
        const char* e = std::getenv("MACKY_PSO_ASYNC_WAIT_MS");
        return static_cast<long long>((e && std::atof(e) >= 0 ? std::atof(e) : 20.0) * 1000.0);
    }()};
    std::unordered_map<PipelineKey, PendingPso, PipelineKeyHash> pending_psos;
    std::shared_ptr<std::atomic<int>> async_inflight = std::make_shared<std::atomic<int>>(0);
    bool frame_put_off = false; // a draw of this frame was put off: no more waiting until the next present

    std::unordered_map<PipelineKey, PendingPso, PipelineKeyHash>::iterator StartAsync(const PipelineKey& key, MTLRenderPipelineDescriptor* pd,
                                                                                      uint64_t identity, bool archive) {
        PendingPso p;
        p.st = std::make_shared<AsyncPso>();
        p.pd = pd;
        p.identity = identity;
        p.archive = archive;
        p.start = std::chrono::steady_clock::now();
        if (prep::CompileGuard* g = archive ? Guard() : nullptr) p.st->scope = g->Begin(GuardKey(identity), GuardStages(key));
        std::shared_ptr<AsyncPso> st = p.st;
        std::shared_ptr<std::atomic<int>> inflight = async_inflight;
        inflight->fetch_add(1);
        ++cache_stats.pso_async_compiles;
        const uint64_t t0 = devconsole::CountersEnabled() ? devconsole::detail::NowNs() : 0;  // off: no clock read
        [device newRenderPipelineStateWithDescriptor:pd
                                   completionHandler:^(id<MTLRenderPipelineState> state, NSError* error) {
                                       if (t0) devconsole::AddTime(devconsole::Timer::kPipelineCompileAsync, devconsole::detail::NowNs() - t0);
                                       {
                                           std::lock_guard<std::mutex> lock(st->mu);
                                           st->state = state;
                                           if (!state) st->error = error ? error.localizedDescription.UTF8String : "unknown";
                                           st->done = true;
                                       }
                                       st->scope.Release();
                                       st->cv.notify_all();
                                       inflight->fetch_sub(1);
                                   }];
        return pending_psos.emplace(key, std::move(p)).first;
    }

    // Ready: *out is the pipeline (archived like a synchronous build, erased from the pending map).
    AsyncResult PollPending(std::unordered_map<PipelineKey, PendingPso, PipelineKeyHash>::iterator it, id<MTLRenderPipelineState>* out) {
        PendingPso& p = it->second;
        AsyncPso& st = *p.st;
        bool done = false;
        {
            std::unique_lock<std::mutex> lock(st.mu);
            if (!st.done && !frame_put_off && async_wait.count() > 0) {
                devconsole::ScopedTimer t(devconsole::Timer::kPipelineCompileWait);  // the draw thread waits for the PSO
                st.cv.wait_for(lock, async_wait, [&] { return st.done; });
            }
            done = st.done;
        }
        if (!done) {
            const double age = std::chrono::duration<double>(std::chrono::steady_clock::now() - p.start).count();
            if (age > prep::CompileGuard::kCapSeconds) {
                if (prep::CompileGuard* g = p.archive ? Guard() : nullptr) g->RecordTimeout(GuardKey(p.identity), prep::CompileGuard::kCapSeconds);
                ++cache_stats.pso_timeouts;
                failed_pipelines.insert(it->first);
                pending_psos.erase(it);
                return AsyncResult::Failed;
            }
            frame_put_off = true;
            ++cache_stats.pso_put_off;
            return AsyncResult::PutOff;
        }
        id<MTLRenderPipelineState> state = st.state;
        if (!state) {
            std::cerr << "[macky-core] D3D9 pipeline failed (async): " << st.error << "\n";
            if (p.archive) RecordPipelineRefusal(Guard(), p.identity, st.error);
            failed_pipelines.insert(it->first);
            pending_psos.erase(it);
            return AsyncResult::Failed;
        }
        if (p.archive) {
            ++cache_stats.pipeline_misses;
            if (id<MTLBinaryArchive> writer = Archive()) AddToArchive(writer, p.pd, p.identity);
        }
        *out = state;
        pending_psos.erase(it);
        return AsyncResult::Ready;
    }

    // No archive may be serialized while Metal compiles on another thread: waits (at most the cap)
    // for the async compiles still in flight.
    void WaitAsyncInflight() {
        const auto t0 = std::chrono::steady_clock::now();
        while (async_inflight->load() > 0 &&
               std::chrono::steady_clock::now() - t0 < std::chrono::duration<double>(prep::CompileGuard::kCapSeconds)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    void WaitAsyncIdle() {
        WaitAsyncInflight();
        pending_psos.clear();
    }

    std::string BytecodePath(uint64_t hash) {
        const std::string& root = CacheRoot();
        return root.empty() ? "" : root + "/bytecode/" + shader_cache::HashName(hash) + ".bin";
    }

    // Cached translation of `tokens`, or a fresh one (written to disk when it succeeded).
    TranslatedShader Translate(const uint32_t* tokens, size_t count, uint64_t hash, bool* from_cache) {
        *from_cache = false;
        const size_t len = shader_cache::BytecodeLength(tokens, count);
        const std::string path = MslPath(hash);
        TranslatedShader s;
        if (!path.empty()) {
            // The bytecode itself, by hash (local cache, never in the repo): the prepare step
            // translates it again when the translator changes.
            const std::string bpath = BytecodePath(hash);
            std::error_code bec;
            if (!std::filesystem::exists(bpath, bec)) {
                std::filesystem::create_directories(std::filesystem::path(bpath).parent_path(), bec);
                shader_cache::WriteAtomic(bpath, std::string(reinterpret_cast<const char*>(tokens), len * 4));
            }
            std::string data;
            if (shader_cache::ReadFile(path, &data) && shader_cache::Deserialize(data, hash, len, &s)) {
                ++cache_stats.msl_hits;
                *from_cache = true;
                return s;
            }
            ++cache_stats.msl_misses;
            // Refused before by this very translator: the reason, without translating again.
            if (prep::NegativeCache* neg = MslNegative()) {
                if (const std::optional<prep::NegativeEntry> e = neg->Find(shader_cache::HashName(hash))) {
                    ++cache_stats.msl_negative_hits;
                    s.success = false;
                    s.error = e->reason + " (cached refusal)";
                    return s;
                }
            }
        }
        s = D3D9ShaderTranslator().TranslateBytecode(tokens, count, "macky_main");
        if (!s.success && !path.empty()) {
            if (prep::NegativeCache* neg = MslNegative()) neg->Add(shader_cache::HashName(hash), prep::NegativeKind::Failed, s.error);
        }
        if (!path.empty() && s.success) {
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
            if (shader_cache::WriteAtomic(path, shader_cache::Serialize(s, len))) ++cache_stats.msl_writes;
        }
        return s;
    }

    uint64_t NewHandle() { return next_tex_id++; }

    // ---- Metal 4 helpers ------------------------------------------------------------------

    // A new allocation joins the residency set (Metal 4; no-op on Metal 3).
    void Track(id<MTLAllocation> a) {
        if (!a) return;
        MACKY_IF_M4(*this) {
            [M4().residency addAllocation:a];
            M4().residency_dirty = true;
        }
    }

    // `r` left the backend's tables. Metal 4 command buffers do not retain resources: keep it
    // alive (and resident when `resident`) until every command buffer recorded so far completed.
    // Metal 3: nothing to do (the command buffers retain what they use).
    void Retire(id<MTLResource> r, bool resident = true) {
        if (!r) return;
        MACKY_IF_M4(*this) {
            OnComplete(CurrentSerial(), [this, r, resident]() {
                if (!resident) return;
                MACKY_IF_M4(*this) {
                    [M4().residency removeAllocation:r];
                    M4().residency_dirty = true;
                }
            });
        }
    }

    // Metal 4: `fn` runs on this thread once the timeline passed `serial` (ProcessCompleted).
    void OnComplete(uint64_t serial, std::function<void()> fn) {
        MACKY_IF_M4(*this) {
            M4().on_complete.emplace_back(serial, std::move(fn));
        }
    }

    // Metal 4: latest serial the GPU finished (the event's value) into `completed`.
    void RefreshCompleted() {
        MACKY_IF_M4(*this) {
            const uint64_t v = M4().event.signaledValue;
            uint64_t prev = completed->load();
            while (prev < v && !completed->compare_exchange_weak(prev, v)) {}
        }
    }

    // Metal 4: runs the completion work of every finished command buffer (the job of the Metal 3
    // completed handlers).
    void ProcessCompleted() {
        MACKY_IF_M4(*this) {
            RefreshCompleted();
            const uint64_t done = completed->load();
            auto& q = M4().on_complete;
            while (!q.empty() && q.front().first <= done) {
                std::function<void()> fn = std::move(q.front().second);
                q.pop_front();
                fn();
            }
        }
    }

    // Metal 4: blocks until the timeline reaches `serial`.
    void WaitSerial(uint64_t serial) {
        MACKY_IF_M4(*this) {
            while (![M4().event waitUntilSignaledValue:serial timeoutMS:5000]) {
                std::cerr << "[macky-core] Metal 4: still waiting for command buffer " << serial << " (completed "
                          << M4().event.signaledValue << ")\n";
            }
            ProcessCompleted();
        }
    }

    API_AVAILABLE(macos(26.0)) void M4Barrier(id<MTL4CommandEncoder> enc, MTLStages before) {
        // Conservative: everything submitted before waits for this encoder's stages.
        [enc barrierAfterQueueStages:Metal4State::kAllWork beforeStages:before visibilityOptions:MTL4VisibilityOptionDevice];
    }

    // Copy encoder (Metal 4 merged blit into compute) on the open command buffer.
    API_AVAILABLE(macos(26.0)) id<MTL4ComputeCommandEncoder> M4CopyEncoder() {
        EndOffscreenEncoder();
        EnsureCommands();
        id<MTL4ComputeCommandEncoder> enc = [M4().cb computeCommandEncoder];
        M4Barrier(enc, MTLStageBlit);
        return enc;
    }

    // Render encoder for `pass` on the open command buffer, argument tables bound.
    API_AVAILABLE(macos(26.0)) id<MTL4RenderCommandEncoder> M4RenderEncoder(MTL4RenderPassDescriptor* pass) {
        EnsureCommands();
        id<MTL4RenderCommandEncoder> enc = [M4().cb renderCommandEncoderWithDescriptor:pass];
        if (!enc) return nil;
        M4Barrier(enc, MTLStageVertex | MTLStageFragment);
        [enc setArgumentTable:M4().vtable atStages:MTLRenderStageVertex];
        [enc setArgumentTable:M4().ftable atStages:MTLRenderStageFragment];
        return enc;
    }

    // Metal 4 queue, allocators, timeline, residency set and argument tables. false = use Metal 3.
    API_AVAILABLE(macos(26.0)) bool InitMetal4() {
        if (![device supportsFamily:MTLGPUFamilyMetal4]) {
            std::cerr << "[macky-core] GPU " << device.name.UTF8String << " lacks MTLGPUFamilyMetal4\n";
            return false;
        }
        auto state = std::make_unique<Metal4State>();
        Metal4State& s = *state;
        NSError* err = nil;
        MTL4CommandQueueDescriptor* qd = [[MTL4CommandQueueDescriptor alloc] init];
        qd.label = @"macky.d3d9.queue";
        s.queue = [device newMTL4CommandQueueWithDescriptor:qd error:&err];
        if (!s.queue) {
            std::cerr << "[macky-core] newMTL4CommandQueue failed: " << (err ? err.localizedDescription.UTF8String : "unknown") << "\n";
            return false;
        }
        for (auto& a : s.allocators) {
            a = [device newCommandAllocator];
            if (!a) return false;
        }
        s.event = [device newSharedEvent];
        if (!s.event) return false;
        s.event.signaledValue = 0; // serials start at 1
        s.event.label = @"macky.d3d9.timeline";
        MTLResidencySetDescriptor* rd = [[MTLResidencySetDescriptor alloc] init];
        rd.label = @"macky.d3d9.residency";
        rd.initialCapacity = 256;
        s.residency = [device newResidencySetWithDescriptor:rd error:&err];
        if (!s.residency) {
            std::cerr << "[macky-core] newResidencySet failed: " << (err ? err.localizedDescription.UTF8String : "unknown") << "\n";
            return false;
        }
        [s.queue addResidencySet:s.residency];
        MTL4ArgumentTableDescriptor* ad = [[MTL4ArgumentTableDescriptor alloc] init];
        ad.maxBufferBindCount = kMaxBufferSlots;          // vertex: streams 0..15, constants 16..18, FF 20..21
        ad.maxTextureBindCount = kGpuMaxSamplers;
        ad.maxSamplerStateBindCount = kGpuMaxSamplers;
        ad.initializeBindings = YES;
        ad.supportAttributeStrides = NO;     // strides are static, in each pipeline's vertex descriptor
        ad.label = @"macky.d3d9.vtable";
        s.vtable = [device newArgumentTableWithDescriptor:ad error:&err];
        ad.label = @"macky.d3d9.ftable";
        s.ftable = [device newArgumentTableWithDescriptor:ad error:&err];
        if (!s.vtable || !s.ftable) {
            std::cerr << "[macky-core] newArgumentTable failed: " << (err ? err.localizedDescription.UTF8String : "unknown") << "\n";
            return false;
        }
        s.commit_options = [[MTL4CommitOptions alloc] init];
        [s.commit_options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
            if (feedback.error) {
                std::cerr << "[macky-core] Metal 4 command buffer failed: " << feedback.error.localizedDescription.UTF8String << "\n";
            }
        }];
        m4 = state.release();
        use_metal4 = true;
        // Ring blocks: resident while they exist (released ones leave from on_complete).
        ring.SetResidencyHooks([this](id<MTLBuffer> b) { Track(b); },
                               [this](id<MTLBuffer> b) {
                                   MACKY_IF_M4(*this) {
                                       [M4().residency removeAllocation:b];
                                       M4().residency_dirty = true;
                                   }
                               });
        return true;
    }

    // Waits for the GPU, runs the pending completion work and frees the Metal 4 state.
    void ShutdownMetal4() {
        MACKY_IF_M4(*this) {
            Commit(true);
            if (next_serial > 1) WaitSerial(next_serial - 1u);
            ProcessCompleted();
            Metal4State* s = &M4();
            if (s->resident_layer) [s->queue removeResidencySet:s->resident_layer.residencySet];
            [s->queue removeResidencySet:s->residency];
            ring.SetResidencyHooks({}, {});
            use_metal4 = false;
            delete s;
            m4 = nullptr;
        }
    }

    // ---- Open render pass: one encoder API for both paths (Metal 3 calls forwarded 1:1).
    bool HasPass() const {
        MACKY_IF_M4(*this) { return M4().render != nil; }
        return off_encoder != nil;
    }
    // Shadow of the open encoder's fixed state: a setter whose value the encoder already holds is
    // skipped (one Objective-C message and driver dirty bit less per draw). Reset whenever an
    // encoder starts or ends (a new encoder starts from Metal's defaults, so everything is re-sent).
    static constexpr uint32_t kMaxBufferSlots = 31;
    struct EncShadow {
        id<MTLRenderPipelineState> pipeline = nil; // strong: an address reused by a new object never matches
        id<MTLDepthStencilState> depth = nil;
        bool has_stencil_ref = false, has_winding = false, has_cull = false, has_viewport = false, has_scissor = false,
             has_blend = false, has_fill = false, has_bias = false;
        MTLTriangleFillMode fill = MTLTriangleFillModeFill;
        float bias[2]{};
        uint32_t stencil_ref = 0;
        MTLWinding winding = MTLWindingClockwise;
        MTLCullMode cull = MTLCullModeNone;
        MTLViewport viewport{};
        MTLScissorRect scissor{};
        float blend[4]{};
        // Fragment textures and samplers bound in this encoder (strong, like `pipeline`; held at
        // most until the pass ends).
        // Bit i of *_set: slot i was bound in this encoder. The Metal 4 tables outlive the encoder, so a
        // nil / 0 value must be written too (it is not what the table holds just because the shadow is empty).
        uint32_t ftex_set = 0, fsmp_set = 0, vaddr_set = 0, faddr_set = 0;
        id<MTLTexture> ftex[kGpuMaxSamplers]{};
        id<MTLSamplerState> fsmp[kGpuMaxSamplers]{};
        uint64_t vaddr[kMaxBufferSlots]{}, faddr[kMaxBufferSlots]{}; // Metal 4: buffer addresses in the argument tables
    } enc_shadow;
    void ResetEncShadow() { enc_shadow = EncShadow{}; }

    void EncPipeline(id<MTLRenderPipelineState> p) {
        if (enc_shadow.pipeline == p) return;
        enc_shadow.pipeline = p;
        MACKY_IF_M4(*this) { [M4().render setRenderPipelineState:p]; return; }
        [off_encoder setRenderPipelineState:p];
    }
    void EncDepthStencil(id<MTLDepthStencilState> st) {
        if (enc_shadow.depth == st) return;
        enc_shadow.depth = st;
        MACKY_IF_M4(*this) { [M4().render setDepthStencilState:st]; return; }
        [off_encoder setDepthStencilState:st];
    }
    void EncStencilRef(uint32_t v) {
        if (enc_shadow.has_stencil_ref && enc_shadow.stencil_ref == v) return;
        enc_shadow.has_stencil_ref = true;
        enc_shadow.stencil_ref = v;
        MACKY_IF_M4(*this) { [M4().render setStencilReferenceValue:v]; return; }
        [off_encoder setStencilReferenceValue:v];
    }
    void EncWinding(MTLWinding w) {
        if (enc_shadow.has_winding && enc_shadow.winding == w) return;
        enc_shadow.has_winding = true;
        enc_shadow.winding = w;
        MACKY_IF_M4(*this) { [M4().render setFrontFacingWinding:w]; return; }
        [off_encoder setFrontFacingWinding:w];
    }
    void EncCull(MTLCullMode c) {
        if (enc_shadow.has_cull && enc_shadow.cull == c) return;
        enc_shadow.has_cull = true;
        enc_shadow.cull = c;
        MACKY_IF_M4(*this) { [M4().render setCullMode:c]; return; }
        [off_encoder setCullMode:c];
    }
    void EncViewport(MTLViewport v) {
        if (enc_shadow.has_viewport && std::memcmp(&enc_shadow.viewport, &v, sizeof(v)) == 0) return;
        enc_shadow.has_viewport = true;
        enc_shadow.viewport = v;
        MACKY_IF_M4(*this) { [M4().render setViewport:v]; return; }
        [off_encoder setViewport:v];
    }
    void EncScissor(MTLScissorRect r) {
        if (enc_shadow.has_scissor && std::memcmp(&enc_shadow.scissor, &r, sizeof(r)) == 0) return;
        enc_shadow.has_scissor = true;
        enc_shadow.scissor = r;
        MACKY_IF_M4(*this) { [M4().render setScissorRect:r]; return; }
        [off_encoder setScissorRect:r];
    }
    void EncBlendColor(float r, float g, float b, float a) {
        const float v[4] = {r, g, b, a};
        if (enc_shadow.has_blend && std::memcmp(enc_shadow.blend, v, sizeof(v)) == 0) return;
        enc_shadow.has_blend = true;
        std::memcpy(enc_shadow.blend, v, sizeof(v));
        MACKY_IF_M4(*this) { [M4().render setBlendColorRed:r green:g blue:b alpha:a]; return; }
        [off_encoder setBlendColorRed:r green:g blue:b alpha:a];
    }
    void EncVisibility(MTLVisibilityResultMode mode, NSUInteger offset) {
        MACKY_IF_M4(*this) { [M4().render setVisibilityResultMode:mode offset:offset]; return; }
        [off_encoder setVisibilityResultMode:mode offset:offset];
    }
    API_AVAILABLE(macos(26.0)) void VertexAddress(uint64_t gpu, uint32_t index) {
        if ((enc_shadow.vaddr_set & (1u << index)) && enc_shadow.vaddr[index] == gpu) return;
        enc_shadow.vaddr_set |= 1u << index;
        enc_shadow.vaddr[index] = gpu;
        [M4().vtable setAddress:gpu atIndex:index];
    }
    API_AVAILABLE(macos(26.0)) void FragmentAddress(uint64_t gpu, uint32_t index) {
        if ((enc_shadow.faddr_set & (1u << index)) && enc_shadow.faddr[index] == gpu) return;
        enc_shadow.faddr_set |= 1u << index;
        enc_shadow.faddr[index] = gpu;
        [M4().ftable setAddress:gpu atIndex:index];
    }
    void EncVertexBuffer(id<MTLBuffer> b, NSUInteger offset, uint32_t index) {
        MACKY_IF_M4(*this) { VertexAddress(b.gpuAddress + offset, index); return; }
        [off_encoder setVertexBuffer:b offset:offset atIndex:index];
    }
    void EncFragmentBuffer(id<MTLBuffer> b, NSUInteger offset, uint32_t index) {
        MACKY_IF_M4(*this) { FragmentAddress(b.gpuAddress + offset, index); return; }
        [off_encoder setFragmentBuffer:b offset:offset atIndex:index];
    }
    // set*Bytes does not exist in Metal 4: the bytes go to ring memory of the open command buffer.
    // Bytes equal to the last upload for the same stage / index under the same ring generation
    // (same command buffer, memory not recycled) reuse that upload: draws that repeat their
    // uniforms (misc, fixed-function state, unchanged constants) cost a memcmp, not an allocation
    // and a copy. The comparison reads the previous upload in place (shared storage).
    struct BytesUpload {
        uint64_t generation = 0;
        const void* cpu = nullptr;
        uint64_t gpu = 0;
        size_t len = 0;
    };
    static constexpr uint32_t kBytesCacheSlots = 32;
    BytesUpload vs_bytes_cache[kBytesCacheSlots]{}, fs_bytes_cache[kBytesCacheSlots]{};
    // GPU address of `len` bytes equal to `p` in ring memory of the open command buffer (0 = out of memory).
    uint64_t RingBytes(BytesUpload* cache, const void* p, size_t len, uint32_t index) {
        BytesUpload* c = index < kBytesCacheSlots ? &cache[index] : nullptr;
        const uint64_t gen = ring.Generation();
        if (c && c->generation == gen && c->len == len && std::memcmp(c->cpu, p, len) == 0) {
            EnsureCommands(); // as Upload would (no-op while the command buffer is open)
            if (ring.Generation() == gen) return c->gpu;
        }
        id<MTLBuffer> b = nil;
        NSUInteger off = 0;
        if (!Transient(p, len, &b, &off)) return 0;
        const uint64_t gpu = b.gpuAddress + off;
        if (c) *c = {ring.Generation(), static_cast<const uint8_t*>(b.contents) + off, gpu, len};
        return gpu;
    }
    bool EncShaderConstants(const TranslatedShader& info, const float* app, bool vertex);
    bool EncVertexBytes(const void* p, size_t len, uint32_t index) {
        MACKY_IF_M4(*this) {
            const uint64_t gpu = RingBytes(vs_bytes_cache, p, len, index);
            if (!gpu) return false;
            VertexAddress(gpu, index);
            return true;
        }
        [off_encoder setVertexBytes:p length:len atIndex:index];
        return true;
    }
    bool EncFragmentBytes(const void* p, size_t len, uint32_t index) {
        MACKY_IF_M4(*this) {
            const uint64_t gpu = RingBytes(fs_bytes_cache, p, len, index);
            if (!gpu) return false;
            FragmentAddress(gpu, index);
            return true;
        }
        [off_encoder setFragmentBytes:p length:len atIndex:index];
        return true;
    }
    void EncFragmentTexture(id<MTLTexture> t, uint32_t index) {
        if ((enc_shadow.ftex_set & (1u << index)) && enc_shadow.ftex[index] == t) return;
        enc_shadow.ftex_set |= 1u << index;
        enc_shadow.ftex[index] = t;
        MACKY_IF_M4(*this) { [M4().ftable setTexture:t.gpuResourceID atIndex:index]; return; }
        [off_encoder setFragmentTexture:t atIndex:index];
    }
    void EncFragmentSampler(id<MTLSamplerState> st, uint32_t index) {
        if ((enc_shadow.fsmp_set & (1u << index)) && enc_shadow.fsmp[index] == st) return;
        enc_shadow.fsmp_set |= 1u << index;
        enc_shadow.fsmp[index] = st;
        MACKY_IF_M4(*this) { [M4().ftable setSamplerState:st.gpuResourceID atIndex:index]; return; }
        [off_encoder setFragmentSamplerState:st atIndex:index];
    }
    void EncFillMode(MTLTriangleFillMode f) {
        if (enc_shadow.has_fill && enc_shadow.fill == f) return;
        enc_shadow.has_fill = true;
        enc_shadow.fill = f;
        MACKY_IF_M4(*this) { [M4().render setTriangleFillMode:f]; return; }
        [off_encoder setTriangleFillMode:f];
    }
    void EncDepthBias(float bias, float slope) {
        const float v[2] = {bias, slope};
        if (enc_shadow.has_bias && std::memcmp(enc_shadow.bias, v, sizeof(v)) == 0) return;
        enc_shadow.has_bias = true;
        std::memcpy(enc_shadow.bias, v, sizeof(v));
        MACKY_IF_M4(*this) { [M4().render setDepthBias:bias slopeScale:slope clamp:0.0f]; return; }
        [off_encoder setDepthBias:bias slopeScale:slope clamp:0.0f];
    }
    void EncDraw(MTLPrimitiveType prim, NSUInteger start, NSUInteger count, NSUInteger instances = 1) {
        MACKY_IF_M4(*this) { [M4().render drawPrimitives:prim vertexStart:start vertexCount:count instanceCount:instances]; return; }
        [off_encoder drawPrimitives:prim vertexStart:start vertexCount:count instanceCount:instances];
    }
    void EncDrawIndexed(MTLPrimitiveType prim, NSUInteger count, MTLIndexType type, id<MTLBuffer> ib, NSUInteger offset,
                        NSInteger base_vertex, NSUInteger instances = 1) {
        MACKY_IF_M4(*this) {
            const NSUInteger isz = type == MTLIndexTypeUInt32 ? 4u : 2u;
            [M4().render drawIndexedPrimitives:prim
                                    indexCount:count
                                     indexType:type
                                   indexBuffer:ib.gpuAddress + offset
                             indexBufferLength:count * isz
                                 instanceCount:instances
                                    baseVertex:base_vertex
                                  baseInstance:0];
            return;
        }
        [off_encoder drawIndexedPrimitives:prim
                                indexCount:count
                                 indexType:type
                               indexBuffer:ib
                         indexBufferOffset:offset
                             instanceCount:instances
                                baseVertex:base_vertex
                              baseInstance:0];
    }

    void EndOffscreenEncoder() {
        ResetEncShadow();
        MACKY_IF_M4(*this) {
            if (M4().render) {
                [M4().render endEncoding];
                M4().render = nil;
            }
        }
        if (off_encoder) {
            [off_encoder endEncoding];
            off_encoder = nil;
        }
        for (uint64_t& t : off_targets) t = 0;
        off_ds = 0;
        pass_has_vis = false;
        counting = false;
    }

    bool PassUses(uint64_t handle) const {
        if (!handle) return false;
        for (uint64_t t : off_targets) if (t == handle) return true;
        return false;
    }

    // Serial EndQuery / an event records: the open command buffer, else the last one submitted.
    uint64_t CurrentSerial() const { return cmd_serial ? cmd_serial : next_serial - 1u; }

    // Starts counting the active occlusion query in the open encoder (a fresh slot).
    void StartCounting() {
        if (!HasPass() || !active_occlusion || counting) return;
        auto it = queries.find(active_occlusion);
        if (it == queries.end()) return;
        if (!pass_has_vis) {
            // A pass opened before the first occlusion query: the next draw opens one that has it.
            EndOffscreenEncoder();
            return;
        }
        if (vis_used >= kVisSlots) {
            static bool logged = false;
            if (!logged) { logged = true; std::cerr << "[macky-core] occlusion query: visibility slots exhausted in one command buffer\n"; }
            return;
        }
        const NSUInteger off = vis_used++ * 8u;
        std::memset(static_cast<uint8_t*>(vis_block.contents) + off, 0, 8);
        it->second.state->pending.fetch_add(1);
        vis_slots.emplace_back(it->second.state, off);
        EncVisibility(MTLVisibilityResultModeCounting, off);
        counting = true;
    }

    void StopCounting() {
        if (!HasPass() || !counting) return;
        EncVisibility(MTLVisibilityResultModeDisabled, 0);
        counting = false;
    }

    id<MTLBuffer> AcquireVisBlock() {
        {
            std::lock_guard<std::mutex> lock(vis_shared->mu);
            if (!vis_shared->free.empty()) {
                id<MTLBuffer> b = vis_shared->free.back();
                vis_shared->free.pop_back();
                return b;
            }
        }
        id<MTLBuffer> b = [device newBufferWithLength:kVisSlots * 8u options:MTLResourceStorageModeShared];
        Track(b);
        return b;
    }

    // Clear pipeline for colour format `fmt` (built once per format; the colour-less one is used
    // for depth / stencil-only clears).
    id<MTLRenderPipelineState> ClearPipeline(MTLPixelFormat fmt, bool writes_color, uint32_t samples = 1) {
        const uint32_t key = (static_cast<uint32_t>(fmt) << 1) | (writes_color ? 1u : 0u) | (samples << 16);
        auto it = clear_pipelines.find(key);
        if (it != clear_pipelines.end()) return it->second;
        MTLRenderPipelineDescriptor* d = [[MTLRenderPipelineDescriptor alloc] init];
        d.vertexFunction = clear_vs;
        d.fragmentFunction = clear_fs;
        d.colorAttachments[0].pixelFormat = fmt;
        d.colorAttachments[0].writeMask = writes_color ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
        d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        d.rasterSampleCount = samples;
        NSError* error = nil;
        id<MTLRenderPipelineState> p = nil;
        {
            devconsole::ScopedTimer t(devconsole::Timer::kPipelineCompileSync);
            p = [device newRenderPipelineStateWithDescriptor:d error:&error];
        }
        if (!p) std::cerr << "[macky-core] clear pipeline: " << (error ? error.localizedDescription.UTF8String : "unknown") << "\n";
        clear_pipelines[key] = p;
        return p;
    }

    // ---- Multisampled targets: `color` written outside a pass (WriteRenderTarget) goes back into
    // the samples with a full-target draw that reads it texel by texel (every sample of a pixel
    // gets the pixel). Its own pass, without depth, ends with a plain store: `color` is sampled
    // here, so it cannot be this pass's resolve target.
    id<MTLFunction> msaa_load_vs = nil, msaa_load_fs = nil;
    bool msaa_load_tried = false;
    std::unordered_map<uint32_t, id<MTLRenderPipelineState>> msaa_load_pipelines; // MTLPixelFormat | samples << 16

    bool RefreshSamples(GpuRenderTarget& t) {
        static constexpr const char* kMsaaLoadMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;
vertex float4 macky_msaa_load_vertex(uint vid [[vertex_id]]) {
    return float4((vid == 1) ? 3.0f : -1.0f, (vid == 2) ? -3.0f : 1.0f, 0.0f, 1.0f);
}
fragment float4 macky_msaa_load_fragment(float4 pos [[position]], texture2d<float> src [[texture(0)]]) {
    return src.read(uint2(pos.xy));
}
)MSL";
        if (!msaa_load_tried) {
            msaa_load_tried = true;
            NSError* error = nil;
            id<MTLLibrary> lib = [device newLibraryWithSource:[NSString stringWithUTF8String:kMsaaLoadMsl] options:NewMslCompileOptions() error:&error];
            msaa_load_vs = [lib newFunctionWithName:@"macky_msaa_load_vertex"];
            msaa_load_fs = [lib newFunctionWithName:@"macky_msaa_load_fragment"];
            if (!msaa_load_vs || !msaa_load_fs)
                std::cerr << "[macky-core] MSAA load pipeline: " << (error ? error.localizedDescription.UTF8String : "no functions") << "\n";
        }
        if (!msaa_load_vs || !msaa_load_fs || !t.msaa_color) return false;
        const uint32_t key = static_cast<uint32_t>(t.color.pixelFormat) | (t.samples << 16);
        id<MTLRenderPipelineState> p = nil;
        if (auto it = msaa_load_pipelines.find(key); it != msaa_load_pipelines.end()) {
            p = it->second;
        } else {
            MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
            pd.vertexFunction = msaa_load_vs;
            pd.fragmentFunction = msaa_load_fs;
            pd.colorAttachments[0].pixelFormat = t.color.pixelFormat;
            pd.rasterSampleCount = t.samples;
            NSError* error = nil;
            {
                devconsole::ScopedTimer t(devconsole::Timer::kPipelineCompileSync);
                p = [device newRenderPipelineStateWithDescriptor:pd error:&error];
            }
            if (!p) std::cerr << "[macky-core] MSAA load pipeline: " << (error ? error.localizedDescription.UTF8String : "unknown") << "\n";
            msaa_load_pipelines[key] = p;
        }
        if (!p) return false;
        EndOffscreenEncoder();
        bool open = false;
        MACKY_IF_M4(*this) {
            MTL4RenderPassDescriptor* pass = [[MTL4RenderPassDescriptor alloc] init];
            pass.colorAttachments[0].texture = t.msaa_color;
            pass.colorAttachments[0].loadAction = MTLLoadActionDontCare; // the triangle covers it all
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            M4().render = M4RenderEncoder(pass);
            open = M4().render != nil;
        }
        if (!use_metal4) {
            MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = t.msaa_color;
            pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            off_encoder = [OffscreenCommands() renderCommandEncoderWithDescriptor:pass];
            open = off_encoder != nil;
        }
        if (!open) return false;
        ResetEncShadow();
        EncPipeline(p);
        EncViewport((MTLViewport){0.0, 0.0, static_cast<double>(t.width), static_cast<double>(t.height), 0.0, 1.0});
        EncFragmentTexture(t.color, 0);
        EncDraw(MTLPrimitiveTypeTriangle, 0, 3);
        EndOffscreenEncoder();
        t.msaa_stale = false;
        return true;
    }

    // Opens the offscreen command buffer if none is open (serial = cmd_serial).
    void EnsureCommands() {
        MACKY_IF_M4(*this) {
            Metal4State& s = M4();
            if (s.cb) return;
            // Next allocator, once the command buffer that last used it completed (at most
            // kAllocators command buffers in flight).
            s.slot = (s.slot + 1u) % Metal4State::kAllocators;
            if (s.allocator_serial[s.slot]) WaitSerial(s.allocator_serial[s.slot]);
            [s.allocators[s.slot] reset];
            ProcessCompleted();
            s.cb = [device newCommandBuffer];
            [s.cb beginCommandBufferWithAllocator:s.allocators[s.slot]];
            cmd_serial = next_serial++;
            s.allocator_serial[s.slot] = cmd_serial;
            return;
        }
        if (!off_cmd) {
            off_cmd = [command_queue commandBuffer];
            cmd_serial = next_serial++;
        }
    }

    // Metal 3 path only.
    id<MTLCommandBuffer> OffscreenCommands() {
        EnsureCommands();
        return off_cmd;
    }

    void MarkUse(uint64_t handle) {
        if (handle) last_use[handle] = cmd_serial;
    }

    bool Busy(uint64_t handle) {
        auto it = last_use.find(handle);
        if (it == last_use.end() || it->second <= completed->load()) return false;
        RefreshCompleted(); // Metal 4: `completed` follows the event, read it again before renaming
        return it->second > completed->load();
    }

    // Ring memory owned by the open command buffer (recycled when it completes).
    void* Upload(size_t bytes, id<MTLBuffer>* out, NSUInteger* offset) {
        EnsureCommands();
        return ring.Allocate(bytes, out, offset);
    }

    // Copies `bytes` into ring memory owned by the open command buffer.
    bool Transient(const void* src, size_t bytes, id<MTLBuffer>* out, NSUInteger* offset) {
        if (!src || bytes == 0) return false;
        void* dst = Upload(bytes, out, offset);
        if (!dst) return false;
        std::memcpy(dst, src, bytes);
        return true;
    }

    // Ends the open pass and submits the offscreen command buffer (optionally waiting).
    void Commit(bool wait) {
        MACKY_IF_M4(*this) {
            CommitMetal4(wait);
            return;
        }
        EndOffscreenEncoder();
        if (!off_cmd) return;
        const uint64_t serial = cmd_serial;
        std::shared_ptr<std::atomic<uint64_t>> done = completed;
        ring.Retire(off_cmd);
        if (vis_block) {
            // Before the serial handler: a query is ready only once its slots were added.
            id<MTLBuffer> block = vis_block;
            std::vector<std::pair<std::shared_ptr<QueryState>, NSUInteger>> slots;
            slots.swap(vis_slots);
            std::shared_ptr<VisShared> vs = vis_shared;
            [off_cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
                const uint8_t* base = static_cast<const uint8_t*>(block.contents);
                for (const auto& sl : slots) {
                    uint64_t n = 0;
                    std::memcpy(&n, base + sl.second, 8);
                    sl.first->samples.fetch_add(n);
                    sl.first->pending.fetch_sub(1);
                }
                std::lock_guard<std::mutex> lock(vs->mu);
                if (vs->free.size() < 8) vs->free.push_back(block);
            }];
            vis_block = nil;
            vis_used = 0;
        }
        [off_cmd addCompletedHandler:^(id<MTLCommandBuffer>) {
            uint64_t prev = done->load();
            while (prev < serial && !done->compare_exchange_weak(prev, serial)) {}
        }];
        [off_cmd commit];
        if (wait) {
            [off_cmd waitUntilCompleted];
            uint64_t prev = completed->load();
            while (prev < serial && !completed->compare_exchange_weak(prev, serial)) {}
            if (off_cmd.status == MTLCommandBufferStatusError) {
                std::cerr << "[macky-core] Metal command buffer failed: "
                          << (off_cmd.error ? off_cmd.error.localizedDescription.UTF8String : "unknown") << "\n";
            }
        }
        off_cmd = nil;
        cmd_serial = 0;
    }

    // Commit on Metal 4: the ring / visibility completion work runs from on_complete, the command
    // buffer signals its serial on the timeline event, a pending drawable is presented.
    API_AVAILABLE(macos(26.0)) void CommitMetal4(bool wait) {
        Metal4State& s = M4();
        EndOffscreenEncoder();
        if (!s.cb) return;
        const uint64_t serial = cmd_serial;
        if (std::function<void()> recycle = ring.Detach()) OnComplete(serial, std::move(recycle));
        if (vis_block) {
            // Before `completed` reaches the serial a query may read pending != 0: it waits for it.
            id<MTLBuffer> block = vis_block;
            std::vector<std::pair<std::shared_ptr<QueryState>, NSUInteger>> slots;
            slots.swap(vis_slots);
            std::shared_ptr<VisShared> vs = vis_shared;
            OnComplete(serial, [this, block, slots, vs]() {
                const uint8_t* base = static_cast<const uint8_t*>(block.contents);
                for (const auto& sl : slots) {
                    uint64_t n = 0;
                    std::memcpy(&n, base + sl.second, 8);
                    sl.first->samples.fetch_add(n);
                    sl.first->pending.fetch_sub(1);
                }
                std::lock_guard<std::mutex> lock(vs->mu);
                if (vs->free.size() < 8) {
                    vs->free.push_back(block);
                } else {
                    MACKY_IF_M4(*this) {
                        [M4().residency removeAllocation:block];
                        M4().residency_dirty = true;
                    }
                }
            });
            vis_block = nil;
            vis_used = 0;
        }
        [s.cb endCommandBuffer];
        if (s.residency_dirty) {
            [s.residency commit];
            s.residency_dirty = false;
        }
        id<MTL4CommandBuffer> bufs[1] = {s.cb};
        id<CAMetalDrawable> drawable = s.drawable;
        s.drawable = nil;
        if (drawable) [s.queue waitForDrawable:drawable];
        [s.queue commit:bufs count:1 options:s.commit_options];
        if (drawable) {
            [s.queue signalDrawable:drawable];
            if (s.drawable_min_duration > 0.0) [drawable presentAfterMinimumDuration:s.drawable_min_duration];
            else [drawable present];
        }
        [s.queue signalEvent:s.event value:serial];
        s.cb = nil;
        cmd_serial = 0;
        if (wait) WaitSerial(serial);
    }

    uint64_t NewDepthStencil(uint32_t width, uint32_t height, uint32_t samples = 1) {
        if (!device || width == 0 || height == 0) return 0;
        MTLTextureDescriptor* dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                      width:width
                                                                                     height:height
                                                                                  mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget;
        dd.storageMode = MTLStorageModePrivate;
        if (samples > 1) {
            if (![device supportsTextureSampleCount:samples]) return 0;
            dd.textureType = MTLTextureType2DMultisample;
            dd.sampleCount = samples;
        }
        GpuDepthStencil ds;
        ds.texture = [device newTextureWithDescriptor:dd];
        if (!ds.texture) return 0;
        Track(ds.texture);
        ds.width = width;
        ds.height = height;
        ds.samples = samples > 1 ? samples : 1u;
        const uint64_t handle = NewHandle();
        depth_stencils[handle] = ds;
        return handle;
    }

    // Depth-stencil handle a pass on `rt` uses: `ds` (0 = the target's own). 0 = none usable
    // (unknown, or smaller than the target: D3D9 requires it at least as large).
    // A depth-stencil with another sample count than the target cannot share a pass with it (D3D9
    // requires them to match): the target's own is used instead.
    uint64_t PassDepthStencil(const GpuRenderTarget& rt, uint64_t ds) {
        uint64_t h = ds ? ds : rt.own_ds;
        auto it = depth_stencils.find(h);
        if (it != depth_stencils.end() && it->second.samples != rt.samples) it = depth_stencils.find(h = rt.own_ds);
        if (it == depth_stencils.end() || it->second.width < rt.width || it->second.height < rt.height) return 0;
        return h;
    }

    // MTLRenderPassDescriptor (Metal 3) or MTL4RenderPassDescriptor: same attachment classes.
    template <typename PassDescriptor>
    static void AttachDepthStencil(PassDescriptor* pass, GpuDepthStencil& ds) {
        pass.depthAttachment.texture = ds.texture;
        pass.depthAttachment.loadAction = ds.clear_depth ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.depthAttachment.clearDepth = ds.clear_z;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.stencilAttachment.texture = ds.texture;
        pass.stencilAttachment.loadAction = ds.clear_stencil ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.stencilAttachment.clearStencil = ds.clear_s;
        pass.stencilAttachment.storeAction = MTLStoreActionStore;
        ds.clear_depth = ds.clear_stencil = false;
    }

    // Render pass on `handle` with depth-stencil `ds` (0 = the target's own). false = no pass.
    bool BeginPass(uint64_t handle, uint64_t ds = 0) {
        const uint64_t set[kGpuMaxRenderTargets] = {handle, 0, 0, 0};
        return BeginPass(set, ds);
    }

    // Render pass on colour targets `handles` (MRT: [0] required, 0 = attachment unused; all the
    // size of [0]) with depth-stencil `ds` (0 = [0]'s own), reusing the open one unless it uses
    // other attachments or a load-action clear is pending. The pass is reached through Enc*.
    bool BeginPass(const uint64_t (&handles)[kGpuMaxRenderTargets], uint64_t ds) {
        GpuRenderTarget* rts[kGpuMaxRenderTargets] = {};
        bool pending = false;
        for (uint32_t i = 0; i < kGpuMaxRenderTargets; ++i) {
            if (!handles[i]) { if (i == 0) return false; continue; }
            auto it = targets.find(handles[i]);
            if (it == targets.end()) return false;
            rts[i] = &it->second;
            pending |= rts[i]->clear_color;
        }
        GpuRenderTarget& rt = *rts[0];
        const uint64_t dsh = PassDepthStencil(rt, ds);
        if (!dsh) return false;
        GpuDepthStencil& dst = depth_stencils[dsh];
        bool same = HasPass() && off_ds == dsh && !pending && !dst.clear_depth && !dst.clear_stencil;
        for (uint32_t i = 0; same && i < kGpuMaxRenderTargets; ++i) same = off_targets[i] == handles[i];
        if (same) return true;
        EndOffscreenEncoder();
        for (GpuRenderTarget* t : rts) {
            if (t && t->msaa_stale && !t->clear_color && !RefreshSamples(*t)) return false;
        }
        MACKY_IF_M4(*this) {
            MTL4RenderPassDescriptor* pass = [[MTL4RenderPassDescriptor alloc] init];
            FillPass(pass, rts, rt, dst);
            if (!M4BeginPass(pass)) return false;
            FinishBeginPass(handles, dsh);
            return true;
        }
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        FillPass(pass, rts, rt, dst);
        off_encoder = [OffscreenCommands() renderCommandEncoderWithDescriptor:pass];
        FinishBeginPass(handles, dsh);
        return true;
    }

    template <typename PassDescriptor>
    void FillPass(PassDescriptor* pass, GpuRenderTarget* (&rts)[kGpuMaxRenderTargets], const GpuRenderTarget& rt, GpuDepthStencil& dst) {
        for (uint32_t i = 0; i < kGpuMaxRenderTargets; ++i) {
            if (!rts[i]) continue;
            MTLRenderPassColorAttachmentDescriptor* ca = pass.colorAttachments[i];
            ca.texture = rts[i]->color;
            ca.loadAction = rts[i]->clear_color ? MTLLoadActionClear : MTLLoadActionLoad;
            ca.clearColor = rts[i]->clear_rgba;
            ca.storeAction = MTLStoreActionStore;
            if (rts[i]->msaa_color) { // multisampled: draw the samples, resolve into `color` as the pass ends
                ca.texture = rts[i]->msaa_color;
                ca.resolveTexture = rts[i]->color;
                ca.storeAction = MTLStoreActionStoreAndMultisampleResolve;
                rts[i]->msaa_stale = false; // BeginPass refreshed them (or the clear replaces them)
            }
            rts[i]->clear_color = false;
        }
        AttachDepthStencil(pass, dst);
        // A shared depth-stencil may be larger than the target: render over the target only.
        pass.renderTargetWidth = rt.width;
        pass.renderTargetHeight = rt.height;
        EnsureCommands(); // a vis block belongs to the open command buffer
        if (vis_enabled) {
            if (!vis_block) vis_block = AcquireVisBlock();
            pass.visibilityResultBuffer = vis_block;
        }
    }

    API_AVAILABLE(macos(26.0)) bool M4BeginPass(MTL4RenderPassDescriptor* pass) {
        // Metal 3's MTLRenderPassDescriptor default: counters reset per pass (one slot per pass).
        pass.visibilityResultType = MTLVisibilityResultTypeReset;
        M4().render = M4RenderEncoder(pass);
        return M4().render != nil;
    }

    void FinishBeginPass(const uint64_t (&handles)[kGpuMaxRenderTargets], uint64_t dsh) {
        ResetEncShadow(); // fresh encoder: Metal defaults
        for (uint32_t i = 0; i < kGpuMaxRenderTargets; ++i) off_targets[i] = handles[i];
        off_ds = dsh;
        pass_has_vis = vis_block != nil && vis_enabled;
        StartCounting(); // an occlusion query active across passes keeps counting in this one
    }

    // Ends the open pass and applies any pending clear on `handle`'s colour and own
    // depth-stencil (before a blit touches it).
    void ResolvePending(uint64_t handle) {
        auto it = targets.find(handle);
        if (it != targets.end()) {
            auto dit = depth_stencils.find(it->second.own_ds);
            const bool ds_pending = dit != depth_stencils.end() && (dit->second.clear_depth || dit->second.clear_stencil);
            if (it->second.clear_color || ds_pending) BeginPass(handle);
        }
        EndOffscreenEncoder();
    }

    // Ends the open pass and applies any pending clear on depth-stencil `handle` (depth-only pass).
    void ResolveDepthStencil(uint64_t handle) {
        EndOffscreenEncoder();
        auto it = depth_stencils.find(handle);
        if (it == depth_stencils.end() || !(it->second.clear_depth || it->second.clear_stencil)) return;
        MACKY_IF_M4(*this) {
            MTL4RenderPassDescriptor* pass = [[MTL4RenderPassDescriptor alloc] init];
            AttachDepthStencil(pass, it->second);
            [M4RenderEncoder(pass) endEncoding];
            return;
        }
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        AttachDepthStencil(pass, it->second);
        [[OffscreenCommands() renderCommandEncoderWithDescriptor:pass] endEncoding];
    }

    // MSL function of a shader variant, compiled on first use (nil = failed, logged once).
    // Vertex: integer inputs (uint / sint masks), 10-10-10-2 inputs (udec / dec3n masks). Pixel:
    // `float_rt_mask` = colour outputs whose target is floating point (written unclamped,
    // MACKY_RT<n>_FLOAT).
    using VariantId = std::pair<uint64_t, uint32_t>;
    static VariantId MakeVariant(uint32_t uint_mask, uint32_t sint_mask, uint32_t float_rt_mask, uint32_t udec_mask, uint32_t dec3n_mask) {
        return {static_cast<uint64_t>(uint_mask) | (static_cast<uint64_t>(sint_mask) << 16) | (static_cast<uint64_t>(float_rt_mask & 0xFu) << 32),
                (udec_mask & 0xFFFFu) | ((dec3n_mask & 0xFFFFu) << 16)};
    }

    // Compiles one variant of translated MSL (thread-safe: no backend state). nil = failed.
    static id<MTLFunction> CompileVariant(id<MTLDevice> dev, const std::string& msl, uint32_t uint_mask, uint32_t sint_mask,
                                          uint32_t float_rt_mask, uint32_t udec_mask, uint32_t dec3n_mask, NSError** error) {
        MTLCompileOptions* opts = NewMslCompileOptions();
        const VariantId vkey = MakeVariant(uint_mask, sint_mask, float_rt_mask, udec_mask, dec3n_mask);
        if (vkey.first || vkey.second) {
            NSMutableDictionary* macros = [NSMutableDictionary dictionary];
            for (uint32_t r = 0; r < 16; ++r) {
                if (uint_mask & (1u << r)) macros[[NSString stringWithFormat:@"MACKY_V%u_UINT", r]] = @1;
                if (sint_mask & (1u << r)) macros[[NSString stringWithFormat:@"MACKY_V%u_SINT", r]] = @1;
                if (udec_mask & (1u << r)) macros[[NSString stringWithFormat:@"MACKY_V%u_UDEC3", r]] = @1;
                if (dec3n_mask & (1u << r)) macros[[NSString stringWithFormat:@"MACKY_V%u_DEC3N", r]] = @1;
            }
            for (uint32_t n = 0; n < kGpuMaxRenderTargets; ++n) {
                if (float_rt_mask & (1u << n)) macros[[NSString stringWithFormat:@"MACKY_RT%u_FLOAT", n]] = @1;
            }
            opts.preprocessorMacros = macros;
        }
        id<MTLLibrary> lib = [dev newLibraryWithSource:[NSString stringWithUTF8String:msl.c_str()] options:opts error:error];
        return lib ? [lib newFunctionWithName:@"macky_main"] : nil;
    }

    id<MTLFunction> ShaderFunction(uint64_t handle, GpuShaderEntry& sh, uint32_t uint_mask, uint32_t sint_mask,
                                   uint32_t float_rt_mask = 0, uint32_t udec_mask = 0, uint32_t dec3n_mask = 0) {
        const VariantId vkey = MakeVariant(uint_mask, sint_mask, float_rt_mask, udec_mask, dec3n_mask);
        auto it = sh.fns.find(vkey);
        if (it != sh.fns.end()) return it->second;
        NSError* error = nil;
        ++cache_stats.msl_compiles;
        id<MTLFunction> fn = CompileVariant(device, sh.info.msl_source, uint_mask, sint_mask, float_rt_mask, udec_mask, dec3n_mask, &error);
        if (!fn) {
            std::cerr << "[macky-core] D3D9 " << sh.info.profile << " shader " << std::hex << handle << std::dec
                      << " did not compile to Metal (reference rasterizer draws it): "
                      << (error ? error.localizedDescription.UTF8String : "no entry point") << "\n";
        }
        sh.fns[vkey] = fn;
        return fn;
    }

    // Every D3DSAMP_* field Metal expresses, packed: one MTLSamplerState per distinct set.
    static uint64_t SamplerKey(const GpuSamplerState& st) {
        const auto addr = [](uint32_t a) -> uint64_t { return (a >= 1 && a <= 5) ? a : 1u; };
        const auto filt = [](uint32_t f) -> uint64_t { return std::min<uint32_t>(f, 7u); };
        const bool aniso = st.mag_filter == 3 || st.min_filter == 3; // D3DTEXF_ANISOTROPIC
        const uint64_t max_aniso = aniso ? std::clamp<uint32_t>(st.max_anisotropy, 1u, 16u) - 1u : 0u;
        const bool border = st.address_u == 4 || st.address_v == 4 || st.address_w == 4;
        return addr(st.address_u) | (addr(st.address_v) << 3) | (addr(st.address_w) << 6) | (filt(st.mag_filter) << 9) |
               (filt(st.min_filter) << 12) | (static_cast<uint64_t>(std::min<uint32_t>(st.mip_filter, 2u)) << 15) |
               (max_aniso << 17) | (static_cast<uint64_t>(std::min<uint32_t>(st.max_mip_level, 15u)) << 21) |
               (static_cast<uint64_t>(border ? BorderColorClass(st.border_color) : 0u) << 25) |
               (static_cast<uint64_t>(LodBiasFixed(st.lod_bias)) << 27);
    }

    // D3DSAMP_MIPMAPLODBIAS in the precision Metal keeps (lodBias is S4.6: [-16, 15.999] in 1/64
    // steps), as 11 unsigned bits: biases Metal cannot tell apart share one sampler state.
    static uint32_t LodBiasFixed(float bias) {
        if (!(bias == bias)) bias = 0.0f; // NaN bits from the game: no bias
        const float q = std::round(std::clamp(bias, -16.0f, 1023.0f / 64.0f) * 64.0f);
        return static_cast<uint32_t>(static_cast<int32_t>(q) + 1024) & 0x7FFu;
    }

    // Metal has three border colours; D3DSAMP_BORDERCOLOR is any ARGB. Closest of the three:
    // alpha < 0x80 -> transparent black, else opaque white if the colour is light, opaque black otherwise.
    static uint32_t BorderColorClass(uint32_t argb) {
        if ((argb >> 24) < 0x80u) return 0u;
        const uint32_t r = (argb >> 16) & 0xFFu, g = (argb >> 8) & 0xFFu, b = argb & 0xFFu;
        return (r * 299u + g * 587u + b * 114u) >= 128u * 1000u ? 2u : 1u;
    }

    id<MTLSamplerState> SamplerFor(const GpuSamplerState& st) {
        const uint64_t skey = SamplerKey(st);
        auto sit = samplers.find(skey);
        if (sit != samplers.end()) return sit->second;
        MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
        // D3DTEXF_POINT = 1; LINEAR (2) and above (ANISOTROPIC, PYRAMIDALQUAD, GAUSSIANQUAD) filter linearly.
        sd.magFilter = st.mag_filter >= 2 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        sd.minFilter = st.min_filter >= 2 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        // D3DSAMP_MIPFILTER: NONE samples level 0 only; POINT nearest level; LINEAR (and above) blends two.
        sd.mipFilter = st.mip_filter == 0 ? MTLSamplerMipFilterNotMipmapped
                     : st.mip_filter == 1 ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterLinear;
        // D3DSAMP_MAXANISOTROPY only counts when a filter is D3DTEXF_ANISOTROPIC (as in D3D9).
        const uint32_t aniso = static_cast<uint32_t>((skey >> 17) & 0xFu) + 1u;
        sd.maxAnisotropy = aniso;
        // D3DSAMP_MAXMIPLEVEL: index of the most detailed level sampled (0 = level 0).
        sd.lodMinClamp = static_cast<float>(std::min<uint32_t>(st.max_mip_level, 15u));
        sd.sAddressMode = ToMtlAddressMode(st.address_u);
        sd.tAddressMode = ToMtlAddressMode(st.address_v);
        sd.rAddressMode = ToMtlAddressMode(st.address_w);
        switch ((skey >> 25) & 0x3u) {
            case 2: sd.borderColor = MTLSamplerBorderColorOpaqueWhite; break;
            case 1: sd.borderColor = MTLSamplerBorderColorOpaqueBlack; break;
            default: sd.borderColor = MTLSamplerBorderColorTransparentBlack; break;
        }
        // D3DSAMP_MIPMAPLODBIAS: added to the computed LOD before the mip clamp, as in D3D9.
        if (@available(macOS 26.0, *)) {
            sd.lodBias = static_cast<float>(static_cast<int32_t>((skey >> 27) & 0x7FFu) - 1024) / 64.0f;
        }
        if (use_metal4) sd.supportArgumentBuffers = YES; // bound through MTL4ArgumentTable
        id<MTLSamplerState> state = [device newSamplerStateWithDescriptor:sd];
        samplers[skey] = state;
        return state;
    }

    static MTLSamplerAddressMode ToMtlAddressMode(uint32_t a) {
        switch (a) {
            case 2: return MTLSamplerAddressModeMirrorRepeat;
            case 3: return MTLSamplerAddressModeClampToEdge;
            case 4: return MTLSamplerAddressModeClampToBorderColor; // D3DTADDRESS_BORDER (colour: BorderColorClass)
            case 5: return MTLSamplerAddressModeMirrorClampToEdge;  // D3DTADDRESS_MIRRORONCE
            default: return MTLSamplerAddressModeRepeat;
        }
    }

    static MTLPixelFormat SrgbFormat(MTLPixelFormat f) {
        switch (f) {
            case MTLPixelFormatBGRA8Unorm: return MTLPixelFormatBGRA8Unorm_sRGB;
            case MTLPixelFormatBC1_RGBA: return MTLPixelFormatBC1_RGBA_sRGB;
            case MTLPixelFormatBC2_RGBA: return MTLPixelFormatBC2_RGBA_sRGB;
            case MTLPixelFormatBC3_RGBA: return MTLPixelFormatBC3_RGBA_sRGB;
            default: return MTLPixelFormatInvalid;
        }
    }

    id<MTLTexture> WhiteFor(GpuTextureType type) const {
        return type == GpuTextureType::Cube ? fallback_white_cube : type == GpuTextureType::Volume ? fallback_white_3d : fallback_white_tex;
    }

    // The texture a sampler of `type` reads. Unbound, unknown or of another type (a cube bound to
    // a 2D sampler) samples white, like an unbound stage. `srgb`: D3DSAMP_SRGBTEXTURE view.
    id<MTLTexture> TextureFor(uint64_t handle, GpuTextureType type = GpuTextureType::Tex2D, bool srgb = false) {
        id<MTLTexture> white = WhiteFor(type);
        if (handle == 0) return white;
        auto it = textures.find(handle);
        if (it == textures.end()) return white;
        id<MTLTexture> tex = it->second;
        const MTLTextureType want = type == GpuTextureType::Cube ? MTLTextureTypeCube
                                  : type == GpuTextureType::Volume ? MTLTextureType3D : MTLTextureType2D;
        if (tex.textureType != want) return white;
        if (!srgb) return tex;
        const MTLPixelFormat sf = SrgbFormat(tex.pixelFormat);
        if (sf == MTLPixelFormatInvalid) return tex;
        SrgbView& v = srgb_views[handle];
        if (v.base != tex || !v.view) {
            // Sampled textures carry MTLTextureUsagePixelFormatView; render targets do not, but a
            // view that only switches sRGB-ness of the same format needs no usage flag.
            Retire(v.view, false); // replaced view: still read by recorded draws
            v.base = tex;
            v.view = [tex newTextureViewWithPixelFormat:sf
                                            textureType:tex.textureType
                                                 levels:NSMakeRange(0, tex.mipmapLevelCount)
                                                 slices:NSMakeRange(0, tex.textureType == MTLTextureTypeCube ? 6 : 1)
                                                swizzle:tex.swizzle];
        }
        return v.view ? v.view : tex;
    }

    // Feedback loop (Draw samples a render target it also draws to): a copy of the target's
    // colour as it stands before the draw, recorded in order with the draws (it ends the open
    // pass; the draw's pass opens again with a load). Metal has no fragment-to-fragment barrier
    // inside a render pass (only tile shaders / raster order groups), so a copy is the one way
    // to read what earlier draws wrote, on Metal 4 and Metal 3 alike. `*base` gets the copy to
    // Retire once the draw is encoded; the return value is what to bind: sampled like
    // TextureFor(handle, Tex2D, srgb) samples the target. nil = no copy.
    id<MTLTexture> SnapshotTarget(uint64_t handle, bool srgb, id<MTLTexture> __strong* base) {
        auto rit = targets.find(handle);
        auto tit = textures.find(handle);
        if (rit == targets.end() || tit == textures.end()) return nil;
        id<MTLTexture> color = rit->second.color;
        id<MTLTexture> sampled = tit->second; // swizzled view for R16F / RG16F / R32F
        const bool swizzled = sampled != color;
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:color.pixelFormat
                                                                                      width:color.width
                                                                                     height:color.height
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | (swizzled ? MTLTextureUsagePixelFormatView : 0);
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> snap = [device newTextureWithDescriptor:td];
        if (!snap) return nil;
        Track(snap);
        // A pending load-action clear is real contents for the copy. Ending the open pass also
        // resolves a multisampled target into `color` (StoreAndMultisampleResolve): the copy reads
        // that one-sample texture, which is what sampling the target reads.
        ResolvePending(handle);
        const MTLOrigin zero = MTLOriginMake(0, 0, 0);
        const MTLSize size = MTLSizeMake(color.width, color.height, 1);
        MACKY_IF_M4(*this) {
            id<MTL4ComputeCommandEncoder> copy = M4CopyEncoder();
            [copy copyFromTexture:color sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:size toTexture:snap
                 destinationSlice:0 destinationLevel:0 destinationOrigin:zero];
            [copy endEncoding];
        }
        if (!use_metal4) {
            id<MTLBlitCommandEncoder> blit = [OffscreenCommands() blitCommandEncoder];
            [blit copyFromTexture:color sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:size toTexture:snap
                 destinationSlice:0 destinationLevel:0 destinationOrigin:zero];
            [blit endEncoding];
        }
        *base = snap;
        id<MTLTexture> view = snap;
        if (swizzled) {
            view = [snap newTextureViewWithPixelFormat:color.pixelFormat
                                           textureType:MTLTextureType2D
                                                levels:NSMakeRange(0, 1)
                                                slices:NSMakeRange(0, 1)
                                               swizzle:sampled.swizzle];
        } else if (srgb) {
            const MTLPixelFormat sf = SrgbFormat(color.pixelFormat);
            if (sf != MTLPixelFormatInvalid) view = [snap newTextureViewWithPixelFormat:sf];
        }
        return view ? view : snap;
    }
};

namespace {

id<MTLLibrary> LoadLibrary(id<MTLDevice> device, const std::string& metallib_path, uint64_t* file_hash = nullptr) {
    NSString* bundle_metallib = [[NSBundle mainBundle] pathForResource:@"macky_basic" ofType:@"metallib"];
    NSString* path = bundle_metallib;
    if (!path) {
        const char* env = std::getenv("MACKY_METALLIB");
        const std::string p = (env && *env) ? std::string(env) : metallib_path;
        if (p.empty()) return nil;
        path = [NSString stringWithUTF8String:p.c_str()];
    }
    if (file_hash) { // bytes of the metallib: identity of the fixed-function pipelines
        NSData* bytes = [NSData dataWithContentsOfFile:path];
        uint64_t h = 0xCBF29CE484222325ull;
        const unsigned char* b = static_cast<const unsigned char*>(bytes.bytes);
        for (NSUInteger i = 0; bytes && i < bytes.length; ++i) { h ^= b[i]; h *= 0x100000001B3ull; }
        *file_hash = h;
    }
    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithURL:[NSURL fileURLWithPath:path] error:&error];
    if (!library) {
        std::cerr << "[macky-core] Failed to load metallib (" << path.UTF8String << "): "
                  << (error ? error.localizedDescription.UTF8String : "unknown") << "\n";
    }
    return library;
}

id<MTLTexture> MakeWhiteTexture(id<MTLDevice> device) {
    MTLTextureDescriptor* white_desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                         width:1
                                                                                        height:1
                                                                                     mipmapped:NO];
    id<MTLTexture> tex = [device newTextureWithDescriptor:white_desc];
    const uint8_t white_px[4] = {255, 255, 255, 255};
    [tex replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:white_px bytesPerRow:4];
    return tex;
}

// 1x1 white cube (6 faces) or 1x1x1 volume: what an unbound cube / volume sampler reads.
id<MTLTexture> MakeWhiteTexture(id<MTLDevice> device, MTLTextureType type) {
    MTLTextureDescriptor* d = [[MTLTextureDescriptor alloc] init];
    d.textureType = type;
    d.pixelFormat = MTLPixelFormatBGRA8Unorm;
    d.width = d.height = d.depth = 1;
    d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [device newTextureWithDescriptor:d];
    const uint8_t white_px[4] = {255, 255, 255, 255};
    const NSUInteger slices = type == MTLTextureTypeCube ? 6 : 1;
    for (NSUInteger sl = 0; sl < slices; ++sl) {
        [tex replaceRegion:MTLRegionMake3D(0, 0, 0, 1, 1, 1) mipmapLevel:0 slice:sl withBytes:white_px bytesPerRow:4 bytesPerImage:0];
    }
    return tex;
}

MTLVertexFormat ToMtl(GpuVertexFormat f) {
    switch (f) {
        case GpuVertexFormat::Float1: return MTLVertexFormatFloat;
        case GpuVertexFormat::Float2: return MTLVertexFormatFloat2;
        case GpuVertexFormat::Float3: return MTLVertexFormatFloat3;
        case GpuVertexFormat::Float4: return MTLVertexFormatFloat4;
        case GpuVertexFormat::ColorBGRA8: return MTLVertexFormatUChar4Normalized_BGRA;
        case GpuVertexFormat::UByte4N: return MTLVertexFormatUChar4Normalized;
        case GpuVertexFormat::Short2N: return MTLVertexFormatShort2Normalized;
        case GpuVertexFormat::Short4N: return MTLVertexFormatShort4Normalized;
        case GpuVertexFormat::UShort2N: return MTLVertexFormatUShort2Normalized;
        case GpuVertexFormat::UShort4N: return MTLVertexFormatUShort4Normalized;
        case GpuVertexFormat::Half2: return MTLVertexFormatHalf2;
        case GpuVertexFormat::Half4: return MTLVertexFormatHalf4;
        case GpuVertexFormat::UByte4: return MTLVertexFormatUChar4;
        case GpuVertexFormat::Short2: return MTLVertexFormatShort2;
        case GpuVertexFormat::Short4: return MTLVertexFormatShort4;
        case GpuVertexFormat::UDec3: return MTLVertexFormatUInt1010102Normalized;
        case GpuVertexFormat::Dec3N: return MTLVertexFormatInt1010102Normalized;
        default: return MTLVertexFormatInvalid;
    }
}

// D3DBLEND -> MTLBlendFactor (BOTHSRCALPHA / BOTHINVSRCALPHA are resolved by the caller).
MTLBlendFactor ToMtlBlend(uint32_t b) {
    switch (b) {
        case 1: return MTLBlendFactorZero;
        case 3: return MTLBlendFactorSourceColor;
        case 4: return MTLBlendFactorOneMinusSourceColor;
        case 5: return MTLBlendFactorSourceAlpha;
        case 6: return MTLBlendFactorOneMinusSourceAlpha;
        case 7: return MTLBlendFactorDestinationAlpha;
        case 8: return MTLBlendFactorOneMinusDestinationAlpha;
        case 9: return MTLBlendFactorDestinationColor;
        case 10: return MTLBlendFactorOneMinusDestinationColor;
        case 11: return MTLBlendFactorSourceAlphaSaturated;
        case 14: return MTLBlendFactorBlendColor;
        case 15: return MTLBlendFactorOneMinusBlendColor;
        default: return MTLBlendFactorOne;
    }
}

MTLBlendOperation ToMtlBlendOp(uint32_t op) {
    switch (op) {
        case 2: return MTLBlendOperationSubtract;
        case 3: return MTLBlendOperationReverseSubtract;
        case 4: return MTLBlendOperationMin;
        case 5: return MTLBlendOperationMax;
        default: return MTLBlendOperationAdd;
    }
}

MTLCompareFunction ToMtlCompare(uint32_t f) {
    switch (f) {
        case 1: return MTLCompareFunctionNever;
        case 2: return MTLCompareFunctionLess;
        case 3: return MTLCompareFunctionEqual;
        case 4: return MTLCompareFunctionLessEqual;
        case 5: return MTLCompareFunctionGreater;
        case 6: return MTLCompareFunctionNotEqual;
        case 7: return MTLCompareFunctionGreaterEqual;
        default: return MTLCompareFunctionAlways;
    }
}

// D3DSTENCILOP -> Metal (KEEP 1, ZERO 2, REPLACE 3, INCRSAT 4, DECRSAT 5, INVERT 6, INCR 7, DECR 8).
MTLStencilOperation ToMtlStencilOp(uint32_t op) {
    switch (op) {
        case 2: return MTLStencilOperationZero;
        case 3: return MTLStencilOperationReplace;
        case 4: return MTLStencilOperationIncrementClamp;
        case 5: return MTLStencilOperationDecrementClamp;
        case 6: return MTLStencilOperationInvert;
        case 7: return MTLStencilOperationIncrementWrap;
        case 8: return MTLStencilOperationDecrementWrap;
        default: return MTLStencilOperationKeep;
    }
}

// D3D9 compares (StencilRef & StencilMask) CompFunc (stencil & StencilMask); Metal compares the
// masked reference against the masked stored value the same way round. 8-bit stencil plane.
MTLStencilDescriptor* ToMtlStencil(uint32_t func, uint32_t fail, uint32_t zfail, uint32_t pass, uint32_t mask, uint32_t write_mask) {
    MTLStencilDescriptor* st = [[MTLStencilDescriptor alloc] init];
    st.stencilCompareFunction = ToMtlCompare(func);
    st.stencilFailureOperation = ToMtlStencilOp(fail);
    st.depthFailureOperation = ToMtlStencilOp(zfail);
    st.depthStencilPassOperation = ToMtlStencilOp(pass);
    st.readMask = mask & 0xFFu;
    st.writeMask = write_mask & 0xFFu;
    return st;
}

// Cache key of the MTLDepthStencilState a draw needs: depth func (4 bits), depth write (bit 4),
// stencil enable (bit 5), then CW and CCW func/fail/zfail/pass (4 bits each), read and write
// masks. The reference value is encoder state (setStencilReferenceValue), not part of the key.
uint64_t DepthStencilKey(const GpuDrawDesc& d) {
    uint64_t key = (d.depth_test ? (d.depth_func & 0xFu) : 8u) | ((d.depth_test && d.depth_write) ? 0x10u : 0u);
    if (!d.stencil_enable) return key;
    auto face = [](uint32_t func, uint32_t fail, uint32_t zfail, uint32_t pass) -> uint64_t {
        return (func & 0xFu) | ((fail & 0xFu) << 4) | ((zfail & 0xFu) << 8) | ((pass & 0xFu) << 12);
    };
    const uint64_t cw = face(d.stencil_func, d.stencil_fail, d.stencil_zfail, d.stencil_pass);
    const uint64_t ccw = d.two_sided_stencil ? face(d.ccw_stencil_func, d.ccw_stencil_fail, d.ccw_stencil_zfail, d.ccw_stencil_pass) : cw;
    key |= 0x20u;
    key |= cw << 6;
    key |= ccw << 22;
    key |= static_cast<uint64_t>(d.stencil_mask & 0xFFu) << 38;
    key |= static_cast<uint64_t>(d.stencil_write_mask & 0xFFu) << 46;
    return key;
}

MTLColorWriteMask ToMtlWriteMask(uint32_t d3d) {
    MTLColorWriteMask m = MTLColorWriteMaskNone;
    if (d3d & 1u) m |= MTLColorWriteMaskRed;
    if (d3d & 2u) m |= MTLColorWriteMaskGreen;
    if (d3d & 4u) m |= MTLColorWriteMaskBlue;
    if (d3d & 8u) m |= MTLColorWriteMaskAlpha;
    return m;
}

struct Rgba { float r, g, b, a; };
Rgba Unpack(uint32_t argb) {
    return {((argb >> 16) & 0xFFu) / 255.0f, ((argb >> 8) & 0xFFu) / 255.0f, (argb & 0xFFu) / 255.0f, ((argb >> 24) & 0xFFu) / 255.0f};
}


} // namespace

MetalBackend::MetalBackend() : impl_(new Impl()) {}

MetalBackend::~MetalBackend() {
    Shutdown();
    delete impl_;
    impl_ = nullptr;
}

bool MetalBackend::Initialize(SDL_Window* window, uint32_t width, uint32_t height, const std::string& metallib_path) {
    if (!window) {
        return false;
    }

    @autoreleasepool {
        impl_->device = MTLCreateSystemDefaultDevice();
        if (!impl_->device) {
            std::cerr << "[macky-core] Failed to create MTLDevice\n";
            return false;
        }

        impl_->command_queue = [impl_->device newCommandQueue];
        if (!impl_->command_queue) {
            std::cerr << "[macky-core] Failed to create MTLCommandQueue\n";
            return false;
        }
        impl_->ring.Reset(impl_->device);

        impl_->metal_view = SDL_Metal_CreateView(window);
        if (!impl_->metal_view) {
            std::cerr << "[macky-core] SDL_Metal_CreateView failed: " << SDL_GetError() << "\n";
            return false;
        }

        impl_->metal_layer = (__bridge CAMetalLayer*)SDL_Metal_GetLayer(impl_->metal_view);
        impl_->metal_layer.device = impl_->device;
        impl_->metal_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        impl_->metal_layer.drawableSize = CGSizeMake(width, height);

        NSError* error = nil;
        id<MTLLibrary> library = LoadLibrary(impl_->device, metallib_path);
        if (!library) {
            return false;
        }
        impl_->library = library;

        id<MTLFunction> vert_fn = [library newFunctionWithName:@"vertex_main"];
        id<MTLFunction> frag_fn = [library newFunctionWithName:@"fragment_main"];
        if (!vert_fn || !frag_fn) {
            std::cerr << "[macky-core] Missing vertex_main or fragment_main in metallib\n";
            return false;
        }

        MTLVertexDescriptor* vertex_desc = [[MTLVertexDescriptor alloc] init];
        vertex_desc.attributes[0].format = MTLVertexFormatFloat4;
        vertex_desc.attributes[0].offset = 0;
        vertex_desc.attributes[0].bufferIndex = 0;
        vertex_desc.attributes[1].format = MTLVertexFormatFloat4;
        vertex_desc.attributes[1].offset = sizeof(float) * 4;
        vertex_desc.attributes[1].bufferIndex = 0;
        vertex_desc.attributes[2].format = MTLVertexFormatFloat2;
        vertex_desc.attributes[2].offset = sizeof(float) * 8;
        vertex_desc.attributes[2].bufferIndex = 0;
        vertex_desc.layouts[0].stride = sizeof(float) * 10;
        vertex_desc.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

        MTLRenderPipelineDescriptor* pipe_desc = [[MTLRenderPipelineDescriptor alloc] init];
        pipe_desc.vertexFunction = vert_fn;
        pipe_desc.fragmentFunction = frag_fn;
        pipe_desc.vertexDescriptor = vertex_desc;
        pipe_desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;

        impl_->pipeline = [impl_->device newRenderPipelineStateWithDescriptor:pipe_desc error:&error];
        if (!impl_->pipeline) {
            std::cerr << "[macky-core] Failed to create MTLRenderPipelineState: "
                      << (error ? error.localizedDescription.UTF8String : "unknown") << "\n";
            return false;
        }

        MTLSamplerDescriptor* smp_desc = [[MTLSamplerDescriptor alloc] init];
        smp_desc.minFilter = MTLSamplerMinMagFilterLinear;
        smp_desc.magFilter = MTLSamplerMinMagFilterLinear;
        smp_desc.sAddressMode = MTLSamplerAddressModeRepeat;
        smp_desc.tAddressMode = MTLSamplerAddressModeRepeat;
        impl_->sampler = [impl_->device newSamplerStateWithDescriptor:smp_desc];

        impl_->fallback_white_tex = MakeWhiteTexture(impl_->device);
        impl_->fallback_white_cube = MakeWhiteTexture(impl_->device, MTLTextureTypeCube);
        impl_->fallback_white_3d = MakeWhiteTexture(impl_->device, MTLTextureType3D);
    }

    return true;
}

bool MetalBackend::InitializeHeadless(const std::string& metallib_path) {
    @autoreleasepool {
        impl_->device = MTLCreateSystemDefaultDevice();
        if (!impl_->device) {
            return false;
        }
        impl_->ring.Reset(impl_->device);
        // Metal 4 by default on macOS 26+; MACKY_GPU_LEGACY=1 runs the Metal 3 path unchanged.
        const char* legacy_env = std::getenv("MACKY_GPU_LEGACY");
        const bool legacy = legacy_env && std::strcmp(legacy_env, "1") == 0;
        if (!legacy) {
            if (@available(macOS 26.0, *)) {
                impl_->InitMetal4();
            }
        }
        impl_->command_queue = [impl_->device newCommandQueue]; // Metal 3 path (Metal 4: unused)
        std::cerr << "[macky-core] D3D9 GPU path: "
                  << (impl_->use_metal4 ? "Metal 4" : legacy ? "Metal 3 (MACKY_GPU_LEGACY=1)" : "Metal 3 (Metal 4 unavailable)")
                  << " on " << impl_->device.name.UTF8String << "\n";
        impl_->library = LoadLibrary(impl_->device, metallib_path, &impl_->metallib_hash);
        if (!impl_->command_queue || !impl_->library) {
            impl_->device = nil;
            return false;
        }
        impl_->ff_fragment_fn = [impl_->library newFunctionWithName:@"ff_fragment"];
        impl_->ff_fragment_flat_fn = [impl_->library newFunctionWithName:@"ff_fragment_flat"];
        id<MTLFunction> clear_vs = [impl_->library newFunctionWithName:@"clear_vertex"];
        id<MTLFunction> clear_fs = [impl_->library newFunctionWithName:@"clear_fragment"];
        if (!impl_->ff_fragment_fn || !clear_vs || !clear_fs) {
            std::cerr << "[macky-core] metallib lacks ff_fragment / clear_vertex / clear_fragment\n";
            impl_->device = nil;
            return false;
        }
        impl_->clear_vs = clear_vs;
        impl_->clear_fs = clear_fs;
        // BGRA8 clear pipelines now (the common target); other formats on first use.
        for (int writes_color = 0; writes_color < 2; ++writes_color) {
            if (!impl_->ClearPipeline(MTLPixelFormatBGRA8Unorm, writes_color != 0)) {
                impl_->device = nil;
                return false;
            }
        }
        for (int i = 0; i < 4; ++i) {
            MTLDepthStencilDescriptor* ds = [[MTLDepthStencilDescriptor alloc] init];
            ds.depthCompareFunction = MTLCompareFunctionAlways;
            ds.depthWriteEnabled = (i & 1) ? YES : NO;
            if (i & 2) {
                // Stencil clear: every covered pixel takes the reference value.
                MTLStencilDescriptor* st = [[MTLStencilDescriptor alloc] init];
                st.stencilCompareFunction = MTLCompareFunctionAlways;
                st.stencilFailureOperation = MTLStencilOperationReplace;
                st.depthFailureOperation = MTLStencilOperationReplace;
                st.depthStencilPassOperation = MTLStencilOperationReplace;
                st.readMask = 0xFF;
                st.writeMask = 0xFF;
                ds.frontFaceStencil = st;
                ds.backFaceStencil = st;
            }
            impl_->clear_depth_states[i] = [impl_->device newDepthStencilStateWithDescriptor:ds];
        }
        impl_->fallback_white_tex = MakeWhiteTexture(impl_->device);
        impl_->fallback_white_cube = MakeWhiteTexture(impl_->device, MTLTextureTypeCube);
        impl_->fallback_white_3d = MakeWhiteTexture(impl_->device, MTLTextureType3D);
        impl_->Track(impl_->fallback_white_tex);
        impl_->Track(impl_->fallback_white_cube);
        impl_->Track(impl_->fallback_white_3d);
        impl_->Prepare(); // pipelines of the user's list, built before the first frame
    }
    return true;
}

bool MetalBackend::IsReady() const {
    return impl_ && impl_->device && impl_->library;
}

void MetalBackend::Shutdown() {
    if (!impl_) {
        return;
    }

    @autoreleasepool {
        impl_->ShutdownMetal4(); // Metal 4: waits for the GPU and frees the queue / residency set
        if (impl_->off_cmd) {
            impl_->Commit(true);
        }
        impl_->EndOffscreenEncoder();
        impl_->SaveArchive();
        impl_->ResetArchiveStore();
        impl_->pso_list_open = false;
        impl_->prepared_root.clear();
        impl_->tex_formats.clear();
        impl_->tex_descs.clear();
        impl_->srgb_views.clear();
        impl_->spares.clear();
        impl_->spare_bytes = 0;
        impl_->last_use.clear();
        impl_->ring.Reset(nil);
        impl_->present_layer = nil;
        impl_->present_pipeline = nil;
        impl_->present_nearest = impl_->present_linear = nil;
        impl_->gamma_lut = nil;
        for (auto& st : impl_->clear_depth_states) st = nil;
        impl_->targets.clear();
        impl_->depth_stencils.clear();
        impl_->buffers.clear();
        impl_->pipelines.clear();
        impl_->failed_pipelines.clear();
        impl_->last_pipeline = nil;
        impl_->last_pipeline_key = PipelineKey{};
        impl_->ResetEncShadow();
        impl_->shaders.clear();
        impl_->zero_stream = nil;
        impl_->depth_states.clear();
        impl_->samplers.clear();
        impl_->ff_vertex_fns.clear();
        impl_->ff_fragment_fn = nil;
        impl_->ff_fragment_flat_fn = nil;
        impl_->clear_pipelines.clear();
        impl_->clear_vs = impl_->clear_fs = nil;
        impl_->queries.clear();
        impl_->active_occlusion = 0;
        impl_->vis_enabled = false;
        impl_->vis_block = nil;
        impl_->vis_slots.clear();
        impl_->vis_used = 0;
        {
            std::lock_guard<std::mutex> lock(impl_->vis_shared->mu);
            impl_->vis_shared->free.clear();
        }
        impl_->library = nil;
        impl_->textures.clear();
        impl_->fallback_white_tex = nil;
        impl_->fallback_white_cube = nil;
        impl_->fallback_white_3d = nil;
        impl_->sampler = nil;
        impl_->current_encoder = nil;
        impl_->current_cmd_buffer = nil;
        impl_->current_drawable = nil;
        impl_->pipeline = nil;
        impl_->command_queue = nil;
        impl_->device = nil;
        if (impl_->metal_view) {
            SDL_Metal_DestroyView(impl_->metal_view);
            impl_->metal_view = nullptr;
        }
        impl_->metal_layer = nil;
    }
}

uint64_t MetalBackend::CreateTexture2D(uint32_t width, uint32_t height) {
    if (!impl_ || !impl_->device || width == 0 || height == 0) {
        return 0;
    }
    @autoreleasepool {
        MTLTextureDescriptor* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                       width:width
                                                                                      height:height
                                                                                   mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [impl_->device newTextureWithDescriptor:desc];
        if (!tex) {
            return 0;
        }
        impl_->Track(tex);
        const uint64_t id = impl_->next_tex_id++;
        impl_->textures[id] = tex;
        return id;
    }
}

void MetalBackend::UpdateTexture2D(uint64_t handle, uint32_t width, uint32_t height, const void* bgra_pixels, uint32_t pitch) {
    if (!impl_ || handle == 0 || !bgra_pixels) {
        return;
    }
    auto it = impl_->textures.find(handle);
    if (it == impl_->textures.end()) {
        return;
    }
    devconsole::ScopedTimer upload_timer(devconsole::Timer::kUploadTexture);
    @autoreleasepool {
        [it->second replaceRegion:MTLRegionMake2D(0, 0, width, height)
                      mipmapLevel:0
                        withBytes:bgra_pixels
                      bytesPerRow:pitch];
    }
}

void MetalBackend::DestroyTexture2D(uint64_t handle) {
    if (!impl_ || handle == 0) {
        return;
    }
    if (auto it = impl_->textures.find(handle); it != impl_->textures.end()) impl_->Retire(it->second);
    if (auto it = impl_->srgb_views.find(handle); it != impl_->srgb_views.end()) impl_->Retire(it->second.view, false);
    impl_->DropSpares(handle);
    impl_->textures.erase(handle);
    impl_->tex_formats.erase(handle);
    impl_->tex_descs.erase(handle);
    impl_->srgb_views.erase(handle);
    impl_->last_use.erase(handle);
}

void MetalBackend::BindTexture2D(uint32_t stage, uint64_t handle) {
    if (!impl_ || stage >= 8) {
        return;
    }
    impl_->bound_textures[stage] = handle;
}

void MetalBackend::BeginFrame(float clear_r, float clear_g, float clear_b, float clear_a) {
    @autoreleasepool {
        impl_->current_drawable = [impl_->metal_layer nextDrawable];
        if (!impl_->current_drawable) {
            return;
        }

        impl_->current_cmd_buffer = [impl_->command_queue commandBuffer];
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = impl_->current_drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(clear_r, clear_g, clear_b, clear_a);

        impl_->current_encoder = [impl_->current_cmd_buffer renderCommandEncoderWithDescriptor:pass];
        [impl_->current_encoder setRenderPipelineState:impl_->pipeline];
        [impl_->current_encoder setFragmentSamplerState:impl_->sampler atIndex:0];
        [impl_->current_encoder setFragmentTexture:impl_->fallback_white_tex atIndex:0];
    }
}

void MetalBackend::DrawVertices(const void* data, size_t byte_size, uint32_t vertex_count) {
    if (!impl_->current_encoder || !data || byte_size == 0 || vertex_count == 0) {
        return;
    }

    @autoreleasepool {
        id<MTLTexture> tex0 = impl_->fallback_white_tex;
        if (impl_->bound_textures[0] != 0) {
            auto it = impl_->textures.find(impl_->bound_textures[0]);
            if (it != impl_->textures.end()) {
                tex0 = it->second;
            }
        }
        [impl_->current_encoder setFragmentTexture:tex0 atIndex:0];

        id<MTLBuffer> vbuf = [impl_->device newBufferWithBytes:data
                                                      length:byte_size
                                                     options:MTLResourceStorageModeShared];
        [impl_->current_encoder setVertexBuffer:vbuf offset:0 atIndex:0];
        [impl_->current_encoder drawPrimitives:MTLPrimitiveTypeTriangle
                                   vertexStart:0
                                   vertexCount:vertex_count];
    }
}

void MetalBackend::EndFrameAndPresent() {
    if (!impl_->current_cmd_buffer || !impl_->current_encoder || !impl_->current_drawable) {
        return;
    }

    impl_->frame_put_off = false; // a new frame: a pipeline still compiling may be waited for again
    @autoreleasepool {
        [impl_->current_encoder endEncoding];
        [impl_->current_cmd_buffer presentDrawable:impl_->current_drawable];
        [impl_->current_cmd_buffer commit];

        impl_->current_encoder = nil;
        impl_->current_cmd_buffer = nil;
        impl_->current_drawable = nil;
    }
}

// ---- Offscreen D3D9 path ------------------------------------------------------------------

namespace {

MTLPixelFormat ToMtlTextureFormat(GpuTextureFormat f) {
    switch (f) {
        case GpuTextureFormat::BC1: return MTLPixelFormatBC1_RGBA;
        case GpuTextureFormat::BC2: return MTLPixelFormatBC2_RGBA;
        case GpuTextureFormat::BC3: return MTLPixelFormatBC3_RGBA;
        case GpuTextureFormat::A8: return MTLPixelFormatA8Unorm; // samples (0, 0, 0, a), as D3D9
        case GpuTextureFormat::BGRA4: return MTLPixelFormatABGR4Unorm;
        default: return MTLPixelFormatBGRA8Unorm;
    }
}

MTLPixelFormat ToMtlTargetFormat(GpuTextureFormat f) {
    switch (f) {
        case GpuTextureFormat::BGRA8: return MTLPixelFormatBGRA8Unorm;
        case GpuTextureFormat::R16F: return MTLPixelFormatR16Float;
        case GpuTextureFormat::RG16F: return MTLPixelFormatRG16Float;
        case GpuTextureFormat::RGBA16F: return MTLPixelFormatRGBA16Float;
        case GpuTextureFormat::R32F: return MTLPixelFormatR32Float;
        case GpuTextureFormat::RGB10A2: return MTLPixelFormatBGR10A2Unorm; // = D3DFMT_A2R10G10B10 bits
        default: return MTLPixelFormatInvalid;
    }
}

bool IsTargetOnly(GpuTextureFormat f) {
    return f == GpuTextureFormat::R16F || f == GpuTextureFormat::RG16F || f == GpuTextureFormat::RGBA16F ||
           f == GpuTextureFormat::R32F || f == GpuTextureFormat::RGB10A2;
}

bool IsBC(GpuTextureFormat f) {
    return f == GpuTextureFormat::BC1 || f == GpuTextureFormat::BC2 || f == GpuTextureFormat::BC3;
}

uint32_t FullMipCount(uint32_t w, uint32_t h, uint32_t d) {
    uint32_t m = std::max({w, h, d}), n = 1;
    while (m > 1) { m >>= 1; ++n; }
    return n;
}

// Bytes per row (per block row for BC) and rows (block rows) of a level `w` x `h`.
uint32_t RowBytes(GpuTextureFormat f, uint32_t w) {
    if (f == GpuTextureFormat::A8) return w;
    if (f == GpuTextureFormat::BGRA4) return w * 2u;
    if (!IsBC(f)) return w * 4u;
    return ((w + 3u) / 4u) * (f == GpuTextureFormat::BC1 ? 8u : 16u);
}
uint32_t RowCount(GpuTextureFormat f, uint32_t h) { return IsBC(f) ? (h + 3u) / 4u : h; }

// `d` has its levels resolved (CreateTexture).
id<MTLTexture> MakeSampledTexture(id<MTLDevice> device, const GpuTextureDesc& d) {
    MTLTextureDescriptor* desc = [[MTLTextureDescriptor alloc] init];
    desc.pixelFormat = ToMtlTextureFormat(d.format);
    desc.textureType = d.type == GpuTextureType::Cube ? MTLTextureTypeCube
                     : d.type == GpuTextureType::Volume ? MTLTextureType3D : MTLTextureType2D;
    desc.width = d.width;
    desc.height = d.height;
    desc.depth = d.type == GpuTextureType::Volume ? d.depth : 1;
    desc.mipmapLevelCount = std::max(1u, d.levels);
    // PixelFormatView: D3DSAMP_SRGBTEXTURE samples through an sRGB view (Impl::TextureFor).
    // RenderTarget: generateMipmapsForTexture renders the chain.
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView |
                 (d.autogen_mipmaps ? MTLTextureUsageRenderTarget : 0);
    if (d.format == GpuTextureFormat::BGRX8) {
        // D3DFMT_X8R8G8B8: the X byte is undefined, alpha samples as 1.
        desc.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
                                                     MTLTextureSwizzleOne);
    } else if (d.format == GpuTextureFormat::BGRA4) {
        // D3DFMT_A4R4G4B4 bits 15..0 = A R G B; ABGR4Unorm names them R G B A.
        desc.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha,
                                                     MTLTextureSwizzleRed);
    }
    return [device newTextureWithDescriptor:desc];
}

// Renamed storage keeps every level / face except the one about to be uploaded. CPU copy: the
// old texture is only read by the recorded draws, so reading it now is safe (GPU-generated mips
// of an autogen texture are rebuilt by the GenerateMipmaps that follows the level 0 upload).
void CopyOtherSubresources(id<MTLTexture> from, id<MTLTexture> to, const GpuTextureDesc& d, uint32_t skip_level, uint32_t skip_face) {
    const uint32_t faces = d.type == GpuTextureType::Cube ? 6u : 1u;
    std::vector<uint8_t> tmp;
    for (uint32_t l = 0; l < to.mipmapLevelCount; ++l) {
        const uint32_t w = std::max(1u, d.width >> l), h = std::max(1u, d.height >> l);
        const uint32_t dep = d.type == GpuTextureType::Volume ? std::max(1u, d.depth >> l) : 1u;
        const uint32_t pitch = RowBytes(d.format, w), image = pitch * RowCount(d.format, h);
        tmp.resize(static_cast<size_t>(image) * dep);
        const MTLRegion region = MTLRegionMake3D(0, 0, 0, w, h, dep);
        const NSUInteger bpi = d.type == GpuTextureType::Volume ? image : 0;
        for (uint32_t f = 0; f < faces; ++f) {
            if (l == skip_level && f == skip_face) continue;
            [from getBytes:tmp.data() bytesPerRow:pitch bytesPerImage:bpi fromRegion:region mipmapLevel:l slice:f];
            [to replaceRegion:region mipmapLevel:l slice:f withBytes:tmp.data() bytesPerRow:pitch bytesPerImage:bpi];
        }
    }
}

// One box of one level from `from` to `to` (same shape), through the CPU: neither is being written by the GPU.
void CopyTextureBox(id<MTLTexture> from, id<MTLTexture> to, const GpuTextureDesc& d, uint32_t level, uint32_t face,
                    const GpuTextureBox& b, std::vector<uint8_t>& tmp) {
    const uint32_t w = b.x1 - b.x0, h = b.y1 - b.y0, dep = b.z1 - b.z0;
    const uint32_t pitch = RowBytes(d.format, w), image = pitch * RowCount(d.format, h);
    tmp.resize(static_cast<size_t>(image) * dep);
    const MTLRegion region = MTLRegionMake3D(b.x0, b.y0, b.z0, w, h, dep);
    const NSUInteger bpi = d.type == GpuTextureType::Volume ? image : 0;
    [from getBytes:tmp.data() bytesPerRow:pitch bytesPerImage:bpi fromRegion:region mipmapLevel:level slice:face];
    [to replaceRegion:region mipmapLevel:level slice:face withBytes:tmp.data() bytesPerRow:pitch bytesPerImage:bpi];
}

// D3DBLEND_BOTHSRCALPHA (12) / BOTHINVSRCALPHA (13) set both factors from the source one.
void ResolveBothBlend(uint32_t& src, uint32_t& dst) {
    if (src == 12) { src = 5; dst = 6; }
    else if (src == 13) { src = 6; dst = 5; }
}

MTLPrimitiveType ToMtlPrimitive(GpuPrimitive p) {
    switch (p) {
        case GpuPrimitive::Lines: return MTLPrimitiveTypeLine;
        case GpuPrimitive::LineStrip: return MTLPrimitiveTypeLineStrip;
        case GpuPrimitive::TriangleStrip: return MTLPrimitiveTypeTriangleStrip;
        case GpuPrimitive::Points: return MTLPrimitiveTypePoint;
        default: return MTLPrimitiveTypeTriangle;
    }
}

// Mirrors FFVertexUniforms / FFFragmentUniforms in basic.metal.
struct FFVertexUniformsCpu {
    float wvp[16];
    float target_size[4];
    float viewport_size[4];
    float default_diffuse[4];
    float point[4];       // size, min, max, scale enable
    float point_scale[4]; // A, B, C, viewport height
    float world_view[16];
    float fog[4];          // start, end, density, -
    uint32_t fog_mode[4];  // enable, table mode, vertex mode, range fog
    float clip[6][4];      // object space
    uint32_t clip_enable[4];
    uint32_t tc_index[8];  // input set per output texcoord
};

struct FFTexCoordGenCpu {
    float m[16];
    uint32_t cfg[4]; // gen, D3DTTFF flags, input components, -
};

struct FFTexGenUniformsCpu {
    float normal_matrix[16];
    uint32_t flags[4]; // normalize normals, local viewer
    FFTexCoordGenCpu tc[kGpuMaxTexCoords];
};

struct FFBlendUniformsCpu {
    float world_view[4][16];
    float normal_matrix[4][16];
    float proj[16];
    uint32_t count[4];
    float misc[4]; // tween factor, BLENDINDICES scale
};

struct FFLightCpu {
    float diffuse[4], specular[4], ambient[4];
    float position[4], direction[4];
    float atten[4]; // range, attenuation0, attenuation1, attenuation2
    float spot[4];  // falloff, cos(theta / 2), cos(phi / 2), type
};

struct FFLightingCpu {
    float normal_matrix[16];
    float mat_diffuse[4], mat_ambient[4], mat_specular[4], mat_emissive[4];
    float global_ambient[4];
    uint32_t sources[4];
    uint32_t flags[4];
    float power[4];
    FFLightCpu lights[kGpuMaxLights];
};

struct FFStageCpu {
    uint32_t color[4];
    uint32_t alpha[4];
    uint32_t misc[4];   // result arg, has texture, projected, D3DTSS_CONSTANT
    float bump[4];      // BUMPENVMAT00, 01, 10, 11
    float bump_l[4];    // BUMPENVLSCALE, BUMPENVLOFFSET
};

struct FFFragmentUniformsCpu {
    FFStageCpu stages[kGpuMaxStages];
    float tfactor[4];
    uint32_t alpha_test[4];
    uint32_t misc[4]; // specular add, point sprite, sRGB write
    float fog_color[4];
    float fog_params[4];   // start, end, density, -
    uint32_t fog_mode[4];  // enable, table mode, w-fog, -
};

struct ClearUniformsCpu {
    float color[4];
    float depth[4];
};

static_assert(sizeof(FFVertexUniformsCpu) == 384, "FFVertexUniforms layout");
static_assert(sizeof(FFFragmentUniformsCpu) == 80 * kGpuMaxStages + 96, "FFFragmentUniforms layout");
static_assert(sizeof(FFTexGenUniformsCpu) == 80 + 80 * kGpuMaxTexCoords, "FFTexGenUniforms layout");
static_assert(sizeof(FFBlendUniformsCpu) == 9 * 64 + 32, "FFBlendUniforms layout");
static_assert(sizeof(FFLightingCpu) == 192 + 112 * kGpuMaxLights, "FFLighting layout");

// ff_fragment: stage n's cube map is at texture(kFfCubeTextureBase + n) (basic.metal FF_FRAGMENT_PARAMS).
constexpr uint32_t kFfCubeTextureBase = 8;
static_assert(kFfCubeTextureBase + kGpuMaxStages <= kGpuMaxSamplers, "FFP cube slots fit the fragment argument table");

// ff_vertex function constants past the attribute slots (basic.metal).
constexpr uint32_t kFfConstPoints = 17, kFfConstLighting = 18, kFfConstTexGen = 19, kFfConstVertexBlend = 20,
                   kFfConstIndexedBlend = 21, kFfConstTween = 22, kFfConstCount = 23;
static_assert(kGpuAttrCount == kFfConstPoints, "ff_vertex constants 0..16 are the attribute slots");

// Row-major D3D 4x4: out = a * b.
void Mul4(const float* a, const float* b, float* out) {
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            float v = 0;
            for (int k = 0; k < 4; ++k) v += a[r * 4 + k] * b[k * 4 + c];
            out[r * 4 + c] = v;
        }
}

constexpr float kIdentity4[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

// Normals with row vectors: n' = n * transpose(inverse(M3x3)). Written as a row-major 4x4
// (w row / column zero). A singular matrix gives zero normals (nothing lit by N.L).
void NormalMatrix(const float* m, float* out) {
    const float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9], i = m[10];
    const float A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    const float det = a * A + b * B + c * C;
    std::memset(out, 0, 16 * sizeof(float));
    if (det == 0.0f) return;
    const float inv = 1.0f / det;
    // inverse(M) = adj(M) / det; its transpose is the cofactor matrix / det.
    out[0] = A * inv; out[1] = B * inv; out[2] = C * inv;
    out[4] = -(b * i - c * h) * inv; out[5] = (a * i - c * g) * inv; out[6] = -(a * h - b * g) * inv;
    out[8] = (b * f - c * e) * inv; out[9] = -(a * f - c * d) * inv; out[10] = (a * e - b * d) * inv;
}

void Normalize3(float* v) {
    const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len > 0.0f) { v[0] /= len; v[1] /= len; v[2] /= len; }
}

void StoreRgba(float* out, uint32_t argb) {
    const Rgba c = Unpack(argb);
    out[0] = c.r; out[1] = c.g; out[2] = c.b; out[3] = c.a;
}

} // namespace

bool MetalBackend::SupportsBCTextures() const {
    if (!impl_ || !impl_->device) return false;
    if (@available(macOS 11.0, *)) {
        return impl_->device.supportsBCTextureCompression;
    }
    return true; // every Mac GPU before Apple silicon decodes BC1-3
}

uint64_t MetalBackend::CreateTexture(uint32_t width, uint32_t height, GpuTextureFormat format) {
    GpuTextureDesc d;
    d.width = width;
    d.height = height;
    d.format = format;
    return CreateTexture(d);
}

uint64_t MetalBackend::CreateTexture(const GpuTextureDesc& in) {
    if (!impl_ || !impl_->device || in.width == 0) return 0;
    GpuTextureDesc d = in;
    if (d.type == GpuTextureType::Cube) d.height = d.width;
    if (d.type != GpuTextureType::Volume) d.depth = 1;
    if (d.height == 0 || d.depth == 0 || IsTargetOnly(d.format)) return 0;
    if (IsBC(d.format)) {
        if (!SupportsBCTextures()) return 0;
        d.autogen_mipmaps = false; // not renderable: GenerateMipmaps cannot fill the chain
    }
    // A swizzled texture cannot be a render target, which the generated chain needs.
    if (d.autogen_mipmaps && d.format == GpuTextureFormat::BGRA4) return 0;
    const uint32_t full = FullMipCount(d.width, d.height, d.depth);
    d.levels = (d.autogen_mipmaps || d.levels == 0) ? full : std::min(d.levels, full);
    @autoreleasepool {
        id<MTLTexture> tex = MakeSampledTexture(impl_->device, d);
        if (!tex) return 0;
        impl_->Track(tex);
        const uint64_t handle = impl_->NewHandle();
        impl_->textures[handle] = tex;
        impl_->tex_formats[handle] = d.format;
        impl_->tex_descs[handle] = d;
        return handle;
    }
}

void MetalBackend::UploadTexture(uint64_t handle, const void* data, uint32_t pitch) {
    UploadTextureLevel(handle, 0, 0, data, pitch, 0);
}

void MetalBackend::UploadTextureLevel(uint64_t handle, uint32_t level, uint32_t face, const void* data, uint32_t pitch,
                                      uint32_t slice_pitch) {
    if (!impl_) return;
    auto dt = impl_->tex_descs.find(handle);
    if (dt == impl_->tex_descs.end() || level >= dt->second.levels) return;
    const GpuTextureDesc& d = dt->second;
    const uint32_t w = std::max(1u, d.width >> level), h = std::max(1u, d.height >> level);
    const uint32_t dep = d.type == GpuTextureType::Volume ? std::max(1u, d.depth >> level) : 1u;
    UploadTextureRegion(handle, level, face, GpuTextureBox{0, 0, 0, w, h, dep}, data, pitch, slice_pitch);
}

bool MetalBackend::TextureRegionIsCheap(uint64_t handle) {
    return impl_ && (!impl_->Busy(handle) || impl_->FreeSpare(handle) >= 0);
}

void MetalBackend::UploadTextureRegion(uint64_t handle, uint32_t level, uint32_t face, const GpuTextureBox& box, const void* data,
                                       uint32_t pitch, uint32_t slice_pitch) {
    if (!impl_ || !impl_->device || !data || pitch == 0 || box.Empty()) return;
    auto it = impl_->textures.find(handle);
    auto dt = impl_->tex_descs.find(handle);
    if (it == impl_->textures.end() || dt == impl_->tex_descs.end() || impl_->targets.count(handle)) return;
    const GpuTextureDesc& d = dt->second;
    const uint32_t faces = d.type == GpuTextureType::Cube ? 6u : 1u;
    if (level >= d.levels || face >= faces) return;
    const uint32_t lw = std::max(1u, d.width >> level), lh = std::max(1u, d.height >> level);
    const uint32_t ld = d.type == GpuTextureType::Volume ? std::max(1u, d.depth >> level) : 1u;
    const GpuTextureBox whole{0, 0, 0, lw, lh, ld};
    if (!whole.Covers(box)) return;
    const size_t sub = static_cast<size_t>(face) * d.levels + level;
    Impl& m = *impl_;
    devconsole::ScopedTimer upload_timer(devconsole::Timer::kUploadTexture);
    @autoreleasepool {
        if (m.Busy(handle)) {
            // Still read by recorded draws: the new contents go to another storage.
            id<MTLTexture> old = it->second, fresh = nil;
            const uint64_t old_serial = m.last_use[handle];
            std::vector<uint8_t> tmp;
            if (const int i = m.FreeSpare(handle); i >= 0) {
                auto& list = m.spares[handle].list;
                Impl::SpareStorage s = std::move(list[static_cast<size_t>(i)]);
                list.erase(list.begin() + i);
                fresh = s.tex;
                m.spare_bytes -= fresh.allocatedSize;
                for (uint32_t f = 0; f < faces; ++f) {
                    for (uint32_t l = 0; l < d.levels; ++l) {
                        const size_t k = static_cast<size_t>(f) * d.levels + l;
                        const GpuTextureBox& st = s.stale[k];
                        if (!st.Empty() && !(k == sub && box.Covers(st))) CopyTextureBox(old, fresh, d, l, f, st, tmp);
                    }
                }
            } else {
                fresh = MakeSampledTexture(m.device, d);
                if (!fresh) return;
                CopyOtherSubresources(old, fresh, d, level, face);
                if (!box.Covers(whole)) CopyTextureBox(old, fresh, d, level, face, whole, tmp);
                m.Track(fresh);
            }
            // Kept as a spare once the texture proved it changes often (generated mips are not
            // tracked: those textures always take a new storage).
            Impl::SpareSet& set = m.spares[handle];
            const uint64_t bytes = old.allocatedSize;
            if (++set.renames >= 2u && !d.autogen_mipmaps && set.list.size() < Impl::kSparesPerTexture &&
                m.spare_bytes + bytes <= Impl::kSpareBudget) {
                m.spare_bytes += bytes;
                set.list.push_back({old, old_serial, std::vector<GpuTextureBox>(static_cast<size_t>(faces) * d.levels)});
            } else {
                m.Retire(old);
            }
            it->second = fresh;
            m.last_use.erase(handle);
            m.AgeSpares();
        }
        if (auto sp = m.spares.find(handle); sp != m.spares.end())
            for (Impl::SpareStorage& s : sp->second.list) s.stale[sub].Add(box);
        const uint32_t h = box.y1 - box.y0;
        const NSUInteger bpi = d.type == GpuTextureType::Volume ? (slice_pitch ? slice_pitch : pitch * RowCount(d.format, h)) : 0;
        [it->second replaceRegion:MTLRegionMake3D(box.x0, box.y0, box.z0, box.x1 - box.x0, h, box.z1 - box.z0) mipmapLevel:level
                            slice:face withBytes:data bytesPerRow:pitch bytesPerImage:bpi];
    }
}

void MetalBackend::GenerateMipmaps(uint64_t handle) {
    if (!impl_ || !impl_->device) return;
    auto it = impl_->textures.find(handle);
    auto dt = impl_->tex_descs.find(handle);
    if (it == impl_->textures.end() || dt == impl_->tex_descs.end() || !dt->second.autogen_mipmaps) return;
    if (it->second.mipmapLevelCount < 2) return;
    @autoreleasepool {
        // Same command buffer as the draws: Metal orders the blit after the draws recorded before
        // it (which keep reading the old chain only if UploadTexture renamed the storage) and
        // before the draws recorded after it.
        impl_->EndOffscreenEncoder();
        MACKY_IF_M4(*impl_) {
            id<MTL4ComputeCommandEncoder> copy = impl_->M4CopyEncoder();
            [copy generateMipmapsForTexture:it->second];
            [copy endEncoding];
            impl_->MarkUse(handle);
            return;
        }
        id<MTLBlitCommandEncoder> blit = [impl_->OffscreenCommands() blitCommandEncoder];
        [blit generateMipmapsForTexture:it->second];
        [blit endEncoding];
        impl_->MarkUse(handle);
    }
}

uint32_t MetalBackend::TextureLevelCount(uint64_t handle) const {
    if (!impl_) return 0;
    auto it = impl_->textures.find(handle);
    return it == impl_->textures.end() ? 0u : static_cast<uint32_t>(it->second.mipmapLevelCount);
}

uint64_t MetalBackend::CreateBuffer(size_t bytes) {
    if (!impl_ || !impl_->device) return 0;
    @autoreleasepool {
        id<MTLBuffer> buf = [impl_->device newBufferWithLength:std::max<size_t>(bytes, 16) options:MTLResourceStorageModeShared];
        if (!buf) return 0;
        impl_->Track(buf);
        const uint64_t handle = impl_->NewHandle();
        impl_->buffers[handle] = buf;
        return handle;
    }
}

void MetalBackend::UpdateBuffer(uint64_t handle, const void* data, size_t bytes) {
    if (!impl_ || !impl_->device || !data || bytes == 0) return;
    auto it = impl_->buffers.find(handle);
    if (it == impl_->buffers.end()) return;
    @autoreleasepool {
        if (impl_->Busy(handle) || it->second.length < bytes) {
            const size_t len = std::max<size_t>(bytes, it->second.length);
            id<MTLBuffer> fresh = [impl_->device newBufferWithLength:len options:MTLResourceStorageModeShared];
            if (!fresh) return;
            impl_->Track(fresh);
            impl_->Retire(it->second);
            it->second = fresh;
            impl_->last_use.erase(handle);
        }
        std::memcpy(it->second.contents, data, bytes);
    }
}

void MetalBackend::UpdateBufferRange(uint64_t handle, size_t offset, const void* data, size_t bytes, BufferUpdate mode) {
    if (!impl_ || !impl_->device || !data || bytes == 0) return;
    auto it = impl_->buffers.find(handle);
    if (it == impl_->buffers.end()) return;
    @autoreleasepool {
        const size_t end = offset + bytes;
        const bool busy = impl_->Busy(handle);
        const bool grow = it->second.length < end;
        if (grow || (busy && mode != BufferUpdate::NoOverwrite)) {
            // Rename: draws already recorded keep the old storage.
            const size_t len = std::max<size_t>(end, it->second.length);
            id<MTLBuffer> fresh = [impl_->device newBufferWithLength:len options:MTLResourceStorageModeShared];
            if (!fresh) return;
            // Preserve (and a NoOverwrite that had to grow) keeps the bytes outside the range; the
            // old buffer is shared memory the GPU only reads, so the CPU copy is safe.
            if (mode != BufferUpdate::Discard) std::memcpy(fresh.contents, it->second.contents, it->second.length);
            impl_->Track(fresh);
            impl_->Retire(it->second);
            it->second = fresh;
            impl_->last_use.erase(handle);
        }
        std::memcpy(static_cast<uint8_t*>(it->second.contents) + offset, data, bytes);
    }
}

void MetalBackend::DestroyBuffer(uint64_t handle) {
    if (!impl_) return;
    if (auto it = impl_->buffers.find(handle); it != impl_->buffers.end()) impl_->Retire(it->second);
    impl_->buffers.erase(handle);
    impl_->last_use.erase(handle);
}

uint64_t MetalBackend::CreateRenderTarget(uint32_t width, uint32_t height, GpuTextureFormat format, uint32_t samples) {
    if (!impl_ || !impl_->device || width == 0 || height == 0) return 0;
    const MTLPixelFormat pf = ToMtlTargetFormat(format);
    if (pf == MTLPixelFormatInvalid) return 0;
    if (samples <= 1) samples = 1;
    else if (!SupportsSampleCount(format, samples) || ![impl_->device supportsTextureSampleCount:samples]) return 0;
    @autoreleasepool {
        MTLTextureDescriptor* cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf
                                                                                      width:width
                                                                                     height:height
                                                                                  mipmapped:NO];
        // R16F / G16R16F / R32F sample their missing channels as 1 in D3D9 (Metal: 0, 0, 1):
        // they are sampled through a swizzled view, which needs PixelFormatView.
        const bool swizzled = format == GpuTextureFormat::R16F || format == GpuTextureFormat::RG16F || format == GpuTextureFormat::R32F;
        cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | (swizzled ? MTLTextureUsagePixelFormatView : 0);
        cd.storageMode = MTLStorageModePrivate;
        GpuRenderTarget rt;
        rt.color = [impl_->device newTextureWithDescriptor:cd];
        if (!rt.color) return 0;
        impl_->Track(rt.color);
        rt.format = format;
        if (samples > 1) {
            MTLTextureDescriptor* md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:width height:height mipmapped:NO];
            md.textureType = MTLTextureType2DMultisample;
            md.sampleCount = samples;
            md.usage = MTLTextureUsageRenderTarget;
            md.storageMode = MTLStorageModePrivate;
            rt.msaa_color = [impl_->device newTextureWithDescriptor:md];
            if (!rt.msaa_color) return 0;
            impl_->Track(rt.msaa_color);
            rt.samples = samples;
        }
        rt.own_ds = impl_->NewDepthStencil(width, height, samples);
        if (!rt.own_ds) return 0;
        rt.width = width;
        rt.height = height;
        id<MTLTexture> sampled = rt.color;
        if (swizzled) {
            const MTLTextureSwizzle g = format == GpuTextureFormat::RG16F ? MTLTextureSwizzleGreen : MTLTextureSwizzleOne;
            sampled = [rt.color newTextureViewWithPixelFormat:pf
                                                  textureType:MTLTextureType2D
                                                       levels:NSMakeRange(0, 1)
                                                       slices:NSMakeRange(0, 1)
                                                      swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, g, MTLTextureSwizzleOne,
                                                                                            MTLTextureSwizzleOne)];
            if (!sampled) return 0;
        }
        const uint64_t handle = impl_->NewHandle();
        impl_->textures[handle] = sampled; // render-to-texture: sampled through the same handle
        impl_->tex_formats[handle] = format;
        impl_->targets[handle] = rt;
        return handle;
    }
}

uint32_t MetalBackend::RenderTargetSamples(uint64_t handle) const {
    if (!impl_) return 1;
    auto it = impl_->targets.find(handle);
    return it == impl_->targets.end() ? 1u : it->second.samples;
}

namespace {
// The system default device, asked once (IDirect3D9 answers capability queries before a
// MetalBackend exists).
id<MTLDevice> CapsDevice() {
    static id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    return dev;
}
} // namespace

// Colour: every render-target format but R32F, whose MSAA resolve Metal does not promise on every
// Apple GPU family (Metal feature set tables); 2 / 4 / 8 samples as the device reports them.
bool MetalBackend::SupportsSampleCount(GpuTextureFormat format, uint32_t samples) {
    if (samples <= 1) return true;
    if (samples != 2 && samples != 4 && samples != 8) return false;
    if (ToMtlTargetFormat(format) == MTLPixelFormatInvalid || format == GpuTextureFormat::R32F) return false;
    id<MTLDevice> dev = CapsDevice();
    return dev && [dev supportsTextureSampleCount:samples];
}

bool MetalBackend::SupportsDepthSampleCount(uint32_t samples) {
    if (samples <= 1) return true;
    if (samples != 2 && samples != 4 && samples != 8) return false;
    id<MTLDevice> dev = CapsDevice();
    return dev && [dev supportsTextureSampleCount:samples];
}

GpuTextureFormat MetalBackend::RenderTargetFormat(uint64_t handle) const {
    if (!impl_) return GpuTextureFormat::BGRA8;
    auto it = impl_->targets.find(handle);
    return it == impl_->targets.end() ? GpuTextureFormat::BGRA8 : it->second.format;
}

void MetalBackend::DestroyRenderTarget(uint64_t handle) {
    if (!impl_) return;
    if (impl_->PassUses(handle)) impl_->EndOffscreenEncoder();
    auto it = impl_->targets.find(handle);
    if (it != impl_->targets.end()) {
        Impl& m = *impl_;
        if (auto dit = m.depth_stencils.find(it->second.own_ds); dit != m.depth_stencils.end()) m.Retire(dit->second.texture);
        m.Retire(it->second.color);
        m.Retire(it->second.msaa_color);
        m.Retire(it->second.readback);
        if (auto tit = m.textures.find(handle); tit != m.textures.end() && tit->second != it->second.color) m.Retire(tit->second, false);
        if (auto vit = m.srgb_views.find(handle); vit != m.srgb_views.end()) m.Retire(vit->second.view, false);
        impl_->depth_stencils.erase(it->second.own_ds);
    }
    impl_->targets.erase(handle);
    impl_->textures.erase(handle);
    impl_->tex_formats.erase(handle);
    impl_->srgb_views.erase(handle);
    impl_->last_use.erase(handle);
}

uint64_t MetalBackend::CreateDepthStencil(uint32_t width, uint32_t height, uint32_t samples) {
    if (!impl_ || !SupportsDepthSampleCount(samples)) return 0;
    @autoreleasepool {
        return impl_->NewDepthStencil(width, height, samples);
    }
}

void MetalBackend::DestroyDepthStencil(uint64_t handle) {
    if (!impl_ || !impl_->depth_stencils.count(handle)) return;
    for (const auto& kv : impl_->targets) {
        if (kv.second.own_ds == handle) return; // owned by a render target: DestroyRenderTarget frees it
    }
    if (impl_->off_ds == handle) impl_->EndOffscreenEncoder();
    impl_->Retire(impl_->depth_stencils[handle].texture);
    impl_->depth_stencils.erase(handle);
}

void MetalBackend::ClearRenderTarget(uint64_t handle, uint32_t flags, uint32_t argb, float z, const int32_t* rects,
                                     uint32_t rect_count, uint32_t stencil, uint64_t depth_stencil) {
    if (!impl_ || !impl_->device) return;
    auto it = impl_->targets.find(handle);
    if (it == impl_->targets.end()) return;
    flags &= 7u; // D3DCLEAR_TARGET | ZBUFFER | STENCIL
    if (!flags) return;
    GpuRenderTarget& rt = it->second;
    const uint64_t dsh = impl_->PassDepthStencil(rt, depth_stencil);
    if (!dsh) return;
    GpuDepthStencil& ds = impl_->depth_stencils[dsh];
    const int32_t w = static_cast<int32_t>(rt.width), h = static_cast<int32_t>(rt.height);
    const Rgba c = Unpack(argb);
    const float zc = std::clamp(z, 0.0f, 1.0f);
    const uint32_t sc = stencil & 0xFFu;
    // A whole-target clear is a load-action clear only if it also covers the whole depth-stencil.
    const bool ds_fits = ds.width == rt.width && ds.height == rt.height;
    bool full = rects == nullptr || rect_count == 0;
    for (uint32_t i = 0; !full && i < rect_count; ++i) {
        const int32_t* r = rects + i * 4;
        full = r[0] <= 0 && r[1] <= 0 && r[2] >= w && r[3] >= h;
    }
    @autoreleasepool {
        if (full && (ds_fits || !(flags & 6u))) {
            // Whole target: a load-action clear on the next pass (no draw, no extra bandwidth).
            if (impl_->PassUses(handle) || impl_->off_ds == dsh) impl_->EndOffscreenEncoder();
            if (flags & 1u) { rt.clear_color = true; rt.clear_rgba = MTLClearColorMake(c.r, c.g, c.b, c.a); rt.clear_argb = argb; }
            if (flags & 2u) { ds.clear_depth = true; ds.clear_z = zc; }
            if (flags & 4u) { ds.clear_stencil = true; ds.clear_s = sc; }
            return;
        }
        id<MTLRenderPipelineState> clear = impl_->ClearPipeline(rt.color.pixelFormat, (flags & 1u) != 0, rt.samples);
        if (!clear) return;
        Impl& m = *impl_;
        if (!m.BeginPass(handle, dsh)) return;
        m.MarkUse(handle);
        // D3D9 Clear is not a draw: an active occlusion query does not count its pixels.
        const bool was_counting = m.counting;
        m.StopCounting();
        m.EncPipeline(clear);
        m.EncDepthStencil(m.clear_depth_states[((flags & 2u) ? 1 : 0) | ((flags & 4u) ? 2 : 0)]);
        m.EncStencilRef(sc);
        m.EncCull(MTLCullModeNone);
        m.EncFillMode(MTLTriangleFillModeFill); // a wireframe / biased draw may have set them on this encoder
        m.EncDepthBias(0.0f, 0.0f);
        m.EncViewport((MTLViewport){0.0, 0.0, static_cast<double>(w), static_cast<double>(h), 0.0, 1.0});
        ClearUniformsCpu u{{c.r, c.g, c.b, c.a}, {zc, 0.0f, 0.0f, 0.0f}};
        if (!m.EncFragmentBytes(&u, sizeof(u), 0)) return;
        const int32_t whole[4] = {0, 0, w, h};
        const uint32_t n = (rects && rect_count) ? rect_count : 1u;
        for (uint32_t i = 0; i < n; ++i) {
            const int32_t* r = (rects && rect_count) ? rects + i * 4 : whole;
            const int32_t l = std::clamp(r[0], 0, w), t = std::clamp(r[1], 0, h);
            const int32_t rr = std::clamp(r[2], 0, w), bb = std::clamp(r[3], 0, h);
            if (rr <= l || bb <= t) continue;
            m.EncScissor((MTLScissorRect){static_cast<NSUInteger>(l), static_cast<NSUInteger>(t),
                                          static_cast<NSUInteger>(rr - l), static_cast<NSUInteger>(bb - t)});
            m.EncDraw(MTLPrimitiveTypeTriangle, 0, 3);
        }
        m.EncScissor((MTLScissorRect){0, 0, rt.width, rt.height});
        if (was_counting) impl_->StartCounting();
    }
}

uint64_t MetalBackend::CreateShader(const uint32_t* tokens, size_t count, GpuShaderInfo* info) {
    if (!impl_ || !impl_->device || !tokens || count < 2) return 0;
    Impl& m = *impl_;
    uint64_t handle = D3D9ShaderTranslator::HashBytecode(tokens, count);
    if (handle == 0) handle = 1;
    auto it = m.shaders.find(handle);
    if (it != m.shaders.end()) ++m.cache_stats.msl_mem_hits;
    if (it == m.shaders.end()) {
        @autoreleasepool {
            GpuShaderEntry entry;
            bool cached = false;
            entry.info = m.Translate(tokens, count, handle, &cached);
            if (!entry.info.success) {
                entry.failed = true;
                std::cerr << "[macky-core] D3D9 " << (entry.info.profile.empty() ? "shader" : entry.info.profile) << " " << std::hex
                          << handle << std::dec << " stays on the reference rasterizer: " << entry.info.error << "\n";
            }
            it = m.shaders.emplace(handle, std::move(entry)).first;
            // Compile the all-float variant now: a shader that does not compile fails here, once.
            if (!it->second.failed && !m.ShaderFunction(handle, it->second, 0, 0)) {
                if (cached) {
                    // A cached MSL that no longer compiles (edited / damaged file): drop it and
                    // translate again before giving up on the GPU.
                    std::error_code ec;
                    std::filesystem::remove(m.MslPath(handle), ec);
                    it->second.fns.clear();
                    it->second.info = m.Translate(tokens, count, handle, &cached);
                    it->second.failed = !it->second.info.success || !m.ShaderFunction(handle, it->second, 0, 0);
                } else {
                    it->second.failed = true;
                }
            }
        }
    }
    if (it->second.failed) return 0;
    if (info) {
        info->pixel = it->second.info.stage == ShaderStage::Pixel;
        info->sampler_mask = it->second.info.sampler_mask;
        info->sampler_cube_mask = it->second.info.sampler_cube_mask;
        info->sampler_volume_mask = it->second.info.sampler_volume_mask;
    }
    return handle;
}

namespace {

// Float constants as the shader reads them: the application's registers with the shader's own
// `def` values over them (a def always wins, also under relative addressing).
// Written straight into ring memory (`out` holds ShaderConstantBytes(info)).
size_t ShaderConstantBytes(const TranslatedShader& info) {
    return static_cast<size_t>(std::max<uint32_t>(info.float_const_count, 1)) * 16u;
}

void WriteShaderConstants(const TranslatedShader& info, const float* app, float* out) {
    const size_t n = info.float_const_count;
    if (app && n) std::memcpy(out, app, n * 16u);
    else std::memset(out, 0, ShaderConstantBytes(info));
    for (const ShaderConstantDef& def : info.default_constants) {
        if (def.reg_index < n) std::memcpy(&out[def.reg_index * 4u], def.value, 16);
    }
}

} // namespace

// Binds the stage's float constants (kMslVsConstBuffer / kMslPsConstBuffer). Metal 4: built on
// the stack and passed through RingBytes, so a draw whose constants equal the previous draw's
// (same stage, same command buffer) reuses that upload. Metal 3 (or a file over 4 KB): written
// straight into fresh ring memory as before.
bool MetalBackend::Impl::EncShaderConstants(const TranslatedShader& info, const float* app, bool vertex) {
    const size_t bytes = ShaderConstantBytes(info);
    MACKY_IF_M4(*this) {
        alignas(16) float scratch[256 * 4];
        if (bytes <= sizeof(scratch)) {
            WriteShaderConstants(info, app, scratch);
            const uint32_t index = vertex ? kMslVsConstBuffer : kMslPsConstBuffer;
            const uint64_t gpu = RingBytes(vertex ? vs_bytes_cache : fs_bytes_cache, scratch, bytes, index);
            if (!gpu) return false;
            if (vertex) VertexAddress(gpu, index);
            else FragmentAddress(gpu, index);
            return true;
        }
    }
    id<MTLBuffer> cbuf = nil;
    NSUInteger coff = 0;
    float* consts = static_cast<float*>(Upload(bytes, &cbuf, &coff));
    if (!consts) return false;
    WriteShaderConstants(info, app, consts);
    if (vertex) EncVertexBuffer(cbuf, coff, kMslVsConstBuffer);
    else EncFragmentBuffer(cbuf, coff, kMslPsConstBuffer);
    return true;
}

namespace {

void FillMisc(MslShaderMisc& misc, double vw, double vh, const int32_t* ints, const uint32_t* bools) {
    std::memset(&misc, 0, sizeof(misc));
    misc.viewport[0] = static_cast<float>(vw);
    misc.viewport[1] = static_cast<float>(vh);
    misc.viewport[2] = static_cast<float>(1.0 / vw);
    misc.viewport[3] = static_cast<float>(1.0 / vh);
    if (ints) std::memcpy(misc.i, ints, sizeof(misc.i));
    if (bools) std::memcpy(misc.b, bools, sizeof(misc.b));
    misc.point[0] = 1.0f; misc.point[1] = 1.0f; misc.point[2] = 64.0f; // D3D9 defaults: POINTSIZE, _MIN, _MAX
}

// Components a vertex format carries (0 = absent): D3D9 pads the missing texture coordinates.
uint32_t FormatComponents(GpuVertexFormat f) {
    switch (f) {
        case GpuVertexFormat::Invalid: return 0;
        case GpuVertexFormat::Float1: return 1;
        case GpuVertexFormat::Float2: case GpuVertexFormat::Short2N: case GpuVertexFormat::UShort2N:
        case GpuVertexFormat::Half2: case GpuVertexFormat::Short2: return 2;
        case GpuVertexFormat::Float3: return 3;
        default: return 4;
    }
}

// 10-10-10-2 vertex shader inputs: converted by the MSL (MACKY_V<N>_UDEC3 / _DEC3N).
bool IsPackedFormat(GpuVertexFormat f) { return f == GpuVertexFormat::UDec3 || f == GpuVertexFormat::Dec3N; }

bool IsIntegerFormat(GpuVertexFormat f) {
    return f == GpuVertexFormat::UByte4 || f == GpuVertexFormat::Short2 || f == GpuVertexFormat::Short4;
}

// Whether fixed-function stage `s` (< stage_count) reads its texture, as DXVK decides it
// (D3D9DeviceEx::GetTextureStageArgMask / GetTextureStageStateFlags): an argument the op uses is
// D3DTA_TEXTURE (2, modifiers stripped; D3DTA_CONSTANT 6 is not a texture read), or the op samples it by itself (BLENDTEXTUREALPHA 13,
// BLENDTEXTUREALPHAPM 15, BUMPENVMAP 22, BUMPENVMAPLUMINANCE 23), or the previous stage is
// PREMODULATE (17: ff_fragment multiplies Current by this stage's texture).
bool FfStageReadsTexture(const GpuDrawDesc& d, uint32_t s) {
    auto op_reads = [](uint32_t op, uint32_t arg0, uint32_t arg1, uint32_t arg2) {
        if (op <= 1u) return false; // D3DTOP_DISABLE
        if (op == 13u || op == 15u || op == 22u || op == 23u) return true;
        const uint32_t used = op == 2u || op == 17u  ? 0b010u  // SELECTARG1, PREMODULATE: arg1
                            : op == 3u               ? 0b100u  // SELECTARG2: arg2
                            : op == 24u || op == 25u ? 0b111u  // MULTIPLYADD, LERP: arg0, arg1, arg2
                                                     : 0b110u; // the rest: arg1, arg2
        const uint32_t args[3] = {arg0, arg1, arg2};
        for (uint32_t i = 0; i < 3; ++i) {
            if ((used & (1u << i)) && (args[i] & 0xFu) == 2u) return true;
        }
        return false;
    };
    const GpuTextureStage& st = d.stages[s];
    if (op_reads(st.color_op, st.color_arg0, st.color_arg1, st.color_arg2)) return true;
    if (op_reads(st.alpha_op, st.alpha_arg0, st.alpha_arg1, st.alpha_arg2)) return true;
    return s > 0 && d.stages[s - 1].color_op == 17u;
}

} // namespace

GpuFeedbackLoopStats MetalBackend::FeedbackLoopStats() const {
    return impl_ ? impl_->feedback : GpuFeedbackLoopStats{};
}

// ---- Pipeline descriptor from a key (live Draw and the prepare step build through this one) --

namespace {

MTLRenderPipelineDescriptor* BuildPipelineDescriptor(const PipelineKey& key, id<MTLFunction> vfn, id<MTLFunction> ffn) {
    MTLVertexDescriptor* vd = [[MTLVertexDescriptor alloc] init];
    bool zero_used = false;
    for (uint32_t i = 0; i < key.attr_count; ++i) {
        const uint32_t reg = key.attrs[i] & 0xFFu, fmt = (key.attrs[i] >> 8) & 0xFFu, stream = (key.attrs[i] >> 16) & 0xFFu;
        if (fmt == kKeyZeroFormat) {
            zero_used = true;
            vd.attributes[reg].format = MTLVertexFormatFloat4;
            vd.attributes[reg].offset = 0;
            vd.attributes[reg].bufferIndex = kMslVsZeroStream;
        } else {
            vd.attributes[reg].format = ToMtl(static_cast<GpuVertexFormat>(fmt));
            vd.attributes[reg].offset = key.attr_offsets[i];
            vd.attributes[reg].bufferIndex = stream;
        }
    }
    for (uint32_t s = 0; s < kGpuMaxStreams; ++s) {
        if (!(key.stream_mask & (1u << s))) continue;
        if (key.strides[s] == 0) {
            // D3D9 stride 0: every vertex reads the same element.
            vd.layouts[s].stepFunction = MTLVertexStepFunctionConstant;
            vd.layouts[s].stepRate = 0;
            vd.layouts[s].stride = 16;
        } else if (key.step_rates[s]) {
            // SetStreamSourceFreq(D3DSTREAMSOURCE_INSTANCEDATA | n): one element per n instances.
            vd.layouts[s].stepFunction = MTLVertexStepFunctionPerInstance;
            vd.layouts[s].stepRate = key.step_rates[s];
            vd.layouts[s].stride = key.strides[s];
        } else {
            vd.layouts[s].stepFunction = MTLVertexStepFunctionPerVertex;
            vd.layouts[s].stride = key.strides[s];
        }
    }
    if (zero_used) {
        vd.layouts[kMslVsZeroStream].stepFunction = MTLVertexStepFunctionConstant;
        vd.layouts[kMslVsZeroStream].stepRate = 0;
        vd.layouts[kMslVsZeroStream].stride = 16;
    }
    MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = vfn;
    pd.fragmentFunction = ffn;
    pd.vertexDescriptor = vd;
    // Every offscreen pass carries a Depth32Float_Stencil8 attachment (the target's own or
    // the bound depth-stencil surface), so every pipeline declares both planes.
    pd.depthAttachmentPixelFormat = static_cast<MTLPixelFormat>(key.depth_format);
    pd.stencilAttachmentPixelFormat = static_cast<MTLPixelFormat>(key.depth_format);
    pd.rasterSampleCount = key.sample_count;
    const uint32_t src = key.blend_rgb & 0xFFu, dst = (key.blend_rgb >> 8) & 0xFFu, op = (key.blend_rgb >> 16) & 0xFFu;
    const uint32_t src_a = key.blend_alpha & 0xFFu, dst_a = (key.blend_alpha >> 8) & 0xFFu, op_a = (key.blend_alpha >> 16) & 0xFFu;
    for (uint32_t i = 0; i < kGpuMaxRenderTargets; ++i) {
        if (!key.color_formats[i]) continue;
        MTLRenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[i];
        ca.pixelFormat = static_cast<MTLPixelFormat>(key.color_formats[i]);
        const uint32_t mask = (key.write_mask >> (i * 4u)) & 0xFu;
        ca.writeMask = ToMtlWriteMask(mask);
        // D3D9 has one blend state for every render target (D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING).
        ca.blendingEnabled = (key.blend && mask) ? YES : NO;
        if (key.blend && mask) {
            ca.sourceRGBBlendFactor = ToMtlBlend(src);
            ca.destinationRGBBlendFactor = ToMtlBlend(dst);
            ca.rgbBlendOperation = ToMtlBlendOp(op);
            ca.sourceAlphaBlendFactor = ToMtlBlend(src_a);
            ca.destinationAlphaBlendFactor = ToMtlBlend(dst_a);
            ca.alphaBlendOperation = ToMtlBlendOp(op_a);
        }
    }
    return pd;
}

// Vertex-input integer masks the vertex function variant depends on (as Draw derives them).
void KeyIntMasks(const PipelineKey& key, uint32_t* uint_mask, uint32_t* sint_mask) {
    *uint_mask = *sint_mask = 0;
    if (!key.vertex_shader) return;
    for (uint32_t i = 0; i < key.attr_count; ++i) {
        const uint32_t reg = key.attrs[i] & 0xFFu, fmt = (key.attrs[i] >> 8) & 0xFFu;
        if (fmt == kKeyZeroFormat || reg >= 16) continue;
        if (fmt == static_cast<uint32_t>(GpuVertexFormat::UByte4)) *uint_mask |= 1u << reg;
        else if (IsIntegerFormat(static_cast<GpuVertexFormat>(fmt))) *sint_mask |= 1u << reg;
    }
}

// Runs fn(0..count) on `workers` threads at user-initiated QoS while the calling thread reports
// progress (it is the only thread that touches the UI callback).
void RunParallel(size_t count, uint32_t workers, const std::function<void(size_t)>& fn, const std::function<void()>& poll) {
    if (count == 0) return;
    dispatch_queue_t outer = dispatch_queue_create_with_target(
        "macky.pso.prepare", DISPATCH_QUEUE_SERIAL, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
    dispatch_group_t group = dispatch_group_create();
    auto next = std::make_shared<std::atomic<size_t>>(0);
    dispatch_group_async(group, outer, ^{
        dispatch_apply(workers, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t) {
            for (size_t i; (i = next->fetch_add(1)) < count;) {
                @autoreleasepool { fn(i); }
            }
        });
    });
    while (dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 40 * NSEC_PER_MSEC)) != 0) poll();
    poll();
}

} // namespace

// Metal's serializer leaves a build folder per flush in <tmp>/com.apple.gpuarchiver that it never
// deletes (MacNativeGames reached 65,536 folders and 25 GB in a night). Removed at start, only
// those older than ten minutes and only while no other instance of this cache is alive: every
// instance holds a shared flock on <root>/.pso.lock, cleaning needs the exclusive one.
void MetalBackend::Impl::CleanGpuArchiverFolders() {
    const std::string root = CacheRoot();
    if (root.empty() || lock_fd >= 0) return;
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    lock_fd = ::open((root + "/.pso.lock").c_str(), O_RDWR | O_CREAT, 0644);
    if (lock_fd < 0) return;
    if (::flock(lock_fd, LOCK_EX | LOCK_NB) != 0) { ::flock(lock_fd, LOCK_SH); return; }
    const std::filesystem::path dir = std::filesystem::path(NSTemporaryDirectory().UTF8String) / "com.apple.gpuarchiver";
    uint32_t removed = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (e.path().filename().string().rfind("gpuarchiver-", 0) != 0) continue;
        std::error_code te;
        const auto age = std::filesystem::file_time_type::clock::now() - std::filesystem::last_write_time(e.path(), te);
        if (te || age < std::chrono::minutes(10)) continue;
        std::filesystem::remove_all(e.path(), te);
        if (!te) ++removed;
    }
    if (removed) std::fprintf(stderr, "[macky-core] pipeline archive: removed %u stale Metal serializer folders\n", removed);
    ::flock(lock_fd, LOCK_SH);
}

// Every pipeline the lists name, built before the first frame (NX2Apple "prepare step"):
// 1. shaders: each key names the hash of the ORIGINAL bytecode; its MSL comes from bytecode_msl/,
//    else the bytecode saved in bytecode/ is translated again (translator changed); a shader
//    with neither (the game has not loaded it yet) skips its keys without error. Function
//    variants compile in parallel;
// 2. every pipeline's identity (key + MSL bytes) names the one archive file holding it: those
//    files open in parallel and the pipeline is built from THAT file only (FailOnBinaryArchiveMiss),
//    a pipeline no index holds asks no archive and compiles cold, in parallel;
// 3. cold pipelines are written as new files of kPerFile pipelines, and small or oversized files
//    are compacted the same way, recompiling from the original functions; files are serialized
//    one by one after every compile has finished (serializing while another thread compiles
//    crashes Metal);
// 4. shaders and pipelines go into the maps Draw reads, so the first frame finds them built.
void MetalBackend::Impl::Prepare() {
    const std::string root = CacheRoot();
    if (root.empty() || !device || !library || prepared_root == root) return;
    prepared_root = root;
    const char* off = std::getenv("MACKY_PSO_PREPARE");
    if (off && std::strcmp(off, "0") == 0) return;
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    const auto since = [&t0]() { return std::chrono::duration<double>(Clock::now() - t0).count(); };
    cache_stats.prepare_lines = cache_stats.prepare_archive_hits = cache_stats.prepare_cold_compiles = 0;
    cache_stats.prepare_skipped = cache_stats.prepare_shaders = cache_stats.prepare_files_written = 0;
    cache_stats.prepare_unarchivable = cache_stats.prepare_retranslated = cache_stats.prepare_files_compacted = 0;
    cache_stats.prepare_negative = cache_stats.prepare_files_pruned = 0;

    CleanGpuArchiverFolders();
    LoadArchiveIndex();
    prep::CompileGuard* guard = Guard(); // recovers the markers a crashed run left
    PsoList& list = List();
    const std::vector<PipelineKey> keys = list.Keys();
    cache_stats.prepare_lines = static_cast<uint32_t>(keys.size());
    if (keys.empty()) return;

    uint32_t workers = std::max(1u, static_cast<uint32_t>(std::thread::hardware_concurrency()));
    if (const char* w = std::getenv("MACKY_PSO_PREPARE_THREADS"); w && std::atoi(w) > 0) workers = static_cast<uint32_t>(std::atoi(w));
    cache_stats.prepare_workers = workers;

    // ---- progress policy (calling thread only)
    std::atomic<uint32_t> done{0}, total{0};
    bool shown = false;
    auto last_log = t0;
    const auto poll = [&]() {
        const double el = since();
        const uint32_t d = done.load(), t = total.load();
        if (!shown) {
            if (el < 0.5 || d == 0 || d >= t) return;
            if (el * (t - d) / d < 0.3) return; // nearly there: no screen that flashes up and goes
            shown = true;
        }
        if (prepare_progress) {
            prepare_progress(d, t);
        } else if (Clock::now() - last_log > std::chrono::seconds(1)) {
            last_log = Clock::now();
            std::fprintf(stderr, "[macky-core] pipeline prepare: %u/%u\n", d, t);
        }
    };

    // ---- 1. shaders
    struct PShader { uint64_t handle; GpuShaderEntry entry; bool ok = false, retranslated = false; };
    std::vector<PShader> pshaders;
    std::unordered_map<uint64_t, size_t> shader_index;
    const auto want_shader = [&](uint64_t h) {
        if (!h || shader_index.count(h)) return;
        shader_index[h] = pshaders.size();
        pshaders.push_back({h, GpuShaderEntry{}, false, false});
    };
    for (const PipelineKey& k : keys) { want_shader(k.vertex_shader); want_shader(k.pixel_shader); }
    struct Variant { size_t shader; uint32_t u, s, f, ud, d3; id<MTLFunction> fn = nil; };
    std::vector<Variant> variants;
    std::unordered_map<uint64_t, std::vector<std::pair<VariantId, size_t>>> variant_index; // handle -> (variant, index)
    for (const PipelineKey& k : keys) {
        uint32_t u = 0, s = 0;
        KeyIntMasks(k, &u, &s);
        const auto add = [&](uint64_t h, uint32_t uu, uint32_t ss, uint32_t ff, uint32_t ud, uint32_t d3) {
            const VariantId vk = MakeVariant(uu, ss, ff, ud, d3);
            for (auto& e : variant_index[h]) if (e.first == vk) return;
            variant_index[h].push_back({vk, variants.size()});
            variants.push_back({shader_index[h], uu, ss, ff, ud, d3});
        };
        if (k.vertex_shader) add(k.vertex_shader, u, s, 0, k.dec_masks & 0xFFFFu, k.dec_masks >> 16);
        if (k.pixel_shader) add(k.pixel_shader, 0, 0, k.float_rt_mask & 0xFu, 0, 0);
    }
    total = static_cast<uint32_t>(pshaders.size() + variants.size() + keys.size());
    RunParallel(pshaders.size(), workers, [&](size_t i) {
        PShader& ps = pshaders[i];
        std::string data;
        // The cached MSL (any token count: the handle is the content hash of the bytecode)...
        if (shader_cache::ReadFile(MslPath(ps.handle), &data) && shader_cache::Deserialize(data, ps.handle, 0, &ps.entry.info)) {
            ps.ok = true;
        } else if (shader_cache::ReadFile(BytecodePath(ps.handle), &data) && data.size() >= 8 && data.size() % 4 == 0) {
            // ... or the bytecode seen while playing, translated again.
            std::vector<uint32_t> tokens(data.size() / 4);
            std::memcpy(tokens.data(), data.data(), data.size());
            uint64_t h = D3D9ShaderTranslator::HashBytecode(tokens.data(), tokens.size());
            if (h == 0) h = 1;
            if (h == ps.handle) {
                ps.entry.info = D3D9ShaderTranslator().TranslateBytecode(tokens.data(), tokens.size(), "macky_main");
                if (ps.entry.info.success) {
                    ps.ok = ps.retranslated = true;
                    const size_t len = shader_cache::BytecodeLength(tokens.data(), tokens.size());
                    std::error_code mec;
                    std::filesystem::create_directories(std::filesystem::path(MslPath(ps.handle)).parent_path(), mec);
                    shader_cache::WriteAtomic(MslPath(ps.handle), shader_cache::Serialize(ps.entry.info, len));
                }
            }
        }
        if (ps.ok) ps.entry.msl_hash = MslHash(ps.entry);
        ++done;
    }, poll);
    RunParallel(variants.size(), workers, [&](size_t i) {
        Variant& v = variants[i];
        const PShader& ps = pshaders[v.shader];
        if (ps.ok) v.fn = CompileVariant(device, ps.entry.info.msl_source, v.u, v.s, v.f, v.ud, v.d3, nullptr);
        ++done;
    }, poll);
    cache_stats.msl_compiles += static_cast<uint32_t>(variants.size());
    // A shader whose variant did not compile is dropped (CreateShader will decide when drawn).
    for (const Variant& v : variants) if (!v.fn) pshaders[v.shader].ok = false;
    for (PShader& ps : pshaders) {
        if (ps.ok) ++cache_stats.prepare_shaders;
        if (ps.ok && ps.retranslated) ++cache_stats.prepare_retranslated;
    }
    const auto fn_for = [&](uint64_t h, uint32_t u, uint32_t s, uint32_t f, uint32_t ud, uint32_t d3) -> id<MTLFunction> {
        const PShader& ps = pshaders[shader_index[h]];
        if (!ps.ok) return nil;
        const VariantId vk = MakeVariant(u, s, f, ud, d3);
        for (auto& e : variant_index[h]) if (e.first == vk) return variants[e.second].fn;
        return nil;
    };

    // ---- 2. functions, identities, archive files, pipelines
    struct PPipe {
        id<MTLFunction> v = nil, f = nil;
        id<MTLRenderPipelineState> state = nil;
        uint64_t identity = 0;
        long file = -1; // archive file holding it (-1: none)
        bool skip = false, hit = false, archivable = false, negative = false;
    };
    std::vector<PPipe> pipes(keys.size());
    for (size_t i = 0; i < keys.size(); ++i) {
        const PipelineKey& k = keys[i];
        uint32_t u = 0, s = 0;
        KeyIntMasks(k, &u, &s);
        if (k.vertex_shader) {
            pipes[i].v = fn_for(k.vertex_shader, u, s, 0, k.dec_masks & 0xFFFFu, k.dec_masks >> 16);
        } else if (!(k.ff_bits & kPsoKeyProgrammable)) {
            const uint32_t bits = k.ff_bits;
            auto fit = ff_vertex_fns.find(bits);
            if (fit != ff_vertex_fns.end()) {
                pipes[i].v = fit->second;
            } else {
                MTLFunctionConstantValues* cv = [[MTLFunctionConstantValues alloc] init];
                for (uint32_t c = 0; c < kFfConstCount; ++c) {
                    bool b = (bits >> c) & 1u;
                    [cv setConstantValue:&b type:MTLDataTypeBool atIndex:c];
                }
                NSError* error = nil;
                pipes[i].v = [library newFunctionWithName:@"ff_vertex" constantValues:cv error:&error];
                if (pipes[i].v) ff_vertex_fns[bits] = pipes[i].v;
            }
        }
        pipes[i].f = k.pixel_shader ? fn_for(k.pixel_shader, 0, 0, k.float_rt_mask & 0xFu, 0, 0)
                                    : (k.flat_shade ? ff_fragment_flat_fn : ff_fragment_fn);
        // Formats the descriptor cannot express (a list written by another build) are skipped.
        bool bad = !pipes[i].v || !pipes[i].f;
        for (uint32_t a = 0; a < k.attr_count && !bad; ++a) {
            const uint32_t fmt = (k.attrs[a] >> 8) & 0xFFu;
            if (fmt != kKeyZeroFormat && ToMtl(static_cast<GpuVertexFormat>(fmt)) == MTLVertexFormatInvalid) bad = true;
            if ((k.attrs[a] & 0xFFu) >= 31u) bad = true;
        }
        pipes[i].skip = bad;
        if (!bad) {
            const uint64_t vm = k.vertex_shader ? pshaders[shader_index[k.vertex_shader]].entry.msl_hash : 0;
            const uint64_t fm = k.pixel_shader ? pshaders[shader_index[k.pixel_shader]].entry.msl_hash : 0;
            pipes[i].identity = Identity(k, vm, fm);
            auto it = arch_of.find(pipes[i].identity);
            if (it != arch_of.end()) pipes[i].file = static_cast<long>(it->second);
            // Took the process down (or ran past the cap) before on this macOS build: left to the draw
            // path, which refuses it too and lets the reference rasterizer draw it.
            if (guard && guard->ShouldSkip(GuardKey(pipes[i].identity), nullptr)) {
                pipes[i].skip = pipes[i].negative = true;
                ++cache_stats.prepare_negative;
            }
        }
    }
    {   // open, in parallel, only the files that hold something the list asks for
        std::vector<size_t> to_open;
        std::unordered_set<size_t> seen;
        for (const PPipe& p : pipes) if (p.file >= 0 && seen.insert(static_cast<size_t>(p.file)).second) to_open.push_back(static_cast<size_t>(p.file));
        total += static_cast<uint32_t>(to_open.size());
        RunParallel(to_open.size(), workers, [&](size_t i) { OpenArchive(to_open[i]); ++done; }, poll);
        for (size_t i : to_open) if (!arch_files[i].ar) KillArchive(i); // Metal rejected it: gone with its index
        for (PPipe& p : pipes) if (p.file >= 0 && arch_files[static_cast<size_t>(p.file)].dead) p.file = -1;
    }
    RunParallel(keys.size(), workers, [&](size_t i) {
        PPipe& p = pipes[i];
        if (!p.skip) {
            MTLRenderPipelineDescriptor* pd = BuildPipelineDescriptor(keys[i], p.v, p.f);
            p.archivable = Archivable(pd);
            // A marker on disk while Metal works: if this compile kills the process, the next start
            // skips it instead of crashing again (prep::CompileGuard).
            prep::CompileGuard::Scope scope = guard ? guard->Begin(GuardKey(p.identity), GuardStages(keys[i])) : prep::CompileGuard::Scope();
            if (p.file >= 0) {
                pd.binaryArchives = @[arch_files[static_cast<size_t>(p.file)].ar]; // only the file that holds it
                p.state = [device newRenderPipelineStateWithDescriptor:pd options:MTLPipelineOptionFailOnBinaryArchiveMiss reflection:nil error:nil];
                p.hit = p.state != nil;
            }
            if (!p.state) {
                pd.binaryArchives = nil;
                NSError* error = nil;
                p.state = [device newRenderPipelineStateWithDescriptor:pd error:&error]; // cold compile
                if (!p.state) {
                    p.skip = true;
                    RecordPipelineRefusal(guard, p.identity, error ? error.localizedDescription.UTF8String : "unknown");
                }
            }
        }
        ++done;
    }, poll);
    uint32_t hits = 0, cold = 0, skipped = 0, unarchivable = 0;
    for (const PPipe& p : pipes) {
        if (p.skip) ++skipped;
        else if (p.hit) ++hits;
        else { ++cold; if (!p.archivable) ++unarchivable; }
    }
    cache_stats.prepare_archive_hits = hits;
    cache_stats.prepare_cold_compiles = cold;
    cache_stats.prepare_skipped = skipped;
    cache_stats.prepare_unarchivable = unarchivable;

    // ---- 3. new files for what no file holds; compaction of small / oversized files
    std::vector<size_t> repack_files;
    {
        std::vector<size_t> small;
        for (size_t i = 0; i < arch_files.size(); ++i) {
            const ArchFile& af = arch_files[i];
            if (af.dead) continue;
            if (af.ids.size() > kOversize) repack_files.push_back(i);
            else if (af.ids.size() < kPerFile) small.push_back(i);
        }
        if (small.size() > kMaxSmallFiles) repack_files.insert(repack_files.end(), small.begin(), small.end());
    }
    std::unordered_set<size_t> repack_set(repack_files.begin(), repack_files.end());
    std::vector<size_t> to_write; // key indices, in list order
    for (size_t i = 0; i < keys.size(); ++i) {
        const PPipe& p = pipes[i];
        if (p.skip || !p.archivable) continue;
        if (!p.hit || repack_set.count(static_cast<size_t>(p.file))) to_write.push_back(i);
    }
    bool wrote_all = true;
    if (!to_write.empty()) {
        struct Group { std::vector<size_t> idx; std::vector<uint64_t> ids; id<MTLBinaryArchive> ar = nil; };
        std::vector<Group> groups;
        for (size_t n = 0; n < to_write.size(); n += kPerFile) {
            Group g;
            g.idx.assign(to_write.begin() + n, to_write.begin() + std::min(to_write.size(), n + kPerFile));
            groups.push_back(std::move(g));
        }
        total += static_cast<uint32_t>(groups.size());
        RunParallel(groups.size(), workers, [&](size_t gi) {
            Group& g = groups[gi];
            MTLBinaryArchiveDescriptor* ad = [[MTLBinaryArchiveDescriptor alloc] init];
            NSError* error = nil;
            g.ar = [device newBinaryArchiveWithDescriptor:ad error:&error];
            for (size_t i : g.idx) {
                if (!g.ar) break;
                MTLRenderPipelineDescriptor* pd = BuildPipelineDescriptor(keys[i], pipes[i].v, pipes[i].f); // original functions
                NSError* add_error = nil;
                if ([g.ar addRenderPipelineFunctionsWithDescriptor:pd error:&add_error]) g.ids.push_back(pipes[i].identity);
            }
            ++done;
        }, poll);
        // Every compile has returned: serialize one file at a time.
        for (Group& g : groups) {
            if (g.ids.empty()) continue;
            if (WriteArchiveFile(g.ar, g.ids)) ++cache_stats.prepare_files_written;
            else wrote_all = false;
        }
    }
    if (wrote_all) { // their pipelines now live in the new files
        for (size_t i : repack_files) { KillArchive(i); ++cache_stats.prepare_files_compacted; }
    }
    {   // files that served this list are in use; the rest age out (PruneArchives)
        std::unordered_set<size_t> referenced;
        for (const PPipe& p : pipes) {
            if (p.file < 0) continue;
            referenced.insert(static_cast<size_t>(p.file));
            if (p.hit) TouchArchive(static_cast<size_t>(p.file));
        }
        cache_stats.prepare_files_pruned = PruneArchives(referenced);
    }

    // ---- 4. into the caches Draw uses
    for (PShader& ps : pshaders) {
        if (!ps.ok || shaders.count(ps.handle)) continue;
        for (const auto& e : variant_index[ps.handle]) ps.entry.fns[e.first] = variants[e.second].fn;
        shaders.emplace(ps.handle, std::move(ps.entry));
    }
    for (size_t i = 0; i < keys.size(); ++i) {
        if (!pipes[i].skip && pipes[i].state) pipelines[keys[i]] = pipes[i].state;
    }
    cache_stats.prepare_seconds = since();
    done = total.load();
    if (shown && prepare_progress) prepare_progress(total.load(), total.load());
    std::fprintf(stderr,
                 "[macky-core] pipeline prepare: %zu lines (%u shaders, %u re-translated; %u pipelines: %u from archives, "
                 "%u compiled cold (%u not archivable), %u skipped, %u refused by the crash memory) in %.3f s on %u workers; "
                 "archive files: %u written, %u compacted, %u pruned\n",
                 keys.size(), cache_stats.prepare_shaders, cache_stats.prepare_retranslated, hits + cold, hits, cold, unarchivable,
                 skipped, cache_stats.prepare_negative, cache_stats.prepare_seconds, workers, cache_stats.prepare_files_written,
                 cache_stats.prepare_files_compacted, cache_stats.prepare_files_pruned);
}

bool MetalBackend::Draw(const GpuDrawDesc& d) {
    if (!impl_ || !impl_->device || !impl_->ff_fragment_fn) return false;
    auto tit = impl_->targets.find(d.target);
    if (tit == impl_->targets.end()) return false;
    if (d.count == 0) return true;
    // D3DRS_MULTISAMPLEMASK enabling none of the target's samples: D3D9 writes nothing.
    if (tit->second.samples > 1 && (d.sample_mask & ((1u << tit->second.samples) - 1u)) == 0) return true;
    Impl& m = *impl_;

    // ---- Programmable stages (handles from CreateShader; a failed shader never gets one)
    GpuShaderEntry* vsh = nullptr;
    GpuShaderEntry* psh = nullptr;
    if (d.vertex_shader) {
        auto it = m.shaders.find(d.vertex_shader);
        if (it == m.shaders.end() || it->second.failed || it->second.info.stage != ShaderStage::Vertex) return false;
        vsh = &it->second;
    }
    if (d.pixel_shader) {
        auto it = m.shaders.find(d.pixel_shader);
        if (it == m.shaders.end() || it->second.failed || it->second.info.stage != ShaderStage::Pixel) return false;
        psh = &it->second;
        // The fixed-function vertex stage writes tex0..tex7.
        if (!vsh && (psh->info.texcoord_mask & ~0xFFu)) return false;
    }
    if (vsh && d.pretransformed) return false; // POSITIONT skips the vertex shader: the caller drops it
    // Fixed-function lighting: untransformed vertices through the fixed-function vertex stage only.
    const bool lit = !vsh && !d.pretransformed && d.lighting_enabled;
    // Vertex blending (D3DRS_VERTEXBLEND 1..3 weights) and texgen / texture transforms: the
    // fixed-function vertex stage only (texgen needs camera space: not for POSITIONT).
    // Indexed blending (D3DRS_INDEXEDVERTEXBLENDENABLE) also covers D3DVBF_0WEIGHTS: one matrix by index.
    const bool iblend = !vsh && !d.pretransformed && d.indexed_blend && d.vertex_blend <= 3u;
    const bool vblend = !vsh && !d.pretransformed && ((d.vertex_blend >= 1u && d.vertex_blend <= 3u) || iblend);
    const bool tween = !vsh && !d.pretransformed && d.tweening;
    bool texgen = false;
    if (!vsh) {
        for (const GpuTexCoordGen& tc : d.texcoords) {
            if ((tc.gen != 0u && tc.gen <= 4u && !d.pretransformed) || (tc.transform & 0x1FFu) != 0u) texgen = true;
        }
    }

    const GpuVertexAttribute& pos = d.attrs[kGpuAttrPosition];
    if (!vsh && pos.format == GpuVertexFormat::Invalid) return false;

    // ---- Colour targets: RT0 plus the bound MRT slots (same size as RT0).
    uint64_t rt_handles[kGpuMaxRenderTargets] = {d.target, 0, 0, 0};
    const GpuRenderTarget* rts[kGpuMaxRenderTargets] = {&tit->second, nullptr, nullptr, nullptr};
    for (uint32_t i = 1; i < kGpuMaxRenderTargets; ++i) {
        const uint64_t h = d.extra_targets[i - 1];
        if (!h) continue;
        auto it = m.targets.find(h);
        if (it == m.targets.end() || it->second.width != tit->second.width || it->second.height != tit->second.height) return false;
        if (h == d.target || it->second.samples != tit->second.samples) return false; // D3D9: same multisample type
        rt_handles[i] = h;
        rts[i] = &it->second;
    }
    auto bound = [&rt_handles](uint64_t tex) {
        if (!tex) return false;
        for (uint64_t h : rt_handles) if (h == tex) return true;
        return false;
    };
    // Feedback loop: a colour target also bound as a texture. Only what the draw really reads
    // counts (DXVK UpdateActiveHazardsRT): fixed-function stages per FfStageReadsTexture, pixel
    // shader samplers in sampler_mask (the translator's dcl'd samplers). A target is one level, so
    // it is always mip 0 (a surface of another level is another handle: no loop, as in DXVK).
    // Read: sampled from a copy taken just before the draw (Impl::SnapshotTarget). Bound but not
    // read: bound as white instead. Never dropped in silence.
    const uint32_t stage_count = psh ? 0u : std::min<uint32_t>(d.stage_count, kGpuMaxStages);
    const uint32_t sampler_mask = psh ? psh->info.sampler_mask : 0u;
    uint32_t fb_read = 0;   // stages (fixed function) / samplers (pixel shader) that read a target
    uint32_t fb_unread = 0; // fixed-function stages bound to a target they do not read
    for (uint32_t s = 0; s < stage_count; ++s) {
        if (!bound(d.stages[s].texture)) continue;
        if (FfStageReadsTexture(d, s)) fb_read |= 1u << s;
        else fb_unread |= 1u << s;
    }
    for (uint32_t s = 0; s < kGpuMaxSamplers; ++s) {
        const uint32_t bit = 1u << s;
        // A cube / volume sampler reads white from a (2D) target: no loop.
        if (!(sampler_mask & bit) || ((psh->info.sampler_cube_mask | psh->info.sampler_volume_mask) & bit)) continue;
        if (bound(d.samplers[s].texture)) fb_read |= bit;
    }

    @autoreleasepool {
        const uint32_t tw = tit->second.width, th = tit->second.height;

        // ---- Pipeline key: vertex layout + function constants (validated before any encoding).
        // Only plain integers go into it; the MTLVertexDescriptor is built from the key on a miss.
        bool stream_used[kGpuMaxStreams]{};
        bool zero_used = false;
        uint32_t uint_mask = 0, sint_mask = 0, udec_mask = 0, dec3n_mask = 0;
        uint32_t bits = 0;
        PipelineKey key;
        key.vertex_shader = d.vertex_shader;
        key.pixel_shader = d.pixel_shader;
        if (vsh) {
            // Programmable: input vN reads the element with the usage / index its dcl names
            // (D3D9 semantics matching); inputs no element provides read 0.
            key.ff_bits = 0x80000000u;
            if (vsh->info.inputs.size() > kKeyMaxAttrs) return false;
            for (const ShaderInputDecl& in : vsh->info.inputs) {
                const GpuVertexElement* el = nullptr;
                for (uint32_t e = 0; e < std::min(d.element_count, kGpuMaxElements); ++e) {
                    if (d.elements[e].usage == in.usage && d.elements[e].usage_index == in.usage_index) { el = &d.elements[e]; break; }
                }
                if (in.reg >= 31u) return false;
                uint32_t& entry = key.attrs[key.attr_count];
                uint32_t& entry_off = key.attr_offsets[key.attr_count];
                ++key.attr_count;
                if (!el) {
                    zero_used = true;
                    entry = in.reg | (kKeyZeroFormat << 8);
                    continue;
                }
                if (ToMtl(el->format) == MTLVertexFormatInvalid || el->stream >= kGpuMaxStreams || (el->offset & 3u)) return false;
                const GpuVertexStream& st = d.streams[el->stream];
                if ((!st.buffer && !st.data) || (st.stride & 3u)) return false;
                stream_used[el->stream] = true;
                if (el->format == GpuVertexFormat::UByte4) uint_mask |= 1u << in.reg;
                else if (IsIntegerFormat(el->format)) sint_mask |= 1u << in.reg;
                else if (el->format == GpuVertexFormat::UDec3) udec_mask |= 1u << in.reg;
                else if (el->format == GpuVertexFormat::Dec3N) dec3n_mask |= 1u << in.reg;
                entry = in.reg | (static_cast<uint32_t>(el->format) << 8) | (el->stream << 16);
                entry_off = el->offset;
            }
        } else {
            bits = d.pretransformed ? 1u : 0u;
            for (uint32_t slot = 1; slot < kGpuAttrCount; ++slot) {
                if (d.attrs[slot].format != GpuVertexFormat::Invalid) bits |= 1u << slot;
            }
            if (d.primitive == GpuPrimitive::Points) bits |= 1u << kFfConstPoints;
            if (lit) bits |= 1u << kFfConstLighting;
            if (texgen) bits |= 1u << kFfConstTexGen;
            if (vblend) bits |= 1u << kFfConstVertexBlend;
            if (iblend) bits |= 1u << kFfConstIndexedBlend;
            if (tween) bits |= 1u << kFfConstTween;
            key.ff_bits = bits;
            for (uint32_t slot = 0; slot < kGpuAttrCount; ++slot) {
                const GpuVertexAttribute& a = d.attrs[slot];
                if (a.format == GpuVertexFormat::Invalid) continue;
                // ff_vertex reads float attributes only.
                // (BLENDINDICES also takes UBYTE4 / SHORT: Metal converts them to the float4 input.)
                if (ToMtl(a.format) == MTLVertexFormatInvalid || (IsIntegerFormat(a.format) && slot != kGpuAttrBlendIndices) || IsPackedFormat(a.format) ||
                    a.stream >= kGpuMaxStreams || (a.offset & 3u)) return false;
                const GpuVertexStream& st = d.streams[a.stream];
                if (!st.buffer && !st.data) return false;
                if (st.stride & 3u) return false;
                stream_used[a.stream] = true;
                key.attrs[key.attr_count] = slot | (static_cast<uint32_t>(a.format) << 8) | (a.stream << 16);
                key.attr_offsets[key.attr_count] = a.offset;
                ++key.attr_count;
            }
        }
        for (uint32_t s = 0; s < kGpuMaxStreams; ++s) {
            if (!stream_used[s]) continue;
            key.stream_mask |= 1u << s;
            key.strides[s] = d.streams[s].stride;
            key.step_rates[s] = d.streams[s].stride ? d.streams[s].instance_step_rate : 0u;
        }

        uint32_t src = d.src_blend, dst = d.dst_blend, src_a = d.src_blend_alpha, dst_a = d.dst_blend_alpha;
        ResolveBothBlend(src, dst);
        ResolveBothBlend(src_a, dst_a);
        if (!d.separate_alpha) { src_a = src; dst_a = dst; }
        const uint32_t op_a = d.separate_alpha ? d.blend_op_alpha : d.blend_op;
        if (d.blend) {
            key.blend = 1u;
            key.blend_rgb = src | (dst << 8) | (d.blend_op << 16);
            key.blend_alpha = src_a | (dst_a << 8) | (op_a << 16);
        }
        // Colour attachments: each bound target's format. RT1..3 are written only by a pixel
        // shader that writes oC1..oC3 (the fixed-function stage and unwritten outputs leave them
        // untouched: write mask 0). float_rt_mask: outputs the shader writes unclamped.
        const uint32_t color_out = psh ? psh->info.color_out_mask : 1u;
        uint32_t float_rt_mask = 0;
        key.write_mask = d.write_mask & 0xFu;
        for (uint32_t i = 0; i < kGpuMaxRenderTargets; ++i) {
            if (!rts[i]) continue;
            key.color_formats[i] = static_cast<uint32_t>(rts[i]->color.pixelFormat);
            if (i > 0 && (color_out & (1u << i))) key.write_mask |= (d.extra_write_masks[i - 1] & 0xFu) << (i * 4u);
            if (IsFloatTargetFormat(rts[i]->format) && (color_out & (1u << i))) float_rt_mask |= 1u << i;
        }
        key.depth_format = static_cast<uint32_t>(MTLPixelFormatDepth32Float_Stencil8);
        key.sample_count = rts[0]->samples;
        key.flat_shade = (!psh && d.flat_shade && m.ff_fragment_flat_fn) ? 1u : 0u; // FF fragment with D3DSHADE_FLAT
        key.float_rt_mask = psh ? float_rt_mask : 0u;
        key.dec_masks = (udec_mask & 0xFFFFu) | ((dec3n_mask & 0xFFFFu) << 16);

        NormalizePipelineKey(&key); // what no pipeline reads is zero: the same key for the same pipeline
        // ---- Pipeline (cached by PipelineKey)
        id<MTLRenderPipelineState> pipeline = nil;
        auto pit = m.pipelines.end();
        if (m.last_pipeline && key == m.last_pipeline_key) {
            pipeline = m.last_pipeline; // same pipeline as the previous draw: no hash, no lookup
            ++m.cache_stats.pso_hits;
        } else if ((pit = m.pipelines.find(key)) != m.pipelines.end()) {
            pipeline = pit->second;
            m.last_pipeline_key = key;
            m.last_pipeline = pipeline;
            ++m.cache_stats.pso_hits;
        } else if (m.pso_async && !m.pending_psos.empty() && m.pending_psos.count(key)) {
            // Compiling off the render thread (MACKY_PSO_ASYNC=1): ready, or this draw is put off.
            id<MTLRenderPipelineState> ready = nil;
            const auto r = m.PollPending(m.pending_psos.find(key), &ready);
            if (r == Impl::AsyncResult::PutOff) return true; // skipped this frame, drawn once ready
            if (r == Impl::AsyncResult::Failed) return false;
            pipeline = ready;
            m.RecordPipeline(key);
            m.pipelines[key] = pipeline;
            m.last_pipeline_key = key;
            m.last_pipeline = pipeline;
        } else {
            if (m.failed_pipelines.count(key)) return false;
            ++m.cache_stats.pso_misses;
            id<MTLFunction> vfn = nil;
            if (vsh) {
                vfn = m.ShaderFunction(d.vertex_shader, *vsh, uint_mask, sint_mask, 0, udec_mask, dec3n_mask);
                if (!vfn) { m.failed_pipelines.insert(key); return false; }
            } else {
                auto fit = m.ff_vertex_fns.find(bits);
                if (fit != m.ff_vertex_fns.end()) {
                    vfn = fit->second;
                } else {
                    MTLFunctionConstantValues* cv = [[MTLFunctionConstantValues alloc] init];
                    for (uint32_t i = 0; i < kFfConstCount; ++i) {
                        bool v = (bits >> i) & 1u;
                        [cv setConstantValue:&v type:MTLDataTypeBool atIndex:i];
                    }
                    NSError* error = nil;
                    vfn = [m.library newFunctionWithName:@"ff_vertex" constantValues:cv error:&error];
                    if (!vfn) {
                        std::cerr << "[macky-core] ff_vertex specialization failed: "
                                  << (error ? error.localizedDescription.UTF8String : "unknown") << "\n";
                        return false;
                    }
                    m.ff_vertex_fns[bits] = vfn;
                }
            }
            id<MTLFunction> ffn = psh ? m.ShaderFunction(d.pixel_shader, *psh, 0, 0, float_rt_mask)
                                      : (key.flat_shade ? m.ff_fragment_flat_fn : m.ff_fragment_fn);
            if (!ffn) { m.failed_pipelines.insert(key); return false; }
            MTLRenderPipelineDescriptor* pd = BuildPipelineDescriptor(key, vfn, ffn);
            NSError* error = nil;
            const bool cached = !m.ArchiveDir().empty();
            uint64_t identity = 0;
            prep::CompileGuard::Scope guard_scope;
            if (cached) {
                // The archive file whose index holds this pipeline, and only that one (Metal asks
                // every archive attached to a descriptor); a pipeline no index holds asks none.
                m.LoadArchiveIndex();
                identity = m.Identity(key, vsh ? m.MslHash(*vsh) : 0, psh ? m.MslHash(*psh) : 0);
                // Crash memory: a pipeline that took the process down on this macOS build (or ran
                // past the cap) is refused; the reference rasterizer draws it.
                if (prep::CompileGuard* g = m.Guard()) {
                    std::string why;
                    if (g->ShouldSkip(Impl::GuardKey(identity), &why)) {
                        std::cerr << "[macky-core] D3D9 pipeline " << Impl::GuardKey(identity) << " refused: " << why << "\n";
                        ++m.cache_stats.pso_negative_skips;
                        m.failed_pipelines.insert(key);
                        return false;
                    }
                    guard_scope = g->Begin(Impl::GuardKey(identity), Impl::GuardStages(key));
                }
                auto ai = m.arch_of.find(identity);
                if (ai != m.arch_of.end()) {
                    const size_t file = ai->second;
                    if (id<MTLBinaryArchive> ar = m.OpenArchive(file)) {
                        pd.binaryArchives = @[ar];
                        devconsole::ScopedTimer t(devconsole::Timer::kPipelineCompileSync);  // archive probe on the draw thread
                        pipeline = [m.device newRenderPipelineStateWithDescriptor:pd
                                                                          options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                                       reflection:nil
                                                                            error:nil];
                        if (pipeline) {
                            ++m.cache_stats.pipeline_hits;
                            m.TouchArchive(file);
                        }
                    } else {
                        m.KillArchive(file);
                    }
                }
            }
            if (!pipeline && m.pso_async) {
                pd.binaryArchives = nil;
                guard_scope.Release(); // the async compile carries its own marker
                id<MTLRenderPipelineState> ready = nil;
                const auto r = m.PollPending(m.StartAsync(key, pd, identity, cached), &ready);
                if (r == Impl::AsyncResult::PutOff) return true;
                if (r == Impl::AsyncResult::Failed) return false;
                pipeline = ready;
            } else if (!pipeline) {
                pd.binaryArchives = nil;
                {
                    devconsole::ScopedTimer t(devconsole::Timer::kPipelineCompileSync);  // cold compile on the draw thread
                    pipeline = [m.device newRenderPipelineStateWithDescriptor:pd error:&error];
                }
                if (pipeline && cached) {
                    ++m.cache_stats.pipeline_misses;
                    if (id<MTLBinaryArchive> writer = m.Archive()) m.AddToArchive(writer, pd, identity);
                }
            }
            guard_scope.Release();
            if (!pipeline) {
                std::cerr << "[macky-core] D3D9 " << (vsh || psh ? "shader" : "FF") << " pipeline failed: "
                          << (error ? error.localizedDescription.UTF8String : "unknown") << "\n";
                if (cached) Impl::RecordPipelineRefusal(m.Guard(), identity, error ? error.localizedDescription.UTF8String : "unknown");
                if (vsh || psh) m.failed_pipelines.insert(key); // logged once; the fixed-function set is finite
                return false;
            }
            m.RecordPipeline(key);
            m.pipelines[key] = pipeline;
            m.last_pipeline_key = key;
            m.last_pipeline = pipeline;
        }

        // ---- Depth-stencil state (cached by DepthStencilKey)
        const uint64_t dkey = DepthStencilKey(d);
        id<MTLDepthStencilState> depth_state = nil;
        auto dit = m.depth_states.find(dkey);
        if (dit != m.depth_states.end()) {
            depth_state = dit->second;
        } else {
            MTLDepthStencilDescriptor* ds = [[MTLDepthStencilDescriptor alloc] init];
            ds.depthCompareFunction = d.depth_test ? ToMtlCompare(d.depth_func) : MTLCompareFunctionAlways;
            ds.depthWriteEnabled = (dkey & 0x10u) ? YES : NO;
            if (d.stencil_enable) {
                // D3D9 front = clockwise (setFrontFacingWinding:Clockwise below); D3DRS_CCW_* is the
                // back face under TWOSIDEDSTENCILMODE, otherwise both faces use the CW state.
                ds.frontFaceStencil = ToMtlStencil(d.stencil_func, d.stencil_fail, d.stencil_zfail, d.stencil_pass,
                                                   d.stencil_mask, d.stencil_write_mask);
                ds.backFaceStencil = d.two_sided_stencil
                                         ? ToMtlStencil(d.ccw_stencil_func, d.ccw_stencil_fail, d.ccw_stencil_zfail,
                                                        d.ccw_stencil_pass, d.stencil_mask, d.stencil_write_mask)
                                         : ds.frontFaceStencil;
            }
            depth_state = [m.device newDepthStencilStateWithDescriptor:ds];
            m.depth_states[dkey] = depth_state;
        }

        // ---- Scissor (empty = nothing to draw)
        MTLScissorRect scissor = {0, 0, tw, th};
        if (d.scissor_enable) {
            const int32_t l = std::clamp(d.scissor[0], 0, static_cast<int32_t>(tw));
            const int32_t t = std::clamp(d.scissor[1], 0, static_cast<int32_t>(th));
            const int32_t r = std::clamp(d.scissor[2], 0, static_cast<int32_t>(tw));
            const int32_t b = std::clamp(d.scissor[3], 0, static_cast<int32_t>(th));
            if (r <= l || b <= t) return true;
            scissor = {static_cast<NSUInteger>(l), static_cast<NSUInteger>(t), static_cast<NSUInteger>(r - l), static_cast<NSUInteger>(b - t)};
        }

        // ---- Resolve buffers before opening the pass
        id<MTLBuffer> index_buf = nil;
        NSUInteger index_off = 0;
        const uint32_t isz = d.index32 ? 4u : 2u;
        if (d.indexed) {
            const size_t need = static_cast<size_t>(d.count) * isz;
            if (d.index_buffer) {
                auto bit = m.buffers.find(d.index_buffer);
                if (bit == m.buffers.end() || d.index_offset + need > bit->second.length) return false;
                index_buf = bit->second;
                index_off = d.index_offset;
            } else if (!d.index_data || d.index_offset + need > d.index_size) {
                return false;
            }
        }
        for (uint32_t s = 0; s < kGpuMaxStreams; ++s) {
            if (!stream_used[s]) continue;
            const GpuVertexStream& st = d.streams[s];
            if (st.buffer ? (!m.buffers.count(st.buffer) || (st.offset & 3u)) : (st.offset >= st.size)) return false;
        }
        if (zero_used && !m.zero_stream) {
            m.zero_stream = [m.device newBufferWithLength:16 options:MTLResourceStorageModeShared];
            if (!m.zero_stream) return false;
            std::memset(m.zero_stream.contents, 0, 16);
            m.Track(m.zero_stream);
        }

        // ---- Feedback loop: copies of the targets the draw reads, before its pass opens.
        // Kept alive until the draw is encoded, then retired (Metal 4 keeps them to completion).
        struct FeedbackCopies {
            Impl& m;
            id<MTLTexture> base[kGpuMaxSamplers];
            id<MTLTexture> bind[kGpuMaxSamplers];
            ~FeedbackCopies() {
                for (uint32_t i = 0; i < kGpuMaxSamplers; ++i) {
                    bool first = base[i] != nil;
                    for (uint32_t j = 0; first && j < i; ++j) first = base[j] != base[i];
                    if (first) m.Retire(base[i]);
                }
            }
        } fb{m, {}, {}};
        if (fb_read) {
            for (uint32_t s = 0; s < kGpuMaxSamplers; ++s) {
                if (!(fb_read & (1u << s))) continue;
                const GpuSamplerState& smp = psh ? static_cast<const GpuSamplerState&>(d.samplers[s])
                                                 : static_cast<const GpuSamplerState&>(d.stages[s]);
                const uint64_t h = psh ? d.samplers[s].texture : d.stages[s].texture;
                // One copy per target and sRGB-ness (two samplers reading one target share it).
                for (uint32_t j = 0; j < s && !fb.bind[s]; ++j) {
                    if (!(fb_read & (1u << j))) continue;
                    const uint64_t hj = psh ? d.samplers[j].texture : d.stages[j].texture;
                    const uint32_t sj = psh ? d.samplers[j].srgb : d.stages[j].srgb;
                    if (hj == h && (sj != 0) == (smp.srgb != 0)) { fb.bind[s] = fb.bind[j]; fb.base[s] = fb.base[j]; }
                }
                if (!fb.bind[s]) {
                    id<MTLTexture> base = nil;
                    fb.bind[s] = m.SnapshotTarget(h, smp.srgb != 0, &base);
                    fb.base[s] = base;
                }
                if (!fb.bind[s]) {
                    ++m.feedback.failed;
                    return false;
                }
            }
            ++m.feedback.copied;
        }
        if (fb_unread) ++m.feedback.unbound;

        if (!m.BeginPass(rt_handles, d.depth_stencil)) return false;
        for (uint64_t h : rt_handles) m.MarkUse(h);

        for (uint32_t s = 0; s < kGpuMaxStreams; ++s) {
            if (!stream_used[s]) continue;
            const GpuVertexStream& st = d.streams[s];
            if (st.buffer) {
                m.EncVertexBuffer(m.buffers[st.buffer], st.offset, s);
                m.MarkUse(st.buffer);
            } else {
                id<MTLBuffer> buf = nil;
                NSUInteger off = 0;
                if (!m.Transient(static_cast<const uint8_t*>(st.data) + st.offset, st.size - st.offset, &buf, &off)) return false;
                m.EncVertexBuffer(buf, off, s);
            }
        }
        if (zero_used) m.EncVertexBuffer(m.zero_stream, 0, kMslVsZeroStream);
        if (d.indexed) {
            const size_t need = static_cast<size_t>(d.count) * isz;
            if (!index_buf || (index_off & 3u)) {
                // Transient indices, or an offset Metal cannot bind (index offsets are 4-byte aligned).
                const uint8_t* src_idx = index_buf ? static_cast<const uint8_t*>(index_buf.contents) + index_off
                                                   : static_cast<const uint8_t*>(d.index_data) + d.index_offset;
                if (!m.Transient(src_idx, need, &index_buf, &index_off)) return false;
            } else {
                m.MarkUse(d.index_buffer);
            }
        }

        m.EncPipeline(pipeline);
        m.EncDepthStencil(depth_state);
        m.EncStencilRef(d.stencil_enable ? (d.stencil_ref & 0xFFu) : 0u);
        m.EncWinding(MTLWindingClockwise);
        // D3DCULL_CW (2) culls clockwise (front in Metal's winding), D3DCULL_CCW (3) counter-clockwise.
        m.EncCull(d.cull == 2 ? MTLCullModeFront : (d.cull == 3 ? MTLCullModeBack : MTLCullModeNone));
        // D3DRS_FILLMODE WIREFRAME; D3DRS_DEPTHBIAS (z units -> Metal's units of the minimum
        // resolvable depth: x 2^24, the r of a 24-bit depth buffer) and SLOPESCALEDEPTHBIAS (same scale).
        m.EncFillMode(d.wireframe ? MTLTriangleFillModeLines : MTLTriangleFillModeFill);
        // ST-07: the unit depends on the attachment's Metal format, not on the D3D format the game asked
        // for (DXVK scales 2^16 / 2^24 / 2^23 because there the attachment follows the D3D format; here
        // every depth-stencil is Depth32Float_Stencil8 whatever CreateDepthStencilSurface said), so one
        // scale serves a D16 game too.
        m.EncDepthBias(d.depth_bias * 16777216.0f, d.slope_scale_depth_bias);

        double vx = d.viewport[0], vy = d.viewport[1], vw = d.viewport[2], vh = d.viewport[3];
        double vzn = d.viewport[4], vzf = d.viewport[5];
        if (d.pretransformed || vw <= 0 || vh <= 0) {
            // POSITIONT is already in target pixels (ff_vertex maps it over the whole target).
            vx = 0; vy = 0; vw = tw; vh = th;
            if (d.pretransformed) { vzn = 0; vzf = 1; }
        }
        m.EncViewport((MTLViewport){vx, vy, vw, vh, vzn, vzf});
        m.EncScissor(scissor);
        const Rgba bf = Unpack(d.blend_factor);
        m.EncBlendColor(bf.r, bf.g, bf.b, bf.a);

        if (vsh) {
            if (!m.EncShaderConstants(vsh->info, d.vs_float, true)) return false;
            MslShaderMisc misc;
            FillMisc(misc, vw, vh, d.vs_int, d.vs_bool);
            misc.clip_enable[0] = d.clip_plane_enable & 0x3Fu;
            misc.point[0] = d.point_size; misc.point[1] = d.point_size_min; misc.point[2] = d.point_size_max; // SH-05
            std::memcpy(misc.clip_planes, d.clip_planes, sizeof(misc.clip_planes)); // clip space, as given
            if (!m.EncVertexBytes(&misc, sizeof(misc), kMslVsMiscBuffer)) return false;
        } else {
            FFVertexUniformsCpu vu{};
            std::memcpy(vu.wvp, d.wvp, sizeof(vu.wvp)); // row-major D3DMATRIX bytes = transposed float4x4 (row-vector maths)
            vu.target_size[0] = static_cast<float>(tw); vu.target_size[1] = static_cast<float>(th);
            vu.target_size[2] = 1.0f / static_cast<float>(tw); vu.target_size[3] = 1.0f / static_cast<float>(th);
            vu.viewport_size[0] = static_cast<float>(vw); vu.viewport_size[1] = static_cast<float>(vh);
            vu.viewport_size[2] = 1.0f / static_cast<float>(vw); vu.viewport_size[3] = 1.0f / static_cast<float>(vh);
            StoreRgba(vu.default_diffuse, d.default_diffuse);
            vu.point[0] = d.point_size; vu.point[1] = d.point_size_min; vu.point[2] = d.point_size_max;
            vu.point[3] = d.point_scale_enable ? 1.0f : 0.0f;
            vu.point_scale[0] = d.point_scale_a; vu.point_scale[1] = d.point_scale_b; vu.point_scale[2] = d.point_scale_c;
            vu.point_scale[3] = static_cast<float>(vh);
            Mul4(d.world, d.view, vu.world_view);
            vu.fog[0] = d.fog_start; vu.fog[1] = d.fog_end; vu.fog[2] = d.fog_density;
            vu.fog_mode[0] = d.fog_enable ? 1u : 0u;
            vu.fog_mode[1] = d.fog_table_mode <= 3u ? d.fog_table_mode : 0u;
            vu.fog_mode[2] = d.fog_vertex_mode <= 3u ? d.fog_vertex_mode : 0u;
            vu.fog_mode[3] = d.fog_range ? 1u : 0u;
            // World-space planes to object space: dot(P, v * W) = dot(W * P, v) (row vectors).
            vu.clip_enable[0] = d.clip_plane_enable & 0x3Fu;
            for (uint32_t p = 0; p < kGpuMaxClipPlanes; ++p) {
                for (int r = 0; r < 4; ++r) {
                    const float* w = &d.world[r * 4];
                    vu.clip[p][r] = w[0] * d.clip_planes[p][0] + w[1] * d.clip_planes[p][1] + w[2] * d.clip_planes[p][2] +
                                    w[3] * d.clip_planes[p][3];
                }
            }
            for (uint32_t t = 0; t < kGpuMaxTexCoords; ++t) vu.tc_index[t] = d.texcoords[t].index & 7u;
            if (!m.EncVertexBytes(&vu, sizeof(vu), 20)) return false;
            if (texgen) {
                id<MTLBuffer> tbuf = nil;
                NSUInteger toff = 0;
                auto* tg = static_cast<FFTexGenUniformsCpu*>(m.Upload(sizeof(FFTexGenUniformsCpu), &tbuf, &toff));
                if (!tg) return false;
                std::memset(tg, 0, sizeof(*tg));
                NormalMatrix(vu.world_view, tg->normal_matrix);
                tg->flags[0] = d.normalize_normals ? 1u : 0u;
                tg->flags[1] = d.local_viewer ? 1u : 0u;
                for (uint32_t t = 0; t < kGpuMaxTexCoords; ++t) {
                    const GpuTexCoordGen& in = d.texcoords[t];
                    FFTexCoordGenCpu& out = tg->tc[t];
                    std::memcpy(out.m, in.matrix, sizeof(out.m));
                    out.cfg[0] = in.gen <= 4u ? in.gen : 0u;
                    const uint32_t count = in.transform & 0xFFu;
                    out.cfg[1] = (in.transform & 0x100u) | (count <= 4u ? count : 0u); // PROJECTED | COUNT (garbage count = 0)
                    // Components of the input set (D3D9 pads the rest with 1, 0 before the matrix).
                    // An absent set reads (0, 0, 0, 1): already 4 components.
                    const uint32_t dims = FormatComponents(d.attrs[kGpuAttrTex0 + (in.index & 7u)].format);
                    out.cfg[2] = dims ? dims : 4u;
                }
                m.EncVertexBuffer(tbuf, toff, 22);
            }
            if (vblend || tween) {
                id<MTLBuffer> bbuf = nil;
                NSUInteger boff = 0;
                auto* bl = static_cast<FFBlendUniformsCpu*>(m.Upload(sizeof(FFBlendUniformsCpu), &bbuf, &boff));
                if (!bl) return false;
                std::memset(bl, 0, sizeof(*bl));
                const uint32_t n = d.vertex_blend + 1u;
                if (vblend && !iblend) {
                    for (uint32_t i = 0; i < n; ++i) {
                        Mul4(i == 0 ? d.world : d.world_blend[i - 1], d.view, bl->world_view[i]);
                        NormalMatrix(bl->world_view[i], bl->normal_matrix[i]);
                    }
                }
                std::memcpy(bl->proj, d.proj, sizeof(bl->proj));
                bl->count[0] = vblend ? n : 0u;
                bl->misc[0] = d.tween_factor;
                if (iblend) {
                    // Matrix i of the table = WORLDMATRIX(i) * VIEW; entry N = identity world (a
                    // matrix the game never set); then the N + 1 normal matrices.
                    const uint32_t cnt = std::min(d.world_matrix_count, 256u);
                    const GpuVertexAttribute& bi = d.attrs[kGpuAttrBlendIndices];
                    bl->count[1] = cnt;
                    bl->misc[1] = (bi.format == GpuVertexFormat::ColorBGRA8 || bi.format == GpuVertexFormat::UByte4N) ? 255.0f : 1.0f;
                    id<MTLBuffer> ibuf = nil;
                    NSUInteger ioff = 0;
                    auto* tbl = static_cast<float*>(m.Upload(size_t{cnt + 1u} * 2u * 64u, &ibuf, &ioff));
                    if (!tbl) return false;
                    float* wv = tbl;
                    float* nm = tbl + size_t{cnt + 1u} * 16u;
                    for (uint32_t i = 0; i <= cnt; ++i) {
                        Mul4(i < cnt ? d.world_matrices + size_t{i} * 16u : kIdentity4, d.view, wv + size_t{i} * 16u);
                        NormalMatrix(wv + size_t{i} * 16u, nm + size_t{i} * 16u);
                    }
                    m.EncVertexBuffer(ibuf, ioff, 24);
                }
                m.EncVertexBuffer(bbuf, boff, 23);
            }
            if (lit) {
                id<MTLBuffer> lbuf = nil;
                NSUInteger loff = 0;
                auto* l = static_cast<FFLightingCpu*>(m.Upload(sizeof(FFLightingCpu), &lbuf, &loff));
                if (!l) return false;
                std::memset(l, 0, sizeof(*l));
                NormalMatrix(vu.world_view, l->normal_matrix);
                std::memcpy(l->mat_diffuse, d.material.diffuse, 16);
                std::memcpy(l->mat_ambient, d.material.ambient, 16);
                std::memcpy(l->mat_specular, d.material.specular, 16);
                std::memcpy(l->mat_emissive, d.material.emissive, 16);
                StoreRgba(l->global_ambient, d.ambient_color);
                const auto src = [&d](uint32_t s) { return d.color_vertex && s <= 2u ? s : 0u; };
                l->sources[0] = src(d.diffuse_source); l->sources[1] = src(d.specular_source);
                l->sources[2] = src(d.ambient_source); l->sources[3] = src(d.emissive_source);
                const uint32_t count = std::min(d.light_count, kGpuMaxLights);
                l->flags[0] = count;
                l->flags[1] = d.specular_enabled ? 1u : 0u;
                l->flags[2] = d.local_viewer ? 1u : 0u;
                l->flags[3] = d.normalize_normals ? 1u : 0u;
                l->power[0] = d.material.power;
                const float* v = d.view;
                for (uint32_t i = 0; i < count; ++i) {
                    const GpuLight& in = d.lights[i];
                    FFLightCpu& out = l->lights[i];
                    std::memcpy(out.diffuse, in.diffuse, 16);
                    std::memcpy(out.specular, in.specular, 16);
                    std::memcpy(out.ambient, in.ambient, 16);
                    // World -> camera space with VIEW (row vectors: p * V).
                    const float* p = in.position;
                    const float* dir = in.direction;
                    for (int c = 0; c < 3; ++c) {
                        out.position[c] = p[0] * v[c] + p[1] * v[4 + c] + p[2] * v[8 + c] + v[12 + c];
                        out.direction[c] = dir[0] * v[c] + dir[1] * v[4 + c] + dir[2] * v[8 + c];
                    }
                    Normalize3(out.direction);
                    out.atten[0] = in.range; out.atten[1] = in.attenuation0;
                    out.atten[2] = in.attenuation1; out.atten[3] = in.attenuation2;
                    out.spot[0] = in.falloff;
                    out.spot[1] = std::cos(in.theta * 0.5f);
                    out.spot[2] = std::cos(in.phi * 0.5f);
                    out.spot[3] = static_cast<float>(in.type);
                }
                m.EncVertexBuffer(lbuf, loff, 21);
            }
        }

        if (psh) {
            if (!m.EncShaderConstants(psh->info, d.ps_float, false)) return false;
            MslShaderMisc misc;
            FillMisc(misc, vw, vh, d.ps_int, d.ps_bool);
            misc.alpha_test[0] = d.alpha_test ? 1u : 0u;
            misc.alpha_test[1] = d.alpha_func;
            misc.alpha_test[2] = d.alpha_ref & 0xFFu;
            misc.alpha_test[3] = d.srgb_write ? 1u : 0u; // D3DRS_SRGBWRITEENABLE
            misc.point[3] = (d.primitive == GpuPrimitive::Points && d.point_sprite_enable) ? 1.0f : 0.0f; // SH-05: texcoords = point coord
            StoreRgba(misc.fog_color, d.fog_color);
            misc.fog_params[0] = d.fog_start; misc.fog_params[1] = d.fog_end; misc.fog_params[2] = d.fog_density;
            misc.fog_mode[0] = d.fog_enable ? 1u : 0u;
            misc.fog_mode[1] = d.fog_table_mode <= 3u ? d.fog_table_mode : 0u;
            misc.fog_mode[2] = d.fog_wfog ? 1u : 0u;
            // ps_1_0..1_3 `tex tN`: D3DTTFF_PROJECTED of stage N (the COUNT bits do not matter to the
            // pixel side; Sims 2 sets PROJECTED alone with a vertex shader, 0x6c0650 / 0x6c0bc0).
            for (uint32_t s = 0; s < kGpuMaxTexCoords; ++s) {
                if (d.texcoords[s].transform & 0x100u) misc.clip_enable[1] |= 1u << s;
            }
            // ps_1_x texbem / texbeml / bem: D3DTSS_BUMPENVMAT00..11 and BUMPENVLSCALE / LOFFSET of
            // each stage (the bridge fills them in GpuDrawDesc::stages also with a pixel shader).
            for (uint32_t s = 0; s < kGpuMaxStages && s < 8u; ++s) {
                std::memcpy(misc.bump_env[s][0], d.stages[s].bump_mat, sizeof(misc.bump_env[s][0]));
                misc.bump_env[s][1][0] = d.stages[s].bump_lscale;
                misc.bump_env[s][1][1] = d.stages[s].bump_loffset;
            }
            if (!m.EncFragmentBytes(&misc, sizeof(misc), kMslPsMiscBuffer)) return false;
            for (uint32_t s = 0; s < kGpuMaxSamplers; ++s) {
                if (!(sampler_mask & (1u << s))) continue;
                const GpuSampler& smp = d.samplers[s];
                const GpuTextureType type = (psh->info.sampler_cube_mask & (1u << s))     ? GpuTextureType::Cube
                                          : (psh->info.sampler_volume_mask & (1u << s)) ? GpuTextureType::Volume
                                                                                        : GpuTextureType::Tex2D;
                m.EncFragmentTexture(fb.bind[s] ? fb.bind[s] : m.TextureFor(smp.texture, type, smp.srgb != 0), s);
                m.EncFragmentSampler(m.SamplerFor(smp), s);
                m.MarkUse(smp.texture);
            }
        } else {
            FFFragmentUniformsCpu fu{};
            for (uint32_t s = 0; s < stage_count; ++s) {
                const GpuTextureStage& st = d.stages[s];
                fu.stages[s].color[0] = st.color_op; fu.stages[s].color[1] = st.color_arg1;
                fu.stages[s].color[2] = st.color_arg2; fu.stages[s].color[3] = st.color_arg0;
                fu.stages[s].alpha[0] = st.alpha_op; fu.stages[s].alpha[1] = st.alpha_arg1;
                fu.stages[s].alpha[2] = st.alpha_arg2; fu.stages[s].alpha[3] = st.alpha_arg0;
                fu.stages[s].misc[0] = st.result_arg;
                fu.stages[s].misc[3] = st.constant; // D3DTSS_CONSTANT (D3DCOLOR) for D3DTA_CONSTANT
                // has texture: 1 = 2D at texture(s), 2 = cube at texture(kFfCubeTextureBase + s) (FFP-01).
                fu.stages[s].misc[1] = st.texture && !(fb_unread & (1u << s)) ? (st.texture_type == GpuTextureType::Cube ? 2u : 1u) : 0u;
                const uint32_t tt = d.texcoords[s].transform;
                // D3DTTFF_PROJECTED divides by w whatever the COUNT bits (the vertex side moved the
                // divisor there), also behind a vertex shader (Windows, Wine visual.c
                // test_texture_transform_flags; wined3d settings->op[i].projected). POSITIONT keeps
                // COUNT1..4 only: native results there are inconsistent (the Wine test skips them).
                const bool count_ok = (tt & 0xFFu) >= 1u && (tt & 0xFFu) <= 4u;
                fu.stages[s].misc[2] = ((tt & 0x100u) && (!d.pretransformed || count_ok)) ? 1u : 0u;
                std::memcpy(fu.stages[s].bump, st.bump_mat, sizeof(fu.stages[s].bump));
                fu.stages[s].bump_l[0] = st.bump_lscale;
                fu.stages[s].bump_l[1] = st.bump_loffset;
            }
            StoreRgba(fu.tfactor, d.texture_factor);
            fu.alpha_test[0] = d.alpha_test ? 1u : 0u;
            fu.alpha_test[1] = d.alpha_func;
            fu.alpha_test[2] = d.alpha_ref & 0xFFu;
            fu.alpha_test[3] = stage_count;
            fu.misc[0] = d.specular_enabled ? 1u : 0u;
            fu.misc[1] = (d.primitive == GpuPrimitive::Points && d.point_sprite_enable) ? 1u : 0u;
            fu.misc[2] = d.srgb_write ? 1u : 0u;
            StoreRgba(fu.fog_color, d.fog_color);
            fu.fog_params[0] = d.fog_start; fu.fog_params[1] = d.fog_end; fu.fog_params[2] = d.fog_density;
            fu.fog_mode[0] = d.fog_enable ? 1u : 0u;
            fu.fog_mode[1] = d.fog_table_mode <= 3u ? d.fog_table_mode : 0u;
            fu.fog_mode[2] = d.fog_wfog ? 1u : 0u;
            if (!m.EncFragmentBytes(&fu, sizeof(fu), 20)) return false;
            // ff_fragment declares a 2D texture, a cube and a sampler per stage: every slot holds one of
            // its own type (white when the stage does not read it), bound only when it changes. A stage
            // without a texture never samples, so any sampler does.
            for (uint32_t s = 0; s < kGpuMaxStages; ++s) {
                const GpuTextureStage& st = d.stages[s];
                const uint64_t th_handle = s < stage_count && !(fb_unread & (1u << s)) ? st.texture : 0;
                if (!th_handle) {
                    m.EncFragmentTexture(m.fallback_white_tex, s);
                    m.EncFragmentTexture(m.fallback_white_cube, kFfCubeTextureBase + s);
                    if (!(m.enc_shadow.fsmp_set & (1u << s))) m.EncFragmentSampler(m.SamplerFor(st), s);
                    continue;
                }
                const bool cube = st.texture_type == GpuTextureType::Cube;
                m.EncFragmentTexture(fb.bind[s] ? fb.bind[s] : m.TextureFor(cube ? 0 : th_handle, GpuTextureType::Tex2D, st.srgb != 0), s);
                m.EncFragmentTexture(cube ? m.TextureFor(th_handle, GpuTextureType::Cube, st.srgb != 0) : m.fallback_white_cube,
                                     kFfCubeTextureBase + s);
                m.EncFragmentSampler(m.SamplerFor(st), s);
                m.MarkUse(th_handle);
            }
        }

        const MTLPrimitiveType prim = ToMtlPrimitive(d.primitive);
        const NSUInteger instances = std::max<uint32_t>(d.instance_count, 1u);
        if (d.indexed) {
            m.EncDrawIndexed(prim, d.count, d.index32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16, index_buf, index_off, d.base_vertex,
                             instances);
        } else {
            m.EncDraw(prim, d.vertex_start, d.count, instances);
        }
    }
    return true;
}

namespace {

float HalfToFloat(uint16_t h) {
    __fp16 v;
    std::memcpy(&v, &h, 2);
    return static_cast<float>(v);
}

uint16_t FloatToHalf(float f) {
    const __fp16 v = static_cast<__fp16>(f);
    uint16_t h;
    std::memcpy(&h, &v, 2);
    return h;
}

uint32_t Unorm8(float v) {
    if (!(v > 0.0f)) return 0u; // NaN too
    return v >= 1.0f ? 255u : static_cast<uint32_t>(v * 255.0f + 0.5f);
}

// One pixel of a target format -> 0xAARRGGBB (clamped; missing channels 1, as D3D9 reads them).
uint32_t PixelToArgb(GpuTextureFormat f, const uint8_t* p) {
    float r = 1, g = 1, b = 1, a = 1;
    switch (f) {
        case GpuTextureFormat::R16F: { uint16_t h; std::memcpy(&h, p, 2); r = HalfToFloat(h); break; }
        case GpuTextureFormat::RG16F: {
            uint16_t h[2]; std::memcpy(h, p, 4); r = HalfToFloat(h[0]); g = HalfToFloat(h[1]); break;
        }
        case GpuTextureFormat::RGBA16F: {
            uint16_t h[4]; std::memcpy(h, p, 8);
            r = HalfToFloat(h[0]); g = HalfToFloat(h[1]); b = HalfToFloat(h[2]); a = HalfToFloat(h[3]);
            break;
        }
        case GpuTextureFormat::R32F: std::memcpy(&r, p, 4); break;
        case GpuTextureFormat::RGB10A2: {
            uint32_t v; std::memcpy(&v, p, 4); // D3DFMT_A2R10G10B10: B 0-9, G 10-19, R 20-29, A 30-31
            b = (v & 0x3FFu) / 1023.0f; g = ((v >> 10) & 0x3FFu) / 1023.0f; r = ((v >> 20) & 0x3FFu) / 1023.0f;
            a = (v >> 30) / 3.0f;
            break;
        }
        default: { uint32_t v; std::memcpy(&v, p, 4); return v; }
    }
    return (Unorm8(a) << 24) | (Unorm8(r) << 16) | (Unorm8(g) << 8) | Unorm8(b);
}

void ArgbToPixel(GpuTextureFormat f, uint32_t argb, uint8_t* p) {
    const Rgba c = Unpack(argb);
    switch (f) {
        case GpuTextureFormat::R16F: { const uint16_t h = FloatToHalf(c.r); std::memcpy(p, &h, 2); break; }
        case GpuTextureFormat::RG16F: { const uint16_t h[2] = {FloatToHalf(c.r), FloatToHalf(c.g)}; std::memcpy(p, h, 4); break; }
        case GpuTextureFormat::RGBA16F: {
            const uint16_t h[4] = {FloatToHalf(c.r), FloatToHalf(c.g), FloatToHalf(c.b), FloatToHalf(c.a)};
            std::memcpy(p, h, 8);
            break;
        }
        case GpuTextureFormat::R32F: std::memcpy(p, &c.r, 4); break;
        case GpuTextureFormat::RGB10A2: {
            const auto q = [](float v, float m) { return static_cast<uint32_t>(std::clamp(v, 0.0f, 1.0f) * m + 0.5f); };
            const uint32_t v = q(c.b, 1023.0f) | (q(c.g, 1023.0f) << 10) | (q(c.r, 1023.0f) << 20) | (q(c.a, 3.0f) << 30);
            std::memcpy(p, &v, 4);
            break;
        }
        default: std::memcpy(p, &argb, 4); break;
    }
}

} // namespace

bool MetalBackend::ReadRenderTarget(uint64_t handle, uint32_t* argb, float* depth, uint64_t depth_stencil) {
    if (!impl_ || !impl_->device || !argb) return false;
    auto it = impl_->targets.find(handle);
    if (it == impl_->targets.end()) return false;
    @autoreleasepool {
        Impl& m = *impl_;
        // Colour only and the target holds nothing but a pending whole-target clear (no pass since):
        // every pixel is the clear colour. A BGRA8 target stores it exactly (x/255 back to unorm8),
        // so the bytes are the ones a GPU copy would give, without a commit and a wait for every
        // command buffer before it (a GPU flush: Sims 2 0x6a50c0 clears and locks a 16x16 target).
        if (!depth && it->second.clear_color && it->second.format == GpuTextureFormat::BGRA8) {
            std::fill(argb, argb + size_t{it->second.width} * it->second.height, it->second.clear_argb);
            return true;
        }
        const uint64_t dsh = m.PassDepthStencil(it->second, depth_stencil);
        // No usable depth-stencil (smaller than the target) or a multisampled one: colour only.
        if (!dsh || m.depth_stencils[dsh].samples > 1) depth = nullptr;
        m.ResolvePending(handle);
        if (depth) m.ResolveDepthStencil(dsh);
        GpuRenderTarget& rt = m.targets[handle];
        const uint32_t bpp = TargetBytesPerPixel(rt.format);
        const NSUInteger w = rt.width, h = rt.height, plane = w * h * 4u, color_bytes = w * h * bpp;
        const NSUInteger depth_off = (color_bytes + 255u) & ~NSUInteger{255u};
        if (!rt.readback || rt.readback.length < depth_off + plane) {
            m.Retire(rt.readback);
            rt.readback = [m.device newBufferWithLength:depth_off + plane options:MTLResourceStorageModeShared];
            m.Track(rt.readback);
        }
        if (!rt.readback) return false;
        MACKY_IF_M4(m) {
            id<MTL4ComputeCommandEncoder> copy = m.M4CopyEncoder();
            [copy copyFromTexture:rt.color sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                         toBuffer:rt.readback destinationOffset:0 destinationBytesPerRow:w * bpp destinationBytesPerImage:color_bytes];
            if (depth) {
                [copy copyFromTexture:m.depth_stencils[dsh].texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(w, h, 1)
                             toBuffer:rt.readback destinationOffset:depth_off destinationBytesPerRow:w * 4u destinationBytesPerImage:plane
                              options:MTLBlitOptionDepthFromDepthStencil];
            }
            [copy endEncoding];
        }
        if (!m.use_metal4) {
            id<MTLBlitCommandEncoder> blit = [m.OffscreenCommands() blitCommandEncoder];
            [blit copyFromTexture:rt.color sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                         toBuffer:rt.readback destinationOffset:0 destinationBytesPerRow:w * bpp destinationBytesPerImage:color_bytes];
            if (depth) {
                [blit copyFromTexture:m.depth_stencils[dsh].texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(w, h, 1)
                             toBuffer:rt.readback destinationOffset:depth_off destinationBytesPerRow:w * 4u destinationBytesPerImage:plane
                              options:MTLBlitOptionDepthFromDepthStencil];
            }
            [blit endEncoding];
        }
        m.Commit(true);
        const uint8_t* src = static_cast<const uint8_t*>(rt.readback.contents);
        if (rt.format == GpuTextureFormat::BGRA8) {
            // BGRA8 bytes read as little-endian uint32 are 0xAARRGGBB.
            std::memcpy(argb, src, plane);
        } else {
            for (NSUInteger i = 0; i < w * h; ++i) argb[i] = PixelToArgb(rt.format, src + i * bpp);
        }
        if (depth) std::memcpy(depth, src + depth_off, plane);
    }
    return true;
}

bool MetalBackend::ReadRenderTargetRaw(uint64_t handle, void* out, size_t bytes) {
    if (!impl_ || !impl_->device || !out) return false;
    auto it = impl_->targets.find(handle);
    if (it == impl_->targets.end()) return false;
    @autoreleasepool {
        Impl& m = *impl_;
        m.ResolvePending(handle);
        GpuRenderTarget& rt = it->second;
        const uint32_t bpp = TargetBytesPerPixel(rt.format);
        const NSUInteger w = rt.width, h = rt.height, color_bytes = w * h * bpp;
        if (bytes < color_bytes) return false;
        if (!rt.readback || rt.readback.length < color_bytes) {
            m.Retire(rt.readback);
            rt.readback = [m.device newBufferWithLength:color_bytes + w * h * 4u + 256u options:MTLResourceStorageModeShared];
            m.Track(rt.readback);
        }
        if (!rt.readback) return false;
        MACKY_IF_M4(m) {
            id<MTL4ComputeCommandEncoder> copy = m.M4CopyEncoder();
            [copy copyFromTexture:rt.color sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                         toBuffer:rt.readback destinationOffset:0 destinationBytesPerRow:w * bpp destinationBytesPerImage:color_bytes];
            [copy endEncoding];
        }
        if (!m.use_metal4) {
            id<MTLBlitCommandEncoder> blit = [m.OffscreenCommands() blitCommandEncoder];
            [blit copyFromTexture:rt.color sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                         toBuffer:rt.readback destinationOffset:0 destinationBytesPerRow:w * bpp destinationBytesPerImage:color_bytes];
            [blit endEncoding];
        }
        m.Commit(true);
        std::memcpy(out, rt.readback.contents, color_bytes);
    }
    return true;
}

bool MetalBackend::WriteRenderTarget(uint64_t handle, const uint32_t* argb, const float* depth, uint64_t depth_stencil) {
    if (!impl_ || !impl_->device || !argb) return false;
    auto it = impl_->targets.find(handle);
    if (it == impl_->targets.end()) return false;
    @autoreleasepool {
        Impl& m = *impl_;
        GpuRenderTarget& rt = it->second;
        const uint64_t dsh = m.PassDepthStencil(rt, depth_stencil);
        // No usable depth-stencil (smaller than the target) or a multisampled one: colour only.
        if (!dsh || m.depth_stencils[dsh].samples > 1) depth = nullptr;
        // The new contents replace any pending clear of the planes being written (a pending
        // stencil clear still applies: only depth is written here).
        rt.clear_color = false;
        if (depth) {
            m.depth_stencils[dsh].clear_depth = false;
            m.ResolveDepthStencil(dsh);
        }
        m.ResolvePending(handle);
        const uint32_t bpp = TargetBytesPerPixel(rt.format);
        const NSUInteger w = rt.width, h = rt.height, plane = w * h * 4u, color_bytes = w * h * bpp;
        id<MTLBuffer> cbuf = nil, dbuf = nil;
        NSUInteger coff = 0, doff = 0;
        if (rt.format == GpuTextureFormat::BGRA8) {
            if (!m.Transient(argb, plane, &cbuf, &coff)) return false;
        } else {
            uint8_t* dst = static_cast<uint8_t*>(m.Upload(color_bytes, &cbuf, &coff));
            if (!dst) return false;
            for (NSUInteger i = 0; i < w * h; ++i) ArgbToPixel(rt.format, argb[i], dst + i * bpp);
        }
        if (depth && !m.Transient(depth, plane, &dbuf, &doff)) return false;
        if (rt.msaa_color) rt.msaa_stale = true; // the samples take `color` before the next pass loads them
        MACKY_IF_M4(m) {
            id<MTL4ComputeCommandEncoder> copy = m.M4CopyEncoder();
            [copy copyFromBuffer:cbuf sourceOffset:coff sourceBytesPerRow:w * bpp sourceBytesPerImage:color_bytes sourceSize:MTLSizeMake(w, h, 1)
                       toTexture:rt.color destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            if (depth) {
                [copy copyFromBuffer:dbuf sourceOffset:doff sourceBytesPerRow:w * 4u sourceBytesPerImage:plane sourceSize:MTLSizeMake(w, h, 1)
                           toTexture:m.depth_stencils[dsh].texture destinationSlice:0 destinationLevel:0
                   destinationOrigin:MTLOriginMake(0, 0, 0) options:MTLBlitOptionDepthFromDepthStencil];
            }
            [copy endEncoding];
            m.MarkUse(handle);
            return true;
        }
        id<MTLBlitCommandEncoder> blit = [m.OffscreenCommands() blitCommandEncoder];
        [blit copyFromBuffer:cbuf sourceOffset:coff sourceBytesPerRow:w * bpp sourceBytesPerImage:color_bytes sourceSize:MTLSizeMake(w, h, 1)
                   toTexture:rt.color destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        if (depth) {
            [blit copyFromBuffer:dbuf sourceOffset:doff sourceBytesPerRow:w * 4u sourceBytesPerImage:plane sourceSize:MTLSizeMake(w, h, 1)
                       toTexture:m.depth_stencils[dsh].texture destinationSlice:0 destinationLevel:0
               destinationOrigin:MTLOriginMake(0, 0, 0) options:MTLBlitOptionDepthFromDepthStencil];
        }
        [blit endEncoding];
        m.MarkUse(handle);
    }
    return true;
}

// ---- Surface copies on the GPU (IDirect3DDevice9::StretchRect / UpdateSurface / GetRenderTargetData)
//
// Recorded on the same command stream as the draws: a copy sees every draw recorded before it and
// the draws recorded after it see the copy (Metal 3: hazard tracking between encoders; Metal 4:
// the queue barrier every encoder opens with, M4CopyEncoder / M4RenderEncoder). Nothing waits
// for the GPU except EndReadback, when the game reads the bytes.

namespace {

// Stretch blit shaders (macky_stretch_vertex / macky_stretch_fragment) live in shaders/basic.metal.
// Uniforms of the vertex function: the source rect in normalized uv.
struct StretchUniformsCpu { float uv_rect[4]; };

bool RectInside(const int32_t* r, uint32_t w, uint32_t h) {
    return r[0] >= 0 && r[1] >= 0 && r[2] > r[0] && r[3] > r[1] && r[2] <= static_cast<int32_t>(w) && r[3] <= static_cast<int32_t>(h);
}

} // namespace

bool MetalBackend::StretchRenderTarget(uint64_t src, const int32_t* src_rect, uint64_t dst, const int32_t* dst_rect, uint32_t filter) {
    if (!impl_ || !impl_->device || !src_rect || !dst_rect) return false;
    Impl& m = *impl_;
    auto dit = m.targets.find(dst);
    auto sit = m.textures.find(src);
    if (dit == m.targets.end() || sit == m.textures.end()) return false;
    auto srt = m.targets.find(src);
    // Source: a render target (its colour texture) or a sampled 2D texture (one level is enough).
    id<MTLTexture> src_tex = srt != m.targets.end() ? srt->second.color : sit->second;
    if (src_tex.textureType != MTLTextureType2D) return false;
    const uint32_t sw = static_cast<uint32_t>(src_tex.width), sh = static_cast<uint32_t>(src_tex.height);
    if (!RectInside(src_rect, sw, sh) || !RectInside(dst_rect, dit->second.width, dit->second.height)) return false;
    const int32_t cw = src_rect[2] - src_rect[0], ch = src_rect[3] - src_rect[1];
    const bool same_size = cw == dst_rect[2] - dst_rect[0] && ch == dst_rect[3] - dst_rect[1];
    @autoreleasepool {
        // Pending load-action clears are real contents for a copy: apply them first.
        if (srt != m.targets.end()) m.ResolvePending(src);
        m.ResolvePending(dst);
        GpuRenderTarget& d = m.targets[dst];
        // Same size and same pixel format: a plain copy (no filtering, as D3D9 does at 1:1).
        // Within one texture the regions may overlap: that goes through the draw below via a copy.
        // A multisampled destination takes the draw: a copy would only reach its resolved image.
        if (same_size && src_tex.pixelFormat == d.color.pixelFormat && src_tex != d.color && !d.msaa_color) {
            const MTLOrigin so = MTLOriginMake(static_cast<NSUInteger>(src_rect[0]), static_cast<NSUInteger>(src_rect[1]), 0);
            const MTLOrigin dor = MTLOriginMake(static_cast<NSUInteger>(dst_rect[0]), static_cast<NSUInteger>(dst_rect[1]), 0);
            const MTLSize size = MTLSizeMake(static_cast<NSUInteger>(cw), static_cast<NSUInteger>(ch), 1);
            MACKY_IF_M4(m) {
                id<MTL4ComputeCommandEncoder> copy = m.M4CopyEncoder();
                [copy copyFromTexture:src_tex sourceSlice:0 sourceLevel:0 sourceOrigin:so sourceSize:size toTexture:d.color
                     destinationSlice:0 destinationLevel:0 destinationOrigin:dor];
                [copy endEncoding];
            }
            if (!m.use_metal4) {
                id<MTLBlitCommandEncoder> blit = [m.OffscreenCommands() blitCommandEncoder];
                [blit copyFromTexture:src_tex sourceSlice:0 sourceLevel:0 sourceOrigin:so sourceSize:size toTexture:d.color
                     destinationSlice:0 destinationLevel:0 destinationOrigin:dor];
                [blit endEncoding];
            }
            m.MarkUse(src);
            m.MarkUse(dst);
            return true;
        }
        // Stretch, format conversion, or source == destination: a draw into the destination rect.
        if (!m.stretch_tried) {
            m.stretch_tried = true;
            m.stretch_vs = [m.library newFunctionWithName:@"macky_stretch_vertex"];
            m.stretch_fs = [m.library newFunctionWithName:@"macky_stretch_fragment"];
            if (!m.stretch_vs || !m.stretch_fs)
                std::cerr << "[macky-core] metallib lacks macky_stretch_vertex / macky_stretch_fragment: StretchRect draws off\n";
            MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
            if (m.use_metal4) sd.supportArgumentBuffers = YES; // bound through MTL4ArgumentTable
            sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
            sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
            m.stretch_samplers[0] = [m.device newSamplerStateWithDescriptor:sd];
            sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
            m.stretch_samplers[1] = [m.device newSamplerStateWithDescriptor:sd];
        }
        if (!m.stretch_vs || !m.stretch_fs) return false;
        const uint32_t pkey = static_cast<uint32_t>(d.color.pixelFormat) | (d.samples << 16);
        id<MTLRenderPipelineState> pipeline = nil;
        if (auto pit = m.stretch_pipelines.find(pkey); pit != m.stretch_pipelines.end()) {
            pipeline = pit->second;
        } else {
            MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
            pd.vertexFunction = m.stretch_vs;
            pd.fragmentFunction = m.stretch_fs;
            pd.colorAttachments[0].pixelFormat = d.color.pixelFormat;
            pd.rasterSampleCount = d.samples;
            pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8; // passes carry the target's depth-stencil
            pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
            NSError* error = nil;
            {
                devconsole::ScopedTimer t(devconsole::Timer::kPipelineCompileSync);
                pipeline = [m.device newRenderPipelineStateWithDescriptor:pd error:&error];
            }
            if (!pipeline) std::cerr << "[macky-core] StretchRect pipeline: " << (error ? error.localizedDescription.UTF8String : "unknown") << "\n";
            m.stretch_pipelines[pkey] = pipeline;
        }
        if (!pipeline) return false;
        // Source == destination (D3D9 forbids stretching within one surface; a same-size copy
        // with overlapping rects lands here): sample a snapshot of the source rect.
        id<MTLTexture> sample = sit->second;
        float uv[4] = {static_cast<float>(src_rect[0]) / sw, static_cast<float>(src_rect[1]) / sh, static_cast<float>(src_rect[2]) / sw,
                       static_cast<float>(src_rect[3]) / sh};
        if (src_tex == d.color) {
            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:d.color.pixelFormat
                                                                                          width:static_cast<NSUInteger>(cw)
                                                                                         height:static_cast<NSUInteger>(ch)
                                                                                      mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            id<MTLTexture> snap = [m.device newTextureWithDescriptor:td];
            if (!snap) return false;
            m.Track(snap);
            const MTLOrigin so = MTLOriginMake(static_cast<NSUInteger>(src_rect[0]), static_cast<NSUInteger>(src_rect[1]), 0);
            const MTLSize size = MTLSizeMake(static_cast<NSUInteger>(cw), static_cast<NSUInteger>(ch), 1);
            MACKY_IF_M4(m) {
                id<MTL4ComputeCommandEncoder> copy = m.M4CopyEncoder();
                [copy copyFromTexture:d.color sourceSlice:0 sourceLevel:0 sourceOrigin:so sourceSize:size toTexture:snap
                     destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [copy endEncoding];
            }
            if (!m.use_metal4) {
                id<MTLBlitCommandEncoder> blit = [m.OffscreenCommands() blitCommandEncoder];
                [blit copyFromTexture:d.color sourceSlice:0 sourceLevel:0 sourceOrigin:so sourceSize:size toTexture:snap
                     destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
            }
            m.Retire(snap);
            sample = snap;
            uv[0] = 0.0f; uv[1] = 0.0f; uv[2] = 1.0f; uv[3] = 1.0f;
        }
        if (!m.BeginPass(dst)) return false;
        const bool was_counting = m.counting;
        m.StopCounting(); // a copy is not a draw: an active occlusion query does not count it
        m.EncPipeline(pipeline);
        m.EncDepthStencil(m.clear_depth_states[0]); // depth / stencil untouched
        m.EncCull(MTLCullModeNone);
        m.EncFillMode(MTLTriangleFillModeFill);
        m.EncDepthBias(0.0f, 0.0f);
        m.EncViewport((MTLViewport){static_cast<double>(dst_rect[0]), static_cast<double>(dst_rect[1]),
                                    static_cast<double>(dst_rect[2] - dst_rect[0]), static_cast<double>(dst_rect[3] - dst_rect[1]), 0.0, 1.0});
        m.EncScissor((MTLScissorRect){static_cast<NSUInteger>(dst_rect[0]), static_cast<NSUInteger>(dst_rect[1]),
                                      static_cast<NSUInteger>(dst_rect[2] - dst_rect[0]), static_cast<NSUInteger>(dst_rect[3] - dst_rect[1])});
        StretchUniformsCpu u{{uv[0], uv[1], uv[2], uv[3]}};
        if (!m.EncVertexBytes(&u, sizeof(u), 0)) return false;
        m.EncFragmentTexture(sample, 0);
        m.EncFragmentSampler(m.stretch_samplers[filter == 2u ? 1 : 0], 0); // D3DTEXF_LINEAR; NONE / POINT: nearest
        m.EncDraw(MTLPrimitiveTypeTriangle, 0, 3);
        m.EncScissor((MTLScissorRect){0, 0, d.width, d.height});
        if (was_counting) m.StartCounting();
        m.MarkUse(src);
        m.MarkUse(dst);
    }
    return true;
}

bool MetalBackend::CopyDepthStencil(uint64_t src, uint64_t dst) {
    if (!impl_ || !impl_->device || src == dst) return false;
    Impl& m = *impl_;
    auto sit = m.depth_stencils.find(src);
    auto dit = m.depth_stencils.find(dst);
    if (sit == m.depth_stencils.end() || dit == m.depth_stencils.end()) return false;
    if (sit->second.width != dit->second.width || sit->second.height != dit->second.height) return false;
    @autoreleasepool {
        // Pending load-action clears are real contents for a copy: apply them first (this also
        // ends the open pass, so the copy is ordered after every draw recorded so far).
        m.ResolveDepthStencil(src);
        m.ResolveDepthStencil(dst);
        id<MTLTexture> st = m.depth_stencils[src].texture, dt = m.depth_stencils[dst].texture;
        const MTLSize size = MTLSizeMake(st.width, st.height, 1);
        MACKY_IF_M4(m) {
            id<MTL4ComputeCommandEncoder> copy = m.M4CopyEncoder();
            [copy copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:size toTexture:dt
                 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [copy endEncoding];
        }
        if (!m.use_metal4) {
            id<MTLBlitCommandEncoder> blit = [m.OffscreenCommands() blitCommandEncoder];
            [blit copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:size toTexture:dt
                 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
        }
        m.MarkUse(src);
        m.MarkUse(dst);
    }
    return true;
}

uint64_t MetalBackend::BeginReadback(uint64_t handle) {
    if (!impl_ || !impl_->device) return 0;
    auto it = impl_->targets.find(handle);
    if (it == impl_->targets.end()) return 0;
    @autoreleasepool {
        Impl& m = *impl_;
        m.ResolvePending(handle);
        GpuRenderTarget& rt = it->second;
        const uint32_t bpp = TargetBytesPerPixel(rt.format);
        const NSUInteger w = rt.width, h = rt.height, bytes = w * h * bpp;
        Impl::Readback rb;
        rb.buf = [m.device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        if (!rb.buf) return 0;
        m.Track(rb.buf);
        rb.bytes = bytes;
        MACKY_IF_M4(m) {
            id<MTL4ComputeCommandEncoder> copy = m.M4CopyEncoder();
            [copy copyFromTexture:rt.color sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                         toBuffer:rb.buf destinationOffset:0 destinationBytesPerRow:w * bpp destinationBytesPerImage:bytes];
            [copy endEncoding];
        }
        if (!m.use_metal4) {
            id<MTLBlitCommandEncoder> blit = [m.OffscreenCommands() blitCommandEncoder];
            [blit copyFromTexture:rt.color sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                         toBuffer:rb.buf destinationOffset:0 destinationBytesPerRow:w * bpp destinationBytesPerImage:bytes];
            [blit endEncoding];
            rb.cb3 = m.off_cmd;
        }
        m.MarkUse(handle);
        rb.serial = m.cmd_serial;
        // Submitted now, not waited for: the GPU works while the game goes on until it locks.
        m.Commit(false);
        const uint64_t ticket = m.NewHandle();
        m.readbacks[ticket] = rb;
        return ticket;
    }
}

bool MetalBackend::EndReadback(uint64_t ticket, void* out, size_t bytes) {
    if (!impl_) return false;
    Impl& m = *impl_;
    auto it = m.readbacks.find(ticket);
    if (it == m.readbacks.end()) return false;
    Impl::Readback rb = it->second;
    m.readbacks.erase(it);
    @autoreleasepool {
        if (rb.serial && rb.serial == m.cmd_serial) m.Commit(false); // still recording (not expected)
        MACKY_IF_M4(m) { m.WaitSerial(rb.serial); }
        if (rb.cb3) [rb.cb3 waitUntilCompleted];
        const bool ok = out && bytes <= rb.bytes;
        if (ok) std::memcpy(out, rb.buf.contents, bytes);
        m.Retire(rb.buf);
        return ok;
    }
}

void MetalBackend::CancelReadback(uint64_t ticket) {
    if (!impl_) return;
    auto it = impl_->readbacks.find(ticket);
    if (it == impl_->readbacks.end()) return;
    impl_->Retire(it->second.buf);
    impl_->readbacks.erase(it);
}

// ---- Queries ---------------------------------------------------------------------------------

uint64_t MetalBackend::CreateQuery(GpuQueryType type) {
    if (!impl_ || !impl_->device) return 0;
    Impl& m = *impl_;
    const uint64_t handle = m.NewHandle();
    Impl::GpuQuery q;
    q.type = type;
    m.queries.emplace(handle, std::move(q));
    if (type == GpuQueryType::Occlusion) m.vis_enabled = true; // passes opened from now on can count
    return handle;
}

void MetalBackend::DestroyQuery(uint64_t handle) {
    if (!impl_) return;
    Impl& m = *impl_;
    if (m.active_occlusion == handle) {
        m.StopCounting();
        m.active_occlusion = 0;
    }
    m.queries.erase(handle); // slots still in flight keep their QueryState alive
}

void MetalBackend::BeginQuery(uint64_t handle) {
    if (!impl_ || !impl_->device) return;
    Impl& m = *impl_;
    auto it = m.queries.find(handle);
    if (it == m.queries.end() || it->second.type != GpuQueryType::Occlusion) return;
    @autoreleasepool {
        if (m.active_occlusion && m.active_occlusion != handle) EndQuery(m.active_occlusion);
        m.StopCounting();
        // A new Issue(BEGIN) discards the previous result: fresh counters (old slots in flight
        // still add to the old state, which nobody reads any more).
        it->second.state = std::make_shared<Impl::QueryState>();
        it->second.issued = false;
        m.active_occlusion = handle;
        m.StartCounting();
    }
}

void MetalBackend::EndQuery(uint64_t handle) {
    if (!impl_ || !impl_->device) return;
    Impl& m = *impl_;
    auto it = m.queries.find(handle);
    if (it == m.queries.end()) return;
    if (it->second.type == GpuQueryType::Occlusion) {
        if (m.active_occlusion != handle) return; // END without BEGIN: nothing counted
        m.StopCounting();
        m.active_occlusion = 0;
    }
    it->second.end_serial = m.CurrentSerial();
    it->second.issued = true;
}

bool MetalBackend::GetQueryResult(uint64_t handle, uint64_t* value) {
    if (value) *value = 0;
    if (!impl_ || !impl_->device) return true;
    Impl& m = *impl_;
    auto it = m.queries.find(handle);
    if (it == m.queries.end() || !it->second.issued) return true;
    const Impl::GpuQuery& q = it->second;
    m.ProcessCompleted(); // Metal 4: completion work (visibility slots) of finished command buffers
    if (q.end_serial > m.completed->load()) {
        // Still in the open command buffer: submit it, or the GPU never gets there (a game that
        // spins on GetData without D3DGETDATA_FLUSH would hang).
        if (q.end_serial == m.cmd_serial) {
            @autoreleasepool {
                m.Commit(false);
            }
        }
        return false;
    }
    if (q.type == GpuQueryType::Occlusion) {
        if (q.state->pending.load() != 0) return false; // completion handler not run yet
        if (value) *value = q.state->samples.load();
    } else if (value) {
        *value = 1;
    }
    return true;
}

void MetalBackend::Flush() {
    if (!impl_ || !impl_->device) return;
    @autoreleasepool {
        impl_->Commit(false);
        // New pipelines reach the disk at most every 10 s (a crash loses at most that much);
        // the rest is written by Shutdown.
        if (impl_->archive_unsaved >= MetalBackend::Impl::kOversize ||
            (impl_->archive_unsaved && std::chrono::steady_clock::now() - impl_->archive_saved_at > std::chrono::seconds(10))) {
            impl_->SaveArchive(/*wait=*/false);
        }
    }
}

void MetalBackend::SetPresentLayer(void* ca_metal_layer) {
    if (!impl_ || !impl_->device) return;
    @autoreleasepool {
        Impl& m = *impl_;
        CAMetalLayer* layer = (__bridge CAMetalLayer*)ca_metal_layer;
        MACKY_IF_M4(m) {
            // Metal 4: drawables are not resident implicitly; the layer's residency set joins the
            // queue (the previous layer's leaves once the GPU is done with its drawables).
            Metal4State& s = m.M4();
            if (s.resident_layer && s.resident_layer != layer) {
                m.Commit(false);
                if (m.next_serial > 1) m.WaitSerial(m.next_serial - 1u);
                [s.queue removeResidencySet:s.resident_layer.residencySet];
                s.resident_layer = nil;
            }
        }
        m.present_layer = layer;
        m.drawables.SetLayer(nil); // set again once the layer is ready
        if (!layer) return;
        layer.device = m.device; // before residencySet: the layer has none without a device
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        MACKY_IF_M4(m) {
            Metal4State& s = m.M4();
            if (!s.resident_layer && layer.residencySet) {
                [s.queue addResidencySet:layer.residencySet];
                s.resident_layer = layer;
            }
        }
        if (!m.present_nearest) {
            MTLSamplerDescriptor* sd = [[MTLSamplerDescriptor alloc] init];
            if (m.use_metal4) sd.supportArgumentBuffers = YES; // bound through MTL4ArgumentTable
            sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
            sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
            m.present_nearest = [m.device newSamplerStateWithDescriptor:sd];
            sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
            m.present_linear = [m.device newSamplerStateWithDescriptor:sd];
        }
        // Built here, once (attach time), never during a frame.
        if (!m.present_pipeline || m.present_format != layer.pixelFormat) {
            m.present_pipeline = nil;
            id<MTLFunction> vs = [m.library newFunctionWithName:@"present_vertex"];
            id<MTLFunction> fs = [m.library newFunctionWithName:@"present_fragment"];
            if (!vs || !fs) {
                std::cerr << "[macky-core] metallib lacks present_vertex / present_fragment: direct present off\n";
                m.present_layer = nil;
                return;
            }
            MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
            pd.vertexFunction = vs;
            pd.fragmentFunction = fs;
            pd.colorAttachments[0].pixelFormat = layer.pixelFormat;
            NSError* error = nil;
            m.present_pipeline = [m.device newRenderPipelineStateWithDescriptor:pd error:&error];
            if (!m.present_pipeline) {
                std::cerr << "[macky-core] present pipeline: " << (error ? error.localizedDescription.UTF8String : "unknown") << "\n";
                m.present_layer = nil;
                return;
            }
            m.present_format = layer.pixelFormat;
        }
        m.drawables.SetLayer(layer);
        m.drawables.Prefetch(); // the first Present finds its drawable ready
    }
}

void MetalBackend::SetPresentInterval(uint32_t refreshes) {
    if (impl_) impl_->drawables.SetInterval(refreshes);
}

void MetalBackend::SetPresentWindowHidden(int hidden) {
    if (impl_) impl_->drawables.SetHiddenOverride(hidden);
}

GpuPresentStats MetalBackend::PresentStats() const {
    GpuPresentStats st;
    if (!impl_) return st;
    const present::DrawableSource::Stats d = impl_->drawables.GetStats();
    st.presented = d.acquired;
    st.skipped_hidden = d.skipped_hidden;
    st.skipped_busy = d.skipped_busy;
    st.waited = d.waited;
    return st;
}

void MetalBackend::SetPresentSourceRect(int32_t x, int32_t y, int32_t w, int32_t h) {
    if (!impl_) return;
    impl_->present_has_src = w > 0 && h > 0;
    impl_->present_src[0] = x; impl_->present_src[1] = y; impl_->present_src[2] = w; impl_->present_src[3] = h;
}

void MetalBackend::ClearPresentSourceRect() {
    if (impl_) impl_->present_has_src = false;
}

void MetalBackend::SetPresentKeepAspect(int keep) {
    if (impl_) impl_->present_keep_aspect = keep < 0 ? -1 : (keep ? 1 : 0);
}

bool MetalBackend::HasPresentLayer() const {
    return impl_ && impl_->present_layer && impl_->present_pipeline;
}

bool MetalBackend::PresentRenderTargetToLayer(uint64_t rt_handle) {
    if (!HasPresentLayer()) return false;
    Impl& m = *impl_;
    auto it = m.targets.find(rt_handle);
    if (it == m.targets.end()) return false;
    m.frame_put_off = false; // a new frame: a pipeline still compiling may be waited for again
    @autoreleasepool {
        m.ResolvePending(rt_handle); // a clear with no draw after it still shows
        m.EndOffscreenEncoder();
        if (!m.gamma_lut && !m.RebuildGammaLut()) return false;
        // Never nextDrawable here: the drawable was requested in the background after the last
        // present (DrawableSource). nil = frame skipped (hidden window, or none in time); the
        // frame's draws are still submitted by the caller's Flush.
        id<CAMetalDrawable> drawable = m.drawables.Acquire();
        if (!drawable) return false;
        const GpuRenderTarget& rt = it->second;
        id<MTLTexture> dst = drawable.texture;
        const Impl::PresentGeometry geo =
            m.ComputePresentGeometry(rt.width, rt.height, uint32_t(dst.width), uint32_t(dst.height), m.PresentKeepsAspect());
        const bool scaled_m4 = geo.scaled; // Retina / resized window / source rect
        // Developer console: present.fullscreen (the window is in native full screen), present.bars (the
        // image kept its proportions with black bars) and present.direct (1 macOS scans the layer out
        // without the compositor, 0 composited, -1 unknown: DrawableSource::DirectState), on change and
        // about once a second.
        if (devconsole::CountersEnabled()) {
            const int direct = m.drawables.DirectState();
            const int state = (m.drawables.Fullscreen() ? 1 : 0) | (geo.bars ? 2 : 0) | ((direct + 1) << 2);
            if (state != m.present_shown_state || ++m.present_counter_tick >= 60) {
                m.present_shown_state = state;
                m.present_counter_tick = 0;
                devconsole::PublishCounter("present.fullscreen", (state & 1) ? 1.0 : 0.0);
                devconsole::PublishCounter("present.bars", (state & 2) ? 1.0 : 0.0);
                devconsole::PublishCounter("present.direct", static_cast<double>(direct));
            }
        }
        // The triangle covers the whole drawable unless there are bars (native full screen), which are black.
        const MTLLoadAction load = geo.bars ? MTLLoadActionClear : MTLLoadActionDontCare;
        const MTLClearColor black = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        MACKY_IF_M4(m) {
            MTL4RenderPassDescriptor* pass = [[MTL4RenderPassDescriptor alloc] init];
            pass.colorAttachments[0].texture = dst;
            pass.colorAttachments[0].loadAction = load;
            pass.colorAttachments[0].clearColor = black;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.renderTargetWidth = dst.width;
            pass.renderTargetHeight = dst.height;
            // Same queue as the draws; the encoder's queue barrier orders it after them.
            id<MTL4RenderCommandEncoder> enc = m.M4RenderEncoder(pass);
            if (!enc) return false;
            [enc setRenderPipelineState:m.present_pipeline];
            if (!geo.plain) { [enc setViewport:geo.viewport]; [enc setScissorRect:geo.scissor]; }
            [m.M4().ftable setTexture:rt.color.gpuResourceID atIndex:0];
            [m.M4().ftable setTexture:m.gamma_lut.gpuResourceID atIndex:1];
            [m.M4().ftable setSamplerState:(scaled_m4 ? m.present_linear : m.present_nearest).gpuResourceID atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            m.MarkUse(rt_handle);
            m.M4().drawable = drawable; // waitForDrawable / commit / signalDrawable / present
            m.M4().drawable_min_duration = m.drawables.MinPresentDuration();
            if (m.present_readback) m.last_present = dst;
            m.Commit(m.present_readback);
            m.drawables.Prefetch();
            return true;
        }
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = dst;
        pass.colorAttachments[0].loadAction = load;
        pass.colorAttachments[0].clearColor = black;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        // Same command queue as the draws: Metal orders it after everything recorded on the target.
        id<MTLCommandBuffer> cmd = m.OffscreenCommands();
        id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:m.present_pipeline];
        if (!geo.plain) { [enc setViewport:geo.viewport]; [enc setScissorRect:geo.scissor]; }
        [enc setFragmentTexture:rt.color atIndex:0];
        [enc setFragmentTexture:m.gamma_lut atIndex:1];
        const bool scaled = geo.scaled; // Retina / resized window / source rect
        [enc setFragmentSamplerState:scaled ? m.present_linear : m.present_nearest atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        m.MarkUse(rt_handle);
        const double min_duration = m.drawables.MinPresentDuration();
        if (min_duration > 0.0) [cmd presentDrawable:drawable afterMinimumDuration:min_duration];
        else [cmd presentDrawable:drawable];
        if (m.present_readback) m.last_present = dst;
        m.Commit(m.present_readback);
        m.drawables.Prefetch();
    }
    return true;
}

void MetalBackend::SetGammaRamp(const uint16_t* ramp) {
    if (!impl_ || !impl_->device) return;
    Impl& m = *impl_;
    const bool custom = ramp != nullptr;
    if (custom == m.gamma_custom && (!custom || std::memcmp(m.gamma_ramp, ramp, sizeof(m.gamma_ramp)) == 0) && m.gamma_lut) return;
    m.gamma_custom = custom;
    if (custom) std::memcpy(m.gamma_ramp, ramp, sizeof(m.gamma_ramp));
    @autoreleasepool {
        m.RebuildGammaLut();
    }
}

void MetalBackend::SetPresentReadback(bool on) {
    if (!impl_) return;
    impl_->present_readback = on;
    if (!on) impl_->last_present = nil;
    if (impl_->present_layer && impl_->present_layer.framebufferOnly != !on) {
        impl_->present_layer.framebufferOnly = !on;
        impl_->drawables.Discard(); // a prefetched drawable keeps the old framebufferOnly
    }
}

bool MetalBackend::ReadLastPresented(uint32_t* argb, uint32_t w, uint32_t h) {
    if (!impl_ || !argb || !impl_->last_present) return false;
    id<MTLTexture> t = impl_->last_present;
    if (t.width != w || t.height != h || t.pixelFormat != MTLPixelFormatBGRA8Unorm) return false;
    [t getBytes:argb bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    return true;
}

void MetalBackend::SetShaderCacheDir(const std::string& dir) {
    if (!impl_) return;
    @autoreleasepool {
        impl_->SaveArchive();
    }
    impl_->ResetArchiveStore();
    impl_->cache_resolved = true;
    impl_->cache_root = shader_cache::Disabled() ? "" : dir;
    impl_->pso_list_open = false;
    impl_->prepared_root.clear();
    @autoreleasepool {
        impl_->Prepare(); // no-op until the device and library exist
    }
}

void MetalBackend::PreparePipelines() {
    if (!impl_) return;
    @autoreleasepool {
        impl_->Prepare();
    }
}

void MetalBackend::SetPrepareProgressCallback(PrepareProgressFn fn) {
    if (impl_) impl_->prepare_progress = std::move(fn);
}

std::string MetalBackend::ShaderCacheDir() const {
    return impl_ ? impl_->CacheRoot() : std::string();
}

void MetalBackend::SaveShaderCache() {
    if (!impl_) return;
    @autoreleasepool {
        impl_->SaveArchive();
    }
}

GpuShaderCacheStats MetalBackend::ShaderCacheStats() const {
    return impl_ ? impl_->cache_stats : GpuShaderCacheStats{};
}

int MetalBackend::PsoCompilesInFlight() const {
    return impl_ ? impl_->async_inflight->load(std::memory_order_relaxed) : 0;
}

std::string MetalBackend::DeviceName() const {
    if (!impl_ || !impl_->device) {
        return "Unknown Metal Device";
    }
    return impl_->device.name.UTF8String;
}

uint64_t MetalBackend::RecommendedVramBytes() const {
    if (!impl_ || !impl_->device) {
        return kMax32BitReportedVramBytes;
    }
    constexpr uint64_t kMax32BitVram = kMax32BitReportedVramBytes;
    const uint64_t real_vram = static_cast<uint64_t>(impl_->device.recommendedMaxWorkingSetSize);
    return real_vram > 0 ? std::min(real_vram, kMax32BitVram) : kMax32BitVram;
}

} // namespace macky
