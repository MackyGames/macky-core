#include "macky/d3d12/d3d12_device.hpp"
#include "d3d12_frame_trace.hpp"
#include "macky/shader_prep.hpp"

#include "macky/dxgi/dxgi_device.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>

namespace macky::d3d12 {

using namespace macky::gpu;
using dxgi::DXGI_ERROR_INVALID_CALL;
using dxgi::E_FAIL;
using dxgi::E_INVALIDARG;
using dxgi::S_OK;

namespace {

void Log(const char* what) { std::fprintf(stderr, "[d3d12] %s\n", what); }

bool IsQueueType(D3D12_COMMAND_LIST_TYPE t) {
    return t == D3D12_COMMAND_LIST_TYPE_DIRECT || t == D3D12_COMMAND_LIST_TYPE_COMPUTE ||
           t == D3D12_COMMAND_LIST_TYPE_COPY;
}

// gpu stages a D3D12 resource state is used by (source or destination of a barrier).
uint8_t StagesFor(uint32_t state) {
    constexpr uint8_t kAll = kStageVertex | kStageFragment | kStageCompute | kStageBlit;
    if (state == D3D12_RESOURCE_STATE_COMMON) return kAll;   // also PRESENT
    uint8_t s = 0;
    if (state & (D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER)) s |= kStageVertex | kStageFragment;
    if (state & D3D12_RESOURCE_STATE_INDEX_BUFFER) s |= kStageVertex;
    if (state & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE |
                 D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
        s |= kStageFragment;
    if (state & (D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT))
        s |= kStageVertex | kStageCompute;
    if (state & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) s |= kStageVertex | kStageFragment | kStageCompute;
    if (state & (D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_COPY_SOURCE |
                 D3D12_RESOURCE_STATE_RESOLVE_DEST | D3D12_RESOURCE_STATE_RESOLVE_SOURCE))
        s |= kStageBlit;
    return s ? s : kAll;
}

bool ToBlend(D3D12_BLEND b, GpuBlendFactor* out) {
    switch (b) {
        case D3D12_BLEND_ZERO: *out = GpuBlendFactor::Zero; return true;
        case D3D12_BLEND_ONE: *out = GpuBlendFactor::One; return true;
        case D3D12_BLEND_SRC_COLOR: *out = GpuBlendFactor::SrcColor; return true;
        case D3D12_BLEND_INV_SRC_COLOR: *out = GpuBlendFactor::OneMinusSrcColor; return true;
        case D3D12_BLEND_SRC_ALPHA: *out = GpuBlendFactor::SrcAlpha; return true;
        case D3D12_BLEND_INV_SRC_ALPHA: *out = GpuBlendFactor::OneMinusSrcAlpha; return true;
        case D3D12_BLEND_DEST_ALPHA: *out = GpuBlendFactor::DstAlpha; return true;
        case D3D12_BLEND_INV_DEST_ALPHA: *out = GpuBlendFactor::OneMinusDstAlpha; return true;
        case D3D12_BLEND_DEST_COLOR: *out = GpuBlendFactor::DstColor; return true;
        case D3D12_BLEND_INV_DEST_COLOR: *out = GpuBlendFactor::OneMinusDstColor; return true;
        case D3D12_BLEND_SRC_ALPHA_SAT: *out = GpuBlendFactor::SrcAlphaSaturate; return true;
        case D3D12_BLEND_BLEND_FACTOR: *out = GpuBlendFactor::BlendColor; return true;
        case D3D12_BLEND_INV_BLEND_FACTOR: *out = GpuBlendFactor::OneMinusBlendColor; return true;
        default: return false;   // SRC1_* (dual source): not in gpu::GpuBlendFactor
    }
}

bool ToBlendOp(D3D12_BLEND_OP op, GpuBlendOp* out) {
    switch (op) {
        case D3D12_BLEND_OP_ADD: *out = GpuBlendOp::Add; return true;
        case D3D12_BLEND_OP_SUBTRACT: *out = GpuBlendOp::Subtract; return true;
        case D3D12_BLEND_OP_REV_SUBTRACT: *out = GpuBlendOp::ReverseSubtract; return true;
        case D3D12_BLEND_OP_MIN: *out = GpuBlendOp::Min; return true;
        case D3D12_BLEND_OP_MAX: *out = GpuBlendOp::Max; return true;
        default: return false;
    }
}

bool ToCompare(D3D12_COMPARISON_FUNC f, GpuCompare* out) {
    if (f < D3D12_COMPARISON_FUNC_NEVER || f > D3D12_COMPARISON_FUNC_ALWAYS) return false;
    *out = static_cast<GpuCompare>(f - 1);   // same order: NEVER..ALWAYS
    return true;
}

bool ToStencilOp(D3D12_STENCIL_OP op, GpuStencilOp* out) {
    switch (op) {
        case D3D12_STENCIL_OP_KEEP: *out = GpuStencilOp::Keep; return true;
        case D3D12_STENCIL_OP_ZERO: *out = GpuStencilOp::Zero; return true;
        case D3D12_STENCIL_OP_REPLACE: *out = GpuStencilOp::Replace; return true;
        case D3D12_STENCIL_OP_INCR_SAT: *out = GpuStencilOp::IncrClamp; return true;
        case D3D12_STENCIL_OP_DECR_SAT: *out = GpuStencilOp::DecrClamp; return true;
        case D3D12_STENCIL_OP_INVERT: *out = GpuStencilOp::Invert; return true;
        case D3D12_STENCIL_OP_INCR: *out = GpuStencilOp::IncrWrap; return true;
        case D3D12_STENCIL_OP_DECR: *out = GpuStencilOp::DecrWrap; return true;
        default: return false;
    }
}

bool ToStencilFace(const D3D12_DEPTH_STENCILOP_DESC& d, GpuStencilFaceDesc* out) {
    return ToCompare(d.StencilFunc, &out->compare) && ToStencilOp(d.StencilFailOp, &out->fail_op) &&
           ToStencilOp(d.StencilDepthFailOp, &out->depth_fail_op) && ToStencilOp(d.StencilPassOp, &out->pass_op);
}

bool ToPrimitive(D3D_PRIMITIVE_TOPOLOGY t, GpuPrimitive* out) {
    switch (t) {
        case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: *out = GpuPrimitive::Points; return true;
        case D3D_PRIMITIVE_TOPOLOGY_LINELIST: *out = GpuPrimitive::Lines; return true;
        case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP: *out = GpuPrimitive::LineStrip; return true;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST: *out = GpuPrimitive::Triangles; return true;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: *out = GpuPrimitive::TriangleStrip; return true;
        default: return false;   // adjacency and patch lists: not supported by gpu::GpuPrimitive
    }
}

// The IA topology of a draw with an emulation PSO as IRRuntimePrimitiveType (*out). Null when it
// fits the PSO, else the drop reason: a tessellation PSO takes an N-control-point patch list with N
// = the hull shader's input control points (the runtime maps every patch list to its triangle
// value); a GS PSO takes the topologies of its input primitive (D3D12 leaves other pairings
// undefined; the debug layer reports them).
const char* EmulatedPrimitive(D3D_PRIMITIVE_TOPOLOGY t, const D3D12PipelineState& pso, uint8_t* out) {
    if (pso.ControlPoints()) {
        if (t != static_cast<uint32_t>(D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST) + pso.ControlPoints() - 1)
            return "IA topology is not the patch list of the hull shader's control point count";
        *out = 3;
        return nullptr;
    }
    // IRInputPrimitive of the GS: 1 point, 2 line, 3 triangle, 6 line adj, 7 triangle adj.
    uint8_t prim = 0;
    uint32_t input = 0;
    switch (t) {
        case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: prim = 0, input = 1; break;
        case D3D_PRIMITIVE_TOPOLOGY_LINELIST: prim = 1, input = 2; break;
        case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP: prim = 2, input = 2; break;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST: prim = 3, input = 3; break;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: prim = 4, input = 3; break;
        case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ: prim = 5, input = 6; break;
        case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ: prim = 7, input = 6; break;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ: prim = 6, input = 7; break;
        case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
            return "triangle strip with adjacency has no geometry emulation in Metal Shader Converter";
        default: return "primitive topology not set or not valid for a geometry shader";
    }
    if (pso.GeometryInputPrimitive() != input) return "IA topology does not match the geometry shader input primitive";
    *out = prim;
    return nullptr;
}

D3D12_PRIMITIVE_TOPOLOGY_TYPE TypeOf(GpuPrimitive p) {
    switch (p) {
        case GpuPrimitive::Points: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
        case GpuPrimitive::Lines:
        case GpuPrimitive::LineStrip: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
        default: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
}

uint64_t ShaderHash(const D3D12_MSL_SHADER& s) {
    if (s.hash) return s.hash;
    std::string key(s.msl);
    key.push_back('\0');
    key += s.entry;
    return HashBytesFnv1a(key.data(), key.size());
}

uint32_t FullMipCount(uint64_t w, uint32_t h, uint32_t d) {
    uint64_t m = std::max<uint64_t>({w, h, d, 1});
    uint32_t n = 1;
    while (m > 1) {
        m >>= 1;
        ++n;
    }
    return n;
}

uint64_t AlignUp64(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

void LogCopyOnce(const char* what) {   // copy paths (the query paths have their own LogOnce below)
    static std::set<std::string> seen;
    if (seen.insert(what).second) Log(what);
}

// Shape of a D3D12 resource for subresource math (MipLevels 0 = full chain; 1D has height 1).
struct ResourceShape {
    uint32_t mips = 1, array = 1, planes = 1;
    uint64_t width = 0;
    uint32_t height = 1, depth = 1;
};

bool ShapeOf(const D3D12_RESOURCE_DESC& d, ResourceShape* out) {
    ResourceShape s;
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        s.width = d.Width;
        *out = s;
        return d.Width != 0;
    }
    if (d.Dimension < D3D12_RESOURCE_DIMENSION_TEXTURE1D || d.Dimension > D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
        d.Width == 0 || d.Width > 0xFFFFFFFFu)
        return false;
    s.width = d.Width;
    s.height = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? 1u : std::max(1u, d.Height);
    const bool is3d = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    s.depth = is3d ? std::max<uint32_t>(1u, d.DepthOrArraySize) : 1u;
    s.array = is3d ? 1u : std::max<uint32_t>(1u, d.DepthOrArraySize);
    s.mips = d.MipLevels ? d.MipLevels : FullMipCount(s.width, s.height, s.depth);
    s.planes = dxgi::DxgiPlaneCount(d.Format);
    *out = s;
    return true;
}

struct SubresourceInfo {
    uint32_t mip = 0, slice = 0, plane = 0;
    uint32_t w = 1, h = 1, d = 1;   // extent of the mip in texels
};

bool DecodeSubresource(const D3D12_RESOURCE_DESC& desc, uint32_t sub, SubresourceInfo* out) {
    ResourceShape s;
    if (!ShapeOf(desc, &s) || desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return false;
    const uint64_t per_plane = uint64_t(s.mips) * s.array;
    if (sub >= per_plane * s.planes) return false;
    SubresourceInfo i;
    i.plane = static_cast<uint32_t>(sub / per_plane);
    i.mip = static_cast<uint32_t>(sub % s.mips);
    i.slice = static_cast<uint32_t>((sub / s.mips) % s.array);
    i.w = static_cast<uint32_t>(std::max<uint64_t>(1, s.width >> i.mip));
    i.h = std::max(1u, s.height >> i.mip);
    i.d = std::max(1u, s.depth >> i.mip);
    *out = i;
    return true;
}

// Depth formats the device stores wider than D3D12 lays them out in buffers.
enum class DepthWidening : uint8_t { kNone, kD24, kD16 };

DepthWidening WideningOf(const D3D12Resource& r, uint32_t plane) {
    if (plane != 0) return DepthWidening::kNone;
    switch (r.GetDesc().Format) {
        case dxgi::DXGI_FORMAT_R24G8_TYPELESS:
        case dxgi::DXGI_FORMAT_D24_UNORM_S8_UINT: return DepthWidening::kD24;
        case dxgi::DXGI_FORMAT_R16_TYPELESS:
        case dxgi::DXGI_FORMAT_D16_UNORM:
            return r.Texture() && r.Texture()->desc.format == GpuFormat::D32Float ? DepthWidening::kD16
                                                                                    : DepthWidening::kNone;
        default: return DepthWidening::kNone;
    }
}

constexpr uint32_t kRootConstBytes = kMaxRoot32BitConstants * 4u;

// Buffer indices of the converter's runtime (metal_irconverter_runtime.h: kIRDescriptorHeapBindPoint
// 0, kIRSamplerHeapBindPoint 1, kIRArgumentBufferBindPoint 2, kIRArgumentBufferDrawArgumentsBindPoint
// 4, kIRArgumentBufferUniformsBindPoint 5). This header stays free of the converter's headers.
constexpr uint32_t kMscHeapBindPoint[2] = {0, 1};
constexpr uint32_t kMscArgumentBufferBindPoint = 2;
constexpr uint32_t kMscHullDomainArgumentBufferBindPoint = 3;
constexpr uint32_t kMscVertexBuffersBindPoint = 6;   // kIRVertexBufferBindPoint: IRRuntimeVertexBuffers (emulation)
constexpr uint32_t kMscDrawArgumentsBindPoint = 4;
constexpr uint32_t kMscUniformsBindPoint = 5;

static_assert(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) == 40, "D3D12_SHADER_RESOURCE_VIEW_DESC is 40 bytes on x64");
static_assert(sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) == 40, "D3D12_UNORDERED_ACCESS_VIEW_DESC is 40 bytes on x64");
static_assert(sizeof(D3D12_SAMPLER_DESC) == 52, "D3D12_SAMPLER_DESC is 52 bytes");
static_assert(sizeof(D3D12_CONSTANT_BUFFER_VIEW_DESC) == 16, "D3D12_CONSTANT_BUFFER_VIEW_DESC is 16 bytes");

GpuAddress ToAddress(D3D12_TEXTURE_ADDRESS_MODE m) {
    switch (m) {
        case D3D12_TEXTURE_ADDRESS_MODE_MIRROR: return GpuAddress::MirrorRepeat;
        case D3D12_TEXTURE_ADDRESS_MODE_CLAMP: return GpuAddress::ClampToEdge;
        case D3D12_TEXTURE_ADDRESS_MODE_BORDER: return GpuAddress::ClampToBorder;
        case D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE: return GpuAddress::MirrorClampToEdge;
        default: return GpuAddress::Repeat;
    }
}

uint64_t FloatBits(float f) {
    uint32_t b;
    std::memcpy(&b, &f, 4);
    return b;
}

} // namespace

// ================================================================================================
// D3D12DropCounter
// ================================================================================================

void D3D12DropCounter::Note(const std::string& reason) {
    const std::lock_guard<std::recursive_mutex> lock(mu_);
    if (counts_[reason]++ == 0)
        std::fprintf(stderr, "[d3d12] dropped (first time; counted, summary every %llds): %s\n",
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(interval).count()),
                     reason.c_str());
    ++total_;
    Tick();
}

void D3D12DropCounter::Tick() {
    if (std::chrono::steady_clock::now() - last_summary_ >= interval) Summary(false);
}

void D3D12DropCounter::Summary(bool final) {
    const std::lock_guard<std::recursive_mutex> lock(mu_);
    last_summary_ = std::chrono::steady_clock::now();
    if (total_ == 0 || (!final && total_ == total_at_summary_)) return;
    std::string line;
    for (const auto& kv : counts_) {
        if (!line.empty()) line += "; ";
        line += kv.first + " x " + std::to_string(kv.second);
    }
    std::fprintf(stderr, "[d3d12] %s: %llu draws/dispatches dropped (%llu new): %s\n",
                 final ? "dropped at exit" : "dropped", static_cast<unsigned long long>(total_),
                 static_cast<unsigned long long>(total_ - total_at_summary_), line.c_str());
    total_at_summary_ = total_;
}

// ================================================================================================
// D3D12Resource
// ================================================================================================

uint32_t D3D12SubresourceCount(const D3D12_RESOURCE_DESC& desc) {
    ResourceShape s;
    if (!ShapeOf(desc, &s)) return 0;
    return s.mips * s.array * s.planes;
}

bool D3D12GetCopyableFootprints(const D3D12_RESOURCE_DESC& desc, uint32_t first, uint32_t count, uint64_t base_offset,
                                D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts, uint32_t* num_rows, uint64_t* row_sizes,
                                uint64_t* total_bytes) {
    if (layouts) std::memset(layouts, 0xFF, sizeof(*layouts) * count);
    if (num_rows) std::memset(num_rows, 0xFF, sizeof(*num_rows) * count);
    if (row_sizes) std::memset(row_sizes, 0xFF, sizeof(*row_sizes) * count);
    if (total_bytes) *total_bytes = ~0ull;
    ResourceShape shape;
    if (!ShapeOf(desc, &shape)) return false;
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (first != 0 || count > 1) return false;
        if (count == 1) {
            if (layouts) {
                layouts[0].Offset = base_offset;
                layouts[0].Footprint = {dxgi::DXGI_FORMAT_UNKNOWN, static_cast<uint32_t>(desc.Width), 1, 1,
                                        static_cast<uint32_t>(AlignUp64(desc.Width, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT))};
            }
            if (num_rows) num_rows[0] = 1;
            if (row_sizes) row_sizes[0] = desc.Width;
        }
        if (total_bytes) *total_bytes = count ? desc.Width : 0;
        return true;
    }
    const uint32_t subs = shape.mips * shape.array * shape.planes;
    if (first >= subs || count > subs - first) return false;
    for (uint32_t p = 0; p < shape.planes; ++p)
        if (!dxgi::DxgiPlane(desc.Format, p).bytes) return false;
    uint64_t offset = 0, total = 0;
    for (uint32_t i = 0; i < count; ++i) {
        SubresourceInfo si;
        DecodeSubresource(desc, first + i, &si);
        const dxgi::DxgiPlaneLayout pl = dxgi::DxgiPlane(desc.Format, si.plane);
        const uint32_t w = static_cast<uint32_t>(AlignUp64(si.w, pl.block));
        const uint32_t h = static_cast<uint32_t>(AlignUp64(si.h, pl.block));
        const uint32_t rows = h / pl.block;
        const uint64_t row_size = uint64_t(w / pl.block) * pl.bytes;
        // 512-byte pitch for depth-stencil formats: observed on NV and WARP (vkd3d-proton,
        // libs/vkd3d/device.c:8434-8437, test_get_copyable_footprints_planar).
        const uint64_t pitch = AlignUp64(row_size, uint64_t(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) * shape.planes);
        if (layouts) {
            layouts[i].Offset = base_offset + offset;
            layouts[i].Footprint = {pl.format, w, h, si.d, static_cast<uint32_t>(pitch)};
        }
        if (num_rows) num_rows[i] = rows;
        if (row_sizes) row_sizes[i] = row_size;
        const uint64_t size = (si.d - 1) * pitch * rows + (rows - 1) * pitch + row_size;
        total = offset + size;
        offset = AlignUp64(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    }
    if (total_bytes) *total_bytes = total;
    return true;
}

D3D12Heap::~D3D12Heap() { device_.Destroy(heap_); }   // deferred past the next Submit

D3D12Resource::D3D12Resource(GpuDevice& device, const D3D12_RESOURCE_DESC& desc, D3D12_HEAP_TYPE heap)
    : device_(device), desc_(desc), heap_(heap) {}

D3D12Resource::~D3D12Resource() {
    if (owns_gpu_resource_) {
        if (buffer_) device_.Destroy(buffer_);   // deferred past the next Submit
        if (texture_) device_.Destroy(texture_);
    }
    if (swap_chain_) swap_chain_->ReleaseBufferRef();
}

HRESULT D3D12Resource::Map(uint32_t subresource, const D3D12_RANGE*, void** out) {
    if (subresource != 0 || !buffer_ || !buffer_->cpu) {
        if (out) *out = nullptr;
        return E_INVALIDARG;   // DEFAULT heaps and textures are not CPU-mappable here
    }
    ++map_count_;
    if (out) *out = buffer_->cpu;
    return S_OK;
}

void D3D12Resource::Unmap(uint32_t subresource, const D3D12_RANGE*) {
    if (subresource == 0 && map_count_) --map_count_;
}

D3D12_GPU_VIRTUAL_ADDRESS D3D12Resource::GetGPUVirtualAddress() const {
    return buffer_ ? buffer_->gpu_address : 0;
}

// ================================================================================================
// D3D12DescriptorHeap
// ================================================================================================

D3D12DescriptorHeap::D3D12DescriptorHeap(GpuDevice& device, const D3D12_DESCRIPTOR_HEAP_DESC& desc)
    : device_(device), desc_(desc) {
    if (!HoldsViews()) {
        slots_.resize(desc.NumDescriptors);
    } else if (desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
        views_ = device_.CreateBuffer(size_t(desc.NumDescriptors) * sizeof(D3D12GpuDescriptor), true);
        if (views_) std::memset(views_->cpu, 0, views_->size);   // null descriptors until written
    } else {
        host_views_.resize(desc.NumDescriptors);
    }
}

D3D12DescriptorHeap::~D3D12DescriptorHeap() {
    if (list_) {
        const std::lock_guard<std::mutex> lock(list_->mu);
        auto& v = list_->heaps;
        v.erase(std::remove(v.begin(), v.end(), this), v.end());
    }
    if (views_) device_.Destroy(views_);   // deferred past the next Submit
}

bool D3D12DescriptorHeap::HoldsViews() const {
    return desc_.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || desc_.Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
}

uint8_t* D3D12DescriptorHeap::Base() const {
    if (!HoldsViews()) return reinterpret_cast<uint8_t*>(const_cast<D3D12Descriptor*>(slots_.data()));
    if (views_) return static_cast<uint8_t*>(views_->cpu);
    return reinterpret_cast<uint8_t*>(const_cast<D3D12GpuDescriptor*>(host_views_.data()));
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12DescriptorHeap::GetCPUDescriptorHandleForHeapStart() const {
    return {reinterpret_cast<size_t>(Base())};
}
D3D12_GPU_DESCRIPTOR_HANDLE D3D12DescriptorHeap::GetGPUDescriptorHandleForHeapStart() const {
    // Shader-visible view heaps only: the GPU address of the first IRDescriptorTableEntry, so a
    // descriptor table handle is the table address the converted shaders read.
    return {views_ ? views_->gpu_address : 0};
}
uint32_t D3D12DescriptorHeap::GetDescriptorHandleIncrementSize() const {
    return static_cast<uint32_t>(HoldsViews() ? sizeof(D3D12GpuDescriptor) : sizeof(D3D12Descriptor));
}
bool D3D12DescriptorHeap::Contains(D3D12_CPU_DESCRIPTOR_HANDLE h, uint32_t count) const {
    const size_t base = reinterpret_cast<size_t>(Base());
    const size_t inc = GetDescriptorHandleIncrementSize();
    if (!base || h.ptr < base || count == 0) return false;
    const size_t off = h.ptr - base;
    return off % inc == 0 && off / inc + count <= desc_.NumDescriptors;
}
bool D3D12DescriptorHeap::ContainsGpu(D3D12_GPU_DESCRIPTOR_HANDLE h) const {
    if (!views_ || h.ptr < views_->gpu_address) return false;
    const uint64_t off = h.ptr - views_->gpu_address;
    return off % sizeof(D3D12GpuDescriptor) == 0 && off / sizeof(D3D12GpuDescriptor) < desc_.NumDescriptors;
}
D3D12Descriptor* D3D12DescriptorHeap::Resolve(D3D12_CPU_DESCRIPTOR_HANDLE h) const {
    if (HoldsViews() || !Contains(h)) return nullptr;
    return reinterpret_cast<D3D12Descriptor*>(h.ptr);
}
D3D12GpuDescriptor* D3D12DescriptorHeap::ResolveView(D3D12_CPU_DESCRIPTOR_HANDLE h) const {
    if (!HoldsViews() || !Contains(h)) return nullptr;
    return reinterpret_cast<D3D12GpuDescriptor*>(h.ptr);
}

// ================================================================================================
// D3D12RootSignature
// ================================================================================================

D3D12RootSignature::D3D12RootSignature(RootSignatureDesc desc)
    : desc_(std::move(desc)), layout_(ComputeRootArgumentLayout(desc_)), layout_hash_(HashLayout(layout_)) {}

uint64_t D3D12RootSignature::HashLayout(const RootArgumentLayout& l) {
    std::vector<uint32_t> words;
    words.push_back(l.size);
    words.push_back(l.static_samplers);
    for (const RootArgumentLayout::Param& p : l.params) {
        words.push_back(p.type);
        words.push_back(p.offset);
        words.push_back(p.size);
    }
    const uint64_t h = HashBytesFnv1a(words.data(), words.size() * sizeof(uint32_t));
    return h ? h : 1;   // 0 means "no root signature"
}

// ================================================================================================
// D3D12Fence
// ================================================================================================

D3D12Fence::D3D12Fence(GpuDevice& device, uint64_t initial, std::shared_ptr<D3D12QueueHub> hub)
    : hub_(std::move(hub)), device_(device), value_(initial) {}

D3D12Fence::~D3D12Fence() {
    if (hub_) hub_->ForgetFence(this);
}

void D3D12Fence::QueueSignal(uint64_t value, GpuTimeline t) {
    pending_.emplace_back(value, t);
    Update();
}

void D3D12Fence::Update() {
    const GpuTimeline done = device_.CompletedValue();
    while (!pending_.empty() && pending_.front().second <= done) {
        value_ = pending_.front().first;   // queue signals land in submission order
        pending_.pop_front();
    }
}

uint64_t D3D12Fence::GetCompletedValue() {
    if (device_.Lost()) return UINT64_MAX;   // as D3D12 does with every fence of a removed device
    Update();
    return value_;
}

bool D3D12Fence::Reaches(uint64_t value) {
    if (device_.Lost()) return true;
    Update();
    if (value_ >= value) return true;
    for (const auto& p : pending_)
        if (p.first >= value) return true;
    return false;
}

GpuTimeline D3D12Fence::TimelineOf(uint64_t value) {
    if (device_.Lost()) return 0;
    Update();
    if (value_ >= value) return 0;
    for (const auto& p : pending_)
        if (p.first >= value) return p.second;
    return 0;
}

HRESULT D3D12Fence::SignalFromCpu(uint64_t value) {
    Update();
    value_ = value;
    // Queue signals the CPU value overtakes would land later and lower the value again.
    while (!pending_.empty() && pending_.front().first <= value) pending_.pop_front();
    if (hub_) hub_->Pump();   // queues waiting for this value continue now
    return S_OK;
}

HRESULT D3D12Fence::WaitForValue(uint64_t value) {
    if (device_.Lost()) return S_OK;
    Update();
    if (value_ >= value) return S_OK;
    for (const auto& p : pending_) {
        if (p.first >= value) {
            device_.Wait(p.second);
            Update();
            return S_OK;
        }
    }
    return E_FAIL;   // nothing queued can reach `value`
}

// ================================================================================================
// D3D12CommandAllocator / D3D12PipelineState
// ================================================================================================

HRESULT D3D12CommandAllocator::Reset() {
    if (recording_) return E_FAIL;   // a command list is still recording from this allocator
    return S_OK;
}

GpuPipeline* D3D12PipelineState::Pipeline(GpuPrimitive prim, std::string* why) {
    const auto i = static_cast<size_t>(prim);
    if (i >= 5 || TypeOf(prim) != topology_type_) return nullptr;
    GpuPipeline* p = variants_[i].load(std::memory_order_acquire);
    if (!p) {
        GpuPipelineDesc d = desc_;
        d.topology = prim;
        p = compiler_.GetPipeline(d, why);   // the same one for whoever asks
        variants_[i].store(p, std::memory_order_release);
    }
    return p;
}

// ================================================================================================
// D3D12GraphicsCommandList
// ================================================================================================

D3D12GraphicsCommandList::D3D12GraphicsCommandList(GpuDevice& device, D3D12_COMMAND_LIST_TYPE type,
                                                   D3D12DropCounter* drops)
    : device_(device), type_(type), drops_(drops) {}

namespace {
std::string TraceList(const gpu::GpuCommandList* l) {
    char b[24];
    std::snprintf(b, sizeof(b), "L%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(l) & 0xFFFFFFFull));
    return b;
}
}  // namespace

bool D3D12GraphicsCommandList::Drop(const std::string& reason) {
    ++skipped_draws_;
    if (drops_) drops_->Note(reason);
    return false;
}

D3D12GraphicsCommandList::~D3D12GraphicsCommandList() {
    if (allocator_ && allocator_->recording_ == this) allocator_->recording_ = nullptr;
    if (list_) {
        // gpu::GpuCommandList has no "abandon": hand it back through Submit (open, see header).
        Log("command list destroyed with unsubmitted work: submitted to release it");
        EndPass();
        device_.Submit(list_);
        list_ = nullptr;
    }
    for (gpu::GpuBuffer* b : staging_) device_.Destroy(b);
}

void D3D12GraphicsCommandList::ResetState() {
    barriers_.clear();
    color_clears_.clear();
    depth_clears_.clear();
    std::fill(std::begin(rtv_), std::end(rtv_), nullptr);
    num_rtv_ = 0;
    dsv_ = nullptr;
    pass_open_ = false;
    bound_pipeline_ = nullptr;
    pso_ = nullptr;
    topology_ = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    viewport_ = {};
    has_viewport_ = false;
    scissor_ = {};
    has_scissor_ = false;
    std::fill(std::begin(blend_factor_), std::end(blend_factor_), 0.0f);
    stencil_ref_ = 0;
    std::fill(std::begin(vbs_), std::end(vbs_), D3D12_VERTEX_BUFFER_VIEW{});
    vb_dirty_ = 0;
    ib_ = {};
    std::memset(root_consts_, 0, sizeof(root_consts_));
    root_const_dirty_ = 0;
    graphics_ = RootBindings{};
    compute_ = RootBindings{};
    heaps_[0] = heaps_[1] = nullptr;
    heaps_dirty_ = false;
    compute_heaps_dirty_ = true;
    converter_model_bound_ = false;
    barrier_batches_ = folded_barriers_ = render_passes_ = skipped_draws_ = argument_uploads_ = 0;
}

HRESULT D3D12GraphicsCommandList::Reset(D3D12CommandAllocator* allocator, D3D12PipelineState* initial_state) {
    if (!allocator || allocator->type_ != type_) return E_INVALIDARG;
    if (state_ == State::kRecording) return E_FAIL;              // Close first
    if (allocator->recording_ && allocator->recording_ != this) return E_INVALIDARG;
    if (list_) {
        // Closed but never executed: the work is dropped by D3D12, but the core can only release
        // a gpu::GpuCommandList through Submit (open, see header).
        Log("Reset of a closed list that was never executed: its commands are submitted");
        device_.Submit(list_);
        list_ = nullptr;
    }
    for (gpu::GpuBuffer* b : staging_) device_.Destroy(b);   // that submission has carried them
    staging_.clear();
    occlusion_active_ = false;
    list_ = device_.BeginCommandList();
    if (!list_) return E_FAIL;
    ResetState();
    allocator_ = allocator;
    allocator->recording_ = this;
    pso_ = initial_state;
    state_ = State::kRecording;
    return S_OK;
}

HRESULT D3D12GraphicsCommandList::Close() {
    if (state_ != State::kRecording) return E_FAIL;
    FlushBarriers();
    MaterializeClears(nullptr);
    EndPass();
    if (allocator_ && allocator_->recording_ == this) allocator_->recording_ = nullptr;
    state_ = State::kExecutable;
    return S_OK;
}

bool D3D12GraphicsCommandList::Recording(const char* what) {
    if (state_ == State::kRecording && list_) return true;
    std::fprintf(stderr, "[d3d12] %s on a command list that is not recording: ignored\n", what);
    return false;
}

bool D3D12GraphicsCommandList::InPass(const GpuTexture* t) const {
    if (!pass_open_ || !t) return false;
    if (dsv_ == t) return true;
    for (uint32_t i = 0; i < num_rtv_; ++i)
        if (rtv_[i] == t) return true;
    return false;
}

void D3D12GraphicsCommandList::ResourceBarrier(uint32_t count, const D3D12_RESOURCE_BARRIER* barriers) {
    if (!Recording("ResourceBarrier") || !barriers) return;
    for (uint32_t i = 0; i < count; ++i) {
        const D3D12_RESOURCE_BARRIER& b = barriers[i];
        if (b.Flags & (D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY | D3D12_RESOURCE_BARRIER_FLAG_END_ONLY)) {
            // Split barriers: the END half carries the dependency; the BEGIN half is dropped.
            if (b.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) continue;
        }
        if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            const auto& t = b.Transition;
            if (!t.pResource) continue;
            bool folded = false;
            for (size_t k = barriers_.size(); k-- > 0;) {
                PendingBarrier& p = barriers_[k];
                if (p.type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || p.resource != t.pResource ||
                    p.subresource != t.Subresource)
                    continue;
                if (p.after == t.StateBefore) {
                    p.after = t.StateAfter;   // A->B + B->C = A->C
                    ++folded_barriers_;
                    if (p.before == p.after) {   // A->B->A: no transition left
                        barriers_.erase(barriers_.begin() + static_cast<std::ptrdiff_t>(k));
                        ++folded_barriers_;
                    }
                    folded = true;
                }
                break;
            }
            if (!folded && t.StateBefore != t.StateAfter)
                barriers_.push_back({b.Type, t.pResource, t.Subresource, t.StateBefore, t.StateAfter});
        } else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
            const bool dup = !barriers_.empty() && barriers_.back().type == D3D12_RESOURCE_BARRIER_TYPE_UAV &&
                             barriers_.back().resource == b.UAV.pResource;
            if (dup) {
                ++folded_barriers_;
                continue;
            }
            barriers_.push_back({b.Type, b.UAV.pResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS});
        } else if (b.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
            barriers_.push_back({b.Type, b.Aliasing.pResourceAfter, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON});
        }
    }
}

void D3D12GraphicsCommandList::FlushBarriers() {
    if (barriers_.empty()) return;
    if (trace::Active())
        for (const PendingBarrier& p : barriers_)
            if (p.resource && p.resource->Texture())
                trace::Line("    barrier " + TraceList(list_) + " " + device_.LabelOf(p.resource->Texture()) + " type" +
                            std::to_string(static_cast<int>(p.type)) + " " + prep::Hex64(p.before).substr(10) + ">" +
                            prep::Hex64(p.after).substr(10));
    // A texture leaving render-target use must see its pending clear first; transitions into
    // RENDER_TARGET keep the clear pending so it folds into the next pass's loadAction.
    constexpr uint32_t kTargetStates = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE;
    for (const PendingBarrier& p : barriers_) {
        if (p.resource && p.resource->Texture() && !(p.after & kTargetStates))
            MaterializeClears(p.resource->Texture());
    }
    // Every gpu encoder opens with a full queue barrier (gpu_metal4.mm, OpenBarrier), so
    // dependencies that cross a render pass are already ordered once the pass ends. Only
    // transfers sharing one blit encoder need an explicit barrier.
    EndPass();
    uint8_t after = 0, before = 0;
    for (const PendingBarrier& p : barriers_) {
        after |= StagesFor(p.before);
        before |= StagesFor(p.after);
    }
    constexpr uint8_t kTransfer = kStageBlit | kStageCompute;
    if ((after & kTransfer) && (before & kTransfer)) list_->Barrier(after & kTransfer, before & kTransfer);
    barriers_.clear();
    ++barrier_batches_;
}

void D3D12GraphicsCommandList::MaterializeClears(const GpuTexture* only) {
    auto run = [&](GpuRenderPassDesc& rp) {
        EndPass();
        list_->BeginRenderPass(rp);
        list_->EndRenderPass();
        ++render_passes_;
    };
    for (size_t i = 0; i < color_clears_.size();) {
        const ColorClear& c = color_clears_[i];
        if (only && c.texture != only && c.owner != only) {
            ++i;
            continue;
        }
        GpuRenderPassDesc rp;
        rp.color_count = 1;
        rp.color[0].tex = c.texture;
        rp.color[0].clear = true;
        std::memcpy(rp.color[0].rgba, c.rgba, sizeof(c.rgba));
        run(rp);
        if (trace::Active()) trace::Line("    clear " + TraceList(list_) + " " + device_.LabelOf(c.texture));
        color_clears_.erase(color_clears_.begin() + static_cast<std::ptrdiff_t>(i));
    }
    for (size_t i = 0; i < depth_clears_.size();) {
        const DepthClear& c = depth_clears_[i];
        if (only && c.texture != only && c.owner != only) {
            ++i;
            continue;
        }
        GpuRenderPassDesc rp;
        rp.color_count = 0;
        rp.depth_stencil = c.texture;
        rp.clear_depth = c.depth;
        rp.clear_stencil = c.stencil;
        rp.depth = c.depth_value;
        rp.stencil = c.stencil_value;
        run(rp);
        depth_clears_.erase(depth_clears_.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

void D3D12GraphicsCommandList::EndPass() {
    if (!pass_open_) return;
    list_->EndRenderPass();
    pass_open_ = false;
    bound_pipeline_ = nullptr;
    if (trace::Active() && trace::SaveOutputs()) {
        for (uint32_t i = 0; i < num_rtv_; ++i) trace::SaveTexture(device_, list_, trace_pass_, "rt" + std::to_string(i), rtv_[i]);
        trace::SaveTexture(device_, list_, trace_pass_, "depth", dsv_);
    }
}

bool D3D12GraphicsCommandList::EnsurePass() {
    if (pass_open_) return true;
    if (num_rtv_ == 0 && !dsv_) return false;
    GpuRenderPassDesc rp;
    rp.color_count = static_cast<uint8_t>(num_rtv_);
    for (uint32_t i = 0; i < num_rtv_; ++i) {
        rp.color[i].tex = rtv_[i];
        for (size_t k = 0; k < color_clears_.size(); ++k) {
            if (color_clears_[k].texture != rtv_[i]) continue;
            rp.color[i].clear = true;
            std::memcpy(rp.color[i].rgba, color_clears_[k].rgba, sizeof(color_clears_[k].rgba));
            color_clears_.erase(color_clears_.begin() + static_cast<std::ptrdiff_t>(k));
            break;
        }
    }
    if (dsv_) {
        rp.depth_stencil = dsv_;
        for (size_t k = 0; k < depth_clears_.size(); ++k) {
            const DepthClear& c = depth_clears_[k];
            if (c.texture != dsv_) continue;
            rp.clear_depth = c.depth;
            rp.clear_stencil = c.stencil;
            rp.depth = c.depth_value;
            rp.stencil = c.stencil_value;
            depth_clears_.erase(depth_clears_.begin() + static_cast<std::ptrdiff_t>(k));
            break;
        }
    }
    list_->BeginRenderPass(rp);
    pass_open_ = true;
    bound_pipeline_ = nullptr;
    ++render_passes_;
    if (trace::Active()) {
        trace_pass_ = trace::NextSequence();
        std::string s = std::to_string(trace_pass_) + " pass " + TraceList(list_);
        auto add = [&](const GpuTexture* t, bool clear) {
            s += t ? " [" + device_.LabelOf(t) + " id" + prep::Hex64(t->resource_id) + " fmt" +
                         std::to_string(static_cast<int>(t->desc.format)) + " " + std::to_string(t->desc.width) + "x" +
                         std::to_string(t->desc.height) + (clear ? " clear]" : "]")
                   : " [none]";
        };
        for (uint32_t i = 0; i < num_rtv_; ++i) add(rtv_[i], rp.color[i].clear);
        s += " depth";
        add(dsv_, rp.clear_depth);
        trace::Line(s);
    }
    ApplyPassState();
    return true;
}

// Metal resets dynamic state at every render pass: re-apply what the D3D12 list holds.
void D3D12GraphicsCommandList::ApplyPassState() {
    if (pso_) {
        list_->SetDepthStencil(pso_->DepthStencil(), stencil_ref_, stencil_ref_);
        list_->SetRasterState(pso_->cull, pso_->winding, pso_->depth_bias, pso_->slope_bias, pso_->wireframe);
    }
    list_->SetBlendColor(blend_factor_);
    if (has_viewport_) {
        const float vp[6] = {viewport_.TopLeftX, viewport_.TopLeftY, viewport_.Width,
                             viewport_.Height,   viewport_.MinDepth, viewport_.MaxDepth};
        list_->SetViewport(vp);
    }
    if (has_scissor_) {
        const GpuTexture* t = num_rtv_ && rtv_[0] ? rtv_[0] : dsv_;
        const int32_t w = t ? static_cast<int32_t>(t->desc.width) : 0;
        const int32_t h = t ? static_cast<int32_t>(t->desc.height) : 0;
        const int32_t x0 = std::clamp(scissor_.left, 0, w), y0 = std::clamp(scissor_.top, 0, h);
        const int32_t x1 = std::clamp(scissor_.right, x0, w), y1 = std::clamp(scissor_.bottom, y0, h);
        list_->SetScissor(x0, y0, static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0));
    }
}

void D3D12GraphicsCommandList::OMSetRenderTargets(uint32_t count, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
                                                  bool single_handle_range, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    if (!Recording("OMSetRenderTargets")) return;
    if (count > kMaxRenderTargets) {
        Log("OMSetRenderTargets: more than 8 render targets (gpu::GpuRenderPassDesc limit)");
        count = kMaxRenderTargets;
    }
    GpuTexture* next[kMaxRenderTargets]{};
    for (uint32_t i = 0; i < count && rtvs; ++i) {
        const size_t ptr = single_handle_range ? rtvs[0].ptr + i * sizeof(D3D12Descriptor) : rtvs[i].ptr;
        const auto* d = reinterpret_cast<const D3D12Descriptor*>(ptr);
        next[i] = d && d->kind == D3D12Descriptor::kRtv ? d->texture : nullptr;
    }
    GpuTexture* next_dsv = nullptr;
    if (dsv && dsv->ptr) {
        const auto* d = reinterpret_cast<const D3D12Descriptor*>(dsv->ptr);
        next_dsv = d->kind == D3D12Descriptor::kDsv ? d->texture : nullptr;
    }
    const bool same = count == num_rtv_ && next_dsv == dsv_ && std::equal(next, next + count, rtv_);
    if (same) return;
    EndPass();
    std::copy(std::begin(next), std::end(next), std::begin(rtv_));
    num_rtv_ = count;
    dsv_ = next_dsv;
}

void D3D12GraphicsCommandList::OMSetBlendFactor(const float rgba[4]) {
    if (!Recording("OMSetBlendFactor")) return;
    static const float kOnes[4] = {1.0f, 1.0f, 1.0f, 1.0f};   // nullptr = {1,1,1,1} (d3d12.h)
    std::memcpy(blend_factor_, rgba ? rgba : kOnes, sizeof(blend_factor_));
    if (pass_open_) list_->SetBlendColor(blend_factor_);
}

void D3D12GraphicsCommandList::OMSetStencilRef(uint32_t ref) {
    if (!Recording("OMSetStencilRef")) return;
    stencil_ref_ = ref;
    if (pass_open_ && pso_) list_->SetDepthStencil(pso_->DepthStencil(), ref, ref);
}

void D3D12GraphicsCommandList::ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE rtv, const float rgba[4],
                                                     uint32_t num_rects, const D3D12_RECT*) {
    if (!Recording("ClearRenderTargetView") || !rgba) return;
    if (num_rects) {
        Log("ClearRenderTargetView with rects: not implemented, clear skipped");
        return;
    }
    const auto* d = reinterpret_cast<const D3D12Descriptor*>(rtv.ptr);
    if (!d || d->kind != D3D12Descriptor::kRtv || !d->texture) return;
    FlushBarriers();
    if (InPass(d->texture)) EndPass();   // the clear becomes the next pass's loadAction
    for (ColorClear& c : color_clears_) {
        if (c.texture == d->texture) {
            std::memcpy(c.rgba, rgba, sizeof(c.rgba));
            return;
        }
    }
    ColorClear c{d->texture, d->resource->Texture(), {rgba[0], rgba[1], rgba[2], rgba[3]}};
    color_clears_.push_back(c);
}

void D3D12GraphicsCommandList::ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE dsv, uint32_t flags, float depth,
                                                     uint8_t stencil, uint32_t num_rects, const D3D12_RECT*) {
    if (!Recording("ClearDepthStencilView")) return;
    if (num_rects) {
        Log("ClearDepthStencilView with rects: not implemented, clear skipped");
        return;
    }
    const auto* d = reinterpret_cast<const D3D12Descriptor*>(dsv.ptr);
    if (!d || d->kind != D3D12Descriptor::kDsv || !d->texture) return;
    const bool cd = flags & D3D12_CLEAR_FLAG_DEPTH, cs = flags & D3D12_CLEAR_FLAG_STENCIL;
    if (!cd && !cs) return;
    FlushBarriers();
    if (InPass(d->texture)) EndPass();
    for (DepthClear& c : depth_clears_) {
        if (c.texture != d->texture) continue;
        if (cd) c.depth_value = depth;
        if (cs) c.stencil_value = stencil;
        c.depth |= cd;
        c.stencil |= cs;
        return;
    }
    depth_clears_.push_back({d->texture, d->resource->Texture(), cd, cs, depth, stencil});
}

// ---- UAV clears ----------------------------------------------------------------------------

namespace {

// Channel layout of a format, logical RGBA order (DXGI values: dxgiformat.h).
enum class ChKind : uint8_t { kUnorm, kSnorm, kFloat, kUint, kSint };
struct ChLayout {
    uint8_t n = 0;          // 0: not a format a UAV clear handles
    ChKind kind[4]{};
    uint8_t bits[4]{};
};

ChLayout Layout(ChKind k, uint8_t n, uint8_t b0, uint8_t b1 = 0, uint8_t b2 = 0, uint8_t b3 = 0) {
    ChLayout l;
    l.n = n;
    const uint8_t b[4] = {b0, b1 ? b1 : b0, b2 ? b2 : b0, b3 ? b3 : b0};
    for (uint8_t i = 0; i < n; ++i) {
        l.kind[i] = k;
        l.bits[i] = b[i];
    }
    return l;
}

ChLayout ViewLayout(uint32_t f) {
    using K = ChKind;
    switch (f) {
        case 2: return Layout(K::kFloat, 4, 32);    // R32G32B32A32_FLOAT
        case 3: return Layout(K::kUint, 4, 32);     // _UINT
        case 4: return Layout(K::kSint, 4, 32);     // _SINT
        case 6: return Layout(K::kFloat, 3, 32);    // R32G32B32_FLOAT
        case 7: return Layout(K::kUint, 3, 32);
        case 8: return Layout(K::kSint, 3, 32);
        case 10: return Layout(K::kFloat, 4, 16);   // R16G16B16A16_FLOAT
        case 11: return Layout(K::kUnorm, 4, 16);
        case 12: return Layout(K::kUint, 4, 16);
        case 13: return Layout(K::kSnorm, 4, 16);
        case 14: return Layout(K::kSint, 4, 16);
        case 16: return Layout(K::kFloat, 2, 32);   // R32G32_FLOAT
        case 17: return Layout(K::kUint, 2, 32);
        case 18: return Layout(K::kSint, 2, 32);
        case 24: return Layout(K::kUnorm, 4, 10, 10, 10, 2);   // R10G10B10A2_UNORM
        case 25: return Layout(K::kUint, 4, 10, 10, 10, 2);    // R10G10B10A2_UINT
        case 26: {                                              // R11G11B10_FLOAT
            ChLayout l = Layout(K::kFloat, 3, 11, 11, 10);
            return l;
        }
        case 28: return Layout(K::kUnorm, 4, 8);    // R8G8B8A8_UNORM
        case 30: return Layout(K::kUint, 4, 8);
        case 31: return Layout(K::kSnorm, 4, 8);
        case 32: return Layout(K::kSint, 4, 8);
        case 34: return Layout(K::kFloat, 2, 16);   // R16G16_FLOAT
        case 35: return Layout(K::kUnorm, 2, 16);
        case 36: return Layout(K::kUint, 2, 16);
        case 37: return Layout(K::kSnorm, 2, 16);
        case 38: return Layout(K::kSint, 2, 16);
        case 41: return Layout(K::kFloat, 1, 32);   // R32_FLOAT
        case 42: return Layout(K::kUint, 1, 32);
        case 43: return Layout(K::kSint, 1, 32);
        case 49: return Layout(K::kUnorm, 2, 8);    // R8G8_UNORM
        case 50: return Layout(K::kUint, 2, 8);
        case 51: return Layout(K::kSnorm, 2, 8);
        case 52: return Layout(K::kSint, 2, 8);
        case 54: return Layout(K::kFloat, 1, 16);   // R16_FLOAT
        case 56: return Layout(K::kUnorm, 1, 16);
        case 57: return Layout(K::kUint, 1, 16);
        case 58: return Layout(K::kSnorm, 1, 16);
        case 59: return Layout(K::kSint, 1, 16);
        case 61: return Layout(K::kUnorm, 1, 8);    // R8_UNORM
        case 62: return Layout(K::kUint, 1, 8);
        case 63: return Layout(K::kSnorm, 1, 8);
        case 64: return Layout(K::kSint, 1, 8);
        case 87: return Layout(K::kUnorm, 4, 8);    // B8G8R8A8_UNORM (channels stay logical RGBA)
        default: return {};
    }
}

ChLayout StorageLayout(GpuFormat f) {
    using K = ChKind;
    switch (f) {
        case GpuFormat::BGRA8: case GpuFormat::RGBA8: return Layout(K::kUnorm, 4, 8);
        case GpuFormat::R8Uint: return Layout(K::kUint, 1, 8);
        case GpuFormat::R16Uint: return Layout(K::kUint, 1, 16);
        case GpuFormat::R32Uint: return Layout(K::kUint, 1, 32);
        case GpuFormat::R16Float: return Layout(K::kFloat, 1, 16);
        case GpuFormat::RG16Float: return Layout(K::kFloat, 2, 16);
        case GpuFormat::RGBA16Float: return Layout(K::kFloat, 4, 16);
        case GpuFormat::R32Float: return Layout(K::kFloat, 1, 32);
        case GpuFormat::RG32Float: return Layout(K::kFloat, 2, 32);
        case GpuFormat::RGBA32Float: return Layout(K::kFloat, 4, 32);
        case GpuFormat::BGR10A2Unorm: case GpuFormat::RGB10A2Unorm: return Layout(K::kUnorm, 4, 10, 10, 10, 2);
        case GpuFormat::RG11B10Float: return Layout(K::kFloat, 3, 11, 11, 10);
        case GpuFormat::R8Unorm: return Layout(K::kUnorm, 1, 8);
        case GpuFormat::RG8Unorm: return Layout(K::kUnorm, 2, 8);
        case GpuFormat::RGBA16Unorm: return Layout(K::kUnorm, 4, 16);
        case GpuFormat::RG16Unorm: return Layout(K::kUnorm, 2, 16);
        case GpuFormat::RGBA32Uint: return Layout(K::kUint, 4, 32);
        case GpuFormat::RG32Uint: return Layout(K::kUint, 2, 32);
        case GpuFormat::RGBA8Snorm: return Layout(K::kSnorm, 4, 8);
        default: return {};   // sRGB, depth, block-compressed, shared exponent: not UAV formats
    }
}

uint32_t Mask(uint8_t bits) { return bits >= 32 ? 0xFFFFFFFFu : (1u << bits) - 1u; }

uint32_t F32Bits(float f) {
    uint32_t b;
    std::memcpy(&b, &f, 4);
    return b;
}
float BitsF32(uint32_t b) {
    float f;
    std::memcpy(&f, &b, 4);
    return f;
}

// float16 <-> float, round to nearest even (IEEE half). NaN keeps a quiet NaN.
uint32_t ToHalf(float f) {
    const uint32_t x = F32Bits(f);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const uint32_t ax = x & 0x7FFFFFFFu;
    if (ax > 0x7F800000u) return sign | 0x7E00u;   // NaN
    if (ax >= 0x47800000u) return sign | 0x7C00u;  // >= 65536 (and inf): inf
    if (ax < 0x38800000u) {                        // below the smallest normal half: subnormal or 0
        if (ax < 0x33000000u) return sign;         // under half of the smallest subnormal: zero
        // value = m * 2^(e - 150); in units of the smallest subnormal (2^-24): m >> (126 - e).
        const uint32_t e = ax >> 23, m = (ax & 0x7FFFFFu) | 0x800000u;
        const uint32_t sh = 126 - e;               // >= 14
        const uint32_t q = m >> sh, r = m & ((1u << sh) - 1u), half = 1u << (sh - 1);
        return sign | (q + (r > half || (r == half && (q & 1u))));
    }
    uint32_t h = ((ax - 0x38000000u) >> 13);       // rebias 127 -> 15
    const uint32_t r = ax & 0x1FFFu;
    if (r > 0x1000u || (r == 0x1000u && (h & 1))) ++h;
    return sign | h;
}

float FromHalf(uint32_t h) {
    const uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    if (e == 0) {
        const float v = std::ldexp(static_cast<float>(m), -24);
        return sign ? -v : v;
    }
    if (e == 31) return BitsF32(sign | 0x7F800000u | (m << 13));
    return BitsF32(sign | ((e + 112) << 23) | (m << 13));
}

// Unsigned small floats (5-bit exponent, bias 15): float11 (6-bit mantissa), float10 (5-bit).
float FromSmallFloat(uint32_t v, uint8_t bits) {
    const uint32_t mb = bits - 5;
    const uint32_t e = v >> mb, m = v & ((1u << mb) - 1u);
    if (e == 0) return std::ldexp(static_cast<float>(m), -14 - static_cast<int>(mb));
    if (e == 31) return m ? BitsF32(0x7FC00000u) : BitsF32(0x7F800000u);
    return std::ldexp(1.0f + static_cast<float>(m) / static_cast<float>(1u << mb), static_cast<int>(e) - 15);
}

uint32_t EncodeFloat(ChKind k, uint8_t bits, float f) {
    switch (k) {
        case ChKind::kFloat:
            if (bits == 32) return F32Bits(f);
            if (bits == 16) {
                if (f == f) f = std::max(-65504.0f, std::min(65504.0f, f));
                return ToHalf(f);
            }
            // float11 / float10: no sign; finite values clamp to the largest, then truncate.
            if (f != f) return bits == 11 ? 0x7C1u : 0x3E1u;
            if (!(f > 0.0f)) return 0;
            f = std::min(f, bits == 11 ? 65024.0f : 64512.0f);
            return (ToHalf(f) >> (15 - bits)) & Mask(bits);   // drop the low mantissa bits
        case ChKind::kUnorm: {
            if (f != f) return 0;
            f = std::max(0.0f, std::min(1.0f, f));
            return static_cast<uint32_t>(std::nearbyint(f * static_cast<float>(Mask(bits))));
        }
        case ChKind::kSnorm: {
            if (f != f) return 0;
            f = std::max(-1.0f, std::min(1.0f, f));
            const int32_t v = static_cast<int32_t>(std::nearbyint(f * static_cast<float>(Mask(bits - 1))));
            return static_cast<uint32_t>(v) & Mask(bits);
        }
        default: return 0;
    }
}

uint32_t DecodeToStorage(ChKind k, uint8_t bits, uint32_t v) {
    switch (k) {
        case ChKind::kUint: case ChKind::kSint: return v;
        case ChKind::kFloat:
            if (bits == 32) return v;
            if (bits == 16) return F32Bits(FromHalf(v));
            return F32Bits(FromSmallFloat(v, bits));
        case ChKind::kUnorm: return F32Bits(static_cast<float>(v) / static_cast<float>(Mask(bits)));
        case ChKind::kSnorm: {
            const uint32_t sign = 1u << (bits - 1);
            const int32_t s = static_cast<int32_t>((v ^ sign) - sign);   // sign-extend
            return F32Bits(std::max(-1.0f, static_cast<float>(s) / static_cast<float>(Mask(bits - 1))));
        }
    }
    return 0;
}

void LogUavOnce(const std::string& what) {
    static std::set<std::string> seen;
    if (seen.insert(what).second) std::fprintf(stderr, "[d3d12] %s\n", what.c_str());
}

} // namespace

bool D3D12UavClearValue(DXGI_FORMAT view_format, GpuFormat storage, const uint32_t raw[4], bool is_float,
                        uint32_t out[4], const char** why) {
    const ChLayout v = ViewLayout(view_format), s = StorageLayout(storage);
    if (!v.n) {
        *why = "view format a UAV clear does not handle (typeless, sRGB, depth, packed 16-bit or compressed)";
        return false;
    }
    if (!s.n) {
        *why = "resource storage format a UAV clear does not handle";
        return false;
    }
    if (v.n != s.n) {
        *why = "view and resource formats have different channel counts";
        return false;
    }
    for (uint8_t i = 0; i < v.n; ++i) {
        if (v.bits[i] != s.bits[i]) {
            *why = "view and resource formats have different channel sizes";
            return false;
        }
    }
    if (is_float)
        for (uint8_t i = 0; i < v.n; ++i)
            if (v.kind[i] == ChKind::kUint || v.kind[i] == ChKind::kSint) {
                *why = "ClearUnorderedAccessViewFloat on an integer view format (invalid in D3D12; dropped like DXVK)";
                return false;
            }
    for (uint8_t i = 0; i < 4; ++i) {
        if (i >= v.n) {
            out[i] = 0;
            continue;
        }
        const uint32_t bits = is_float ? EncodeFloat(v.kind[i], v.bits[i], BitsF32(raw[i])) : raw[i] & Mask(v.bits[i]);
        out[i] = DecodeToStorage(s.kind[i], s.bits[i], bits);
    }
    return true;
}

uint32_t D3D12UavClearElement(DXGI_FORMAT view_format, const uint32_t raw[4], bool is_float, uint32_t out[4],
                              const char** why) {
    const ChLayout v = ViewLayout(view_format);
    if (!v.n) {
        *why = "view format a UAV clear does not handle (typeless, sRGB, depth, packed 16-bit or compressed)";
        return 0;
    }
    uint32_t ch[4] = {};
    for (uint8_t i = 0; i < v.n; ++i) {
        if (is_float && (v.kind[i] == ChKind::kUint || v.kind[i] == ChKind::kSint)) {
            *why = "ClearUnorderedAccessViewFloat on an integer view format (invalid in D3D12; dropped like DXVK)";
            return 0;
        }
        ch[i] = is_float ? EncodeFloat(v.kind[i], v.bits[i], BitsF32(raw[i])) : raw[i] & Mask(v.bits[i]);
    }
    if (view_format == dxgi::DXGI_FORMAT_B8G8R8A8_UNORM) std::swap(ch[0], ch[2]);   // memory order
    out[0] = out[1] = out[2] = out[3] = 0;
    uint32_t bit = 0;   // channels are packed from the low bits up; none straddles a 32-bit word
    for (uint8_t i = 0; i < v.n; ++i) {
        out[bit / 32] |= ch[i] << (bit % 32);
        bit += v.bits[i];
    }
    return bit / 8;
}

void D3D12GraphicsCommandList::ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                                            D3D12Resource* resource, const uint32_t values[4],
                                                            uint32_t num_rects, const D3D12_RECT* rects) {
    if (!Recording("ClearUnorderedAccessViewUint") || !values) return;
    if (resource && trace::Watched(device_, resource->Texture()))
        trace::WatchLine(device_, resource->Texture(), "ClearUnorderedAccessViewUint " + std::to_string(values[0]));
    ClearUav(cpu, resource, values, false, num_rects, rects);
}

