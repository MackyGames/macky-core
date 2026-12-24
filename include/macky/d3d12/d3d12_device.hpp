#pragma once

#include "macky/d3d12/d3d12_pso_list.hpp"
#include "macky/d3d12/d3d12_root_signature.hpp"
#include "macky/d3d12/d3d12_types.hpp"
#include "macky/d3d12/dxil_translator.hpp"
#include "macky/gpu/gpu_device.hpp"

#include <mutex>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace macky::dxgi {
class DxgiSwapChain;
}

namespace macky::d3d12 {

// Direct3D 12 frontend straight over macky::gpu (pure C++17, no implicit layer in between):
// a D3D12GraphicsCommandList records into a gpu::GpuCommandList as the app calls it, and
// D3D12CommandQueue::ExecuteCommandLists is gpu::GpuDevice::Submit.
// Objects are plain C++ owners instead of COM (std::unique_ptr; Release = destructor). The
// device must outlive everything it creates. Single-threaded, like gpu::GpuDevice.
//
// Root signatures and shader-visible descriptors follow Metal Shader Converter's explicit layout
// (see "Root arguments" below). Open (documented, not filled in): bundles, per-instance input data, rect clears,
// re-executing a closed list without Reset, D3D12_RESOURCE_BARRIER split barriers, command signatures
// that change root arguments or views per command.

class D3D12Device;
class D3D12GraphicsCommandList;
class D3D12CommandQueue;
class D3D12Fence;

// ---- Timestamps ---------------------------------------------------------------------------
// TIMESTAMP queries and GetClockCalibration read the CPU clock (as MetalHorizon's tsshim does):
// no GPU-side counter is exposed, so a value is taken when the query is recorded. Strictly
// increasing; `frequency` is what GetTimestampFrequency returns. The default clock is
// steady_clock in 10 MHz ticks; a host that has its own timeline (the x64 bridge: the guest's
// QueryPerformanceCounter) replaces `now`.
struct D3D12TimestampClock {
    std::function<uint64_t()> now;
    uint64_t frequency = 10000000;
    uint64_t Now();

private:
    uint64_t last_ = 0;
};

// ---- Query heap ---------------------------------------------------------------------------
// D3D12_QUERY_HEAP_TYPE: 0 OCCLUSION, 1 TIMESTAMP, 2 PIPELINE_STATISTICS, 3 SO_STATISTICS.
class D3D12QueryHeap {
public:
    uint32_t Type() const { return type_; }
    uint32_t Count() const { return count_; }

private:
    friend class D3D12Device;
    friend class D3D12GraphicsCommandList;
    D3D12QueryHeap(uint32_t type, uint32_t count, uint32_t occlusion_base)
        : type_(type), count_(count), occlusion_base_(occlusion_base), values_(count, 0) {}
    uint32_t type_, count_;
    uint32_t occlusion_base_;           // first visibility slot of an OCCLUSION heap
    std::vector<uint64_t> values_;      // TIMESTAMP: the clock value of the last EndQuery
};

// ---- Queue scheduling ---------------------------------------------------------------------
// Every D3D12 queue submits to the device's single Metal queue, so submission order is the only
// order there is. A queue whose Wait names a value no one has signaled yet (another queue's
// Signal not executed yet, or the CPU's) holds back what follows it: its operations wait in the
// queue and are released, in order, by the fence signal that reaches the value. Nothing blocks
// the calling thread (vkd3d-proton does the same with a submission thread; here the single
// guest thread pumps the queues). The hub is shared by the queues and fences of one device.
struct D3D12QueueHub {
    std::vector<D3D12CommandQueue*> queues;
    bool pumping = false;
    void Pump();                          // drains every queue until none makes progress
    void ForgetFence(D3D12Fence* fence);  // a fence is going away: queued ops that name it are dropped
};

// ---- Dropped work -------------------------------------------------------------------------
// Draws and dispatches the slice cannot run are dropped and counted per reason (VIvid does the
// same, glue.rs L2036-2054 and L3683-3689): the first drop of a reason is logged once, then one
// summary line every `interval` and one when the device goes away, instead of a line per draw.
class D3D12DropCounter {
public:
    void Note(const std::string& reason);
    // Logs "[d3d12] dropped: N total (reason x n, ...)" if anything was dropped since the last
    // summary (final: always when anything was ever dropped).
    void Summary(bool final);
    void Tick();   // Summary(false) once `interval` has passed since the last one
    uint64_t Total() const { return total_; }   // Note may come from any recording thread; the rest from one
    const std::map<std::string, uint64_t>& Counts() const { return counts_; }
    std::chrono::steady_clock::duration interval = std::chrono::seconds(10);

private:
    std::recursive_mutex mu_;
    std::map<std::string, uint64_t> counts_;
    uint64_t total_ = 0;
    uint64_t total_at_summary_ = 0;
    std::chrono::steady_clock::time_point last_summary_ = std::chrono::steady_clock::now();
};

// Reasons used by the slice (other reasons come from the converter or the pipeline build).
constexpr const char* kDropNoRootSignature = "converted shaders drawn without a graphics root signature";
constexpr const char* kDropRootSignatureMismatch =
    "graphics root signature bound at the draw has another layout than the PSO's";
// No longer produced by the frontend (compute runs since batch 4); kept as a reason text for callers.
constexpr const char* kDropComputeNotImplemented = "compute pipelines not implemented in the gpu core";
constexpr const char* kDropNoComputeRootSignature = "converted compute shader dispatched without a compute root signature";
constexpr const char* kDropComputeRootSignatureMismatch =
    "compute root signature bound at the dispatch has another layout than the PSO's";
constexpr const char* kDropIndirectRootChanges =
    "ExecuteIndirect: command signature changes root arguments or views per command (not implemented)";

// ---- Heaps, footprints and copy locations (d3d12.h layouts, x64) ---------------------------
// D3D12_HEAP_FLAGS bits the slice reads. ResourceHeapTier 1: a heap holds buffers, non-RT/DS
// textures or RT/DS textures, never buffers and textures together (CreateHeap refuses that).
constexpr uint32_t D3D12_HEAP_FLAG_DENY_BUFFERS = 0x4;
constexpr uint32_t D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES = 0x40;
constexpr uint32_t D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES = 0x80;
constexpr uint32_t D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS = 0xC0;

constexpr uint64_t D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT = 65536;
constexpr uint64_t D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT = 4194304;
constexpr uint64_t D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT = 4096;
constexpr uint32_t D3D12_TEXTURE_DATA_PITCH_ALIGNMENT = 256;
constexpr uint32_t D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT = 512;

struct D3D12_HEAP_DESC {   // 48 bytes
    uint64_t SizeInBytes = 0;
    D3D12_HEAP_PROPERTIES Properties{};
    uint64_t Alignment = 0;
    uint32_t Flags = 0;   // D3D12_HEAP_FLAGS
};

struct D3D12_RESOURCE_ALLOCATION_INFO {
    uint64_t SizeInBytes = 0;
    uint64_t Alignment = 0;
};

struct D3D12_RESOURCE_ALLOCATION_INFO1 {
    uint64_t Offset = 0;
    uint64_t Alignment = 0;
    uint64_t SizeInBytes = 0;
};

struct D3D12_SUBRESOURCE_FOOTPRINT {   // 20 bytes
    DXGI_FORMAT Format = dxgi::DXGI_FORMAT_UNKNOWN;
    uint32_t Width = 0;
    uint32_t Height = 0;
    uint32_t Depth = 0;
    uint32_t RowPitch = 0;
};

struct D3D12_PLACED_SUBRESOURCE_FOOTPRINT {   // 32 bytes
    uint64_t Offset = 0;
    D3D12_SUBRESOURCE_FOOTPRINT Footprint{};
};

enum D3D12_TEXTURE_COPY_TYPE : uint32_t {
    D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX = 0,
    D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT = 1,
};

struct D3D12_TEXTURE_COPY_LOCATION {
    D3D12Resource* pResource = nullptr;
    D3D12_TEXTURE_COPY_TYPE Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT PlacedFootprint{};   // PLACED_FOOTPRINT (buffers)
    uint32_t SubresourceIndex = 0;                          // SUBRESOURCE_INDEX (textures)
};

struct D3D12_BOX {
    uint32_t left = 0, top = 0, front = 0, right = 0, bottom = 0, back = 0;
};

// Subresources of a resource: mips x array slices x planes (depth-stencil formats have two).
uint32_t D3D12SubresourceCount(const D3D12_RESOURCE_DESC& desc);
// ID3D12Device::GetCopyableFootprints, laid out as vkd3d-proton does (libs/vkd3d/device.c:8360):
// rows of RowPitch (256-aligned; 512 for depth-stencil formats), subresources 512-aligned, BC
// footprints in whole 4x4 blocks. MipLevels 0 means the full chain. Any output may be null. False
// (outputs filled with ~0, *total = UINT64_MAX) for a bad format or subresource range.
bool D3D12GetCopyableFootprints(const D3D12_RESOURCE_DESC& desc, uint32_t first, uint32_t count, uint64_t base_offset,
                                D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, uint32_t* num_rows,
                                uint64_t* row_sizes, uint64_t* total_bytes);

class D3D12Heap {
public:
    ~D3D12Heap();
    D3D12Heap(const D3D12Heap&) = delete;
    D3D12Heap& operator=(const D3D12Heap&) = delete;

