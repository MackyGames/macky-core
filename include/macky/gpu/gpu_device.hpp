#pragma once

#include "macky/gpu/gpu_types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace macky::prep {
class CompileGuard;
}

namespace macky::gpu {

// Neutral GPU core over Metal 4 (docs/dxmt-metal4-estudio.md, section 2).
// Pure C++17: no Objective-C, no Metal and no Direct3D types. The implementation
// lives in src/render_core/gpu/gpu_metal4.mm (Objective-C++ with ARC).
//
// Threading: a GpuDevice and the command lists it hands out are single-threaded. GpuCompiler is
// the exception: CompileMsl, LoadLibrary and GetPipeline may run on several threads at once (the
// pipeline prepare step); the archive calls must not overlap a compile (Metal crashes when a
// serializer flushes while another thread compiles, NX2Apple/MacNativeGames).
// Lifetime: every object returned by GpuDevice/GpuCompiler is owned by the device.
//
// Residency: one long-lived MTLResidencySet on the queue holds every allocation. VIvid keeps a
// set per heap only on Macs with >= 32 GiB and binds per encoder (useResource) below that,
// because Xbox titles map ~17 GB of pools (crates/victory-metal/src/metal.rs L443-466). That does
// not carry over here: MTL4 encoders have no useResource (Metal 4 binds residency per queue or
// per command buffer only) and our titles (AoM, Sims 2) stay far below the working set. The
// device logs recommendedMaxWorkingSetSize at creation and warns once if the resident bytes pass
// it; per-command-buffer sets are the step to take if that warning ever shows up.

// Binding layout shared by every pipeline (argument table slots).
constexpr uint32_t kMaxBufferSlots = 31;        // MTL4ArgumentTable maxBufferBindCount
constexpr uint32_t kVertexBufferBase = 16;      // stream N binds at buffer(kVertexBufferBase + N)
constexpr uint32_t kMaxVertexStreams = 15;      // 16..30
constexpr uint32_t kMaxTextureSlots = 16;
constexpr uint32_t kMaxSamplerSlots = 16;
constexpr uint32_t kFramesInFlight = 3;
constexpr uint32_t kMaxOcclusionQueries = 4096; // 8-byte counters in one device visibility buffer

// ---- Resources (hot data in public fields; Metal objects are private) ------------------------
struct GpuBuffer {
    uint64_t gpu_address = 0;
    void* cpu = nullptr;          // nullptr when the buffer is GPU-only (Private)
    size_t size = 0;
};

struct GpuTexture {
    uint64_t resource_id = 0;       // MTLResourceID, bound directly into argument tables
    uint64_t srgb_resource_id = 0;  // sRGB view when desc.srgb_view (0 otherwise)
    GpuTextureDesc desc{};
};

struct GpuSampler {
    uint64_t resource_id = 0;     // cached per GpuSamplerDesc, lives as long as the device
};

struct GpuDepthStencilState;      // cached per GpuDepthStencilDesc
struct GpuShader;                 // MTLLibrary + entry point, keyed by hash
struct GpuPipeline;               // MTLRenderPipelineState, cached per GpuPipelineDesc
struct GpuComputePipeline;        // MTLComputePipelineState + threads per threadgroup, cached per shader

struct GpuAllocation {
    void* cpu = nullptr;
    uint64_t gpu_address = 0;
};

// Memory that placed resources share (D3D12 heaps). A buffer heap is one MTLBuffer: a placed
// buffer is a range of it (gpu_address = heap gpu_address + offset), so buffers at overlapping
// offsets alias exactly, GPU addresses included. A texture heap is an MTLHeap of type Placement:
// textures land at the offset given (aligned to TextureSizeAndAlign) and alias whatever else
// covers those bytes. The heap is resident as a whole; its placed resources are not added again.
enum class GpuHeapKind : uint8_t {
    Buffers = 0,   // private MTLBuffer (D3D12 DEFAULT heaps that hold buffers)
    SharedBuffers, // CPU-visible MTLBuffer (UPLOAD / READBACK heaps)
    Textures,      // private MTLHeap, MTLHeapTypePlacement
};

struct GpuHeap {
    GpuHeapKind kind = GpuHeapKind::Buffers;
    size_t size = 0;
    uint64_t gpu_address = 0;   // buffer heaps
    void* cpu = nullptr;        // SharedBuffers heaps
};

struct GpuSizeAndAlign {
    uint64_t size = 0;
    uint64_t align = 0;
};

// One region of a texture subresource for copies. `slice` is the array layer (0 for Tex3D, whose
// depth range is z..z+d); `stencil` picks the stencil plane of a depth-stencil format (otherwise
// the depth or colour data). Sizes are in texels; for block-compressed formats they may stop at the
// mip edge instead of a block boundary.
struct GpuTextureRegion {
    uint32_t level = 0;
    uint32_t slice = 0;
    uint32_t x = 0, y = 0, z = 0;
    uint32_t w = 1, h = 1, d = 1;
    bool stencil = false;
};

// ---- Render pass ----------------------------------------------------------------------------
struct GpuRenderPassDesc {
    struct Color {
        GpuTexture* tex = nullptr;
        bool clear = false;       // true -> loadAction = Clear, false -> Load
        float rgba[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        bool store = true;
    };
    Color color[8]{};
    uint8_t color_count = 0;
    GpuTexture* depth_stencil = nullptr;
    bool clear_depth = false;
    bool clear_stencil = false;
    float depth = 1.0f;
    uint8_t stencil = 0;
};

class GpuDevice;
class GpuPresenter;

// ---- Ring buffer: 4 MB blocks, 256 B aligned, recycled by timeline ---------------------------
class GpuRingBuffer {
public:
    ~GpuRingBuffer();
    GpuRingBuffer(const GpuRingBuffer&) = delete;
    GpuRingBuffer& operator=(const GpuRingBuffer&) = delete;