void D3D12GraphicsCommandList::ClearUnorderedAccessViewFloat(D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                                                             D3D12Resource* resource, const float values[4],
                                                             uint32_t num_rects, const D3D12_RECT* rects) {
    if (!Recording("ClearUnorderedAccessViewFloat") || !values) return;
    uint32_t raw[4];
    std::memcpy(raw, values, sizeof(raw));
    if (resource && trace::Watched(device_, resource->Texture()))
        trace::WatchLine(device_, resource->Texture(), "ClearUnorderedAccessViewFloat " + std::to_string(values[0]));
    ClearUav(cpu, resource, raw, true, num_rects, rects);
}

void D3D12GraphicsCommandList::ClearUav(D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12Resource* resource, const uint32_t raw[4],
                                        bool is_float, uint32_t num_rects, const D3D12_RECT* rects) {
    const char* what = is_float ? "ClearUnorderedAccessViewFloat" : "ClearUnorderedAccessViewUint";
    auto skip = [&](const char* why) { LogUavOnce(std::string(what) + ": " + why + ": skipped"); };
    const auto* entry = reinterpret_cast<const D3D12GpuDescriptor*>(cpu.ptr);
    if (!resource || !entry) return skip("null resource or descriptor");
    // The view as created (format, mip, slices, element size) when the slot still holds it;
    // otherwise what the entry and the resource say (resource format, mip 0, every slice).
    D3D12UavView recorded;
    const D3D12UavView* view = nullptr;
    if (uav_views_ && uav_views_->Get(cpu.ptr, recorded) && recorded.resource == resource &&
        std::memcmp(&recorded.entry, entry, sizeof(*entry)) == 0)
        view = &recorded;
    const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc = view && view->has_desc ? &view->desc : nullptr;
    FlushBarriers();
    EndPass();

    if (GpuBuffer* b = resource->Buffer()) {
        uint64_t va = entry->gpu_va, bytes = entry->metadata & 0xFFFFFFFFu;
        uint32_t stride = 4;
        bool typed = entry->metadata >> 63;
        if (desc) {
            if (desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER) return skip("buffer with a texture view");
            const bool is_raw = desc->BufferFlags() & D3D12_BUFFER_UAV_FLAG_RAW;
            stride = is_raw ? 4u : desc->BufferStride();
            typed = !stride;
        }
        if (!va || !bytes) return skip("empty buffer view");
        if (va < b->gpu_address || va + bytes > b->gpu_address + b->size) return skip("buffer view outside the resource");
        // Elements a rect list selects (left / right, clamped to the view).
        auto each_range = [&](uint64_t elements, auto&& fill) {
            if (!num_rects || !rects) return fill(uint64_t(0), elements);
            for (uint32_t i = 0; i < num_rects; ++i) {
                const uint64_t l = static_cast<uint64_t>(std::max<int32_t>(0, rects[i].left));
                const uint64_t r = std::min<uint64_t>(elements, static_cast<uint64_t>(std::max<int32_t>(0, rects[i].right)));
                if (l < r) fill(l, r);
            }
        };
        if (typed) {
            if (!desc) return skip("typed buffer view whose description is not known");
            uint32_t element[4];
            const char* why = nullptr;
            const uint32_t size = D3D12UavClearElement(desc->Format, raw, is_float, element, &why);
            if (!size) return skip(why);
            if (va % std::min(size, 4u)) return skip("typed buffer view not aligned to its element");
            each_range(bytes / size, [&](uint64_t first, uint64_t last) {
                list_->FillBufferElements(va + first * size, static_cast<uint32_t>(last - first), size, element);
            });
            return;
        }
        if (is_float) return skip("float clear of a raw / structured buffer (no format: invalid, as in vkd3d-proton)");
        if ((va | bytes | stride) & 3) return skip("buffer view not 4-byte aligned");
        each_range(bytes / stride, [&](uint64_t first, uint64_t last) {
            list_->FillBuffer(va + first * stride, static_cast<size_t>((last - first) * stride), raw[0]);
        });
        return;
    }

    GpuTexture* t = resource->Texture();
    if (!t) return skip("resource without storage");
    if (!entry->texture_view_id) return skip("empty texture view");
    MaterializeClears(t);   // a pending RTV clear of this texture comes first
    ResourceShape shape;
    if (!ShapeOf(resource->GetDesc(), &shape)) return skip("invalid resource description");
    uint32_t mip = 0, first = 0, count = 0xFFFFFFFFu;
    DXGI_FORMAT format = resource->GetDesc().Format;
    if (desc) {
        if (desc->Format != dxgi::DXGI_FORMAT_UNKNOWN) format = desc->Format;
        switch (desc->ViewDimension) {
            case D3D12_UAV_DIMENSION_TEXTURE1D:
            case D3D12_UAV_DIMENSION_TEXTURE2D: mip = desc->u[0]; first = 0; count = 1; break;
            case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
            case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
            case D3D12_UAV_DIMENSION_TEXTURE3D:   // FirstWSlice / WSize (-1: to the end)
                mip = desc->u[0];
                first = desc->u[1];
                count = desc->u[2];
                break;
            default: return skip("texture view dimension not handled (MSAA or buffer)");
        }
    }
    if (desc && desc->u[1] != 0 &&
        (desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D))
        return skip("plane slice != 0");
    if (mip >= shape.mips) return skip("mip slice outside the resource");
    const uint32_t w = std::max(1u, static_cast<uint32_t>(shape.width >> mip));
    const uint32_t h = std::max(1u, shape.height >> mip);
    const uint32_t layers = t->desc.type == GpuTextureType::Tex3D ? std::max(1u, shape.depth >> mip) : shape.array;
    if (first >= layers) return skip("array / depth slice outside the resource");
    count = std::min(count, layers - first);
    uint32_t value[4];
    const char* why = nullptr;
    if (!D3D12UavClearValue(format, t->desc.format, raw, is_float, value, &why)) return skip(why);
    auto fill = [&](int64_t l, int64_t tp, int64_t r, int64_t bt) {
        l = std::max<int64_t>(l, 0);
        tp = std::max<int64_t>(tp, 0);
        r = std::min<int64_t>(r, w);
        bt = std::min<int64_t>(bt, h);
        if (l >= r || tp >= bt) return;
        if (!list_->FillTexture(t, mip, first, count, static_cast<uint32_t>(l), static_cast<uint32_t>(tp),
                                static_cast<uint32_t>(r - l), static_cast<uint32_t>(bt - tp), value))
            skip("texture the gpu core cannot write from a kernel (no ALLOW_UNORDERED_ACCESS or format)");
    };
    if (!num_rects || !rects) {
        fill(0, 0, w, h);
    } else {
        for (uint32_t i = 0; i < num_rects; ++i) fill(rects[i].left, rects[i].top, rects[i].right, rects[i].bottom);
    }
}