    const D3D12_HEAP_DESC& GetDesc() const { return desc_; }
    gpu::GpuHeap* Gpu() const { return heap_; }
    bool HoldsBuffers() const { return !(desc_.Flags & D3D12_HEAP_FLAG_DENY_BUFFERS); }

private:
    friend class D3D12Device;
    D3D12Heap(gpu::GpuDevice& device, const D3D12_HEAP_DESC& desc) : device_(device), desc_(desc) {}
    gpu::GpuDevice& device_;
    D3D12_HEAP_DESC desc_{};
    gpu::GpuHeap* heap_ = nullptr;
};

// ---- Resource -----------------------------------------------------------------------------
class D3D12Resource {
public:
    ~D3D12Resource();
    D3D12Resource(const D3D12Resource&) = delete;
    D3D12Resource& operator=(const D3D12Resource&) = delete;

    // UPLOAD / READBACK buffers only (CPU-visible). `read_range` is a hint (ignored: shared
    // memory is coherent on Apple Silicon). Nested Map/Unmap pairs are counted.
    HRESULT Map(uint32_t subresource, const D3D12_RANGE* read_range, void** out);
    void Unmap(uint32_t subresource, const D3D12_RANGE* written_range);

    D3D12_GPU_VIRTUAL_ADDRESS GetGPUVirtualAddress() const;   // buffers; 0 for textures
    const D3D12_RESOURCE_DESC& GetDesc() const { return desc_; }
    D3D12_HEAP_TYPE HeapType() const { return heap_; }

    gpu::GpuBuffer* Buffer() const { return buffer_; }
    gpu::GpuTexture* Texture() const { return texture_; }
    // Placed resources: the heap (must outlive the resource) and the offset in it.
    D3D12Heap* Heap() const { return placed_heap_; }
    uint64_t HeapOffset() const { return heap_offset_; }
    // pOptimizedClearValue of a render-target / depth-stencil texture (nullptr when none was given).
    const D3D12_CLEAR_VALUE* OptimizedClearValue() const { return has_clear_ ? &clear_ : nullptr; }
    // false for swap chain back buffers: the DxgiSwapChain owns the gpu::GpuTexture.
    bool OwnsGpuResource() const { return owns_gpu_resource_; }
    uint32_t MapCount() const { return map_count_; }

private:
    friend class D3D12Device;
    D3D12Resource(gpu::GpuDevice& device, const D3D12_RESOURCE_DESC& desc, D3D12_HEAP_TYPE heap);

