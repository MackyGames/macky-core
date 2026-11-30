#pragma once

#include "macky/gpu/gpu_types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace macky::gpu {

// Neutral GPU core over Metal 4 (docs/dxmt-metal4-estudio.md, section 2).
// Pure C++17: no Objective-C, no Metal and no Direct3D types. The implementation
// lives in src/render_core/gpu/gpu_metal4.mm (Objective-C++ with ARC).
//
// Threading: a GpuDevice and the command lists it hands out are single-threaded.
// Lifetime: every object returned by GpuDevice/GpuCompiler is owned by the device.

// Binding layout shared by every pipeline (argument table slots).
constexpr uint32_t kMaxBufferSlots = 31;        // MTL4ArgumentTable maxBufferBindCount
constexpr uint32_t kVertexBufferBase = 16;      // stream N binds at buffer(kVertexBufferBase + N)
constexpr uint32_t kMaxVertexStreams = 15;      // 16..30
constexpr uint32_t kMaxTextureSlots = 16;
constexpr uint32_t kMaxSamplerSlots = 16;
constexpr uint32_t kFramesInFlight = 3;

// ---- Resources (hot data in public fields; Metal objects are private) ------------------------
struct GpuBuffer {
    uint64_t gpu_address = 0;
    void* cpu = nullptr;          // nullptr when the buffer is GPU-only (Private)
    size_t size = 0;
};

struct GpuTexture {
    uint64_t resource_id = 0;     // MTLResourceID, bound directly into argument tables
    GpuTextureDesc desc{};
};

struct GpuSampler {
    uint64_t resource_id = 0;     // cached per GpuSamplerDesc, lives as long as the device
};

struct GpuDepthStencilState;      // cached per GpuDepthStencilDesc
struct GpuShader;                 // MTLLibrary + entry point, keyed by hash
struct GpuPipeline;               // MTLRenderPipelineState, cached per GpuPipelineDesc

struct GpuAllocation {
    void* cpu = nullptr;
    uint64_t gpu_address = 0;
};

// ---- Render pass ----------------------------------------------------------------------------
struct GpuRenderPassDesc {
    struct Color {
        GpuTexture* tex = nullptr;
        bool clear = false;       // true -> loadAction = Clear, false -> Load
        float rgba[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        bool store = true;
    };
    Color color[4]{};
    uint8_t color_count = 0;
    GpuTexture* depth_stencil = nullptr;
    bool clear_depth = false;
    bool clear_stencil = false;
    float depth = 1.0f;
    uint8_t stencil = 0;
};

class GpuDevice;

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

    // Closes every block used since the last Retire; they return to the free list
    // once CompletedValue() >= t. GpuDevice::Submit calls this for you.
    void Retire(GpuTimeline t);

    // Diagnostics (tests and telemetry).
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

    // Pipeline for desc.vertex_shader / desc.fragment_shader (shader hashes). Cached.
    // desc.specialization != 0 is passed as function constant uint at index 0.
    GpuPipeline* GetPipeline(const GpuPipelineDesc& desc);

    size_t PrecompiledCount() const;   // render pipelines built so far

private:
    friend class GpuDevice;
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
    void SetDepthStencil(GpuDepthStencilState* state, uint32_t front_ref, uint32_t back_ref);
    void SetViewport(const float xywh_znear_zfar[6]);
    void SetScissor(int32_t x, int32_t y, uint32_t w, uint32_t h);
    void SetVertexBuffer(uint32_t stream, uint64_t gpu_address, uint32_t stride);
    void SetBuffer(uint8_t stages, uint32_t slot, uint64_t gpu_address);
    void SetTexture(uint8_t stages, uint32_t slot, const GpuTexture* tex);
    void SetSampler(uint8_t stages, uint32_t slot, const GpuSampler* sampler);
    void Draw(uint32_t first, uint32_t count, uint32_t instances = 1);
    void DrawIndexed(uint64_t index_address, bool index32, uint32_t count, int32_t base_vertex,
                     uint32_t instances = 1);
    void EndRenderPass();

    // Transfer commands (outside a render pass).
    void UploadTexture(GpuTexture* tex, uint32_t level, uint32_t slice, GpuAllocation src,
                       uint32_t pitch, uint32_t slice_pitch);
    void CopyBuffer(uint64_t dst, uint64_t src, size_t bytes);
    // Copies mip 0 / slice 0 into `dst` (rows of dst_pitch bytes) once the GPU passes
    // the timeline of the Submit that carries this list. `dst` must stay valid until
    // Wait() on that timeline (or a later BeginFrame) returns. Uncompressed formats only.
    void ReadbackTexture(GpuTexture* tex, void* dst, size_t dst_pitch);

    // Queue barrier applied at the start of the next encoder (or now, if one is open).
    // Encoders already get a conservative barrier at every pass boundary.
    void Barrier(uint8_t after_stages, uint8_t before_stages);

    GpuRingBuffer& Ring();

private:
    friend class GpuDevice;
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
    GpuTexture* CreateTexture(const GpuTextureDesc& desc);
    GpuSampler* GetSampler(const GpuSamplerDesc& desc);
    GpuDepthStencilState* GetDepthStencil(const GpuDepthStencilDesc& desc);
    // Deferred: released (and removed from the residency set) once the GPU passes the
    // next Submit. Safe to call while the resource is still in flight.
    void Destroy(GpuBuffer* buffer);
    void Destroy(GpuTexture* texture);

    GpuCompiler& Compiler();

    // Waits for the frame slot (kFramesInFlight in flight) and resets its allocator.
    void BeginFrame();
    GpuCommandList* BeginCommandList();
    GpuTimeline Submit(GpuCommandList* list);    // commit + signalEvent(timeline)
    GpuTimeline CompletedValue() const;          // MTLSharedEvent.signaledValue
    void Wait(GpuTimeline t);                    // readback and tests only

    std::string Name() const;
    uint64_t RecommendedWorkingSet() const;
    bool SupportsBC() const;

    size_t PendingDestroyCount() const;          // diagnostics: deferred releases not yet done

    struct Impl;

private:
    explicit GpuDevice(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace macky::gpu