void D3D12GraphicsCommandList::RSSetViewports(uint32_t count, const D3D12_VIEWPORT* viewports) {
    if (!Recording("RSSetViewports")) return;
    has_viewport_ = count > 0 && viewports;
    if (!has_viewport_) return;
    viewport_ = viewports[0];
    if (pass_open_) ApplyPassState();
}

void D3D12GraphicsCommandList::RSSetScissorRects(uint32_t count, const D3D12_RECT* rects) {
    if (!Recording("RSSetScissorRects")) return;
    has_scissor_ = count > 0 && rects;
    if (!has_scissor_) return;
    scissor_ = rects[0];
    if (pass_open_) ApplyPassState();
}

void D3D12GraphicsCommandList::SetPipelineState(D3D12PipelineState* pso) {
    if (!Recording("SetPipelineState")) return;
    if (pso == pso_) return;
    pso_ = pso;
    if (pass_open_ && pso_) {
        list_->SetDepthStencil(pso_->DepthStencil(), stencil_ref_, stencil_ref_);
        list_->SetRasterState(pso_->cull, pso_->winding, pso_->depth_bias, pso_->slope_bias, pso_->wireframe);
    }
}

void D3D12GraphicsCommandList::SetDescriptorHeaps(uint32_t count, D3D12DescriptorHeap* const* heaps) {
    if (!Recording("SetDescriptorHeaps")) return;
    // D3D12: at most one CBV_SRV_UAV and one SAMPLER heap, both shader visible; the call replaces
    // the previous pair.
    D3D12DescriptorHeap* next[2] = {};
    for (uint32_t i = 0; heaps && i < count; ++i) {
        D3D12DescriptorHeap* h = heaps[i];
        if (!h || !h->HoldsViews() || !(h->GetDesc().Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) {
            Log("SetDescriptorHeaps: a heap is not a shader-visible CBV_SRV_UAV / SAMPLER heap: ignored");
            continue;
        }
        next[h->GetDesc().Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 1 : 0] = h;
    }
    if (next[0] == heaps_[0] && next[1] == heaps_[1]) return;
    heaps_[0] = next[0];
    heaps_[1] = next[1];
    heaps_dirty_ = true;
    compute_heaps_dirty_ = true;
}

void D3D12GraphicsCommandList::SetRootSignature(RootBindings& b, const D3D12RootSignature* sig) {
    if (b.sig == sig) return;   // vkd3d-proton: same root signature, arguments kept
    b.sig = sig;
    std::memset(b.args, 0, sizeof(b.args));
    if (sig && sig->Layout().static_samplers != RootArgumentLayout::kNoStaticSamplers) {
        const uint64_t table = sig->StaticSamplerTable();
        std::memcpy(b.args + sig->Layout().static_samplers, &table, 8);
    }
    b.dirty = true;
}

void D3D12GraphicsCommandList::SetGraphicsRootSignature(const D3D12RootSignature* root_signature) {
    if (!Recording("SetGraphicsRootSignature")) return;
    SetRootSignature(graphics_, root_signature);
}

void D3D12GraphicsCommandList::SetComputeRootSignature(const D3D12RootSignature* root_signature) {
    if (!Recording("SetComputeRootSignature")) return;
    SetRootSignature(compute_, root_signature);
}

void D3D12GraphicsCommandList::WriteRootArgument(RootBindings& b, uint32_t index, uint32_t type, uint32_t offset,
                                                 const void* data, uint32_t bytes, const char* what) {
    if (!Recording(what)) return;
    if (!b.sig) {
        std::fprintf(stderr, "[d3d12] %s without a root signature: ignored\n", what);
        return;
    }
    const RootArgumentLayout& l = b.sig->Layout();
    if (index >= l.params.size()) {
        std::fprintf(stderr, "[d3d12] %s: root parameter %u out of range (%zu): ignored\n", what, index,
                     l.params.size());
        return;
    }
    const RootArgumentLayout::Param& p = l.params[index];
    if (p.type != type || offset + bytes > p.size) {
        std::fprintf(stderr, "[d3d12] %s: root parameter %u has type %u / %u bytes: ignored\n", what, index, p.type,
                     p.size);
        return;
    }
    if (std::memcmp(b.args + p.offset + offset, data, bytes) == 0) return;
    std::memcpy(b.args + p.offset + offset, data, bytes);
    b.dirty = true;
}

void D3D12GraphicsCommandList::SetGraphicsRootDescriptorTable(uint32_t root_index, D3D12_GPU_DESCRIPTOR_HANDLE base) {
    WriteRootArgument(graphics_, root_index, kRootParamDescriptorTable, 0, &base.ptr, 8, "SetGraphicsRootDescriptorTable");
}
void D3D12GraphicsCommandList::SetComputeRootDescriptorTable(uint32_t root_index, D3D12_GPU_DESCRIPTOR_HANDLE base) {
    WriteRootArgument(compute_, root_index, kRootParamDescriptorTable, 0, &base.ptr, 8, "SetComputeRootDescriptorTable");
}
void D3D12GraphicsCommandList::SetComputeRoot32BitConstants(uint32_t root_index, uint32_t count, const void* data,
                                                            uint32_t dest_offset) {
    if (!data) return;
    WriteRootArgument(compute_, root_index, kRootParam32BitConstants, dest_offset * 4u, data, count * 4u,
                      "SetComputeRoot32BitConstants");
}
void D3D12GraphicsCommandList::SetComputeRoot32BitConstant(uint32_t root_index, uint32_t value, uint32_t dest_offset) {
    SetComputeRoot32BitConstants(root_index, 1, &value, dest_offset);
}
void D3D12GraphicsCommandList::SetComputeRootConstantBufferView(uint32_t root_index, D3D12_GPU_VIRTUAL_ADDRESS a) {
    WriteRootArgument(compute_, root_index, kRootParamCbv, 0, &a, 8, "SetComputeRootConstantBufferView");
}
void D3D12GraphicsCommandList::SetGraphicsRootShaderResourceView(uint32_t root_index, D3D12_GPU_VIRTUAL_ADDRESS a) {
    WriteRootArgument(graphics_, root_index, kRootParamSrv, 0, &a, 8, "SetGraphicsRootShaderResourceView");
}
void D3D12GraphicsCommandList::SetComputeRootShaderResourceView(uint32_t root_index, D3D12_GPU_VIRTUAL_ADDRESS a) {
    WriteRootArgument(compute_, root_index, kRootParamSrv, 0, &a, 8, "SetComputeRootShaderResourceView");
}
void D3D12GraphicsCommandList::SetGraphicsRootUnorderedAccessView(uint32_t root_index, D3D12_GPU_VIRTUAL_ADDRESS a) {
    WriteRootArgument(graphics_, root_index, kRootParamUav, 0, &a, 8, "SetGraphicsRootUnorderedAccessView");
}
void D3D12GraphicsCommandList::SetComputeRootUnorderedAccessView(uint32_t root_index, D3D12_GPU_VIRTUAL_ADDRESS a) {
    WriteRootArgument(compute_, root_index, kRootParamUav, 0, &a, 8, "SetComputeRootUnorderedAccessView");
}

void D3D12GraphicsCommandList::SetGraphicsRoot32BitConstants(uint32_t root_index, uint32_t count, const void* data,
                                                             uint32_t dest_offset) {
    if (!Recording("SetGraphicsRoot32BitConstants") || !data) return;
    if (graphics_.sig) {
        WriteRootArgument(graphics_, root_index, kRootParam32BitConstants, dest_offset * 4u, data, count * 4u,
                          "SetGraphicsRoot32BitConstants");
        return;
    }
    if (root_index >= kMaxRootParameters || dest_offset + count > kMaxRoot32BitConstants) {
        Log("SetGraphicsRoot32BitConstants: root index or range out of bounds");
        return;
    }
    std::memcpy(&root_consts_[root_index][dest_offset], data, count * 4u);
    root_const_dirty_ |= static_cast<uint16_t>(1u << root_index);
}

void D3D12GraphicsCommandList::SetGraphicsRoot32BitConstant(uint32_t root_index, uint32_t value,
                                                            uint32_t dest_offset) {
    SetGraphicsRoot32BitConstants(root_index, 1, &value, dest_offset);
}

void D3D12GraphicsCommandList::SetGraphicsRootConstantBufferView(uint32_t root_index,
                                                                 D3D12_GPU_VIRTUAL_ADDRESS address) {
    if (!Recording("SetGraphicsRootConstantBufferView")) return;
    if (graphics_.sig) {
        WriteRootArgument(graphics_, root_index, kRootParamCbv, 0, &address, 8, "SetGraphicsRootConstantBufferView");
        return;
    }
    if (root_index >= kMaxRootParameters) {
        Log("SetGraphicsRootConstantBufferView: root index out of bounds");
        return;
    }
    root_const_dirty_ &= static_cast<uint16_t>(~(1u << root_index));   // the CBV now owns the slot
    list_->SetBuffer(kStageVertex | kStageFragment, root_index, address);
}

void D3D12GraphicsCommandList::IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY topology) {
    if (!Recording("IASetPrimitiveTopology")) return;
    topology_ = topology;
}