    gpu::GpuDevice& device_;
    D3D12_RESOURCE_DESC desc_{};
    D3D12_HEAP_TYPE heap_ = D3D12_HEAP_TYPE_DEFAULT;
    gpu::GpuBuffer* buffer_ = nullptr;
    gpu::GpuTexture* texture_ = nullptr;
    bool owns_gpu_resource_ = true;
    dxgi::DxgiSwapChain* swap_chain_ = nullptr;   // back buffer reference to release
    uint32_t map_count_ = 0;
    D3D12Heap* placed_heap_ = nullptr;
    uint64_t heap_offset_ = 0;
    D3D12_CLEAR_VALUE clear_{};
    bool has_clear_ = false;
};

// ---- Descriptors --------------------------------------------------------------------------
// What a descriptor slot holds. A D3D12_CPU_DESCRIPTOR_HANDLE::ptr is the address of one of
// these inside its heap. RTV/DSV contents are read when the command is recorded (D3D12 rule).
struct D3D12Descriptor {
    enum Kind : uint8_t { kEmpty = 0, kRtv, kDsv };
    Kind kind = kEmpty;
    D3D12Resource* resource = nullptr;
    gpu::GpuTexture* texture = nullptr;
    DXGI_FORMAT format = dxgi::DXGI_FORMAT_UNKNOWN;
};

// A CBV / SRV / UAV / sampler descriptor exactly as converted shaders read it: Metal Shader
// Converter's IRDescriptorTableEntry (metal_irconverter_runtime.h, IRDescriptorTableSetBuffer /
// SetTexture / SetSampler). A descriptor table is the GPU address of its first entry.
struct D3D12GpuDescriptor {
    uint64_t gpu_va = 0;            // buffers: address; samplers: the sampler's MTLResourceID
    uint64_t texture_view_id = 0;   // textures: MTLResourceID
    uint64_t metadata = 0;          // buffers: size in bytes (low 32 bits); textures: min LOD clamp
                                    // (float bits); samplers: LOD bias (float bits)
};
static_assert(sizeof(D3D12GpuDescriptor) == 24, "IRDescriptorTableEntry is three uint64_t");

// What ClearUnorderedAccessView* needs from a UAV that its entry cannot hold (view format, mip,
// slices, element size): recorded per CPU handle by CreateUnorderedAccessView, carried along by
// CopyDescriptorsSimple and dropped when the slot gets another view. `entry` is the entry as it was
// written, so a slot changed some other way no longer matches (vkd3d-proton keeps the same data as
// descriptor metadata next to each CPU descriptor, libs/vkd3d/command.c, d3d12_desc_decode_metadata).
struct D3D12UavView {
    D3D12Resource* resource = nullptr;   // compared only, never dereferenced
    D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
    bool has_desc = false;               // pDesc was given
    D3D12GpuDescriptor entry{};
};
// Behind its own lock: threads that create and copy descriptors at once share it (D3D12's device is free-threaded).
class D3D12UavViews {
public:
    void Set(size_t handle, const D3D12UavView& v);
    void Erase(size_t handle);
    bool Get(size_t handle, D3D12UavView& out) const;
    void Copy(size_t dst, size_t src, uint32_t count, size_t increment);   // the ranges may overlap
    void Retarget(const std::vector<std::pair<uint64_t, uint64_t>>& moved); // texture ids that changed (old, new)

private:
    mutable std::mutex mu_;
    std::unordered_map<size_t, D3D12UavView> map_;
    std::atomic<bool> any_{false};
};

// The value FillTexture writes (raw bits in the storage's sample type, gpu_device.hpp) for a UAV
// clear of a view of `view_format` over storage `storage`. Uint clears copy the low bits of each
// value into the view's channels with no conversion; Float clears convert to UNORM / SNORM / FLOAT
// channels (clamped, round to nearest even; float16 finite values clamp to 65504 and float11/10
// truncate, as vkd3d-proton's copy_and_clamp_clear_color). The bits are then read back as the
// storage format, so a TYPELESS resource seen through another view keeps them exactly. False with
// `why` for formats a UAV cannot have here and for Float clears of integer views (D3D11.3: invalid,
// the runtime drops them; DXVK ignores them).
bool D3D12UavClearValue(DXGI_FORMAT view_format, gpu::GpuFormat storage, const uint32_t raw[4], bool is_float,
                        uint32_t out[4], const char** why);

// The same for a typed buffer view, which has no storage format of its own: the element of
// `view_format` as it lies in memory (`out`, little endian). Returns its size in bytes, 0 with `why`
// when refused (same rules).
uint32_t D3D12UavClearElement(DXGI_FORMAT view_format, const uint32_t raw[4], bool is_float, uint32_t out[4],
                              const char** why);

// RTV / DSV heaps hold D3D12Descriptor slots (CPU handles are their addresses). CBV_SRV_UAV and
// SAMPLER heaps hold D3D12GpuDescriptor entries (increment 24): a shader-visible one keeps them in
// a CPU-visible GPU buffer, so the CPU handle is the entry's mapped address and the GPU handle its
// GPU address (vkd3d-proton's descriptor-buffer model); a CPU-only one keeps them in host memory
// for CopyDescriptors. Writing an entry the GPU is still reading is the app's race, as on Windows.
class D3D12DescriptorHeap;
// The live descriptor heaps of a device: when a texture's ids change (GpuDevice::AllowFormatViews), the entries that
// hold the old ones are written again.
struct D3D12HeapList {
    std::mutex mu;
    std::vector<D3D12DescriptorHeap*> heaps;
};

class D3D12DescriptorHeap {
public:
    ~D3D12DescriptorHeap();
    D3D12DescriptorHeap(const D3D12DescriptorHeap&) = delete;
    D3D12DescriptorHeap& operator=(const D3D12DescriptorHeap&) = delete;

    const D3D12_DESCRIPTOR_HEAP_DESC& GetDesc() const { return desc_; }
    D3D12_CPU_DESCRIPTOR_HANDLE GetCPUDescriptorHandleForHeapStart() const;
    // Shader-visible CBV_SRV_UAV / SAMPLER heaps only ({0} otherwise, as on Windows).
    D3D12_GPU_DESCRIPTOR_HANDLE GetGPUDescriptorHandleForHeapStart() const;
    uint32_t GetDescriptorHandleIncrementSize() const;
    bool HoldsViews() const;   // CBV_SRV_UAV or SAMPLER

    // RTV / DSV: the descriptor a handle points to, or nullptr if the handle is not inside a live
    // heap slot of the right type (checked against the heap the caller names).
    D3D12Descriptor* Resolve(D3D12_CPU_DESCRIPTOR_HANDLE h) const;
    // CBV_SRV_UAV / SAMPLER: same, for an entry.
    D3D12GpuDescriptor* ResolveView(D3D12_CPU_DESCRIPTOR_HANDLE h) const;
    // True when [h, h + count descriptors) lies inside this heap (CPU handle).
    bool Contains(D3D12_CPU_DESCRIPTOR_HANDLE h, uint32_t count = 1) const;
    // True when a GPU handle points at an entry of this (shader-visible) heap.
    bool ContainsGpu(D3D12_GPU_DESCRIPTOR_HANDLE h) const;

private:
    friend class D3D12Device;
    D3D12DescriptorHeap(gpu::GpuDevice& device, const D3D12_DESCRIPTOR_HEAP_DESC& desc);
    uint8_t* Base() const;
    gpu::GpuDevice& device_;
    D3D12_DESCRIPTOR_HEAP_DESC desc_{};
    std::vector<D3D12Descriptor> slots_;           // RTV / DSV; never resized: handles stay valid
    std::vector<D3D12GpuDescriptor> host_views_;   // CBV_SRV_UAV / SAMPLER, not shader visible
    gpu::GpuBuffer* views_ = nullptr;              // CBV_SRV_UAV / SAMPLER, shader visible
    std::shared_ptr<D3D12HeapList> list_;          // CBV_SRV_UAV: where the device finds it
};

// ---- Root signature -----------------------------------------------------------------------
// The parsed description plus its top-level argument buffer layout (RootArgumentLayout).
class D3D12RootSignature {
public:
    D3D12RootSignature(const D3D12RootSignature&) = delete;
    D3D12RootSignature& operator=(const D3D12RootSignature&) = delete;
    const RootSignatureDesc& Desc() const { return desc_; }
    const RootArgumentLayout& Layout() const { return layout_; }
    // Identity of the layout: two root signatures with the same one are interchangeable for a PSO.
    uint64_t LayoutHash() const { return layout_hash_; }
    static uint64_t HashLayout(const RootArgumentLayout& layout);
    // GPU address of the static samplers' table (0 without static samplers). Owned by the device.
    uint64_t StaticSamplerTable() const { return static_sampler_table_; }

private:
    friend class D3D12Device;
    explicit D3D12RootSignature(RootSignatureDesc desc);
    RootSignatureDesc desc_;
    RootArgumentLayout layout_;
    uint64_t layout_hash_ = 0;
    uint64_t static_sampler_table_ = 0;
};

// Largest top-level argument buffer: D3D12 caps a root signature at 64 DWORDs and every
// parameter takes at most 8 bytes per DWORD of cost in the converter's layout.
constexpr uint32_t kMaxRootArgumentBytes = 512;

// ---- Fence --------------------------------------------------------------------------------
// App-chosen 64-bit values over the device's single gpu::GpuTimeline: a queue Signal(v) pairs v
// with the timeline of the last submission on that queue; CPU signals complete at once.
class D3D12Fence {
public:
    D3D12Fence(const D3D12Fence&) = delete;
    D3D12Fence& operator=(const D3D12Fence&) = delete;