    // CPU-visible, GPU-addressable scratch memory valid until the GPU passes the
    // timeline of the Submit that follows this call. Requests larger than a block
    // get a dedicated block that is released (not recycled) when retired.
    GpuAllocation Allocate(size_t bytes, size_t align = 256);

    // Closes every block this ring (one per command list) used since its last Retire; they return
    // to the device pool once CompletedValue() >= t. GpuDevice::Submit calls this for you.
    void Retire(GpuTimeline t);

    // Diagnostics (tests and telemetry), over the device pool shared by every list.
    size_t BlockCount() const;       // blocks alive (in use + retired + free)
    size_t FreeBlockCount() const;   // blocks ready for reuse

    static constexpr size_t kBlockSize = 4u * 1024u * 1024u;

private:
    friend class GpuDevice;
    struct Impl;
    explicit GpuRingBuffer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// ---- Compiler: MTL4Compiler, MTLMathModeSafe -------------------------------------------------
class GpuCompiler {
public:
    ~GpuCompiler();
    GpuCompiler(const GpuCompiler&) = delete;
    GpuCompiler& operator=(const GpuCompiler&) = delete;

    // Compiles MSL source and keeps the entry point under `hash`. Returns the cached
    // shader if `hash` was already compiled. nullptr on compile error (logged).
    GpuShader* CompileMsl(const std::string& msl, const char* entry, uint64_t hash);
    // Loads a compiled Metal library (metallib bytes, e.g. from Metal Shader Converter) and keeps
    // `entry` under `hash`, like CompileMsl. The hash must identify the bytes (translation key).
    GpuShader* LoadLibrary(const void* metallib, size_t size, const char* entry, uint64_t hash);
    bool HasShader(uint64_t hash) const;

    // Pipeline for desc.vertex_shader / desc.fragment_shader (shader hashes). Cached.
    // desc.specialization != 0 is passed as function constant uint at index 0.
    // nullptr on failure; `why` (optional) then says why: a remembered verdict of the compile
    // guard (prep::RememberedReason; a remembered Metal refusal reads "gpu pipeline build failed
    // (remembered)"), "compile timed out" or "gpu pipeline build failed". With a guard, a Metal
    // refusal is recorded (key GuardKey, reason with Metal's message, this macOS build only).
    GpuPipeline* GetPipeline(const GpuPipelineDesc& desc, std::string* why = nullptr);
    // Geometry / tessellation emulation pipeline (GpuEmulationPipelineDesc): a mesh pipeline,
    // drawn only with GpuCommandList::DrawEmulated. Same cache, archive store and compile guard as
    // GetPipeline (identity EmulationPipelineIdentity, guard key "mpso:<hex>").
    GpuPipeline* GetEmulationPipeline(const GpuEmulationPipelineDesc& desc, std::string* why = nullptr);
    static uint64_t EmulationPipelineIdentity(const GpuEmulationPipelineDesc& desc);