void D3D12GraphicsCommandList::IASetVertexBuffers(uint32_t start_slot, uint32_t count,
                                                  const D3D12_VERTEX_BUFFER_VIEW* views) {
    if (!Recording("IASetVertexBuffers")) return;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t slot = start_slot + i;
        if (slot >= kMaxVertexStreams) {
            Log("IASetVertexBuffers: slot >= 15 (gpu::kMaxVertexStreams)");
            break;
        }
        vbs_[slot] = views ? views[i] : D3D12_VERTEX_BUFFER_VIEW{};
        vb_dirty_ |= static_cast<uint16_t>(1u << slot);
    }
}

void D3D12GraphicsCommandList::IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW* view) {
    if (!Recording("IASetIndexBuffer")) return;
    ib_ = view ? *view : D3D12_INDEX_BUFFER_VIEW{};
}

bool D3D12GraphicsCommandList::PrepareDraw() {
    auto skip = [&](const char* why) { return Drop(why); };
    if (!pso_) return skip("no pipeline state");
    if (pso_->IsCompute()) return skip("compute pipeline state bound at a draw");
    if (!pso_->Usable()) return Drop(pso_->UnusableReason());
    const bool converted = pso_->FromMetallib();
    if (converted && !graphics_.sig) return skip(kDropNoRootSignature);
    if (converted && pso_->RootLayoutHash() && pso_->RootLayoutHash() != graphics_.sig->LayoutHash())
        return skip(kDropRootSignatureMismatch);
    // D3D12 has no default viewport/scissor and the scissor test is always on: with none set
    // the hardware rasterizes nothing.
    if (!has_viewport_ || !has_scissor_) return skip("viewport or scissor rect not set");
    GpuPipeline* p = pso_->EmulationPipeline();
    if (p) {
        if (const char* bad = EmulatedPrimitive(topology_, *pso_, &emu_primitive_)) return skip(bad);
    } else {
        GpuPrimitive prim;
        if (!ToPrimitive(topology_, &prim)) return skip("primitive topology not set or unsupported");
        p = pso_->Pipeline(prim);
        if (!p) return skip("topology does not match the PSO topology type, or pipeline build failed");
    }
    FlushBarriers();
    if (trace::Active() && converted) {
        if (trace::SaveInputsOf(pso_->label)) {
            EndPass();   // the copies of its inputs cannot be recorded inside a pass
            const uint32_t seq = trace::NextSequence();
            trace::Line(std::to_string(seq) + " inputs of " + pso_->label);
            trace::Bindings(device_, list_, seq, pso_->label, *graphics_.sig, graphics_.args, true);
        }
    }
    if (!EnsurePass()) return skip("no render target bound");
    if (trace::Active())
        trace::Line("  draw " + pso_->label + " vp " + std::to_string(viewport_.Width) + "x" + std::to_string(viewport_.Height));
    if (scissor_.right <= scissor_.left || scissor_.bottom <= scissor_.top) return skip("empty scissor rect");
    if (p != bound_pipeline_) {
        list_->SetPipeline(p);
        bound_pipeline_ = p;
    }
    for (uint32_t s = 0; vb_dirty_ && s < kMaxVertexStreams; ++s) {
        if (!(vb_dirty_ & (1u << s))) continue;
        list_->SetVertexBuffer(s, vbs_[s].BufferLocation, vbs_[s].StrideInBytes);
        vb_dirty_ &= static_cast<uint16_t>(~(1u << s));
    }
    if (converted) {
        BindConverterArguments();
        return true;
    }
    if (converter_model_bound_) {
        // Buffers 0..5 held the converter's bindings: the MSL slice's root constants go back.
        converter_model_bound_ = false;
        root_const_dirty_ = 0xFFFFu;
    }
    for (uint32_t r = 0; root_const_dirty_ && r < kMaxRootParameters; ++r) {
        if (!(root_const_dirty_ & (1u << r))) continue;
        GpuAllocation a = list_->Ring().Allocate(kRootConstBytes);
        std::memcpy(a.cpu, root_consts_[r], kRootConstBytes);
        list_->SetBuffer(kStageVertex | kStageFragment, r, a.gpu_address);
        root_const_dirty_ &= static_cast<uint16_t>(~(1u << r));
    }
    return true;
}

void D3D12GraphicsCommandList::BindConverterArguments() {
    if (!converter_model_bound_) {
        converter_model_bound_ = true;
        graphics_.dirty = true;
        heaps_dirty_ = true;
    }
    constexpr uint8_t kVF = kStageVertex | kStageFragment;
    if (heaps_dirty_) {
        // SM 6.6 ResourceDescriptorHeap / SamplerDescriptorHeap (kIRDescriptorHeapBindPoint = 0,
        // kIRSamplerHeapBindPoint = 1, manual 4.0 p. 8, 27). Tables do not need them: their
        // addresses are already inside the top-level buffer.
        for (uint32_t i = 0; i < 2; ++i)
            if (heaps_[i]) list_->SetBuffer(kVF, kMscHeapBindPoint[i], heaps_[i]->GetGPUDescriptorHandleForHeapStart().ptr);
        heaps_dirty_ = false;
    }
    if (graphics_.dirty) {
        // A fresh copy per change: draws already recorded keep pointing at theirs.
        const uint32_t bytes = std::max<uint32_t>(8u, graphics_.sig->Layout().size);
        GpuAllocation a = list_->Ring().Allocate(bytes, 16);
        std::memcpy(a.cpu, graphics_.args, bytes);
        list_->SetBuffer(kVF, kMscArgumentBufferBindPoint, a.gpu_address);
        // Emulated hull and domain stages read the same root arguments at
        // kIRArgumentBufferHullDomainBindPoint (3) of the object / mesh stages.
        list_->SetBuffer(kStageObject | kStageMesh, kMscHullDomainArgumentBufferBindPoint, a.gpu_address);
        graphics_.dirty = false;
        ++argument_uploads_;
    }
}

void D3D12GraphicsCommandList::BindDrawParams(bool indexed, uint32_t count, uint32_t instances, uint32_t start,
                                              int32_t base_vertex, bool index32, uint32_t start_instance) {
    // IRRuntimeDrawParams at kIRArgumentBufferDrawArgumentsBindPoint (4) and the index type at
    // kIRArgumentBufferUniformsBindPoint (5), what IRRuntimeDrawPrimitives / DrawIndexedPrimitives
    // set before each draw (metal_irconverter_runtime.h). Shaders reading SV_VertexID /
    // SV_InstanceID need them (needs_draw_params); the rest ignore them.
    GpuAllocation a = list_->Ring().Allocate(48, 16);
    uint32_t dp[8] = {};
    dp[0] = count;
    dp[1] = instances;
    dp[2] = start;
    // IRRuntimeDrawArgument {count, instances, start vertex, start instance} or
    // IRRuntimeDrawIndexedArgument {count, instances, start index, base vertex, start instance}.
    if (indexed) {
        std::memcpy(&dp[3], &base_vertex, 4);
        dp[4] = start_instance;
    } else {
        dp[3] = start_instance;
    }
    std::memcpy(a.cpu, dp, sizeof(dp));
    const uint16_t index_type = indexed ? (index32 ? 2 : 1) : 0;   // IRMetalIndexToIRIndex; kIRNonIndexedDraw
    std::memcpy(static_cast<uint8_t*>(a.cpu) + 32, &index_type, 2);
    list_->SetBuffer(kStageVertex, kMscDrawArgumentsBindPoint, a.gpu_address);
    list_->SetBuffer(kStageVertex, kMscUniformsBindPoint, a.gpu_address + 32);
}

void D3D12GraphicsCommandList::EncodeEmulatedDraw(bool indexed, uint32_t count, uint32_t instances, uint32_t start,
                                                  int32_t base_vertex, bool index32, uint32_t start_instance) {
    // IRRuntimeVertexBuffers (31 x {address, length, stride}) for the stage-in function, which
    // fetches by D3D12 input slot; the object stage reads it at kIRVertexBufferBindPoint.
    struct VertexBuffer {
        uint64_t address;
        uint32_t length;
        uint32_t stride;
    };
    static_assert(sizeof(VertexBuffer) == 16, "IRRuntimeVertexBuffer layout");
    GpuAllocation vb = list_->Ring().Allocate(sizeof(VertexBuffer) * 31, 16);
    auto* out = static_cast<VertexBuffer*>(vb.cpu);
    std::memset(out, 0, sizeof(VertexBuffer) * 31);
    for (uint32_t s = 0; s < kMaxVertexStreams; ++s)
        out[s] = {vbs_[s].BufferLocation, vbs_[s].SizeInBytes, vbs_[s].StrideInBytes};
    gpu::GpuEmulatedDraw d;
    d.primitive = emu_primitive_;
    d.indexed = indexed;
    d.index32 = index32;
    d.count = count;
    d.instances = instances;
    d.start = start;
    d.base_vertex = base_vertex;
    d.base_instance = start_instance;
    d.index_buffer = indexed ? ib_.BufferLocation : 0;
    d.vertex_buffers = vb.gpu_address;
    list_->DrawEmulated(d);
}

void D3D12GraphicsCommandList::DrawInstanced(uint32_t vertex_count, uint32_t instance_count, uint32_t start_vertex,
                                             uint32_t start_instance) {
    if (!Recording("DrawInstanced") || !vertex_count || !instance_count) return;
    if (!PrepareDraw()) return;
    if (trace::HistoryOn()) {
        trace::DrawNote n{this, pso_->label.c_str(), uint32_t(topology_), vertex_count, instance_count, start_vertex, start_instance, 0,
                          0, {}, {}, {}, false, false};
        for (int i = 0; i < 4; ++i) {
            n.vb[i] = vbs_[i].BufferLocation;
            n.vb_size[i] = vbs_[i].SizeInBytes;
            n.vb_stride[i] = vbs_[i].StrideInBytes;
        }
        trace::NoteDraw(device_, n);
    }
    if (pso_->EmulationPipeline()) {
        EncodeEmulatedDraw(false, vertex_count, instance_count, start_vertex, 0, false, start_instance);
        return;
    }
    if (pso_->FromMetallib())
        BindDrawParams(false, vertex_count, instance_count, start_vertex, 0, false, start_instance);
    list_->Draw(start_vertex, vertex_count, instance_count, start_instance);
}

void D3D12GraphicsCommandList::DrawIndexedInstanced(uint32_t index_count, uint32_t instance_count,
                                                    uint32_t start_index, int32_t base_vertex,
                                                    uint32_t start_instance) {
    if (!Recording("DrawIndexedInstanced") || !index_count || !instance_count) return;
    if (!ib_.BufferLocation) {
        Drop("DrawIndexedInstanced without an index buffer");
        return;
    }
    const bool index32 = ib_.Format == dxgi::DXGI_FORMAT_R32_UINT;
    if (!index32 && ib_.Format != dxgi::DXGI_FORMAT_R16_UINT) {
        Drop("DrawIndexedInstanced: index format must be R16_UINT or R32_UINT");
        return;
    }
    if (!PrepareDraw()) return;
    if (trace::HistoryOn()) {
        trace::DrawNote n{this, pso_->label.c_str(), uint32_t(topology_), index_count, instance_count, start_index, start_instance, base_vertex,
                          ib_.BufferLocation, {}, {}, {}, true, index32};
        for (int i = 0; i < 4; ++i) {
            n.vb[i] = vbs_[i].BufferLocation;
            n.vb_size[i] = vbs_[i].SizeInBytes;
            n.vb_stride[i] = vbs_[i].StrideInBytes;
        }
        trace::NoteDraw(device_, n);
    }
    if (pso_->EmulationPipeline()) {
        EncodeEmulatedDraw(true, index_count, instance_count, start_index, base_vertex, index32, start_instance);
        return;
    }
    if (pso_->FromMetallib())
        BindDrawParams(true, index_count, instance_count, start_index, base_vertex, index32, start_instance);
    const uint64_t addr = ib_.BufferLocation + uint64_t(start_index) * (index32 ? 4u : 2u);
    list_->DrawIndexed(addr, index32, index_count, base_vertex, instance_count, start_instance);
}

bool D3D12GraphicsCommandList::PrepareDispatch() {
    if (!pso_) return Drop("Dispatch without a pipeline state");
    if (!pso_->IsCompute()) return Drop("Dispatch with a graphics pipeline state bound");
    if (!pso_->Usable()) return Drop(pso_->UnusableReason());
    GpuComputePipeline* p = pso_->ComputePipeline();
    if (!p) return Drop("compute pipeline state without a gpu pipeline");
    const bool converted = pso_->FromMetallib();
    if (converted && !compute_.sig) return Drop(kDropNoComputeRootSignature);
    if (converted && pso_->RootLayoutHash() && pso_->RootLayoutHash() != compute_.sig->LayoutHash())
        return Drop(kDropComputeRootSignatureMismatch);
    // Pending barriers first (UAV and transitions batch into encoder barriers, FlushBarriers); a
    // dispatch is never inside a render pass: the compute encoder opens behind a queue barrier.
    FlushBarriers();
    EndPass();
    list_->SetComputePipeline(p);
    if (converted) BindComputeArguments();
    if (trace::Active() && converted) {
        trace_pass_ = trace::NextSequence();
        trace::Line(std::to_string(trace_pass_) + " dispatch " + TraceList(list_) + " " + pso_->label);
        list_->Barrier(kStageCompute | kStageBlit, kStageBlit);
        trace::Bindings(device_, list_, trace_pass_, pso_->label, *compute_.sig, compute_.args, true);
        list_->Barrier(kStageBlit, kStageCompute);
    }
    return true;
}

void D3D12GraphicsCommandList::TraceDispatchOutputs() {
    if (!trace::Active() || !trace::SaveOutputs() || !compute_.sig) return;
    list_->Barrier(kStageCompute, kStageBlit);
    trace::SaveUavs(device_, list_, trace_pass_, *compute_.sig, compute_.args);
    list_->Barrier(kStageBlit, kStageCompute);
}

void D3D12GraphicsCommandList::BindComputeArguments() {
    // Same model as BindConverterArguments, on the compute stage's own table: the heaps at
    // kIRDescriptorHeapBindPoint / kIRSamplerHeapBindPoint, the top-level argument buffer at
    // kIRArgumentBufferBindPoint (MSC binds these three for compute too, manual 4.0 p. 8).
    if (compute_heaps_dirty_) {
        for (uint32_t i = 0; i < 2; ++i)
            if (heaps_[i])
                list_->SetBuffer(kStageCompute, kMscHeapBindPoint[i], heaps_[i]->GetGPUDescriptorHandleForHeapStart().ptr);
        compute_heaps_dirty_ = false;
    }
    if (compute_.dirty) {
        // A fresh copy per change: dispatches already recorded keep theirs (D3D12 versioning).
        const uint32_t bytes = std::max<uint32_t>(8u, compute_.sig->Layout().size);
        GpuAllocation a = list_->Ring().Allocate(bytes, 16);
        std::memcpy(a.cpu, compute_.args, bytes);
        list_->SetBuffer(kStageCompute, kMscArgumentBufferBindPoint, a.gpu_address);
        compute_.dirty = false;
        ++argument_uploads_;
    }
}

void D3D12GraphicsCommandList::Dispatch(uint32_t x, uint32_t y, uint32_t z) {
    if (!Recording("Dispatch") || !x || !y || !z) return;
    if (!PrepareDispatch()) return;
    if (trace::Active()) trace::Line("    groups " + std::to_string(x) + " " + std::to_string(y) + " " + std::to_string(z));
    list_->Dispatch(x, y, z);
    TraceDispatchOutputs();
}