    ~D3D12Fence();
    uint64_t GetCompletedValue();
    HRESULT SignalFromCpu(uint64_t value);   // ID3D12Fence::Signal (also releases queues waiting on it)
    // Blocks until GetCompletedValue() >= value. E_FAIL if no pending signal can reach it
    // (would deadlock on Windows too). Also delivers readbacks of the waited submissions.
    HRESULT WaitForValue(uint64_t value);
    // Completed, or signaled by a submission already on the Metal queue (everything after it executes later): what
    // satisfies a queue Wait for `value`, and what WaitForValue can wait for.
    bool Reaches(uint64_t value);
    // The submission whose completion takes the fence to `value`; 0 when it is there already or nothing queued gets it there.
    gpu::GpuTimeline TimelineOf(uint64_t value);

private:
    friend class D3D12Device;
    friend class D3D12CommandQueue;
    D3D12Fence(gpu::GpuDevice& device, uint64_t initial, std::shared_ptr<D3D12QueueHub> hub);
    void QueueSignal(uint64_t value, gpu::GpuTimeline t);
    void Update();

    std::shared_ptr<D3D12QueueHub> hub_;
    gpu::GpuDevice& device_;
    uint64_t value_ = 0;
    std::deque<std::pair<uint64_t, gpu::GpuTimeline>> pending_;   // in submission order
};

// ---- Command allocator --------------------------------------------------------------------
// Command memory lives in gpu::GpuDevice (per-frame MTL4CommandAllocator + ring); Reset only
// enforces the D3D12 rule that no list is recording from it.
class D3D12CommandAllocator {
public:
    D3D12CommandAllocator(const D3D12CommandAllocator&) = delete;
    D3D12CommandAllocator& operator=(const D3D12CommandAllocator&) = delete;

    HRESULT Reset();
    D3D12_COMMAND_LIST_TYPE Type() const { return type_; }

private:
    friend class D3D12Device;
    friend class D3D12GraphicsCommandList;
    explicit D3D12CommandAllocator(D3D12_COMMAND_LIST_TYPE type) : type_(type) {}
    D3D12_COMMAND_LIST_TYPE type_;
    D3D12GraphicsCommandList* recording_ = nullptr;
};

// ---- Pipeline state -----------------------------------------------------------------------
class D3D12PipelineState {
public:
    D3D12PipelineState(const D3D12PipelineState&) = delete;
    D3D12PipelineState& operator=(const D3D12PipelineState&) = delete;

    // Pipeline for the IA topology. gpu::GpuCommandList::Draw takes the primitive from the
    // pipeline, so list/strip variants are separate gpu::GpuPipeline objects (cached by the core).
    // `why` (optional): the core's reason when the build fails (gpu::GpuCompiler::GetPipeline).
    gpu::GpuPipeline* Pipeline(gpu::GpuPrimitive prim, std::string* why = nullptr);
    gpu::GpuDepthStencilState* DepthStencil() const { return depth_stencil_; }
    D3D12_PRIMITIVE_TOPOLOGY_TYPE TopologyType() const { return topology_type_; }

    // A PSO can exist without being drawable: Create*PipelineState succeeds (as VIvid does) and
    // every draw or dispatch that uses it is dropped and counted under this reason. Empty = usable.
    bool Usable() const { return unusable_reason_.empty(); }
    const std::string& UnusableReason() const { return unusable_reason_; }
    bool IsCompute() const { return compute_; }
    // Usable compute PSOs: the gpu pipeline (threadgroup size from the shader's reflection).
    gpu::GpuComputePipeline* ComputePipeline() const { return compute_pipeline_; }
    bool FromMetallib() const { return metallib_; }
    // A PSO with HS/DS/GS: one Metal Shader Converter emulation (mesh) pipeline for every IA
    // topology; draws go through gpu::GpuCommandList::DrawEmulated. Null otherwise.
    gpu::GpuPipeline* EmulationPipeline() const { return emulation_; }
    // Emulated PSOs: HS input control points (0 without tessellation) and the GS input primitive
    // (IRInputPrimitive, 0 without a GS), to check the IA topology of each draw.
    uint32_t ControlPoints() const { return control_points_; }
    uint32_t GeometryInputPrimitive() const { return gs_input_primitive_; }
    // D3D12RootSignature::LayoutHash of the root signature the shaders were converted with (0 when
    // the PSO named none: its shaders carry their own RTS0 and nothing is checked at the draw).
    uint64_t RootLayoutHash() const { return root_layout_hash_; }

    gpu::GpuCull cull = gpu::GpuCull::Back;
    gpu::GpuWinding winding = gpu::GpuWinding::Clockwise;
    float depth_bias = 0.0f;
    float slope_bias = 0.0f;
    bool wireframe = false;
    std::string label;   // "vs:<key> fs:<key>" / "cs:<key>", as the Metal pipelines are labeled

private:
    friend class D3D12Device;
    explicit D3D12PipelineState(gpu::GpuCompiler& compiler) : compiler_(compiler) {}
    gpu::GpuCompiler& compiler_;
    gpu::GpuPipelineDesc desc_{};
    std::atomic<gpu::GpuPipeline*> variants_[5]{};   // indexed by gpu::GpuPrimitive; two lists may ask at once
    gpu::GpuComputePipeline* compute_pipeline_ = nullptr;
    gpu::GpuPipeline* emulation_ = nullptr;
    uint32_t control_points_ = 0;
    uint32_t gs_input_primitive_ = 0;
    gpu::GpuDepthStencilState* depth_stencil_ = nullptr;
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topology_type_ = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    std::string unusable_reason_;
    bool compute_ = false;
    bool metallib_ = false;
    uint64_t root_layout_hash_ = 0;
};

// A PSO from translated DXIL (Metal Shader Converter output) plus the normalized state. Compute
// (state.compute != 0): only `cs` (or `vs`, as the pipeline list's prepare step fills it) is read.
struct D3D12MetallibPipelineDesc {
    const DxilTranslation* cs = nullptr;
    const DxilTranslation* vs = nullptr;
    const DxilTranslation* ps = nullptr;   // may be null (depth-only)
    bool other_stages = false;             // HS / DS / GS present
    // With other_stages: every stage converted with TranslateEmulated (VS with the PSO input layout,
    // ps too when present). hs and ds come together; gs may be alone or follow them.
    const DxilTranslation* hs = nullptr;
    const DxilTranslation* ds = nullptr;
    const DxilTranslation* gs = nullptr;
    D3D12PsoState state;
    const RootSignatureDesc* root_signature = nullptr;   // the one the shaders were converted with
};

// ---- Indirect commands (ID3D12CommandSignature) ------------------------------------------
// What ExecuteIndirect needs from a command signature: the draw / dispatch argument (always the
// last one, D3D12 rule), where it sits in each record and whether other arguments precede it.
struct D3D12IndirectSignature {
    enum Kind : uint8_t { kDraw, kDrawIndexed, kDispatch };
    Kind kind = kDraw;
    uint32_t stride = 0;              // ByteStride
    uint32_t arg_offset = 0;          // byte offset of the draw / dispatch arguments in a record
    bool other_arguments = false;     // CONSTANT / VBV / IBV / CBV / SRV / UAV before it
    static uint32_t ArgumentBytes(Kind k) { return k == kDraw ? 16u : k == kDrawIndexed ? 20u : 12u; }
};

// ---- Graphics command list ----------------------------------------------------------------
class D3D12GraphicsCommandList {
public:
    ~D3D12GraphicsCommandList();
    D3D12GraphicsCommandList(const D3D12GraphicsCommandList&) = delete;
    D3D12GraphicsCommandList& operator=(const D3D12GraphicsCommandList&) = delete;