    // Crash memory and the 60 s cap around pipeline compiles (macky::prep, shader_prep.hpp). With a
    // guard set, a pipeline that is neither cached nor in an archive is compiled on a helper thread
    // inside guard->Run (marker on disk while it runs; the caller waits at most
    // prep::CompileGuard::kCapSeconds, then records a "timeout" verdict), and a key with a verdict
    // for this macOS build is not compiled at all. Keys: GuardKey(desc). nullptr: no guard (the
    // plain synchronous compile). Set it before the first GetPipeline.
    void SetCompileGuard(std::shared_ptr<prep::CompileGuard> guard);
    static std::string GuardKey(const GpuPipelineDesc& desc);   // "pso:<PipelineIdentity hex>"

    // Compute pipeline for `shader` (a CompileMsl / LoadLibrary hash) with the threadgroup size the
    // shader declares ([numthreads], from the converter's reflection). Cached per (shader, size).
    // Same path as GetPipeline: the indexed archive segment that names it (identity
    // ComputePipelineIdentity), the compile guard's verdicts (key ComputeGuardKey, "cpso:<hex>"),
    // then a guarded compile captured for the next segment. nullptr on failure, `why` (optional)
    // then says why ("gpu compute pipeline build failed", "... (remembered)", "compile timed out").
    GpuComputePipeline* GetComputePipeline(uint64_t shader, const uint32_t threads_per_group[3],
                                           std::string* why = nullptr);
    static uint64_t ComputePipelineIdentity(uint64_t shader, const uint32_t threads_per_group[3]);
    static std::string ComputeGuardKey(uint64_t shader, const uint32_t threads_per_group[3]);

    size_t PrecompiledCount() const;   // render pipelines built so far

    // Pipeline cache on disk (MTL4Archive). The compiler captures the binaries of every
    // pipeline it builds (MTL4PipelineDataSetSerializer); SerializeArchive writes them to
    // `path` atomically (path.tmp, fsync, rename). OpenArchive adds an archive written by a
    // previous run to the lookup list so GetPipeline skips the backend compile on a hit.
    // Both return false (logged) on error; a stale or foreign archive only costs a miss.
    // OpenArchive'd files have no index: each is asked directly for pipelines no indexed segment
    // holds (keep them few; the indexed store below is the path for growing caches).
    bool OpenArchive(const std::string& path);
    bool SerializeArchive(const std::string& path);
    size_t ArchiveCount() const;       // archives opened so far (OpenArchive + indexed segments)
    size_t ArchiveHitCount() const;    // pipelines created straight from an archive segment
    int CompilesInFlight() const;      // guarded Metal compiles running now (dev console counter)