void D3D12GraphicsCommandList::ExecuteIndirect(const D3D12IndirectSignature& sig, uint32_t max_count,
                                               D3D12Resource* args, uint64_t args_offset, D3D12Resource* count,
                                               uint64_t count_offset) {
    if (!Recording("ExecuteIndirect") || max_count == 0) return;
    const uint32_t bytes = D3D12IndirectSignature::ArgumentBytes(sig.kind);
    const GpuBuffer* ab = args ? args->Buffer() : nullptr;
    if (!ab || (args_offset & 3) || sig.stride < sig.arg_offset + bytes || (sig.stride & 3) || (sig.arg_offset & 3) ||
        args_offset + uint64_t(max_count - 1) * sig.stride + sig.arg_offset + bytes > ab->size) {
        Log("ExecuteIndirect: argument buffer missing, misaligned or too small: ignored");
        return;
    }
    const GpuBuffer* cb = count ? count->Buffer() : nullptr;
    if (count && (!cb || (count_offset & 3) || count_offset + 4 > cb->size)) {
        Log("ExecuteIndirect: count buffer missing, misaligned or too small: ignored");
        return;
    }
    if (sig.other_arguments) {
        Drop(kDropIndirectRootChanges);
        return;
    }
    const bool dispatch = sig.kind == D3D12IndirectSignature::kDispatch;
    const bool indexed = sig.kind == D3D12IndirectSignature::kDrawIndexed;
    const bool index32 = ib_.Format == dxgi::DXGI_FORMAT_R32_UINT;
    if (indexed && (!ib_.BufferLocation || (!index32 && ib_.Format != dxgi::DXGI_FORMAT_R16_UINT))) {
        Drop("ExecuteIndirect DrawIndexed without an R16_UINT / R32_UINT index buffer");
        return;
    }
    // Records the GPU reads: the app's buffer, or with a count buffer a compacted copy whose
    // records past the count are zero (a zero draw / dispatch does nothing), made on the GPU at
    // this point of the list so it sees whatever earlier work wrote (after the app's barrier to
    // INDIRECT_ARGUMENT, flushed here).
    uint64_t base = ab->gpu_address + args_offset + sig.arg_offset;
    uint64_t step = sig.stride;
    if (cb) {
        FlushBarriers();
        EndPass();
        GpuAllocation scratch = list_->Ring().Allocate(size_t(bytes) * max_count, 16);
        list_->CompactIndirectArguments(scratch.gpu_address, base, sig.stride, bytes, max_count,
                                        cb->gpu_address + count_offset);
        base = scratch.gpu_address;
        step = bytes;
    }
    if (dispatch) {
        if (!PrepareDispatch()) return;
        for (uint32_t i = 0; i < max_count; ++i) list_->DispatchIndirect(base + i * step);
        TraceDispatchOutputs();
        return;
    }
    if (pso_ && pso_->EmulationPipeline()) {
        Drop("ExecuteIndirect with a hull/domain/geometry PSO: indirect emulated draws are not implemented");
        return;
    }
    if (!PrepareDraw()) return;
    const bool converted = pso_->FromMetallib();
    if (converted) {
        // The converter's draw parameters (buffer 4) have the D3D12 argument layout
        // (IRRuntimeDrawArgument / IRRuntimeDrawIndexedArgument): each draw points at its record,
        // as IRRuntimeDrawIndexedPrimitives does for an indirect draw (metal_irconverter_runtime.h).
        GpuAllocation a = list_->Ring().Allocate(16, 16);
        const uint16_t index_type = indexed ? (index32 ? 2 : 1) : 0;
        std::memcpy(a.cpu, &index_type, 2);
        list_->SetBuffer(kStageVertex, kMscUniformsBindPoint, a.gpu_address);
    }
    for (uint32_t i = 0; i < max_count; ++i) {
        const uint64_t rec = base + i * step;
        if (converted) list_->SetBuffer(kStageVertex, kMscDrawArgumentsBindPoint, rec);
        if (indexed) list_->DrawIndexedIndirect(ib_.BufferLocation, index32, ib_.SizeInBytes, rec);
        else list_->DrawIndirect(rec);
    }
}

void D3D12GraphicsCommandList::CopyBufferRegion(D3D12Resource* dst, uint64_t dst_offset, D3D12Resource* src,
                                                uint64_t src_offset, uint64_t bytes) {
    if (!Recording("CopyBufferRegion") || bytes == 0) return;   // a 0-byte copy is a no-op (Metal rejects it)
    if (!dst || !src || !dst->Buffer() || !src->Buffer() || dst_offset + bytes > dst->Buffer()->size ||
        src_offset + bytes > src->Buffer()->size) {
        Log("CopyBufferRegion: invalid resources or range");
        return;
    }
    FlushBarriers();
    EndPass();
    list_->CopyBuffer(dst->GetGPUVirtualAddress() + dst_offset, src->GetGPUVirtualAddress() + src_offset,
                      static_cast<size_t>(bytes));
}

void D3D12GraphicsCommandList::CopyBufferToTexture(D3D12Resource* dst, uint32_t subresource, D3D12Resource* src,
                                                   uint64_t src_offset, uint32_t row_pitch) {
    SubresourceInfo si;
    if (!dst || !DecodeSubresource(dst->GetDesc(), subresource, &si)) {
        Log("CopyBufferToTexture: invalid resources");
        return;
    }
    D3D12_TEXTURE_COPY_LOCATION d, s;
    d.pResource = dst;
    d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    d.SubresourceIndex = subresource;
    s.pResource = src;
    s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    const dxgi::DxgiPlaneLayout pl = dxgi::DxgiPlane(dst->GetDesc().Format, si.plane);
    s.PlacedFootprint.Offset = src_offset;
    s.PlacedFootprint.Footprint = {pl.format, static_cast<uint32_t>(AlignUp64(si.w, pl.block)),
                                   static_cast<uint32_t>(AlignUp64(si.h, pl.block)), si.d, row_pitch};
    CopyTextureRegion(d, 0, 0, 0, s, nullptr);
}

void D3D12GraphicsCommandList::CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION& dst, uint32_t dst_x,
                                                 uint32_t dst_y, uint32_t dst_z, const D3D12_TEXTURE_COPY_LOCATION& src,
                                                 const D3D12_BOX* src_box) {
    if (!Recording("CopyTextureRegion")) return;
    D3D12Resource* d = dst.pResource;
    D3D12Resource* s = src.pResource;
    const bool dst_fp = dst.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    const bool src_fp = src.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    if (!d || !s || (dst_fp && src_fp) || (dst_fp ? !d->Buffer() : !d->Texture()) ||
        (src_fp ? !s->Buffer() : !s->Texture())) {
        Log("CopyTextureRegion: invalid copy locations");
        return;
    }
    // The texture side: its subresource, the box inside it and the matching buffer footprint.
    D3D12Resource* tex = src_fp ? d : s;
    SubresourceInfo si;
    if (!DecodeSubresource(tex->GetDesc(), src_fp ? dst.SubresourceIndex : src.SubresourceIndex, &si)) {
        Log("CopyTextureRegion: subresource out of range");
        return;
    }
    GpuTextureRegion region;
    region.level = si.mip;
    region.slice = si.slice;
    region.stencil = si.plane == 1;

    FlushBarriers();
    if (!dst_fp) MaterializeClears(d->Texture());
    if (!src_fp) MaterializeClears(s->Texture());
    EndPass();

    if (!src_fp && !dst_fp) {   // texture -> texture
        SubresourceInfo di;
        if (!DecodeSubresource(d->GetDesc(), dst.SubresourceIndex, &di)) {
            Log("CopyTextureRegion: destination subresource out of range");
            return;
        }
        D3D12_BOX box = src_box ? *src_box : D3D12_BOX{0, 0, 0, si.w, si.h, si.d};
        box.right = std::min(box.right, si.w);
        box.bottom = std::min(box.bottom, si.h);
        box.back = std::min(box.back, si.d);
        if (box.left >= box.right || box.top >= box.bottom || box.front >= box.back || dst_x >= di.w ||
            dst_y >= di.h || dst_z >= di.d) {
            Log("CopyTextureRegion: empty or out-of-range box");
            return;
        }
        region.x = box.left;
        region.y = box.top;
        region.z = box.front;
        region.w = std::min(box.right - box.left, di.w - dst_x);
        region.h = std::min(box.bottom - box.top, di.h - dst_y);
        region.d = std::min(box.back - box.front, di.d - dst_z);
        if (trace::Watched(device_, d->Texture()))
            trace::WatchLine(device_, d->Texture(), "CopyTextureRegion from " + device_.LabelOf(s->Texture()));
        list_->CopyTextureToTexture(s->Texture(), region, d->Texture(), di.mip, di.slice, dst_x, dst_y, dst_z);
        return;
    }

    const D3D12_SUBRESOURCE_FOOTPRINT& fp = src_fp ? src.PlacedFootprint.Footprint : dst.PlacedFootprint.Footprint;
    const dxgi::DxgiPlaneLayout pl = dxgi::DxgiPlane(fp.Format, 0);
    if (!pl.bytes || fp.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) {
        Log("CopyTextureRegion: footprint format or row pitch not usable");
        return;
    }
    const uint64_t pitch = fp.RowPitch;
    const uint64_t image_pitch = pitch * ((fp.Height + pl.block - 1) / pl.block);
    // Buffer -> texture: the box selects texels of the footprint and lands at dst_x/y/z.
    // Texture -> buffer: the box selects texels of the subresource and lands at dst_x/y/z of the footprint.
    D3D12_BOX box = src_box ? *src_box
                            : src_fp ? D3D12_BOX{0, 0, 0, fp.Width, fp.Height, fp.Depth}
                                     : D3D12_BOX{0, 0, 0, si.w, si.h, si.d};
    uint32_t tex_x, tex_y, tex_z, buf_x, buf_y, buf_z;
    if (src_fp) {
        tex_x = dst_x, tex_y = dst_y, tex_z = dst_z;
        buf_x = box.left, buf_y = box.top, buf_z = box.front;
    } else {
        tex_x = box.left, tex_y = box.top, tex_z = box.front;
        buf_x = dst_x, buf_y = dst_y, buf_z = dst_z;
    }
    if (box.left >= box.right || box.top >= box.bottom || box.front >= box.back || tex_x >= si.w || tex_y >= si.h ||
        tex_z >= si.d || buf_x % pl.block || buf_y % pl.block || tex_x % pl.block || tex_y % pl.block) {
        Log("CopyTextureRegion: empty, unaligned or out-of-range box");
        return;
    }
    // Block-compressed boxes may reach the 4-aligned footprint size: clamp to the mip edge.
    region.x = tex_x;
    region.y = tex_y;
    region.z = tex_z;
    region.w = std::min(box.right - box.left, si.w - tex_x);
    region.h = std::min(box.bottom - box.top, si.h - tex_y);
    region.d = std::min(box.back - box.front, si.d - tex_z);
    const uint64_t rows = (region.h + pl.block - 1) / pl.block;
    const uint64_t row_bytes = uint64_t((region.w + pl.block - 1) / pl.block) * pl.bytes;
    const uint64_t buf_offset = (src_fp ? src : dst).PlacedFootprint.Offset + buf_z * image_pitch +
                                (buf_y / pl.block) * pitch + (buf_x / pl.block) * pl.bytes;
    const uint64_t span = (region.d - 1) * image_pitch + (rows - 1) * pitch + row_bytes;
    GpuBuffer* b = (src_fp ? s : d)->Buffer();
    if (buf_offset > b->size || span > b->size - buf_offset) {
        Log("CopyTextureRegion: footprint outside the buffer");
        return;
    }
    const DepthWidening widen = WideningOf(*tex, si.plane);
    if (dst_fp) {
        if (widen != DepthWidening::kNone) {
            LogCopyOnce("CopyTextureRegion: D24 / D16 depth read back as Depth32Float bits (no conversion)");
            return;
        }
        list_->CopyTextureToBuffer(s->Texture(), region, b->gpu_address + buf_offset, static_cast<uint32_t>(pitch),
                                   static_cast<uint32_t>(image_pitch));
        return;
    }
    if (trace::Watched(device_, d->Texture()))
        trace::WatchLine(device_, d->Texture(),
                         "CopyTextureRegion " + std::to_string(region.x) + "," + std::to_string(region.y) + " " +
                             std::to_string(region.w) + "x" + std::to_string(region.h) + " pitch " + std::to_string(pitch) +
                             " fmt " + std::to_string(static_cast<int>(fp.Format)),
                         b->cpu ? static_cast<const uint8_t*>(b->cpu) + buf_offset : nullptr, row_bytes, rows, pitch);
    if (widen == DepthWidening::kNone) {
        list_->CopyBufferToTexture(b->gpu_address + buf_offset, static_cast<uint32_t>(pitch),
                                   static_cast<uint32_t>(image_pitch), d->Texture(), region);
        return;
    }
    // D24 (low 24 bits of 4 bytes) or D16 (2 bytes) unorm -> float, in ring memory.
    const auto* in = static_cast<const uint8_t*>(b->cpu);
    if (!in) {
        LogCopyOnce("CopyTextureRegion: D24 / D16 depth upload from a GPU-only buffer (needs a conversion pass; skipped)");
        return;
    }
    const uint64_t out_pitch = AlignUp64(uint64_t(region.w) * 4, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    const uint64_t out_image = out_pitch * region.h;
    GpuAllocation a = list_->Ring().Allocate(static_cast<size_t>(out_image * region.d), 256);
    for (uint32_t z = 0; z < region.d; ++z)
        for (uint32_t y = 0; y < region.h; ++y) {
            const uint8_t* row = in + buf_offset + z * image_pitch + y * pitch;
            auto* out = reinterpret_cast<float*>(static_cast<uint8_t*>(a.cpu) + z * out_image + y * out_pitch);
            for (uint32_t x = 0; x < region.w; ++x) {
                if (widen == DepthWidening::kD24) {
                    uint32_t v;
                    std::memcpy(&v, row + x * 4u, 4);
                    out[x] = float(v & 0xFFFFFFu) / 16777215.0f;
                } else {
                    uint16_t v;
                    std::memcpy(&v, row + x * 2u, 2);
                    out[x] = float(v) / 65535.0f;
                }
            }
        }
    list_->CopyBufferToTexture(a.gpu_address, static_cast<uint32_t>(out_pitch), static_cast<uint32_t>(out_image),
                               d->Texture(), region);
}

void D3D12GraphicsCommandList::CopyResource(D3D12Resource* dst, D3D12Resource* src) {
    if (!Recording("CopyResource")) return;
    if (!dst || !src || dst == src) {
        Log("CopyResource: invalid resources");
        return;
    }
    if (dst->Buffer() && src->Buffer()) {
        CopyBufferRegion(dst, 0, src, 0, std::min(dst->Buffer()->size, src->Buffer()->size));
        return;
    }
    GpuTexture* dt = dst->Texture();
    GpuTexture* st = src->Texture();
    if (!dt || !st || dt->desc.type != st->desc.type || dt->desc.width != st->desc.width ||
        dt->desc.height != st->desc.height || dt->desc.depth != st->desc.depth ||
        dt->desc.mip_levels != st->desc.mip_levels || dt->desc.sample_count != st->desc.sample_count) {
        Log("CopyResource: resources of different shapes");
        return;
    }
    FlushBarriers();
    MaterializeClears(st);
    MaterializeClears(dt);
    EndPass();
    if (trace::Watched(device_, dt)) trace::WatchLine(device_, dt, "CopyResource from " + device_.LabelOf(st));
    if (dt->desc.format == st->desc.format) {
        list_->CopyTexture(st, dt);
        return;
    }
    // Typeless families (an sRGB / linear pair): one region per subresource through the view.
    const uint32_t subs = D3D12SubresourceCount(src->GetDesc());
    for (uint32_t i = 0; i < subs; ++i) {
        SubresourceInfo si;
        if (!DecodeSubresource(src->GetDesc(), i, &si)) break;
        GpuTextureRegion r;
        r.level = si.mip;
        r.slice = si.slice;
        r.w = si.w;
        r.h = si.h;
        r.d = si.d;
        list_->CopyTextureToTexture(st, r, dt, si.mip, si.slice, 0, 0, 0);
    }
}

void D3D12GraphicsCommandList::ReadbackTextureForTest(D3D12Resource* texture, void* dst, size_t dst_pitch) {
    if (!Recording("ReadbackTextureForTest") || !texture || !texture->Texture() || !dst) return;
    FlushBarriers();
    MaterializeClears(texture->Texture());
    EndPass();
    list_->ReadbackTexture(texture->Texture(), dst, dst_pitch);
}

// ================================================================================================
// D3D12CommandQueue
// ================================================================================================

void D3D12CommandQueue::ExecuteCommandLists(uint32_t count, D3D12GraphicsCommandList* const* lists) {
    for (uint32_t i = 0; i < count && lists; ++i) {
        D3D12GraphicsCommandList* l = lists[i];
        if (!l || l->state_ != D3D12GraphicsCommandList::State::kExecutable || !l->list_) {
            Log("ExecuteCommandLists: list is not closed (or already executed without Reset): skipped");
            continue;
        }
        // The queue owns the recorded list from here on (the app may Reset the D3D12 list at once,
        // even while this queue still waits on a fence).
        Op op;
        op.kind = Op::kExecute;
        op.list = l->list_;
        op.staging = std::move(l->staging_);
        l->staging_.clear();
        ops_.push_back(std::move(op));
        l->list_ = nullptr;
        l->state_ = D3D12GraphicsCommandList::State::kSubmitted;
    }
    hub_->Pump();
    if (drops_) drops_->Tick();   // a summary at most once per interval, and only with news
}

HRESULT D3D12CommandQueue::Signal(D3D12Fence* fence, uint64_t value) {
    if (!fence) return E_INVALIDARG;
    Op op;
    op.kind = Op::kSignal;
    op.fence = fence;
    op.value = value;
    ops_.push_back(std::move(op));
    hub_->Pump();
    return S_OK;
}

HRESULT D3D12CommandQueue::Wait(D3D12Fence* fence, uint64_t value) {
    if (!fence) return E_INVALIDARG;
    if (ops_.empty() && fence->Reaches(value)) return S_OK;   // already ordered before whatever comes next
    Op op;
    op.kind = Op::kWait;
    op.fence = fence;
    op.value = value;
    ops_.push_back(std::move(op));
    hub_->Pump();
    if (!ops_.empty() && !waited_logged_) {
        waited_logged_ = true;
        Log("Wait: the queue holds its next work until another queue or the CPU signals the fence");
    }
    return S_OK;
}

bool D3D12CommandQueue::Drain() {
    bool progress = false;
    while (!ops_.empty()) {
        Op& op = ops_.front();
        if (op.kind == Op::kWait) {
            if (!op.fence->Reaches(op.value)) break;
        } else if (op.kind == Op::kSignal) {
            // Paired with the last submission of the whole device: the one Metal queue runs every
            // D3D12 queue's work in submission order, so this is after everything released so far.
            device_.Flush();   // whoever waits for the value waits for those lists
            op.fence->QueueSignal(op.value, device_.SubmittedValue());
        } else {
            if (trace::Active()) trace::Line("==== submit list " + TraceList(op.list));
            last_submitted_ = device_.Submit(op.list, true);
            for (gpu::GpuBuffer* b : op.staging) device_.Destroy(b);   // deferred past this Submit
        }
        ops_.pop_front();
        progress = true;
    }
    if (progress) device_.Flush(true);   // a GPU with work to do can wait for the frame's next lists
    return progress;
}

D3D12CommandQueue::~D3D12CommandQueue() {
    // Waits that can never be satisfied must not strand recorded work: release it in order.
    for (Op& op : ops_) {
        if (op.kind == Op::kExecute) {
            device_.Submit(op.list);
            for (gpu::GpuBuffer* b : op.staging) device_.Destroy(b);
        } else if (op.kind == Op::kSignal) {
            op.fence->QueueSignal(op.value, device_.SubmittedValue());
        }
    }
    ops_.clear();
    if (hub_) {
        auto& q = hub_->queues;
        q.erase(std::remove(q.begin(), q.end(), this), q.end());
    }
}

HRESULT D3D12CommandQueue::GetTimestampFrequency(uint64_t* frequency) {
    if (!frequency) return E_INVALIDARG;
    *frequency = clock_ ? clock_->frequency : 10000000ull;
    return S_OK;
}

HRESULT D3D12CommandQueue::GetClockCalibration(uint64_t* gpu_timestamp, uint64_t* cpu_timestamp) {
    if (!gpu_timestamp || !cpu_timestamp) return E_INVALIDARG;
    // The "GPU" timestamps are the same CPU clock, so both counters are one reading.
    const uint64_t t = clock_ ? clock_->Now() : 0;
    *gpu_timestamp = *cpu_timestamp = t;
    return S_OK;
}

void D3D12QueueHub::Pump() {
    if (pumping) return;   // a drain that released a signal is already looping
    pumping = true;
    bool progress = true;
    while (progress) {
        progress = false;
        for (size_t i = 0; i < queues.size(); ++i)
            if (queues[i]->Drain()) progress = true;
    }
    pumping = false;
}

void D3D12QueueHub::ForgetFence(D3D12Fence* fence) {
    for (D3D12CommandQueue* q : queues) {
        for (auto it = q->ops_.begin(); it != q->ops_.end();) {
            if (it->kind != D3D12CommandQueue::Op::kExecute && it->fence == fence) it = q->ops_.erase(it);
            else ++it;
        }
    }
    Pump();
}

uint64_t D3D12TimestampClock::Now() {
    uint64_t t;
    if (now) {
        t = now();
    } else {
        using namespace std::chrono;
        t = static_cast<uint64_t>(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count() / 100);
    }
    if (t <= last_) t = last_ + 1;   // strictly increasing, as the app compares successive reads
    return last_ = t;
}

// ================================================================================================
// Queries
// ================================================================================================

namespace {
// D3D12_QUERY_TYPE: 0 OCCLUSION, 1 BINARY_OCCLUSION, 2 TIMESTAMP, 3 PIPELINE_STATISTICS, 4..7 SO_STATISTICS_STREAMn.
constexpr uint32_t kQueryOcclusion = 0, kQueryBinaryOcclusion = 1, kQueryTimestamp = 2, kQueryPipelineStats = 3;
bool QueryTypeFitsHeap(uint32_t query_type, uint32_t heap_type) {
    switch (heap_type) {
        case 0: return query_type == kQueryOcclusion || query_type == kQueryBinaryOcclusion;
        case 1: return query_type == kQueryTimestamp;
        case 2: return query_type == kQueryPipelineStats;
        case 3: return query_type >= 4 && query_type <= 7;
        default: return false;
    }
}
size_t QueryResultBytes(uint32_t query_type) {
    if (query_type == kQueryPipelineStats) return 11 * 8;   // D3D12_QUERY_DATA_PIPELINE_STATISTICS
    if (query_type >= 4) return 2 * 8;                      // D3D12_QUERY_DATA_SO_STATISTICS
    return 8;
}
void LogOnce(const char* what) {
    static std::set<std::string> seen;
    if (seen.insert(what).second) std::fprintf(stderr, "[d3d12] %s\n", what);
}
}  // namespace

void D3D12GraphicsCommandList::BeginQuery(D3D12QueryHeap* heap, uint32_t type, uint32_t index) {
    if (!Recording("BeginQuery") || !heap) return;
    if (!QueryTypeFitsHeap(type, heap->type_) || index >= heap->count_ || type == kQueryTimestamp) {
        Log("BeginQuery: type does not fit the heap, index out of range or TIMESTAMP (EndQuery only): ignored");
        return;
    }
    if (type == kQueryPipelineStats || type >= 4) {
        LogOnce("PIPELINE_STATISTICS / SO_STATISTICS queries are not measured: they resolve to zeros");
        return;
    }
    if (occlusion_active_) {
        Log("BeginQuery: an occlusion query is already active on this list: ignored");
        return;
    }
    const uint32_t slot = (heap->occlusion_base_ + index) % gpu::kMaxOcclusionQueries;
    list_->BeginOcclusionQuery(slot);
    occlusion_active_ = true;
}

void D3D12GraphicsCommandList::EndQuery(D3D12QueryHeap* heap, uint32_t type, uint32_t index) {
    if (!Recording("EndQuery") || !heap) return;
    if (!QueryTypeFitsHeap(type, heap->type_) || index >= heap->count_) {
        Log("EndQuery: type does not fit the heap or index out of range: ignored");
        return;
    }
    if (type == kQueryTimestamp) {
        heap->values_[index] = clock_ ? clock_->Now() : 0;
        return;
    }
    if (type == kQueryPipelineStats || type >= 4) return;
    if (!occlusion_active_) {
        Log("EndQuery: no active occlusion query: ignored");
        return;
    }
    list_->EndOcclusionQuery();
    occlusion_active_ = false;
}

void D3D12GraphicsCommandList::ResolveQueryData(D3D12QueryHeap* heap, uint32_t type, uint32_t start, uint32_t count,
                                                D3D12Resource* dst, uint64_t dst_offset) {
    if (!Recording("ResolveQueryData") || !heap || !dst || !dst->Buffer() || count == 0) return;
    if (!QueryTypeFitsHeap(type, heap->type_) || start >= heap->count_ || count > heap->count_ - start ||
        (dst_offset & 7u) != 0) {
        Log("ResolveQueryData: type does not fit the heap, range out of the heap or unaligned offset: ignored");
        return;
    }
    const size_t each = QueryResultBytes(type), bytes = each * count;
    if (dst_offset + bytes > dst->Buffer()->size) {
        Log("ResolveQueryData: destination too small");
        return;
    }
    GpuBuffer* stage = device_.CreateBuffer(bytes, true);
    if (!stage || !stage->cpu) {
        Log("ResolveQueryData: no staging buffer");
        return;
    }
    std::memset(stage->cpu, 0, bytes);
    auto* out = static_cast<uint64_t*>(stage->cpu);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t q = start + i;
        if (type == kQueryTimestamp) {
            out[i] = heap->values_[q];
        } else if (type == kQueryOcclusion || type == kQueryBinaryOcclusion) {
            // The core's counters are readable once the Submit that ended the query has completed;
            // a resolve in the same list cannot see them yet: report "visible" (one sample), the
            // safe answer for culling, and say so once.
            uint64_t samples = 0;
            if (!device_.ReadOcclusionResult((heap->occlusion_base_ + q) % gpu::kMaxOcclusionQueries, &samples)) {
                LogOnce("occlusion result not ready at ResolveQueryData: resolved as 1 sample (visible)");
                samples = 1;
            }
            out[i] = type == kQueryBinaryOcclusion ? (samples != 0) : samples;
        }   // PIPELINE_STATISTICS / SO_STATISTICS: zeros
    }
    if (type == kQueryPipelineStats || type >= 4)
        LogOnce("PIPELINE_STATISTICS / SO_STATISTICS queries are not measured: they resolve to zeros");
    FlushBarriers();
    EndPass();
    list_->CopyBuffer(dst->GetGPUVirtualAddress() + dst_offset, stage->gpu_address, bytes);
    staging_.push_back(stage);   // freed after the Submit that carries this list
}