    HRESULT Reset(D3D12CommandAllocator* allocator, D3D12PipelineState* initial_state);
    HRESULT Close();

    // Barriers accumulate and fold (A->B then B->C on the same subresource becomes A->C, A->B->A
    // disappears) and are emitted as one batch before the next command that needs them, the
    // way vkd3d-proton batches into a single vkCmdPipelineBarrier.
    void ResourceBarrier(uint32_t count, const D3D12_RESOURCE_BARRIER* barriers);

    void OMSetRenderTargets(uint32_t count, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, bool single_handle_range,
                            const D3D12_CPU_DESCRIPTOR_HANDLE* dsv);
    void OMSetBlendFactor(const float rgba[4]);
    void OMSetStencilRef(uint32_t ref);
    // Folded into the loadAction of the next render pass on that target. Rect clears: open.
    void ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE rtv, const float rgba[4], uint32_t num_rects,
                               const D3D12_RECT* rects);
    void ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE dsv, uint32_t clear_flags, float depth, uint8_t stencil,
                               uint32_t num_rects, const D3D12_RECT* rects);
    // `cpu` is the UAV's descriptor in a CPU heap (what the clear reads: format, mip, slices, buffer
    // range), `gpu` the same view in the bound shader-visible heap (not needed here). Recorded in
    // order with the other commands: a compute fill (gpu::FillTexture / FillBuffer) of the view's
    // mip and slices, limited to `rects` (x / y in texels; for buffers x is the element range).
    // Raw and structured buffers take values[0] for every 32-bit word (Uint only: a Float clear of
    // a buffer without a format is invalid and skipped, as vkd3d-proton does); typed buffer views
    // take the value in the view's format (D3D12UavClearElement). What cannot be
    // cleared is logged once per reason and skipped.
    void ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE gpu, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                      D3D12Resource* resource, const uint32_t values[4], uint32_t num_rects,
                                      const D3D12_RECT* rects);
    void ClearUnorderedAccessViewFloat(D3D12_GPU_DESCRIPTOR_HANDLE gpu, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                       D3D12Resource* resource, const float values[4], uint32_t num_rects,
                                       const D3D12_RECT* rects);
    void RSSetViewports(uint32_t count, const D3D12_VIEWPORT* viewports);   // viewport 0 is used
    void RSSetScissorRects(uint32_t count, const D3D12_RECT* rects);        // rect 0 is used
    void SetPipelineState(D3D12PipelineState* pso);

    // ---- Root arguments ----
    // With a root signature bound, every Set*Root* call writes the list's copy of the top-level
    // argument buffer (RootArgumentLayout). A draw that finds it changed copies it into ring memory
    // and binds that copy at buffer(2) for the vertex and fragment stages, so each draw keeps the
    // arguments it was recorded with (D3D12 versioning: root arguments are captured per draw,
    // descriptor heap contents are read when the GPU runs). The bound heaps bind at buffer(0)
    // (CBV_SRV_UAV) and buffer(1) (SAMPLER) for SM 6.6 heap indexing, and every draw gets the
    // converter's draw parameters at buffer(4) / buffer(5). Residency: heaps, ring blocks, buffers
    // and textures all live in the device's residency set (gpu_device.hpp), so whatever an entry or
    // argument names is resident. Without a root signature (the MSL slice) root parameter N binds
    // at buffer(N) instead (kMaxRootParameters).
    void SetDescriptorHeaps(uint32_t count, D3D12DescriptorHeap* const* heaps);
    // Changing the root signature leaves every root argument undefined (zeroed here), as
    // vkd3d-proton invalidates them (libs/vkd3d/command.c:14619-14631); the same one is a no-op.
    void SetGraphicsRootSignature(const D3D12RootSignature* root_signature);
    void SetComputeRootSignature(const D3D12RootSignature* root_signature);
    void SetGraphicsRootDescriptorTable(uint32_t root_index, D3D12_GPU_DESCRIPTOR_HANDLE base);
    void SetComputeRootDescriptorTable(uint32_t root_index, D3D12_GPU_DESCRIPTOR_HANDLE base);
    void SetGraphicsRoot32BitConstants(uint32_t root_index, uint32_t count, const void* data, uint32_t dest_offset);
    void SetGraphicsRoot32BitConstant(uint32_t root_index, uint32_t value, uint32_t dest_offset);
    void SetComputeRoot32BitConstants(uint32_t root_index, uint32_t count, const void* data, uint32_t dest_offset);
    void SetComputeRoot32BitConstant(uint32_t root_index, uint32_t value, uint32_t dest_offset);
    void SetGraphicsRootConstantBufferView(uint32_t root_index, D3D12_GPU_VIRTUAL_ADDRESS address);
    void SetComputeRootConstantBufferView(uint32_t root_index, D3D12_GPU_VIRTUAL_ADDRESS address);
    void SetGraphicsRootShaderResourceView(uint32_t root_index, D3D12_GPU_VIRTUAL_ADDRESS address);
    void SetComputeRootShaderResourceView(uint32_t root_index, D3D12_GPU_VIRTUAL_ADDRESS address);
    void SetGraphicsRootUnorderedAccessView(uint32_t root_index, D3D12_GPU_VIRTUAL_ADDRESS address);
    void SetComputeRootUnorderedAccessView(uint32_t root_index, D3D12_GPU_VIRTUAL_ADDRESS address);
    void IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY topology);
    void IASetVertexBuffers(uint32_t start_slot, uint32_t count, const D3D12_VERTEX_BUFFER_VIEW* views);
    void IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW* view);
    void DrawInstanced(uint32_t vertex_count, uint32_t instance_count, uint32_t start_vertex, uint32_t start_instance);
    void DrawIndexedInstanced(uint32_t index_count, uint32_t instance_count, uint32_t start_index, int32_t base_vertex,
                              uint32_t start_instance);
    // Compute PSOs bind the compute root arguments the way draws bind the graphics ones: a fresh
    // copy of the top-level argument buffer at buffer(2) when it changed, the heaps at buffer(0/1).
    void Dispatch(uint32_t x, uint32_t y, uint32_t z);
    // `max_count` records of sig.stride bytes from `args` + args_offset. With a count buffer the
    // command count is min(max_count, *count) read by the GPU when the list runs (the records are
    // copied into ring memory with the ones past the count zeroed: gpu::CompactIndirectArguments),
    // without one it is max_count. Each record becomes one Metal indirect draw / dispatch, in order.
    // Signatures with other arguments (root constants, views, VB/IB) are dropped and counted.
    void ExecuteIndirect(const D3D12IndirectSignature& sig, uint32_t max_count, D3D12Resource* args,
                         uint64_t args_offset, D3D12Resource* count, uint64_t count_offset);
    void CopyBufferRegion(D3D12Resource* dst, uint64_t dst_offset, D3D12Resource* src, uint64_t src_offset,
                          uint64_t bytes);
    // CopyTextureRegion: buffer (placed footprint) -> texture subresource, texture -> buffer and
    // texture -> texture, with an optional source box (texels; whole 4x4 blocks for BC) and
    // destination origin. Clears pending on either texture are materialized first. Depth uploads
    // into the widened formats (D24 and D16 stored as Depth32Float) are converted on the CPU when
    // the source buffer is CPU-visible (read at record time); the reverse direction is not
    // converted (logged once).
    void CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION& dst, uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
                           const D3D12_TEXTURE_COPY_LOCATION& src, const D3D12_BOX* src_box);
    // Whole resource: buffers of the same size, textures of the same layout.
    void CopyResource(D3D12Resource* dst, D3D12Resource* src);
    // CopyTextureRegion from a placed footprint into a whole subresource: rows of `row_pitch` bytes
    // at `src_offset` of a buffer.
    void CopyBufferToTexture(D3D12Resource* dst, uint32_t subresource, D3D12Resource* src, uint64_t src_offset,
                             uint32_t row_pitch);
    // Copies mip 0 of a texture into `dst` (rows of `dst_pitch` bytes) once the submission that
    // carries this list completes; `dst` must stay valid until a fence wait on it returns.
    void ReadbackTextureForTest(D3D12Resource* texture, void* dst, size_t dst_pitch);

    // Queries. TIMESTAMP (EndQuery) takes the device's timestamp clock when recorded; OCCLUSION and
    // BINARY_OCCLUSION count with the core's visibility results; PIPELINE_STATISTICS and
    // SO_STATISTICS resolve to zeros. ResolveQueryData copies into `dst` in list order.
    void BeginQuery(D3D12QueryHeap* heap, uint32_t type, uint32_t index);
    void EndQuery(D3D12QueryHeap* heap, uint32_t type, uint32_t index);
    void ResolveQueryData(D3D12QueryHeap* heap, uint32_t type, uint32_t start, uint32_t count, D3D12Resource* dst,
                          uint64_t dst_offset);

    D3D12_COMMAND_LIST_TYPE GetType() const { return type_; }

    // Diagnostics (tests).
    size_t PendingBarrierCount() const { return barriers_.size(); }
    uint32_t BarrierBatches() const { return barrier_batches_; }   // batches emitted since Reset
    uint32_t FoldedBarriers() const { return folded_barriers_; }   // barriers absorbed by folding
    uint32_t RenderPasses() const { return render_passes_; }       // gpu render passes opened
    uint32_t SkippedDraws() const { return skipped_draws_; }
    uint32_t ArgumentBufferUploads() const { return argument_uploads_; }   // top-level copies since Reset