    // Indexed archive store (the D3D9 backend's design over MTL4Archive, metal_backend.mm
    // "Pipeline archive store"): `dir` holds write-once segments NNNNN-<count>.mtl4archive, each
    // with a <segment>.keys index (first line: stamp = macOS build | GPU | `stamp`, then one
    // pipeline identity per line). A pipeline the index names is created from THAT segment only;
    // one no index names asks no archive. Segments with another stamp, a damaged index or a file
    // that is not a Mach-O are removed (their pipelines come back from the pipeline list).
    // `stamp` should carry whatever changes the binaries (translator / converter identity).
    bool OpenArchiveStore(const std::string& dir, const std::string& stamp);
    // Writes the pipelines built since the last flush that no segment holds as one new segment.
    // Must not overlap a compile. False when nothing was written (nothing new, an error, or a
    // compile past the cap still running in Metal: logged; the next flush writes them).
    bool FlushArchiveStore();
    size_t ArchiveSegmentCount() const;
    bool ArchiveHasPipeline(const GpuPipelineDesc& desc) const;
    bool ArchiveHasComputePipeline(uint64_t shader, const uint32_t threads_per_group[3]) const;
    // Identity of a pipeline in the store: its desc (shader hashes name content) digested.
    static uint64_t PipelineIdentity(const GpuPipelineDesc& desc);

private:
    friend class GpuDevice;
    friend class GpuPresenter;
    struct Impl;
    explicit GpuCompiler(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// ---- Command list: MTL4CommandBuffer + encoders + MTL4ArgumentTable --------------------------
class GpuCommandList {
public:
    ~GpuCommandList();
    GpuCommandList(const GpuCommandList&) = delete;
    GpuCommandList& operator=(const GpuCommandList&) = delete;

    void BeginRenderPass(const GpuRenderPassDesc& desc);
    void SetPipeline(GpuPipeline* pipeline);
    // front_ref / back_ref: stencil reference per face (D3DRS_STENCILREF feeds both).
    void SetDepthStencil(GpuDepthStencilState* state, uint32_t front_ref, uint32_t back_ref);
    // Dynamic rasterizer state. Metal resets it at every render pass: call after BeginRenderPass.
    // `winding` is the front face; depth_bias is in depth units, slope_bias scales the slope.
    void SetRasterState(GpuCull cull, GpuWinding winding, float depth_bias, float slope_bias, bool wireframe);
    void SetBlendColor(const float rgba[4]);
    void SetViewport(const float xywh_znear_zfar[6]);
    void SetScissor(int32_t x, int32_t y, uint32_t w, uint32_t h);
    void SetVertexBuffer(uint32_t stream, uint64_t gpu_address, uint32_t stride);
    // stages: kStageVertex / kStageFragment / kStageCompute (each stage has its own table).
    // kStageObject / kStageMesh share one table (emulation pipelines), which also receives every
    // kStageVertex binding: root arguments bound for the vertex stage reach the VS of an emulated
    // pipeline (object stage) and its DS / GS (mesh stage) the same way.
    void SetBuffer(uint8_t stages, uint32_t slot, uint64_t gpu_address);
    // use_srgb binds srgb_resource_id (falls back to resource_id when there is no view).
    void SetTexture(uint8_t stages, uint32_t slot, const GpuTexture* tex, bool use_srgb = false);
    void SetSampler(uint8_t stages, uint32_t slot, const GpuSampler* sampler);
    // base_instance: the first instance_id ([[instance_id]] counts from it, D3D12 StartInstanceLocation).
    void Draw(uint32_t first, uint32_t count, uint32_t instances = 1, uint32_t base_instance = 0);
    void DrawIndexed(uint64_t index_address, bool index32, uint32_t count, int32_t base_vertex,
                     uint32_t instances = 1, uint32_t base_instance = 0);
    // Indirect draws: `args` (4-byte aligned GPU address) holds MTLDrawPrimitivesIndirectArguments /
    // MTLDrawIndexedPrimitivesIndirectArguments, the layouts of D3D12_DRAW_ARGUMENTS /
    // D3D12_DRAW_INDEXED_ARGUMENTS. Indexed: the index buffer starts at `index_address` and is
    // `index_bytes` long; the arguments' start index is relative to it.
    void DrawIndirect(uint64_t args);
    void DrawIndexedIndirect(uint64_t index_address, bool index32, uint64_t index_bytes, uint64_t args);
    // Draw with an emulation pipeline (GetEmulationPipeline, bound with SetPipeline): the object
    // threadgroup grid and the IRRuntimeDrawParams / IRRuntimeDrawInfo at object/mesh buffers 4 and
    // 5 as metal_irconverter_runtime.h computes them, IRRuntimeVertexBuffers at buffer 6.
    void DrawEmulated(const GpuEmulatedDraw& draw);
    void EndRenderPass();

    // ---- Compute (outside a render pass) ----
    // Compute work shares the transfer encoder (an MTL4ComputeCommandEncoder), so it stays in
    // recording order with copies and, through the pass-boundary barriers, with render passes.
    // Inside the encoder Metal 4 overlaps commands: a dispatch after a transfer (and a transfer after
    // a dispatch) gets a barrier here; dispatch after dispatch only through Barrier(), as D3D12 asks
    // for a UAV barrier between them.
    void SetComputePipeline(GpuComputePipeline* pipeline);
    void Dispatch(uint32_t groups_x, uint32_t groups_y, uint32_t groups_z);
    // `args` holds MTLDispatchThreadgroupsIndirectArguments (= D3D12_DISPATCH_ARGUMENTS).
    void DispatchIndirect(uint64_t args);
    // GPU-side copy of indirect arguments for a count buffer (D3D12 ExecuteIndirect): record i of
    // `max_count` at src + i * src_stride (arg_bytes, 4-aligned) goes to dst + i * arg_bytes when
    // i < *(uint32_t*)count_address, and as zeros otherwise (a zero draw / dispatch does nothing).
    // Runs in order on the GPU, with barriers so later indirect commands read the result.
    void CompactIndirectArguments(uint64_t dst, uint64_t src, uint32_t src_stride, uint32_t arg_bytes,
                                  uint32_t max_count, uint64_t count_address);

    // Fills (D3D12 ClearUnorderedAccessView*). Compute work of the transfer encoder, in recording
    // order, with barriers on both sides (earlier transfers and dispatches finish first; later ones
    // see the result). FillBuffer writes the 32-bit `pattern` over [dst, dst + bytes) (both 4-byte
    // aligned; fillBuffer when its four bytes are equal, a kernel otherwise). FillBufferElements
    // writes `count` elements of 1, 2, 4, 8 or 16 bytes from `dst` (aligned to the element, 4 at
    // most), each the low bytes of `pattern`: a typed buffer view. FillTexture writes
    // `value` into texels [x, x + w) x [y, y + h) of `level`, array layers (Tex3D: depth slices)
    // [slice, slice + slices). `value` is in the texture's sample type: raw uint4 for the integer
    // formats (R8Uint, R16Uint, R32Uint), float4 bits otherwise (Metal converts to the format).
    // The texture needs kUsageStorage; block-compressed and depth formats are refused (false).
    void FillBuffer(uint64_t dst, size_t bytes, uint32_t pattern);
    void FillBufferElements(uint64_t dst, uint32_t count, uint32_t element_bytes, const uint32_t pattern[4]);
    bool FillTexture(GpuTexture* tex, uint32_t level, uint32_t slice, uint32_t slices, uint32_t x, uint32_t y,
                     uint32_t w, uint32_t h, const uint32_t value[4]);

    // Occlusion query `index` (< kMaxOcclusionQueries) counts samples passing depth/stencil
    // between Begin and End (MTLVisibilityResultModeCounting). It may span render passes of
    // the same command list; one query is active at a time. The caller must not reuse an index still in flight.
    // Read the result with GpuDevice::ReadOcclusionResult.
    void BeginOcclusionQuery(uint32_t index);
    void EndOcclusionQuery();

    // Transfer commands (outside a render pass).
    // `slice` is the array layer or cube face (+X, -X, +Y, -Y, +Z, -Z); 0 for Tex3D, whose
    // depth slices come from slice_pitch.
    void UploadTexture(GpuTexture* tex, uint32_t level, uint32_t slice, GpuAllocation src,
                       uint32_t pitch, uint32_t slice_pitch);
    // Fills mips 1..N-1 from mip 0 (color-filterable formats; not BC).
    void GenerateMipmaps(GpuTexture* tex);
    void CopyBuffer(uint64_t dst, uint64_t src, size_t bytes);
    // Region copies between buffers (GPU addresses of this device) and textures, in the order they
    // are recorded relative to the render passes around them (each transfer encoder opens with a
    // queue barrier). `pitch` is the bytes of one row of texels (of 4x4 blocks for BC) and
    // `image_pitch` of one depth slice (Tex3D; ignored otherwise). Commands of one transfer encoder
    // may overlap: a copy that reads what an earlier one wrote needs Barrier(kStageBlit, kStageBlit).
    void CopyBufferToTexture(uint64_t src, uint32_t pitch, uint32_t image_pitch, GpuTexture* dst,
                             const GpuTextureRegion& region);
    void CopyTextureToBuffer(GpuTexture* src, const GpuTextureRegion& region, uint64_t dst, uint32_t pitch,
                             uint32_t image_pitch);
    // `src_region` of `src` into `dst` at (dst_level, dst_slice, dst_x, dst_y, dst_z). Same pixel
    // format, the sRGB / linear pair of a texture with srgb_view (its view is used), or two
    // uncompressed formats of one texel size, whose bits are copied (D32Float -> R32Float).
    void CopyTextureToTexture(GpuTexture* src, const GpuTextureRegion& src_region, GpuTexture* dst,
                              uint32_t dst_level, uint32_t dst_slice, uint32_t dst_x, uint32_t dst_y, uint32_t dst_z);
    // Every level and slice; same type, size, sample count and format.
    void CopyTexture(GpuTexture* src, GpuTexture* dst);
    // Copies `level` / `slice` into `dst` (rows of dst_pitch bytes) once the GPU passes
    // the timeline of the Submit that carries this list. `dst` must stay valid until
    // Wait() on that timeline (or a later BeginFrame) returns. Uncompressed formats only.
    void ReadbackTexture(GpuTexture* tex, void* dst, size_t dst_pitch, uint32_t level = 0, uint32_t slice = 0);

    // Queue barrier applied at the start of the next encoder (or now, if one is open).
    // Encoders already get a conservative barrier at every pass boundary.
    void Barrier(uint8_t after_stages, uint8_t before_stages);

    GpuRingBuffer& Ring();

private:
    friend class GpuDevice;
    friend class GpuPresenter;
    struct Impl;
    explicit GpuCommandList(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// ---- Device ---------------------------------------------------------------------------------
class GpuDevice {
public:
    // nullptr if there is no Metal 4 capable GPU (MTLGPUFamilyMetal4).
    static std::unique_ptr<GpuDevice> Create();
    ~GpuDevice();
    GpuDevice(const GpuDevice&) = delete;
    GpuDevice& operator=(const GpuDevice&) = delete;

    GpuBuffer* CreateBuffer(size_t bytes, bool cpu_visible);
    // CPU-visible buffer over caller memory (newBufferWithBytesNoCopy, no deallocator): `host`
    // and `bytes` must be multiples of HostPageSize(). The caller keeps the memory alive until
    // the deferred Destroy has run (CompletedValue() past the Submit after Destroy).
    // nullptr if Metal refuses it.
    GpuBuffer* CreateBufferNoCopy(void* host, size_t bytes);
    static size_t HostPageSize();
    GpuTexture* CreateTexture(const GpuTextureDesc& desc);
    // Placed resources (see GpuHeap). nullptr when Metal refuses (offset not aligned, range past the
    // heap, wrong heap kind). `bytes` of a buffer heap is rounded up to 16. A placed buffer has the
    // heap's storage (cpu != nullptr in SharedBuffers heaps) and needs no residency of its own.
    GpuHeap* CreateHeap(GpuHeapKind kind, size_t bytes);
    // SharedBuffers heap over caller memory, like CreateBufferNoCopy (same rules and lifetime).
    GpuHeap* CreateHeapNoCopy(void* host, size_t bytes);
    GpuBuffer* CreatePlacedBuffer(GpuHeap* heap, size_t offset, size_t bytes);
    GpuTexture* CreatePlacedTexture(GpuHeap* heap, size_t offset, const GpuTextureDesc& desc);
    // Names a resource in Metal captures (gpucapture / gpudebug, Xcode). A placed buffer shares its
    // heap's MTLBuffer: the label of the last one named stays.
    void SetLabel(GpuBuffer* buffer, const char* name);
    void SetLabel(GpuTexture* tex, const char* name);
    std::string LabelOf(const GpuTexture* tex) const;
    // Bytes from a GPU address to the end of the allocation that holds it (0: none), and its host pointer when the
    // memory is CPU visible.
    size_t AddressableBytes(uint64_t gpu_address, void** cpu = nullptr) const;
    // View of `tex` (newTextureViewWithPixelFormat:textureType:levels:slices:), cached on it: the
    // same desc returns the same view, and the views go with the texture (Destroy). The view's desc
    // is the view's (format, type, base level size, level count, slice count in depth); it can be
    // bound, rendered to and written like any texture, but not destroyed on its own. A desc that
    // covers the whole texture as it is returns `tex`. nullptr if Metal refuses (format of another
    // size class, or a reinterpretation without GpuTextureDesc::format_views) or the range is out.
    GpuTexture* GetTextureView(GpuTexture* tex, const GpuTextureViewDesc& desc);
    // Makes a texture created without GpuTextureDesc::format_views accept views in `format`: when that takes the flag,
    // its Metal texture is replaced by one that has it (always its own allocation), with the contents of the work
    // already committed to the GPU. `tex` and its views stay valid; their resource ids change and `moved` gets each
    // (old, new) pair, for whoever wrote them in a descriptor. True if the texture was replaced.
    bool AllowFormatViews(GpuTexture* tex, GpuFormat format, std::vector<std::pair<uint64_t, uint64_t>>* moved);
    // Typed buffer view (HLSL Buffer<T> / RWBuffer<T>): a texture buffer of `format` over `elements`
    // elements of `buffer` from byte `offset`, as Metal Shader Converter reads it
    // (IRDescriptorTableSetBufferView). Metal wants the texture at a 16-byte aligned offset, so the
    // texture starts below `offset` and `*first_element` says how many elements to skip (the
    // metadata's texture view offset). Cached on the buffer; 0 if Metal refuses.
    uint64_t GetTextureBufferView(GpuBuffer* buffer, uint64_t offset, GpuFormat format, uint32_t elements,
                                  uint32_t* first_element);
    // Size and alignment a texture needs inside a Textures heap ({0, 0} if Metal cannot create it).
    GpuSizeAndAlign TextureSizeAndAlign(const GpuTextureDesc& desc) const;
    bool SupportsSampleCount(uint32_t count) const;
    GpuSampler* GetSampler(const GpuSamplerDesc& desc);
    GpuDepthStencilState* GetDepthStencil(const GpuDepthStencilDesc& desc);
    // Deferred: released (and removed from the residency set) once the GPU passes the
    // next Submit. Safe to call while the resource is still in flight.
    void Destroy(GpuBuffer* buffer);
    void Destroy(GpuTexture* texture);
    // Deferred like the others. Placed resources go first (they reference the heap's memory).
    void Destroy(GpuHeap* heap);

    GpuCompiler& Compiler();

    // Waits for the frame slot (kFramesInFlight in flight) and collects idle command allocators.
    void BeginFrame();
    // Several lists may be open (begun, not submitted) at once, in any number: each holds its own
    // MTL4CommandAllocator from a device pool and its own ring view. Submit them in any order.
    GpuCommandList* BeginCommandList();
    // Commit + signalEvent(timeline). `hold`: the list may wait for the next ones and go with them in one commit, until
    // Flush, a Submit without `hold` or a Wait for it; its timeline does not advance before that.
    GpuTimeline Submit(GpuCommandList* list, bool hold = false);
    void Flush(bool only_if_idle = false);       // held lists go now, or only when the GPU has nothing else to do
    GpuTimeline CompletedValue() const;          // MTLSharedEvent.signaledValue
    GpuTimeline SubmittedValue() const;          // timeline of the last Submit
    // From any thread: whether the GPU is past `t`, after waiting for it up to `ms`. Delivers nothing.
    bool WaitReached(GpuTimeline t, uint32_t ms) const;
    void Wait(GpuTimeline t);                    // readback and tests only
    // macOS revoked this process's GPU access after repeated hangs: nothing submitted runs any more. CompletedValue()
    // then answers SubmittedValue(), so no wait hangs. There is no way back within the process.
    bool Lost() const;
    void SimulateLossForTest();                  // submissions from here on fail, as after a revocation

    std::string Name() const;
    uint64_t RecommendedWorkingSet() const;
    bool SupportsBC() const;

    size_t PendingDestroyCount() const;          // diagnostics: deferred releases not yet done
    size_t CommandAllocatorCount() const;        // diagnostics: MTL4CommandAllocators in the pool
    size_t RingBlockCount() const;               // diagnostics: ring blocks alive (all lists)

    // GPU feedback of every Submit (MTL4CommitOptions feedback handler, runs on a Metal thread).
    struct Feedback {
        uint64_t completed = 0;      // command buffers whose feedback arrived
        uint64_t errors = 0;         // of those, failed on the GPU (each logged, first 16 in full)
        double gpu_ms_last = 0.0;    // GPUEndTime - GPUStartTime of the last one
        double gpu_ms_total = 0.0;
    };
    Feedback GetFeedback() const;

    // Samples counted by occlusion query `index`. false while the Submit that ended it has not
    // completed on the GPU (or the query was never ended).
    bool ReadOcclusionResult(uint32_t index, uint64_t* samples) const;

    struct Impl;

private:
    friend class GpuPresenter;
    explicit GpuDevice(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace macky::gpu