// ================================================================================================
// D3D12Device
// ================================================================================================

std::unique_ptr<D3D12Device> D3D12Device::Create() { return Create(GpuDevice::Create()); }

std::unique_ptr<D3D12Device> D3D12Device::Create(std::unique_ptr<GpuDevice> gpu) {
    if (!gpu) return nullptr;
    return std::unique_ptr<D3D12Device>(new D3D12Device(std::move(gpu)));
}

D3D12Device::~D3D12Device() { drops_.Summary(true); }

std::unique_ptr<D3D12CommandQueue> D3D12Device::CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC& desc) {
    // DIRECT, COMPUTE and COPY queues all submit to the device's single MTL4CommandQueue: D3D12
    // only promises ordering through fences, never concurrency between queues, so serializing
    // them is a valid schedule. BUNDLE is not a queue type (E_INVALIDARG on Windows).
    if (!IsQueueType(desc.Type)) {
        Log("CreateCommandQueue: BUNDLE (or an unknown type) is not a queue type");
        return nullptr;
    }
    auto* q = new D3D12CommandQueue(*gpu_, desc, &drops_, hub_, &clock_);
    hub_->queues.push_back(q);
    return std::unique_ptr<D3D12CommandQueue>(q);
}

std::unique_ptr<D3D12CommandAllocator> D3D12Device::CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE type) {
    if (!IsQueueType(type)) return nullptr;   // bundles: open
    return std::unique_ptr<D3D12CommandAllocator>(new D3D12CommandAllocator(type));
}

std::unique_ptr<D3D12GraphicsCommandList> D3D12Device::CreateCommandList(uint32_t, D3D12_COMMAND_LIST_TYPE type,
                                                                         D3D12CommandAllocator* allocator,
                                                                         D3D12PipelineState* initial_state) {
    if (!IsQueueType(type) || !allocator) return nullptr;
    std::unique_ptr<D3D12GraphicsCommandList> l(new D3D12GraphicsCommandList(*gpu_, type, &drops_));
    l->clock_ = &clock_;
    l->uav_views_ = &uav_views_;
    if (l->Reset(allocator, initial_state) != S_OK) return nullptr;
    return l;
}

std::unique_ptr<D3D12GraphicsCommandList> D3D12Device::CreateClosedCommandList(D3D12_COMMAND_LIST_TYPE type) {
    if (!IsQueueType(type)) return nullptr;
    std::unique_ptr<D3D12GraphicsCommandList> l(new D3D12GraphicsCommandList(*gpu_, type, &drops_));
    l->clock_ = &clock_;
    l->uav_views_ = &uav_views_;
    return l;
}

bool D3D12Device::TextureDescFor(const D3D12_RESOURCE_DESC& desc, GpuTextureDesc* out, const char** why) const {
    ResourceShape shape;
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || !ShapeOf(desc, &shape)) {
        *why = "not a texture description (dimension, width)";
        return false;
    }
    if (desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN) {
        *why = "texture layouts other than UNKNOWN (ROW_MAJOR, swizzles) are not supported";
        return false;
    }
    GpuTextureDesc td;
    const bool ds = desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    td.format = dxgi::ToGpuResourceFormat(desc.Format, ds, &td.srgb_view);
    // A TYPELESS resource is viewed in the formats of its family (D3D12 casting rules).
    // Render targets start without that: it costs lossless compression, which a full-screen target pays on every pass,
    // and most are only ever seen in one format. ViewOf turns it on when a view asks.
    td.format_views = dxgi::IsTypeless(desc.Format) && !ds && !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    if (td.format == GpuFormat::Invalid) {
        *why = "format without a Metal equivalent";
        return false;
    }
    const bool depth_format = td.format == GpuFormat::D32Float || td.format == GpuFormat::D32Float_S8;
    if (ds && !depth_format) {
        *why = "ALLOW_DEPTH_STENCIL on a colour format";
        return false;
    }
    if (depth_format && !ds && !dxgi::IsTypeless(desc.Format)) {
        *why = "depth format without ALLOW_DEPTH_STENCIL";
        return false;
    }
    td.width = static_cast<uint32_t>(shape.width);
    td.height = shape.height;   // 1D textures are 2D textures of height 1 (no 1D type in the gpu core)
    td.mip_levels = shape.mips;
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
        td.type = GpuTextureType::Tex3D;
        td.depth = shape.depth;
    } else {
        td.type = shape.array > 1 ? GpuTextureType::Tex2DArray : GpuTextureType::Tex2D;
        td.depth = shape.array;
    }
    const uint32_t samples = std::max(1u, desc.SampleDesc.Count);
    if (samples > 1) {
        if (td.type != GpuTextureType::Tex2D || td.mip_levels != 1 || samples > 255 ||
            !gpu_->SupportsSampleCount(samples)) {
            *why = "MSAA only as one-level, single-slice 2D textures with a sample count the GPU supports";
            return false;
        }
        td.sample_count = static_cast<uint8_t>(samples);
    }
    td.usage = 0;
    if (!(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) td.usage |= kUsageSampled;
    if (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        td.usage |= kUsageRenderTarget;
    if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) td.usage |= kUsageStorage;
    *out = td;
    return true;
}

namespace {

// Initial states Windows accepts for buffers of CPU heaps (E_INVALIDARG otherwise).
bool CpuHeapStateOk(D3D12_HEAP_TYPE type, uint32_t state) {
    if (type == D3D12_HEAP_TYPE_UPLOAD) return state == D3D12_RESOURCE_STATE_GENERIC_READ;
    if (type == D3D12_HEAP_TYPE_READBACK) return state == D3D12_RESOURCE_STATE_COPY_DEST;
    return true;
}

constexpr uint32_t kRtDsFlags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

} // namespace

std::unique_ptr<D3D12Resource> D3D12Device::CreateCommittedResource(const D3D12_HEAP_PROPERTIES& heap, uint32_t,
                                                                    const D3D12_RESOURCE_DESC& desc,
                                                                    uint32_t initial_state,
                                                                    const D3D12_CLEAR_VALUE* optimized_clear) {
    if (heap.Type != D3D12_HEAP_TYPE_DEFAULT && heap.Type != D3D12_HEAP_TYPE_UPLOAD &&
        heap.Type != D3D12_HEAP_TYPE_READBACK) {
        Log("CreateCommittedResource: CUSTOM heaps are not supported");
        return nullptr;
    }
    std::unique_ptr<D3D12Resource> r(new D3D12Resource(*gpu_, desc, heap.Type));
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (!CpuHeapStateOk(heap.Type, initial_state)) return nullptr;
        if (desc.Width == 0 || desc.Format != dxgi::DXGI_FORMAT_UNKNOWN) return nullptr;
        r->buffer_ = gpu_->CreateBuffer(static_cast<size_t>(desc.Width), heap.Type != D3D12_HEAP_TYPE_DEFAULT);
        if (!r->buffer_) return nullptr;
        return r;
    }
    if (heap.Type != D3D12_HEAP_TYPE_DEFAULT) {
        Pending("CreateCommittedResource: textures in UPLOAD / READBACK heaps");
        return nullptr;
    }
    GpuTextureDesc td;
    const char* why = nullptr;
    if (!TextureDescFor(desc, &td, &why)) {
        Pending(std::string("CreateCommittedResource: ") + why);
        return nullptr;
    }
    r->texture_ = gpu_->CreateTexture(td);
    if (!r->texture_) return nullptr;
    r->desc_.MipLevels = static_cast<uint16_t>(td.mip_levels);   // GetDesc reports the real count
    // The optimized clear value is only a hint for fast clears on Windows; Metal has no
    // clear-colour hint, so it is kept (OptimizedClearValue) and never applied.
    if (optimized_clear && (desc.Flags & kRtDsFlags)) {
        r->clear_ = *optimized_clear;
        r->has_clear_ = true;
    }
    return r;
}

std::unique_ptr<D3D12Heap> D3D12Device::CreateHeap(const D3D12_HEAP_DESC& desc) {
    return CreateHeapOnHostMemory(desc, nullptr, 0);
}

std::unique_ptr<D3D12Heap> D3D12Device::CreateHeapOnHostMemory(const D3D12_HEAP_DESC& desc, void* host,
                                                               size_t host_bytes) {
    const D3D12_HEAP_TYPE type = desc.Properties.Type;
    if (type != D3D12_HEAP_TYPE_DEFAULT && type != D3D12_HEAP_TYPE_UPLOAD && type != D3D12_HEAP_TYPE_READBACK) {
        Pending("CreateHeap: CUSTOM heaps are not supported");
        return nullptr;
    }
    if (desc.SizeInBytes == 0 || (desc.Alignment != 0 && desc.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT &&
                                  desc.Alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT))
        return nullptr;
    const bool buffers = !(desc.Flags & D3D12_HEAP_FLAG_DENY_BUFFERS);
    const bool textures = (desc.Flags & D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS) != D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    if (buffers && textures) {
        Pending("CreateHeap: buffers and textures in one heap (ResourceHeapTier 1 asks for separate heaps)");
        return nullptr;
    }
    if (!buffers && !textures) return nullptr;
    if (textures && type != D3D12_HEAP_TYPE_DEFAULT) {
        Pending("CreateHeap: textures in UPLOAD / READBACK heaps");
        return nullptr;
    }
    std::unique_ptr<D3D12Heap> h(new D3D12Heap(*gpu_, desc));
    const size_t bytes = static_cast<size_t>(desc.SizeInBytes);
    if (host) {
        if (!buffers || type == D3D12_HEAP_TYPE_DEFAULT || host_bytes < bytes) return nullptr;
        h->heap_ = gpu_->CreateHeapNoCopy(host, host_bytes);
    } else {
        const GpuHeapKind kind = textures                          ? GpuHeapKind::Textures
                                 : type == D3D12_HEAP_TYPE_DEFAULT ? GpuHeapKind::Buffers
                                                                   : GpuHeapKind::SharedBuffers;
        h->heap_ = gpu_->CreateHeap(kind, bytes);
    }
    if (!h->heap_) return nullptr;
    return h;
}

std::unique_ptr<D3D12Resource> D3D12Device::CreatePlacedResource(D3D12Heap* heap, uint64_t offset,
                                                                 const D3D12_RESOURCE_DESC& desc, uint32_t initial_state,
                                                                 const D3D12_CLEAR_VALUE* optimized_clear) {
    if (!heap || !heap->Gpu()) return nullptr;
    const D3D12_HEAP_DESC& hd = heap->GetDesc();
    const D3D12_HEAP_TYPE type = hd.Properties.Type;
    std::unique_ptr<D3D12Resource> r(new D3D12Resource(*gpu_, desc, type));
    r->placed_heap_ = heap;
    r->heap_offset_ = offset;
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        if (!heap->HoldsBuffers() || !CpuHeapStateOk(type, initial_state) || desc.Width == 0 ||
            desc.Format != dxgi::DXGI_FORMAT_UNKNOWN || offset % D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
            return nullptr;
        if (offset > hd.SizeInBytes || desc.Width > hd.SizeInBytes - offset) return nullptr;
        r->buffer_ = gpu_->CreatePlacedBuffer(heap->Gpu(), static_cast<size_t>(offset), static_cast<size_t>(desc.Width));
        if (!r->buffer_) return nullptr;
        return r;
    }
    if (heap->HoldsBuffers()) return nullptr;
    const bool rt_ds = desc.Flags & kRtDsFlags;
    if ((rt_ds && (hd.Flags & D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES)) ||
        (!rt_ds && (hd.Flags & D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES)))
        return nullptr;
    GpuTextureDesc td;
    const char* why = nullptr;
    if (!TextureDescFor(desc, &td, &why)) {
        Pending(std::string("CreatePlacedResource: ") + why);
        return nullptr;
    }
    const uint64_t align = desc.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT
                               ? D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT
                               : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    if (offset % align) return nullptr;
    r->texture_ = gpu_->CreatePlacedTexture(heap->Gpu(), static_cast<size_t>(offset), td);
    if (!r->texture_) {
        Log("CreatePlacedResource: Metal refused the texture at that offset (alignment or heap size)");
        return nullptr;
    }
    r->desc_.MipLevels = static_cast<uint16_t>(td.mip_levels);
    if (optimized_clear && rt_ds) {
        r->clear_ = *optimized_clear;
        r->has_clear_ = true;
    }
    return r;
}

D3D12_RESOURCE_ALLOCATION_INFO D3D12Device::GetResourceAllocationInfo(uint32_t count, const D3D12_RESOURCE_DESC* descs,
                                                                      D3D12_RESOURCE_ALLOCATION_INFO1* infos) {
    D3D12_RESOURCE_ALLOCATION_INFO total{0, D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT};
    bool ok = descs != nullptr || count == 0;
    uint64_t offset = 0;
    for (uint32_t i = 0; ok && i < count; ++i) {
        const D3D12_RESOURCE_DESC& d = descs[i];
        uint64_t size = 0, align = 0;
        if (d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            ok = d.Width != 0 && (d.Alignment == 0 || d.Alignment == D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
            align = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
            size = AlignUp64(d.Width, align);
        } else {
            GpuTextureDesc td;
            const char* why = nullptr;
            ok = TextureDescFor(d, &td, &why);
            if (!ok) Pending(std::string("GetResourceAllocationInfo: ") + why);
            uint64_t d3d12_size = 0;
            if (ok) {
                ok = D3D12GetCopyableFootprints(d, 0, D3D12SubresourceCount(d), 0, nullptr, nullptr, nullptr, &d3d12_size);
                d3d12_size *= td.sample_count;
            }
            const GpuSizeAndAlign metal = ok ? gpu_->TextureSizeAndAlign(td) : GpuSizeAndAlign{};
            ok = ok && metal.align != 0;
            const bool msaa = td.sample_count > 1;
            const bool rt_ds = d.Flags & kRtDsFlags;
            if (d.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT && !msaa && !rt_ds &&
                std::max(d3d12_size, metal.size) <= D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT &&
                metal.align <= D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT)
                align = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;   // otherwise 64 KiB, as on Windows
            else if (msaa && d.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
                align = D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT;
            else
                align = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
            align = std::max<uint64_t>(align, metal.align);
            size = AlignUp64(std::max(d3d12_size, metal.size), align);
        }
        if (!ok) break;
        offset = AlignUp64(offset, align);
        if (infos) infos[i] = {offset, align, size};
        offset += size;
        total.Alignment = std::max(total.Alignment, align);
    }
    if (!ok) {
        if (infos)
            for (uint32_t i = 0; i < count; ++i) infos[i] = {~0ull, 0, ~0ull};
        return {~0ull, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT};
    }
    total.SizeInBytes = AlignUp64(offset, total.Alignment);
    return total;
}

std::unique_ptr<D3D12Resource> D3D12Device::CreateCommittedBufferOnHostMemory(const D3D12_HEAP_PROPERTIES& heap,
                                                                              const D3D12_RESOURCE_DESC& desc,
                                                                              uint32_t initial_state, void* host,
                                                                              size_t host_bytes) {
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || desc.Width == 0 || desc.Width > host_bytes ||
        desc.Format != dxgi::DXGI_FORMAT_UNKNOWN)
        return nullptr;
    if (heap.Type == D3D12_HEAP_TYPE_UPLOAD && initial_state != D3D12_RESOURCE_STATE_GENERIC_READ) return nullptr;
    if (heap.Type == D3D12_HEAP_TYPE_READBACK && initial_state != D3D12_RESOURCE_STATE_COPY_DEST) return nullptr;
    if (heap.Type != D3D12_HEAP_TYPE_UPLOAD && heap.Type != D3D12_HEAP_TYPE_READBACK) return nullptr;
    std::unique_ptr<D3D12Resource> r(new D3D12Resource(*gpu_, desc, heap.Type));
    r->buffer_ = gpu_->CreateBufferNoCopy(host, host_bytes);
    if (!r->buffer_) return nullptr;
    return r;
}

std::unique_ptr<D3D12DescriptorHeap> D3D12Device::CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC& desc) {
    if (desc.Type >= D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES || desc.NumDescriptors == 0) return nullptr;
    // RTV/DSV heaps cannot be shader visible (E_INVALIDARG on Windows).
    if ((desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) &&
        (desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE))
        return nullptr;
    std::unique_ptr<D3D12DescriptorHeap> h(new D3D12DescriptorHeap(*gpu_, desc));
    if (h->HoldsViews() && (desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) && !h->views_) return nullptr;
    if (desc.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        h->list_ = view_heaps_;
        const std::lock_guard<std::mutex> lock(view_heaps_->mu);
        view_heaps_->heaps.push_back(h.get());
    }
    return h;
}

uint32_t D3D12Device::GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE type) const {
    return static_cast<uint32_t>(type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER
                                     ? sizeof(D3D12GpuDescriptor)
                                     : sizeof(D3D12Descriptor));
}

void D3D12UavViews::Set(size_t handle, const D3D12UavView& v) {
    const std::lock_guard<std::mutex> lock(mu_);
    map_[handle] = v;
    any_.store(true, std::memory_order_release);
}

void D3D12UavViews::Erase(size_t handle) {
    if (!any_.load(std::memory_order_acquire)) return;
    const std::lock_guard<std::mutex> lock(mu_);
    map_.erase(handle);
}

bool D3D12UavViews::Get(size_t handle, D3D12UavView& out) const {
    const std::lock_guard<std::mutex> lock(mu_);
    const auto it = map_.find(handle);
    if (it == map_.end()) return false;
    out = it->second;
    return true;
}

void D3D12UavViews::Copy(size_t dst, size_t src, uint32_t count, size_t increment) {
    if (!any_.load(std::memory_order_acquire)) return;
    const std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::pair<size_t, D3D12UavView>> moved;
    for (uint32_t i = 0; i < count; ++i)
        if (const auto it = map_.find(src + i * increment); it != map_.end()) moved.emplace_back(dst + i * increment, it->second);
    for (uint32_t i = 0; i < count; ++i) map_.erase(dst + i * increment);
    for (auto& m : moved) map_[m.first] = m.second;
}

void D3D12UavViews::Retarget(const std::vector<std::pair<uint64_t, uint64_t>>& moved) {
    const std::lock_guard<std::mutex> lock(mu_);
    for (auto& [handle, view] : map_)
        for (const auto& [from, to] : moved)
            if (view.entry.texture_view_id == from) {
                view.entry.texture_view_id = to;
                break;
            }
}

void D3D12Device::Pending(const std::string& what) {
    const std::lock_guard<std::mutex> lock(pending_mu_);
    if (pending_[what]++ == 0) std::fprintf(stderr, "[d3d12] pending (once): %s\n", what.c_str());
}

std::unique_ptr<D3D12RootSignature> D3D12Device::CreateRootSignature(const RootSignatureDesc& desc) {
    std::unique_ptr<D3D12RootSignature> r(new D3D12RootSignature(desc));
    if (r->Layout().size > kMaxRootArgumentBytes) {
        std::fprintf(stderr, "[d3d12] CreateRootSignature: top-level argument buffer of %u bytes (max %u)\n",
                     r->Layout().size, kMaxRootArgumentBytes);
        return nullptr;
    }
    if (!desc.samplers.empty()) {
        r->static_sampler_table_ = StaticSamplerTable(desc.samplers);
        if (!r->static_sampler_table_) {
            std::fprintf(stderr, "[d3d12] CreateRootSignature: no memory for %zu static samplers\n", desc.samplers.size());
            return nullptr;
        }
    }
    return r;
}