private:
    friend class D3D12Device;
    friend class D3D12CommandQueue;
    enum class State : uint8_t { kClosed, kRecording, kExecutable, kSubmitted };

    D3D12GraphicsCommandList(gpu::GpuDevice& device, D3D12_COMMAND_LIST_TYPE type, D3D12DropCounter* drops);
    void ResetState();
    bool Drop(const std::string& reason);
    bool Recording(const char* what);
    void FlushBarriers();
    void MaterializeClears(const gpu::GpuTexture* only);
    bool EnsurePass();
    void EndPass();
    void ApplyPassState();
    bool PrepareDraw();
    bool PrepareDispatch();
    void TraceDispatchOutputs();   // d3d12_frame_trace.hpp, no-op unless a trace runs
    uint32_t trace_pass_ = 0;
    struct RootBindings {
        const D3D12RootSignature* sig = nullptr;
        bool dirty = true;
        alignas(8) uint8_t args[kMaxRootArgumentBytes]{};
    };
    // Writes `bytes` at `offset` inside root parameter `index` (type checked against the layout).
    void WriteRootArgument(RootBindings& b, uint32_t index, uint32_t type, uint32_t offset, const void* data,
                           uint32_t bytes, const char* what);
    void SetRootSignature(RootBindings& b, const D3D12RootSignature* sig);
    void BindConverterArguments();
    void BindComputeArguments();
    // A draw with an emulation PSO (EmulationPipeline): IRRuntimeVertexBuffers from the bound
    // vertex buffer views, then gpu::GpuCommandList::DrawEmulated.
    void EncodeEmulatedDraw(bool indexed, uint32_t count, uint32_t instances, uint32_t start, int32_t base_vertex,
                            bool index32, uint32_t start_instance);
    uint8_t emu_primitive_ = 3;   // IRRuntimePrimitiveType of the draw PrepareDraw accepted
    void BindDrawParams(bool indexed, uint32_t count, uint32_t instances, uint32_t start, int32_t base_vertex,
                        bool index32, uint32_t start_instance);
    bool InPass(const gpu::GpuTexture* t) const;
    void ClearUav(D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12Resource* resource, const uint32_t raw[4], bool is_float,
                  uint32_t num_rects, const D3D12_RECT* rects);

    struct PendingBarrier {
        D3D12_RESOURCE_BARRIER_TYPE type;
        D3D12Resource* resource;
        uint32_t subresource;
        uint32_t before;
        uint32_t after;
    };
    // `owner`: the resource's own texture; `texture` may be a view of one of its levels or slices.
    struct ColorClear {
        gpu::GpuTexture* texture;
        const gpu::GpuTexture* owner;
        float rgba[4];
    };
    struct DepthClear {
        gpu::GpuTexture* texture;
        const gpu::GpuTexture* owner;
        bool depth;
        bool stencil;
        float depth_value;
        uint8_t stencil_value;
    };

    gpu::GpuDevice& device_;
    D3D12_COMMAND_LIST_TYPE type_;
    D3D12DropCounter* drops_ = nullptr;   // the device's
    State state_ = State::kClosed;
    gpu::GpuCommandList* list_ = nullptr;
    D3D12TimestampClock* clock_ = nullptr;      // the device's
    const D3D12UavViews* uav_views_ = nullptr;  // the device's
    std::vector<gpu::GpuBuffer*> staging_;      // query-resolve sources: handed to the queue on Execute
    bool occlusion_active_ = false;
    D3D12CommandAllocator* allocator_ = nullptr;

    std::vector<PendingBarrier> barriers_;
    std::vector<ColorClear> color_clears_;
    std::vector<DepthClear> depth_clears_;

    gpu::GpuTexture* rtv_[kMaxRenderTargets]{};
    uint32_t num_rtv_ = 0;
    gpu::GpuTexture* dsv_ = nullptr;
    bool pass_open_ = false;
    gpu::GpuPipeline* bound_pipeline_ = nullptr;

    D3D12PipelineState* pso_ = nullptr;
    D3D_PRIMITIVE_TOPOLOGY topology_ = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    D3D12_VIEWPORT viewport_{};
    bool has_viewport_ = false;
    D3D12_RECT scissor_{};
    bool has_scissor_ = false;
    float blend_factor_[4]{};
    uint32_t stencil_ref_ = 0;

    D3D12_VERTEX_BUFFER_VIEW vbs_[gpu::kMaxVertexStreams]{};
    uint16_t vb_dirty_ = 0;
    D3D12_INDEX_BUFFER_VIEW ib_{};

    uint32_t root_consts_[kMaxRootParameters][kMaxRoot32BitConstants]{};
    uint16_t root_const_dirty_ = 0;

    RootBindings graphics_;
    RootBindings compute_;
    D3D12DescriptorHeap* heaps_[2]{};   // [0] CBV_SRV_UAV, [1] SAMPLER
    bool heaps_dirty_ = false;
    bool compute_heaps_dirty_ = true;   // the compute table's buffers 0/1 (separate from the graphics ones)
    bool converter_model_bound_ = false;   // buffers 0..5 hold the converter's bindings
    uint32_t argument_uploads_ = 0;

    uint32_t barrier_batches_ = 0;
    uint32_t folded_barriers_ = 0;
    uint32_t render_passes_ = 0;
    uint32_t skipped_draws_ = 0;
};

// ---- Command queue ------------------------------------------------------------------------
class D3D12CommandQueue {
public:
    D3D12CommandQueue(const D3D12CommandQueue&) = delete;
    D3D12CommandQueue& operator=(const D3D12CommandQueue&) = delete;

    // Each closed list becomes one gpu::GpuDevice::Submit, in order. Lists that are not closed
    // (or were already executed without a Reset) are skipped and reported on stderr.
    void ExecuteCommandLists(uint32_t count, D3D12GraphicsCommandList* const* lists);
    HRESULT Signal(D3D12Fence* fence, uint64_t value);
    // ID3D12CommandQueue::Wait: what is executed or signaled on this queue afterwards waits until
    // `fence` reaches `value` (see D3D12QueueHub). Never blocks the caller.
    HRESULT Wait(D3D12Fence* fence, uint64_t value);
    HRESULT GetTimestampFrequency(uint64_t* frequency);
    HRESULT GetClockCalibration(uint64_t* gpu_timestamp, uint64_t* cpu_timestamp);
    const D3D12_COMMAND_QUEUE_DESC& GetDesc() const { return desc_; }
    gpu::GpuTimeline LastSubmitted() const { return last_submitted_; }
    // Operations held back by a Wait that is not satisfied yet (diagnostics, tests).
    size_t HeldOperations() const { return ops_.size(); }
    ~D3D12CommandQueue();

private:
    friend class D3D12Device;
    friend struct D3D12QueueHub;
    struct Op {
        enum Kind : uint8_t { kExecute, kSignal, kWait } kind;
        gpu::GpuCommandList* list = nullptr;
        std::vector<gpu::GpuBuffer*> staging;
        D3D12Fence* fence = nullptr;
        uint64_t value = 0;
    };
    D3D12CommandQueue(gpu::GpuDevice& device, const D3D12_COMMAND_QUEUE_DESC& desc, D3D12DropCounter* drops,
                      std::shared_ptr<D3D12QueueHub> hub, D3D12TimestampClock* clock)
        : hub_(std::move(hub)), clock_(clock), device_(device), desc_(desc), drops_(drops) {}
    bool Drain();   // runs operations until one waits; true if any ran
    std::shared_ptr<D3D12QueueHub> hub_;
    D3D12TimestampClock* clock_ = nullptr;
    std::deque<Op> ops_;
    bool waited_logged_ = false;
    gpu::GpuDevice& device_;
    D3D12_COMMAND_QUEUE_DESC desc_{};
    D3D12DropCounter* drops_ = nullptr;
    gpu::GpuTimeline last_submitted_ = 0;
};

// ---- Device -------------------------------------------------------------------------------
class D3D12Device {
public:
    // nullptr without a Metal 4 GPU (D3D12CreateDevice -> DXGI_ERROR_UNSUPPORTED).
    static std::unique_ptr<D3D12Device> Create();
    static std::unique_ptr<D3D12Device> Create(std::unique_ptr<gpu::GpuDevice> gpu);
    ~D3D12Device();
    D3D12Device(const D3D12Device&) = delete;
    D3D12Device& operator=(const D3D12Device&) = delete;

    gpu::GpuDevice& Gpu() const { return *gpu_; }