uint64_t D3D12Device::StaticSamplerTable(const std::vector<StaticSampler>& samplers) {
    // The converter reads the same 24-byte entries as a sampler heap, indexed by position in the
    // description (not by register), so each one is an ordinary CreateSampler.
    std::vector<D3D12GpuDescriptor> table(samplers.size());
    for (size_t i = 0; i < samplers.size(); ++i) {
        const StaticSampler& s = samplers[i];
        D3D12_SAMPLER_DESC d;
        d.Filter = s.filter;
        d.AddressU = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(s.address_u);
        d.AddressV = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(s.address_v);
        d.AddressW = static_cast<D3D12_TEXTURE_ADDRESS_MODE>(s.address_w);
        d.MipLODBias = s.mip_lod_bias;
        d.MaxAnisotropy = s.max_anisotropy;
        d.ComparisonFunc = s.comparison_func;
        // D3D12_STATIC_BORDER_COLOR: 0 transparent black, 1 opaque black, 2 opaque white.
        for (int c = 0; c < 3; ++c) d.BorderColor[c] = s.border_color == 2 ? 1.0f : 0.0f;
        d.BorderColor[3] = s.border_color == 0 ? 0.0f : 1.0f;
        d.MinLOD = s.min_lod;
        d.MaxLOD = s.max_lod;
        CreateSampler(d, {reinterpret_cast<size_t>(&table[i])});
        if (!table[i].gpu_va) return 0;
    }
    std::vector<uint64_t> key(table.size() * sizeof(D3D12GpuDescriptor) / 8);
    std::memcpy(key.data(), table.data(), key.size() * 8);
    GpuBuffer*& b = static_sampler_tables_[key];
    if (!b) {
        b = gpu_->CreateBuffer(key.size() * 8, true);
        if (!b) return 0;
        std::memcpy(b->cpu, key.data(), key.size() * 8);
    }
    return b->gpu_address;
}

void D3D12Device::CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    auto* e = reinterpret_cast<D3D12GpuDescriptor*>(dest.ptr);
    if (!e) return;
    uav_views_.Erase(dest.ptr);
    *e = {};
    if (!desc) return;   // null CBV
    // IRDescriptorTableSetBuffer(entry, gpu_va, metadata = size).
    e->gpu_va = desc->BufferLocation;
    e->metadata = desc->SizeInBytes;
}

void D3D12Device::CreateShaderResourceView(D3D12Resource* resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                           D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    auto* e = reinterpret_cast<D3D12GpuDescriptor*>(dest.ptr);
    if (!e) return;
    uav_views_.Erase(dest.ptr);
    *e = {};
    if (!resource) return;   // null descriptor
    if (GpuBuffer* b = resource->Buffer()) {
        if (!desc || desc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
            Pending("CreateShaderResourceView: buffer without a BUFFER view description");
            return;
        }
        const bool raw = desc->BufferFlags() & D3D12_BUFFER_SRV_FLAG_RAW;
        const uint32_t stride = raw ? 4u : desc->BufferStride();
        if (!stride) {
            WriteTypedBufferView(b, desc->Format, desc->BufferFirstElement(), desc->BufferNumElements(), e,
                                 "CreateShaderResourceView");
            return;
        }
        const uint64_t first = desc->BufferFirstElement() * stride;
        const uint64_t bytes = uint64_t(desc->BufferNumElements()) * stride;
        if (first + bytes > b->size) {
            Log("CreateShaderResourceView: buffer view out of range");
            return;
        }
        e->gpu_va = b->gpu_address + first;
        e->metadata = bytes & 0xFFFFFFFFu;   // IRDescriptorTableGetBufferMetadata, untyped
        return;
    }
    GpuTexture* t = resource->Texture();
    if (!t) return;
    float min_lod = 0.0f;
    const GpuTexture* view = t;
    if (desc) {
        if (desc->Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING)
            Pending("CreateShaderResourceView: component swizzle not implemented (identity used)");
        // Union layouts (d3d12.h): Texture2D {MostDetailedMip, MipLevels, PlaneSlice, ResourceMinLODClamp},
        // Texture2DArray {MostDetailedMip, MipLevels, FirstArraySlice, ArraySize, PlaneSlice, MinLODClamp},
        // Texture3D / TextureCube {MostDetailedMip, MipLevels, ResourceMinLODClamp}.
        GpuTextureType type = t->desc.type;
        uint32_t first_slice = 0, slices = 0, clamp_word = 0xFFu;
        switch (desc->ViewDimension) {
            case D3D12_SRV_DIMENSION_TEXTURE1D:
            case D3D12_SRV_DIMENSION_TEXTURE2D:
                type = GpuTextureType::Tex2D;
                slices = 1;
                clamp_word = desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D ? 3 : 2;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
            case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
                type = GpuTextureType::Tex2DArray;
                first_slice = desc->u[2];
                slices = desc->u[3];
                clamp_word = desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY ? 5 : 4;
                break;
            case D3D12_SRV_DIMENSION_TEXTURE3D:
                type = GpuTextureType::Tex3D;
                clamp_word = 2;
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBE:
                type = GpuTextureType::Cube;
                slices = 6;
                clamp_word = 2;
                break;
            default:   // MS and cube arrays: the resource as it is
                break;
        }
        const bool has_mips = clamp_word != 0xFFu;
        const uint32_t most = has_mips ? desc->MostDetailedMip() : 0;
        const uint32_t levels = has_mips && desc->MipLevels() != 0xFFFFFFFFu ? desc->MipLevels() : 0;
        if (has_mips) {
            // The clamp is absolute (resource levels); the converted shader applies it in the view's.
            std::memcpy(&min_lod, &desc->u[clamp_word], 4);
            min_lod = std::max(0.0f, min_lod - static_cast<float>(most));
        }
        view = ViewOf(resource, desc->Format, type, most, levels, first_slice, slices, "CreateShaderResourceView");
        if (!view) view = t;
    }
    trace::NoteView(view->resource_id, const_cast<GpuTexture*>(view), t);
    // IRDescriptorTableSetTexture(entry, texture, minLODClamp, 0).
    e->texture_view_id = view->resource_id;
    e->metadata = FloatBits(min_lod);
}

void D3D12Device::RetargetViews(const std::vector<std::pair<uint64_t, uint64_t>>& moved) {
    {
        const std::lock_guard<std::mutex> lock(view_heaps_->mu);
        for (D3D12DescriptorHeap* h : view_heaps_->heaps) {
            auto* e = reinterpret_cast<D3D12GpuDescriptor*>(h->Base());
            for (uint32_t i = 0; i < h->desc_.NumDescriptors; ++i)
                for (const auto& [from, to] : moved)
                    if (e[i].texture_view_id == from) {
                        e[i].texture_view_id = to;
                        break;
                    }
        }
    }
    uav_views_.Retarget(moved);
}

GpuTexture* D3D12Device::ViewOf(D3D12Resource* resource, DXGI_FORMAT format, GpuTextureType type, uint32_t base_level,
                                uint32_t levels, uint32_t first_slice, uint32_t slices, const char* what) {
    GpuTexture* t = resource->Texture();
    const GpuFormat tf = t->desc.format;
    GpuFormat vf = tf;
    // Depth resources: their SRVs (R32_FLOAT, R24_UNORM_X8, ...) read the depth texture itself.
    if (format != dxgi::DXGI_FORMAT_UNKNOWN && tf != GpuFormat::D32Float && tf != GpuFormat::D32Float_S8) {
        vf = dxgi::ToGpuFormat(format);
        if (vf == GpuFormat::Invalid) {
            Pending(std::string(what) + ": view format " + std::to_string(format) +
                    " has no core equivalent (resource format used)");
            vf = tf;
        }
    }
    // Whole resource in its own type and format: the texture itself.
    const uint32_t mips = std::max(1u, t->desc.mip_levels);
    const uint32_t all_slices = t->desc.type == GpuTextureType::Tex2DArray ? std::max(1u, t->desc.depth)
                                : t->desc.type == GpuTextureType::Cube   ? 6u
                                                                         : 1u;
    const bool whole = type == t->desc.type && base_level == 0 && (levels == 0 || levels >= mips) &&
                       first_slice == 0 && (slices == 0 || slices >= all_slices);
    if (whole && vf == tf) return t;
    GpuTextureViewDesc v;
    v.format = vf;
    v.type = type;
    v.base_level = base_level;
    v.level_count = levels;
    v.base_slice = first_slice;
    v.slice_count = slices;
    if (vf != tf && dxgi::IsTypeless(resource->GetDesc().Format)) {
        std::vector<std::pair<uint64_t, uint64_t>> moved;
        if (gpu_->AllowFormatViews(t, vf, &moved)) RetargetViews(moved);
    }
    GpuTexture* view = gpu_->GetTextureView(t, v);
    if (!view)
        Pending(std::string(what) + ": view refused (resource format " + std::to_string(resource->GetDesc().Format) +
                ", view format " + std::to_string(format) + ", type " + std::to_string(static_cast<int>(type)) +
                ", mips " + std::to_string(base_level) + "+" + std::to_string(levels) + ", slices " +
                std::to_string(first_slice) + "+" + std::to_string(slices) + "): resource bound");
    return view;
}

void D3D12Device::WriteTypedBufferView(GpuBuffer* b, DXGI_FORMAT format, uint64_t first, uint32_t count,
                                       D3D12GpuDescriptor* e, const char* what) {
    const GpuFormat f = dxgi::ToGpuFormat(format);
    const uint32_t bytes = dxgi::DxgiPlane(format, 0).bytes;
    if (f == GpuFormat::Invalid || !bytes || dxgi::DxgiPlane(format, 0).block != 1) {
        Pending(std::string(what) + ": typed buffer format " + std::to_string(format) + " has no core equivalent");
        return;
    }
    const uint64_t offset = first * bytes;
    const uint64_t size = uint64_t(count) * bytes;
    if (!count || offset + size > b->size) {
        std::fprintf(stderr, "[d3d12] %s: typed buffer view out of range\n", what);
        return;
    }
    uint32_t skip = 0;
    const uint64_t id = gpu_->GetTextureBufferView(b, offset, f, count, &skip);
    if (!id) {
        Pending(std::string(what) + ": Metal refused the texture buffer (format " + std::to_string(format) + ")");
        return;
    }
    // IRDescriptorTableSetBufferView: address of the view, the texture buffer, and the metadata
    // (size, element offset of the view inside the 16-byte aligned texture, typed bit).
    e->gpu_va = b->gpu_address + offset;
    e->texture_view_id = id;
    e->metadata = (size & 0xFFFFFFFFu) | (uint64_t(skip & 0xFFu) << 32) | (uint64_t(1) << 63);
}

void D3D12Device::CreateUnorderedAccessView(D3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                            D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    auto* e = reinterpret_cast<D3D12GpuDescriptor*>(dest.ptr);
    if (!e) return;
    *e = {};
    if (!resource) {
        uav_views_.Erase(dest.ptr);
        return;
    }
    WriteUnorderedAccessView(resource, desc, e);
    // Recorded even when the entry could not be filled (refused format): the clear then says why.
    D3D12UavView v;
    v.resource = resource;
    v.has_desc = desc != nullptr;
    v.desc = desc ? *desc : D3D12_UNORDERED_ACCESS_VIEW_DESC{};
    v.entry = *e;
    uav_views_.Set(dest.ptr, v);
}

void D3D12Device::WriteUnorderedAccessView(D3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                           D3D12GpuDescriptor* e) {
    if (GpuBuffer* b = resource->Buffer()) {
        if (!desc || desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
            Pending("CreateUnorderedAccessView: buffer without a BUFFER view description");
            return;
        }
        const bool raw = desc->BufferFlags() & D3D12_BUFFER_UAV_FLAG_RAW;
        const uint32_t stride = raw ? 4u : desc->BufferStride();
        if (!stride) {
            WriteTypedBufferView(b, desc->Format, desc->BufferFirstElement(), desc->BufferNumElements(), e,
                                 "CreateUnorderedAccessView");
            return;
        }
        const uint64_t first = desc->BufferFirstElement() * stride;
        const uint64_t bytes = uint64_t(desc->BufferNumElements()) * stride;
        if (first + bytes > b->size) {
            Log("CreateUnorderedAccessView: buffer view out of range");
            return;
        }
        e->gpu_va = b->gpu_address + first;
        e->metadata = bytes & 0xFFFFFFFFu;
        return;
    }
    GpuTexture* t = resource->Texture();
    if (!t) return;
    if (!(t->desc.usage & kUsageStorage)) Log("CreateUnorderedAccessView: texture without ALLOW_UNORDERED_ACCESS");
    // Texture2D {MipSlice, PlaneSlice}, Texture2DArray {MipSlice, FirstArraySlice, ArraySize, PlaneSlice},
    // Texture3D {MipSlice, FirstWSlice, WSize}: one level, as D3D12 binds it.
    if (desc) {
        GpuTextureType type = t->desc.type;
        uint32_t first_slice = 0, slices = 0;
        switch (desc->ViewDimension) {
            case D3D12_UAV_DIMENSION_TEXTURE1D:
            case D3D12_UAV_DIMENSION_TEXTURE2D: type = GpuTextureType::Tex2D; slices = 1; break;
            case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
            case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
                type = GpuTextureType::Tex2DArray;
                first_slice = desc->u[1];
                slices = desc->u[2];
                break;
            case D3D12_UAV_DIMENSION_TEXTURE3D:
                type = GpuTextureType::Tex3D;
                if (desc->u[1] != 0 || (desc->u[2] != 0xFFFFFFFFu && desc->u[2] < std::max(1u, t->desc.depth >> desc->MipSlice())))
                    Pending("CreateUnorderedAccessView: Texture3D W-slice range (whole depth bound)");
                break;
            default: break;
        }
        GpuTexture* view = ViewOf(resource, desc->Format, type, desc->MipSlice(), 1, first_slice, slices,
                                  "CreateUnorderedAccessView");
        e->texture_view_id = (view ? view : t)->resource_id;
        trace::NoteView(e->texture_view_id, view ? view : t, t);
        return;
    }
    e->texture_view_id = t->resource_id;
}

void D3D12Device::CreateSampler(const D3D12_SAMPLER_DESC& d, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    auto* e = reinterpret_cast<D3D12GpuDescriptor*>(dest.ptr);
    if (!e) return;
    *e = {};
    GpuSamplerDesc sd;
    const bool aniso = (d.Filter & 0x40) != 0;
    sd.mip = (d.Filter & 0x1) || aniso ? GpuMipFilter::Linear : GpuMipFilter::Nearest;
    sd.mag = (d.Filter & 0x4) || aniso ? GpuFilter::Linear : GpuFilter::Nearest;
    sd.min = (d.Filter & 0x10) || aniso ? GpuFilter::Linear : GpuFilter::Nearest;
    sd.max_anisotropy = static_cast<uint8_t>(aniso ? std::min(16u, std::max(1u, d.MaxAnisotropy)) : 1u);
    const uint32_t reduction = (d.Filter >> 7) & 3u;
    if (reduction == 1) {
        if (!ToCompare(static_cast<D3D12_COMPARISON_FUNC>(d.ComparisonFunc), &sd.compare)) sd.compare = GpuCompare::Never;
    } else if (reduction > 1) {
        Pending("CreateSampler: minimum/maximum reduction filters not implemented (plain filtering)");
    }
    sd.u = ToAddress(d.AddressU);
    sd.v = ToAddress(d.AddressV);
    sd.w = ToAddress(d.AddressW);
    sd.lod_min_clamp = std::max(0.0f, d.MinLOD);
    // The LOD bias goes in the entry (the converter applies it: IRCompatibilityFlagSamplerLODBias),
    // not in the Metal sampler, or it would count twice.
    sd.lod_bias = 0.0f;
    auto byte = [](float f) { return static_cast<uint32_t>(std::min(1.0f, std::max(0.0f, f)) * 255.0f + 0.5f); };
    sd.border_rgba = byte(d.BorderColor[0]) | byte(d.BorderColor[1]) << 8 | byte(d.BorderColor[2]) << 16 |
                     byte(d.BorderColor[3]) << 24;
    const GpuSampler* s = gpu_->GetSampler(sd);
    if (!s) return;
    // IRDescriptorTableSetSampler(entry, sampler, lodBias).
    e->gpu_va = s->resource_id;
    e->metadata = FloatBits(d.MipLODBias);
}

void D3D12Device::CopyDescriptorsSimple(uint32_t count, D3D12_CPU_DESCRIPTOR_HANDLE dest, D3D12_CPU_DESCRIPTOR_HANDLE src,
                                        D3D12_DESCRIPTOR_HEAP_TYPE type) {
    if (!count || !dest.ptr || !src.ptr || dest.ptr == src.ptr) return;
    // Entries are plain data (no references held), so a copy is a byte copy, as on Windows.
    std::memmove(reinterpret_cast<void*>(dest.ptr), reinterpret_cast<const void*>(src.ptr),
                 size_t(count) * GetDescriptorHandleIncrementSize(type));
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        uav_views_.Copy(dest.ptr, src.ptr, count, sizeof(D3D12GpuDescriptor));   // the UAV records travel with the entries
}

void D3D12Device::CreateRenderTargetView(D3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                         D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    auto* d = reinterpret_cast<D3D12Descriptor*>(dest.ptr);
    if (!d) return;
    *d = {};
    if (!resource || !resource->Texture()) {
        Log("CreateRenderTargetView: null or non-texture resource (null RTVs are open)");
        return;
    }
    GpuTexture* target = resource->Texture();
    if (desc) {
        // One level and one slice (the bridge reports array sizes > 1 as pending).
        const bool array = desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        target = ViewOf(resource, desc->Format, GpuTextureType::Tex2D, desc->MipSlice, 1,
                        array ? desc->FirstArraySlice : 0, 1, "CreateRenderTargetView");
        if (!target) return;   // null RTV, as before: draws to it are dropped
    }
    d->kind = D3D12Descriptor::kRtv;
    d->resource = resource;
    d->texture = target;
    d->format = desc && desc->Format != dxgi::DXGI_FORMAT_UNKNOWN ? desc->Format
                                                                 : dxgi::FromGpuFormat(resource->Texture()->desc.format);
}

void D3D12Device::CreateDepthStencilView(D3D12Resource* resource, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                         D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    auto* d = reinterpret_cast<D3D12Descriptor*>(dest.ptr);
    if (!d) return;
    *d = {};
    if (!resource || !resource->Texture()) return;
    const GpuFormat f = resource->Texture()->desc.format;
    if (f != GpuFormat::D32Float && f != GpuFormat::D32Float_S8) {
        Log("CreateDepthStencilView: resource is not a depth format");
        return;
    }
    GpuTexture* target = resource->Texture();
    // One level and one slice (the bridge reports array sizes > 1 as pending). AoM Retold draws each shadow cascade
    // through its own slice of one array.
    const bool array = desc && desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
    if (desc && (desc->MipSlice != 0 || array)) {
        GpuTextureViewDesc v;
        v.format = f;
        v.type = GpuTextureType::Tex2D;
        v.base_level = desc->MipSlice;
        v.level_count = 1;
        v.base_slice = array ? desc->FirstArraySlice : 0;
        v.slice_count = 1;
        target = gpu_->GetTextureView(resource->Texture(), v);
        if (!target) {
            Log("CreateDepthStencilView: mip or array slice out of range");
            return;
        }
    }
    d->kind = D3D12Descriptor::kDsv;
    d->resource = resource;
    d->texture = target;
    d->format = desc && desc->Format != dxgi::DXGI_FORMAT_UNKNOWN ? desc->Format : dxgi::FromGpuFormat(f);
}

std::unique_ptr<D3D12Fence> D3D12Device::CreateFence(uint64_t initial_value, uint32_t) {
    return std::unique_ptr<D3D12Fence>(new D3D12Fence(*gpu_, initial_value, hub_));
}

std::unique_ptr<D3D12QueryHeap> D3D12Device::CreateQueryHeap(uint32_t type, uint32_t count) {
    if (type > 3 || count == 0) return nullptr;
    uint32_t base = 0;
    if (type == 0) {   // visibility slots are device-wide: each OCCLUSION heap gets its own run
        base = next_occlusion_slot_ % gpu::kMaxOcclusionQueries;
        next_occlusion_slot_ += count;
    }
    return std::unique_ptr<D3D12QueryHeap>(new D3D12QueryHeap(type, count, base));
}

std::unique_ptr<D3D12PipelineState> D3D12Device::CreateGraphicsPipelineStateFromMsl(
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) {
    auto fail = [](const char* why) -> std::unique_ptr<D3D12PipelineState> {
        std::fprintf(stderr, "[d3d12] CreateGraphicsPipelineState: %s\n", why);
        return nullptr;
    };
    if (!desc.VS.msl || !desc.VS.entry) return fail("vertex shader missing");
    if (desc.NumRenderTargets > kMaxRenderTargets) return fail("more than 8 render targets");
    if (desc.SampleDesc.Count != 1) return fail("MSAA pipelines are not supported yet");
    if (desc.BlendState.AlphaToCoverageEnable) return fail("AlphaToCoverageEnable is not supported yet");
    const D3D12_RASTERIZER_DESC& rs = desc.RasterizerState;
    if (rs.DepthBiasClamp != 0.0f) return fail("DepthBiasClamp != 0 (gpu::SetRasterState has no clamp)");
    if (!rs.DepthClipEnable) return fail("DepthClipEnable = FALSE (depth clamp not in gpu core yet)");
    if (rs.ConservativeRaster) return fail("conservative rasterization is not supported");

    GpuCompiler& comp = gpu_->Compiler();
    std::unique_ptr<D3D12PipelineState> pso(new D3D12PipelineState(comp));
    GpuPipelineDesc& pd = pso->desc_;

    pd.vertex_shader = ShaderHash(desc.VS);
    if (!comp.CompileMsl(desc.VS.msl, desc.VS.entry, pd.vertex_shader)) return fail("vertex shader compile error");
    if (desc.PS.msl) {
        if (!desc.PS.entry) return fail("pixel shader entry missing");
        pd.fragment_shader = ShaderHash(desc.PS);
        if (!comp.CompileMsl(desc.PS.msl, desc.PS.entry, pd.fragment_shader)) return fail("pixel shader compile error");
    }

    pd.color_count = static_cast<uint8_t>(desc.NumRenderTargets);
    pd.sample_count = 1;
    for (uint32_t i = 0; i < desc.NumRenderTargets; ++i) {
        GpuColorAttachmentDesc& c = pd.color[i];
        c.format = dxgi::ToGpuFormat(desc.RTVFormats[i]);
        if (c.format == GpuFormat::Invalid) return fail("unsupported RTV format");
        const D3D12_RENDER_TARGET_BLEND_DESC& b =
            desc.BlendState.RenderTarget[desc.BlendState.IndependentBlendEnable ? i : 0];
        if (b.LogicOpEnable) return fail("logic ops are not supported by Metal");
        c.blend_enable = b.BlendEnable ? 1 : 0;
        if (!ToBlend(b.SrcBlend, &c.src_rgb) || !ToBlend(b.DestBlend, &c.dst_rgb) ||
            !ToBlend(b.SrcBlendAlpha, &c.src_alpha) || !ToBlend(b.DestBlendAlpha, &c.dst_alpha) ||
            !ToBlendOp(b.BlendOp, &c.op_rgb) || !ToBlendOp(b.BlendOpAlpha, &c.op_alpha))
            return fail("unsupported blend factor or op");
        c.write_mask = b.RenderTargetWriteMask & 0xFu;   // same bit order as gpu (R=1 G=2 B=4 A=8)
    }
    if (desc.DSVFormat != dxgi::DXGI_FORMAT_UNKNOWN) {
        pd.depth_stencil_format = dxgi::ToGpuFormat(desc.DSVFormat);
        if (pd.depth_stencil_format != GpuFormat::D32Float && pd.depth_stencil_format != GpuFormat::D32Float_S8)
            return fail("unsupported DSV format");
    }

    // Input layout: element i -> [[attribute(i)]], InputSlot -> vertex stream.
    const D3D12_INPUT_LAYOUT_DESC& il = desc.InputLayout;
    if (il.NumElements > 16) return fail("more than 16 input elements");
    uint32_t slot_offset[kMaxVertexStreams]{};
    for (uint32_t i = 0; i < il.NumElements; ++i) {
        const D3D12_INPUT_ELEMENT_DESC& e = il.pInputElementDescs[i];
        if (e.InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA)
            return fail("per-instance input data is not in gpu::GpuVertexLayout yet");
        if (e.InputSlot >= kMaxVertexStreams) return fail("InputSlot >= 15");
        const GpuVertexFormat vf = dxgi::ToGpuVertexFormat(e.Format);
        if (vf == GpuVertexFormat::Invalid) return fail("unsupported input element format");
        const uint32_t off = e.AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT ? slot_offset[e.InputSlot]
                                                                                  : e.AlignedByteOffset;
        if (off > 0xFFFFu) return fail("input element offset too large");
        GpuVertexAttr& a = pd.layout.attrs[i];
        a.location = static_cast<uint8_t>(i);
        a.stream = static_cast<uint8_t>(e.InputSlot);
        a.format = vf;
        a.offset = static_cast<uint16_t>(off);
        slot_offset[e.InputSlot] = off + dxgi::VertexFormatSize(e.Format);
        pd.layout.stream_mask |= static_cast<uint16_t>(1u << e.InputSlot);
    }
    pd.layout.attr_count = static_cast<uint8_t>(il.NumElements);   // strides come from IASetVertexBuffers

    switch (desc.PrimitiveTopologyType) {
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT: pd.topology = GpuPrimitive::Points; break;
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE: pd.topology = GpuPrimitive::Lines; break;
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE: pd.topology = GpuPrimitive::Triangles; break;
        default: return fail("topology type must be POINT, LINE or TRIANGLE");
    }
    pso->topology_type_ = desc.PrimitiveTopologyType;

    // Depth/stencil: with DepthEnable = FALSE D3D12 neither tests nor writes depth.
    const D3D12_DEPTH_STENCIL_DESC& ds = desc.DepthStencilState;
    GpuDepthStencilDesc dsd;
    dsd.depth_test = ds.DepthEnable != 0;
    dsd.depth_write = ds.DepthEnable && ds.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL;
    if (ds.DepthEnable && !ToCompare(ds.DepthFunc, &dsd.depth_compare)) return fail("invalid DepthFunc");
    if (!ds.DepthEnable) dsd.depth_compare = GpuCompare::Always;
    dsd.stencil_enable = ds.StencilEnable != 0;
    if (dsd.stencil_enable) {
        dsd.stencil_read_mask = ds.StencilReadMask;
        dsd.stencil_write_mask = ds.StencilWriteMask;
        if (!ToStencilFace(ds.FrontFace, &dsd.front) || !ToStencilFace(ds.BackFace, &dsd.back))
            return fail("invalid stencil op");
    }
    pso->depth_stencil_ = gpu_->GetDepthStencil(dsd);

    pso->cull = rs.CullMode == D3D12_CULL_MODE_FRONT  ? GpuCull::Front
                : rs.CullMode == D3D12_CULL_MODE_BACK ? GpuCull::Back
                                                      : GpuCull::None;
    pso->winding = rs.FrontCounterClockwise ? GpuWinding::CounterClockwise : GpuWinding::Clockwise;
    pso->depth_bias = static_cast<float>(rs.DepthBias);
    pso->slope_bias = rs.SlopeScaledDepthBias;
    pso->wireframe = rs.FillMode == D3D12_FILL_MODE_WIREFRAME;

    // Build the base variant now so compile errors surface at creation, as on Windows.
    GpuPrimitive base = pd.topology;
    if (!pso->Pipeline(base)) return fail("gpu pipeline build failed");
    return pso;
}

std::unique_ptr<D3D12PipelineState> D3D12Device::CreateUnusablePipelineState(bool compute,
                                                                         D3D12_PRIMITIVE_TOPOLOGY_TYPE type,
                                                                         std::string reason) {
    std::unique_ptr<D3D12PipelineState> pso(new D3D12PipelineState(gpu_->Compiler()));
    pso->compute_ = compute;
    pso->topology_type_ = type;
    pso->unusable_reason_ = reason.empty() ? std::string("unusable pipeline state") : std::move(reason);
    return pso;
}

namespace {

// The converter's vertex input name ("texcoord1") -> (SemanticHash("TEXCOORD"), 1).
void SplitSemantic(const std::string& name, uint32_t* hash, uint32_t* index) {
    size_t end = name.size();
    while (end > 0 && name[end - 1] >= '0' && name[end - 1] <= '9') --end;
    *index = end < name.size() ? static_cast<uint32_t>(std::strtoul(name.c_str() + end, nullptr, 10)) : 0u;
    *hash = SemanticHash(std::string_view(name.data(), end));
}

// Metal Shader Converter stage-in functions read input n at [[attribute(11 + n)]]
// (kIRStageInAttributeStartIndex, metal_irconverter_runtime.h).
constexpr uint32_t kMscStageInAttributeBase = 11;

} // namespace

namespace {

// Render targets, blending, sample count and depth format of a metallib PSO (plain or emulated).
bool BuildOutputState(const D3D12PsoState& s, GpuPipelineDesc& pd, std::string* why) {
    auto fail = [why](std::string w) {
        if (why) *why = std::move(w);
        return false;
    };
    if (s.num_render_targets > kMaxRenderTargets) return fail("more than 8 render targets");
    if (s.sample_count > 1) return fail("MSAA pipelines are not supported yet");
    if (s.alpha_to_coverage) return fail("AlphaToCoverageEnable is not supported yet");
    pd.color_count = static_cast<uint8_t>(s.num_render_targets);
    pd.sample_count = 1;
    for (uint32_t i = 0; i < s.num_render_targets; ++i) {
        GpuColorAttachmentDesc& c = pd.color[i];
        c.format = dxgi::ToGpuFormat(static_cast<DXGI_FORMAT>(s.rtv_formats[i]));
        if (c.format == GpuFormat::Invalid) return fail("unsupported RTV format " + std::to_string(s.rtv_formats[i]));
        const D3D12PsoBlend& b = s.blend[i];
        if (b.logic_enable) return fail("logic ops are not supported by Metal");
        c.blend_enable = b.enable ? 1 : 0;
        if (b.enable) {
            if (!ToBlend(static_cast<D3D12_BLEND>(b.src), &c.src_rgb) ||
                !ToBlend(static_cast<D3D12_BLEND>(b.dst), &c.dst_rgb) ||
                !ToBlend(static_cast<D3D12_BLEND>(b.src_alpha), &c.src_alpha) ||
                !ToBlend(static_cast<D3D12_BLEND>(b.dst_alpha), &c.dst_alpha) ||
                !ToBlendOp(static_cast<D3D12_BLEND_OP>(b.op), &c.op_rgb) ||
                !ToBlendOp(static_cast<D3D12_BLEND_OP>(b.op_alpha), &c.op_alpha))
                return fail("unsupported blend factor or op (dual source?)");
        }
        c.write_mask = static_cast<uint8_t>(b.write_mask & 0xFu);
    }
    if (s.dsv_format != dxgi::DXGI_FORMAT_UNKNOWN) {
        pd.depth_stencil_format = dxgi::ToGpuFormat(static_cast<DXGI_FORMAT>(s.dsv_format));
        if (pd.depth_stencil_format != GpuFormat::D32Float && pd.depth_stencil_format != GpuFormat::D32Float_S8)
            return fail("unsupported DSV format " + std::to_string(s.dsv_format));
    }
    return true;
}

} // namespace

bool D3D12Device::BuildMetallibPipelineDesc(const D3D12MetallibPipelineDesc& d, GpuPipelineDesc* out,
                                            std::string* why) {
    auto fail = [why](std::string w) {
        if (why) *why = std::move(w);
        return false;
    };
    const D3D12PsoState& s = d.state;
    if (s.compute) return fail("compute pipelines are built by CreatePipelineStateFromMetallib, not prepared");
    if (d.other_stages) return fail("hull/domain/geometry PSOs are emulation pipelines (BuildEmulationPipelineDesc)");
    if (!d.vs || !d.vs->ok) return fail("vertex shader missing");

    GpuCompiler& comp = gpu_->Compiler();
    GpuPipelineDesc pd;
    if (!BuildOutputState(s, pd, why)) return false;
    if (!comp.LoadLibrary(d.vs->metallib.data(), d.vs->metallib.size(), d.vs->entry.c_str(), d.vs->hash))
        return fail("vertex metallib rejected by Metal");
    pd.vertex_shader = d.vs->hash;
    if (d.ps && d.ps->ok) {
        if (!comp.LoadLibrary(d.ps->metallib.data(), d.ps->metallib.size(), d.ps->entry.c_str(), d.ps->hash))
            return fail("pixel metallib rejected by Metal");
        pd.fragment_shader = d.ps->hash;
    }

    // Vertex inputs the shader reads, matched to input elements by semantic.
    uint32_t n = 0;
    for (const DxilVertexInput& in : d.vs->vertex_inputs) {
        uint32_t hash = 0, index = 0;
        SplitSemantic(in.name, &hash, &index);
        const D3D12PsoElement* e = nullptr;
        for (uint32_t k = 0; k < s.num_elements && k < kPsoMaxInputElements; ++k)
            if (s.elements[k].semantic_hash == hash && s.elements[k].semantic_index == index) e = &s.elements[k];
        if (!e) return fail("vertex input " + in.name + " has no input element");
        if (e->per_instance) return fail("per-instance input data is not in gpu::GpuVertexLayout yet");
        if (e->slot >= kMaxVertexStreams) return fail("InputSlot >= 15");
        const GpuVertexFormat vf = dxgi::ToGpuVertexFormat(static_cast<DXGI_FORMAT>(e->format));
        if (vf == GpuVertexFormat::Invalid) return fail("unsupported input element format " + std::to_string(e->format));
        if (e->offset > 0xFFFFu || n >= 16) return fail("input layout out of range");
        const uint32_t location = kMscStageInAttributeBase + in.attribute;
        if (location > 30) return fail("vertex attribute index out of range");
        GpuVertexAttr& a = pd.layout.attrs[n++];
        a.location = static_cast<uint8_t>(location);
        a.stream = static_cast<uint8_t>(e->slot);
        a.format = vf;
        a.offset = static_cast<uint16_t>(e->offset);
        pd.layout.stream_mask |= static_cast<uint16_t>(1u << e->slot);
    }
    pd.layout.attr_count = static_cast<uint8_t>(n);

    switch (s.topology_type) {
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT: pd.topology = GpuPrimitive::Points; break;
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE: pd.topology = GpuPrimitive::Lines; break;
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE: pd.topology = GpuPrimitive::Triangles; break;
        default: return fail("topology type must be POINT, LINE or TRIANGLE (patches: tessellation)");
    }
    *out = pd;
    return true;
}

bool D3D12Device::BuildEmulationPipelineDesc(const D3D12MetallibPipelineDesc& d, GpuEmulationPipelineDesc* out,
                                             std::string* why) {
    auto fail = [why](std::string w) {
        if (why) *why = std::move(w);
        return false;
    };
    const D3D12PsoState& s = d.state;
    if (s.compute || !d.other_stages) return fail("not a hull/domain/geometry PSO");
    auto emulated = [](const DxilTranslation* t) { return t && t->ok && t->emulated; };
    if (!emulated(d.vs) || d.vs->stage_in_metallib.empty())
        return fail("vertex shader not converted for geometry/tessellation emulation");
    if ((d.hs != nullptr) != (d.ds != nullptr)) return fail("hull and domain shaders come together");
    if (d.hs && (!emulated(d.hs) || !emulated(d.ds))) return fail("hull/domain shader not converted for emulation");
    if (d.gs && !emulated(d.gs)) return fail("geometry shader not converted for emulation");
    if (!d.hs && !d.gs) return fail("no hull/domain/geometry shader");
    if (d.ps && d.ps->ok && !d.ps->emulated) return fail("pixel shader not converted for emulation");
    // D3D12 rule: a PSO with a hull shader takes PATCH topology type, and only such a PSO does.
    if ((d.hs != nullptr) != (s.topology_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH))
        return fail("PATCH topology type goes with a hull shader and only with one");

    GpuEmulationPipelineDesc e;
    if (!BuildOutputState(s, e.base, why)) return false;
    GpuCompiler& comp = gpu_->Compiler();
    auto load = [&](const std::vector<uint8_t>& lib, const char* entry, uint64_t hash) {
        return comp.LoadLibrary(lib.data(), lib.size(), entry, hash) != nullptr;
    };
    if (!load(d.vs->metallib, d.vs->entry.c_str(), d.vs->hash))
        return fail("vertex (object) metallib rejected by Metal");
    e.base.vertex_shader = d.vs->hash;
    // The stage-in library is keyed by its VS translation (whose key holds the input layout).
    e.stage_in = HashBytesFnv1a(&d.vs->hash, sizeof(d.vs->hash)) ^ 0x73746167652d696eull;   // "stage-in"
    if (!load(d.vs->stage_in_metallib, "irconverter_stage_in_shader", e.stage_in))
        return fail("stage-in metallib rejected by Metal");
    if (d.ps && d.ps->ok) {
        if (!load(d.ps->metallib, d.ps->entry.c_str(), d.ps->hash)) return fail("pixel metallib rejected by Metal");
        e.base.fragment_shader = d.ps->hash;
    }
    e.vs_output_size = d.vs->emulation.vs_output_size;
    if (!e.vs_output_size) return fail("vertex shader output size unknown");
    if (d.hs) {
        const DxilEmulationInfo& h = d.hs->emulation;
        const DxilEmulationInfo& ds = d.ds->emulation;
        // What IRRuntimeValidateTessellationPipeline checks: the HS output control points are the
        // DS input ones (D3D12 refuses mismatched signatures at PSO creation too).
        if (h.hs_output_control_points != ds.ds_input_control_points ||
            h.hs_output_control_point_size != ds.ds_input_control_point_size ||
            h.hs_patch_constants_size != ds.ds_patch_constants_size)
            return fail("hull outputs do not match domain inputs");
        if (!h.hs_input_control_points || !h.hs_patches_per_object_tg || !h.hs_object_threads_per_patch)
            return fail("hull reflection incomplete");
        if (!load(d.hs->metallib, "irconverter_hull_shader", d.hs->hash)) return fail("hull metallib rejected by Metal");
        if (!load(d.ds->metallib, "irconverter_dxil_domain_shader", d.ds->hash))
            return fail("domain metallib rejected by Metal");
        e.hull = d.hs->hash;
        e.domain = d.ds->hash;
        e.hs_patches_per_object_tg = h.hs_patches_per_object_tg;
        e.hs_input_control_points = h.hs_input_control_points;
        e.hs_object_threads_per_patch = h.hs_object_threads_per_patch;
        e.max_tess_factor = h.hs_max_tessellation_factor;
        e.tess_output_primitive = static_cast<uint8_t>(h.hs_output_primitive);
        e.max_input_prims_per_mesh_tg = ds.ds_max_input_prims_per_mesh_tg;
        if (!e.tess_output_primitive || e.tess_output_primitive > 4) return fail("tessellator output primitive unknown");
    }
    if (d.gs) {
        if (!load(d.gs->metallib, d.gs->entry.c_str(), d.gs->hash))
            return fail("geometry metallib rejected by Metal");
        e.geometry = d.gs->hash;
        e.max_input_prims_per_mesh_tg = d.gs->emulation.gs_max_input_prims_per_mesh_tg;
        e.gs_instance_count = std::max(1u, d.gs->emulation.gs_instance_count);
    }
    if (!e.max_input_prims_per_mesh_tg) return fail("mesh threadgroup primitive count unknown");
    *out = e;
    return true;
}

std::unique_ptr<D3D12PipelineState> D3D12Device::CreatePipelineStateFromMetallib(const D3D12MetallibPipelineDesc& d) {
    const auto type = static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(d.state.topology_type);
    if (d.state.compute) {
        // Compute: the metallib's kernel with the [numthreads] size of its reflection. Root
        // arguments bind like graphics ones, on the compute table (BindComputeArguments).
        const DxilTranslation* cs = d.cs ? d.cs : d.vs;
        if (!cs || !cs->ok) return CreateUnusablePipelineState(true, type, "compute shader missing");
        GpuCompiler& comp = gpu_->Compiler();
        if (!comp.LoadLibrary(cs->metallib.data(), cs->metallib.size(), cs->entry.c_str(), cs->hash))
            return CreateUnusablePipelineState(true, type, "compute metallib rejected by Metal");
        std::string build_why;
        GpuComputePipeline* cp = comp.GetComputePipeline(cs->hash, cs->threadgroup_size, &build_why);
        if (!cp)
            return CreateUnusablePipelineState(true, type,
                                               build_why.empty() ? std::string("gpu compute pipeline build failed")
                                                                 : build_why);
        std::unique_ptr<D3D12PipelineState> pso(new D3D12PipelineState(gpu_->Compiler()));
        pso->compute_ = true;
        pso->metallib_ = true;
        pso->topology_type_ = type;
        pso->compute_pipeline_ = cp;
        pso->label = "cs:" + prep::Hex64(cs->hash);
        if (d.root_signature)
            pso->root_layout_hash_ = D3D12RootSignature::HashLayout(ComputeRootArgumentLayout(*d.root_signature));
        return pso;
    }
    std::string why;
    GpuPipelineDesc pd;
    GpuEmulationPipelineDesc ed;
    if (d.other_stages ? !BuildEmulationPipelineDesc(d, &ed, &why) : !BuildMetallibPipelineDesc(d, &pd, &why))
        return CreateUnusablePipelineState(d.state.compute != 0, type, why);
    std::unique_ptr<D3D12PipelineState> pso(new D3D12PipelineState(gpu_->Compiler()));
    pso->desc_ = d.other_stages ? ed.base : pd;
    pso->label = "vs:" + prep::Hex64(d.vs ? d.vs->hash : 0) + " fs:" + prep::Hex64(d.ps ? d.ps->hash : 0);
    pso->topology_type_ = type;
    pso->metallib_ = true;
    if (d.root_signature)
        pso->root_layout_hash_ = D3D12RootSignature::HashLayout(ComputeRootArgumentLayout(*d.root_signature));

    const D3D12PsoState& s = d.state;
    GpuDepthStencilDesc dsd;
    dsd.depth_test = s.depth_enable != 0;
    dsd.depth_write = s.depth_enable && s.depth_write_mask == D3D12_DEPTH_WRITE_MASK_ALL;
    if (s.depth_enable && !ToCompare(static_cast<D3D12_COMPARISON_FUNC>(s.depth_func), &dsd.depth_compare))
        return CreateUnusablePipelineState(false, type, "invalid DepthFunc");
    if (!s.depth_enable) dsd.depth_compare = GpuCompare::Always;
    dsd.stencil_enable = s.stencil_enable != 0;
    if (dsd.stencil_enable) {
        dsd.stencil_read_mask = static_cast<uint8_t>(s.stencil_read_mask);
        dsd.stencil_write_mask = static_cast<uint8_t>(s.stencil_write_mask);
        D3D12_DEPTH_STENCILOP_DESC f{}, b{};
        f.StencilFailOp = static_cast<D3D12_STENCIL_OP>(s.front_face[0]);
        f.StencilDepthFailOp = static_cast<D3D12_STENCIL_OP>(s.front_face[1]);
        f.StencilPassOp = static_cast<D3D12_STENCIL_OP>(s.front_face[2]);
        f.StencilFunc = static_cast<D3D12_COMPARISON_FUNC>(s.front_face[3]);
        b.StencilFailOp = static_cast<D3D12_STENCIL_OP>(s.back_face[0]);
        b.StencilDepthFailOp = static_cast<D3D12_STENCIL_OP>(s.back_face[1]);
        b.StencilPassOp = static_cast<D3D12_STENCIL_OP>(s.back_face[2]);
        b.StencilFunc = static_cast<D3D12_COMPARISON_FUNC>(s.back_face[3]);
        if (!ToStencilFace(f, &dsd.front) || !ToStencilFace(b, &dsd.back))
            return CreateUnusablePipelineState(false, type, "invalid stencil op");
    }
    pso->depth_stencil_ = gpu_->GetDepthStencil(dsd);
    pso->cull = s.cull_mode == D3D12_CULL_MODE_FRONT  ? GpuCull::Front
                : s.cull_mode == D3D12_CULL_MODE_BACK ? GpuCull::Back
                                                      : GpuCull::None;
    pso->winding = s.front_ccw ? GpuWinding::CounterClockwise : GpuWinding::Clockwise;
    pso->depth_bias = static_cast<float>(static_cast<int32_t>(s.depth_bias));
    std::memcpy(&pso->slope_bias, &s.slope_scaled_depth_bias, sizeof(float));
    pso->wireframe = s.fill_mode == D3D12_FILL_MODE_WIREFRAME;

    // Build the base variant now: compile errors surface at creation, and it joins the archive.
    // The compile guard (crash memory, 60 s cap, remembered verdicts) lives in the gpu core
    // (GpuCompiler::SetCompileGuard), so this build and the prepare step share it; a key it skips
    // makes the PSO unusable with the remembered reason ("crashed compiler (remembered)").
    std::string build_why;
    if (d.other_stages) {
        // One mesh pipeline serves every IA topology of the type (the topology reaches the object
        // stage at each draw, IRRuntimeDrawInfo).
        pso->emulation_ = gpu_->Compiler().GetEmulationPipeline(ed, &build_why);
        pso->control_points_ = ed.hs_input_control_points;
        pso->gs_input_primitive_ = d.gs ? d.gs->emulation.gs_input_primitive : 0u;
        if (!pso->emulation_)
            pso->unusable_reason_ = build_why.empty() ? std::string("gpu emulation pipeline build failed") : build_why;
        return pso;
    }
    if (!pso->Pipeline(pd.topology, &build_why)) {
        pso->unusable_reason_ = build_why.empty() ? std::string("gpu pipeline build failed") : build_why;
        return pso;
    }
    return pso;   // usable: the list binds the root arguments at each draw (BindConverterArguments)
}

std::unique_ptr<D3D12Resource> D3D12Device::WrapSwapChainBackBuffer(dxgi::DxgiSwapChain& swap_chain, uint32_t index) {
    GpuTexture* tex = swap_chain.GetBuffer(index);
    if (!tex) return nullptr;
    D3D12_RESOURCE_DESC rd;
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = tex->desc.width;
    rd.Height = tex->desc.height;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = dxgi::FromGpuFormat(tex->desc.format);
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    std::unique_ptr<D3D12Resource> r(new D3D12Resource(*gpu_, rd, D3D12_HEAP_TYPE_DEFAULT));
    r->texture_ = tex;
    r->owns_gpu_resource_ = false;
    r->swap_chain_ = &swap_chain;
    swap_chain.AddBufferRef();
    return r;
}

} // namespace macky::d3d12