    std::unique_ptr<D3D12CommandQueue> CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC& desc);
    std::unique_ptr<D3D12CommandAllocator> CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE type);
    // Created recording (as on Windows): Reset is implicit with `allocator` and `initial_state`.
    std::unique_ptr<D3D12GraphicsCommandList> CreateCommandList(uint32_t node_mask, D3D12_COMMAND_LIST_TYPE type,
                                                                D3D12CommandAllocator* allocator,
                                                                D3D12PipelineState* initial_state);
    // ID3D12Device4::CreateCommandList1: created closed, with no allocator; the first Reset binds one.
    std::unique_ptr<D3D12GraphicsCommandList> CreateClosedCommandList(D3D12_COMMAND_LIST_TYPE type);
    std::unique_ptr<D3D12Resource> CreateCommittedResource(const D3D12_HEAP_PROPERTIES& heap, uint32_t heap_flags,
                                                           const D3D12_RESOURCE_DESC& desc, uint32_t initial_state,
                                                           const D3D12_CLEAR_VALUE* optimized_clear);
    // UPLOAD / READBACK buffer whose memory is `host` (zero copies: Map returns `host`). `host`
    // and `host_bytes` must be multiples of gpu::GpuDevice::HostPageSize() and host_bytes >=
    // desc.Width. The caller keeps the memory alive until the GPU is past the Submit that follows
    // the resource's destruction. nullptr if the heap/desc is not a CPU buffer or Metal refuses.
    std::unique_ptr<D3D12Resource> CreateCommittedBufferOnHostMemory(const D3D12_HEAP_PROPERTIES& heap,
                                                                     const D3D12_RESOURCE_DESC& desc,
                                                                     uint32_t initial_state, void* host,
                                                                     size_t host_bytes);
    // Heaps for placed resources (see D3D12Heap). Buffer heaps are one MTLBuffer, texture heaps a
    // placement MTLHeap. nullptr (logged) for CUSTOM heaps, buffers and textures in one heap
    // (ResourceHeapTier 1) or textures in UPLOAD / READBACK heaps.
    std::unique_ptr<D3D12Heap> CreateHeap(const D3D12_HEAP_DESC& desc);
    // UPLOAD / READBACK heap over caller memory (zero copies, like CreateCommittedBufferOnHostMemory).
    std::unique_ptr<D3D12Heap> CreateHeapOnHostMemory(const D3D12_HEAP_DESC& desc, void* host, size_t host_bytes);
    // Placed resources alias whatever else covers their bytes; an ALIASING barrier orders the switch.
    // Same rules as CreateCommittedResource, plus D3D12's: the offset is aligned to the resource's
    // placement alignment (GetResourceAllocationInfo) and the resource fits in the heap.
    std::unique_ptr<D3D12Resource> CreatePlacedResource(D3D12Heap* heap, uint64_t offset, const D3D12_RESOURCE_DESC& desc,
                                                        uint32_t initial_state, const D3D12_CLEAR_VALUE* optimized_clear);
    // Size and alignment of each resource in a heap and of all of them together (`infos`, may be
    // null, gets one entry per desc). Textures: the larger of D3D12's footprint size and Metal's
    // heapTextureSizeAndAlign, aligned to 64 KiB (4 MiB for MSAA, 4 KiB for small textures that
    // ask for it and fit). SizeInBytes = UINT64_MAX for a desc the device cannot create.
    D3D12_RESOURCE_ALLOCATION_INFO GetResourceAllocationInfo(uint32_t count, const D3D12_RESOURCE_DESC* descs,
                                                             D3D12_RESOURCE_ALLOCATION_INFO1* infos);
    std::unique_ptr<D3D12DescriptorHeap> CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC& desc);
    uint32_t GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE type) const;
    // nullptr when the layout does not fit kMaxRootArgumentBytes (logged).
    std::unique_ptr<D3D12RootSignature> CreateRootSignature(const RootSignatureDesc& desc);
    // Shader-visible views, written as D3D12GpuDescriptor entries at `dest` (a CBV_SRV_UAV or
    // SAMPLER heap handle). `desc` may be null where D3D12 allows it (SRV/UAV: whole resource with
    // its format); a null resource writes a null descriptor. What the gpu core cannot express yet
    // (3D depth-slice ranges, swizzles) is approximated and logged once per reason.
    void CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest);
    void CreateShaderResourceView(D3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                  D3D12_CPU_DESCRIPTOR_HANDLE dest);
    void CreateUnorderedAccessView(D3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                   D3D12_CPU_DESCRIPTOR_HANDLE dest);
    void CreateSampler(const D3D12_SAMPLER_DESC& desc, D3D12_CPU_DESCRIPTOR_HANDLE dest);
    // Copies `count` descriptors of `type` (handles already validated by the caller).
    void CopyDescriptorsSimple(uint32_t count, D3D12_CPU_DESCRIPTOR_HANDLE dest, D3D12_CPU_DESCRIPTOR_HANDLE src,
                               D3D12_DESCRIPTOR_HEAP_TYPE type);
    // `desc` may be nullptr (format and mip 0 of the resource). Mip/array slices other than 0
    // are not supported by gpu::GpuRenderPassDesc yet: the slot is left empty and reported.
    void CreateRenderTargetView(D3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                D3D12_CPU_DESCRIPTOR_HANDLE dest);
    void CreateDepthStencilView(D3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                D3D12_CPU_DESCRIPTOR_HANDLE dest);
    std::unique_ptr<D3D12Fence> CreateFence(uint64_t initial_value, uint32_t flags);
    // type: D3D12_QUERY_HEAP_TYPE (0..3); nullptr for an unknown type or count 0.
    std::unique_ptr<D3D12QueryHeap> CreateQueryHeap(uint32_t type, uint32_t count);
    D3D12TimestampClock& Clock() { return clock_; }
    // Compiles VS/PS from MSL with gpu::GpuCompiler and builds the gpu::GpuPipeline.
    // nullptr on compile error or on state this slice cannot express (logged).
    std::unique_ptr<D3D12PipelineState> CreateGraphicsPipelineStateFromMsl(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc);
    // Never null: a PSO the slice cannot draw with comes back unusable, with the reason (logged
    // once per reason). A built one draws with the root arguments of the list (see "Root arguments"
    // in D3D12GraphicsCommandList); its Metal pipeline exists and is archived.
    std::unique_ptr<D3D12PipelineState> CreatePipelineStateFromMetallib(const D3D12MetallibPipelineDesc& desc);
    std::unique_ptr<D3D12PipelineState> CreateUnusablePipelineState(bool compute, D3D12_PRIMITIVE_TOPOLOGY_TYPE type,
                                                                    std::string reason);
    // The gpu pipeline description of a metallib PSO (loads the libraries into the compiler).
    // Thread-safe (the prepare step runs it from several threads). False with `why` when the
    // slice cannot express it.
    bool BuildMetallibPipelineDesc(const D3D12MetallibPipelineDesc& desc, gpu::GpuPipelineDesc* out,
                                   std::string* why);
    // The same for a PSO with HS/DS/GS (desc.other_stages): the emulation pipeline description.
    bool BuildEmulationPipelineDesc(const D3D12MetallibPipelineDesc& desc, gpu::GpuEmulationPipelineDesc* out,
                                    std::string* why);
    D3D12DropCounter& Drops() { return drops_; }
    // IDXGISwapChain::GetBuffer(index, ID3D12Resource): non-owning wrapper; while it lives the
    // swap chain refuses ResizeBuffers (DXGI_ERROR_INVALID_CALL).
    std::unique_ptr<D3D12Resource> WrapSwapChainBackBuffer(dxgi::DxgiSwapChain& swap_chain, uint32_t index);

private:
    explicit D3D12Device(std::unique_ptr<gpu::GpuDevice> gpu)
        : gpu_(std::move(gpu)), hub_(std::make_shared<D3D12QueueHub>()) {}
    void Pending(const std::string& what);   // logged once per text
    void WriteUnorderedAccessView(D3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                  D3D12GpuDescriptor* entry);
    // Texture a view of `resource` binds (format UNKNOWN = the resource's; zero counts = the rest):
    // the texture itself when the view covers it as it is, a gpu::GpuDevice::GetTextureView view
    // otherwise. nullptr (with a pending line naming `what`) when the core refuses the view.
    void RetargetViews(const std::vector<std::pair<uint64_t, uint64_t>>& moved);
    gpu::GpuTexture* ViewOf(D3D12Resource* resource, DXGI_FORMAT format, gpu::GpuTextureType type,
                            uint32_t base_level, uint32_t levels, uint32_t first_slice, uint32_t slices,
                            const char* what);
    // Typed buffer SRV / UAV entry (texture buffer, IRDescriptorTableSetBufferView).
    void WriteTypedBufferView(gpu::GpuBuffer* buffer, DXGI_FORMAT format, uint64_t first, uint32_t count,
                              D3D12GpuDescriptor* entry, const char* what);
    // Texture description of a D3D12 texture desc (TYPELESS, 1D as 2D, MSAA). False with `why`.
    bool TextureDescFor(const D3D12_RESOURCE_DESC& desc, gpu::GpuTextureDesc* out, const char** why) const;
    std::unique_ptr<gpu::GpuDevice> gpu_;
    D3D12DropCounter drops_;
    std::shared_ptr<D3D12QueueHub> hub_;
    D3D12TimestampClock clock_;
    uint32_t next_occlusion_slot_ = 0;
    std::mutex pending_mu_;
    std::map<std::string, uint64_t> pending_;
    // Static sampler tables by content, kept for the device's life: a recorded list may outlive its
    // root signature, and a game has only a handful of distinct sets.
    uint64_t StaticSamplerTable(const std::vector<StaticSampler>& samplers);
    std::map<std::vector<uint64_t>, gpu::GpuBuffer*> static_sampler_tables_;
    D3D12UavViews uav_views_;   // by CPU handle (see D3D12UavView)
    std::shared_ptr<D3D12HeapList> view_heaps_ = std::make_shared<D3D12HeapList>();
};

} // namespace macky::d3d12
