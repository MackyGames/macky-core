// render_core/gpu/ over Metal 4 (macOS 26+). Objective-C++ with ARC (-fobjc-arc).
// Design: docs/dxmt-metal4-estudio.md, section 2.
//
// - One MTL4CommandQueue and a pool of MTL4CommandAllocators: every open command list holds one
//   of its own (Metal 4 allows one open command buffer per allocator), taken free and reset when
//   its last submission has completed, created when none is; bounded and collected when idle.
//   BeginFrame only throttles to kFramesInFlight frames. Each list has its own ring view
//   (GpuRingBuffer) over one shared block pool, so a list kept open (a D3D12 list held behind a
//   queue Wait) never sees its blocks retired by another list's Submit.
// - One MTLSharedEvent as the only timeline: Submit signals ++value, Wait waits on it.
//   Everything that must outlive the GPU (ring blocks, destroyed resources, readback
//   staging) is released when the event passes its value.
// - One long-lived MTLResidencySet attached to the queue: every buffer, texture and
//   ring block enters on creation and leaves on deferred release.
// - MTL4ArgumentTable per stage (vertex, fragment, compute); vertex streams use dynamic strides.
// - Transfers and compute dispatches share one MTL4ComputeCommandEncoder, in recording order;
//   inside it a transfer after a dispatch (or the reverse) gets an encoder barrier.
// - Metal 4 does not track hazards: every encoder opens with a conservative queue
//   barrier (all prior work -> this encoder's stages). Tighten with Metal System Trace.
// - One device visibility buffer (kMaxOcclusionQueries x 8 B) attached to every render pass
//   in Accumulate mode; BeginOcclusionQuery zeroes its counter on the CPU.
// - GpuPresenter renders into a CAMetalDrawable inside the caller's list; Submit brackets the
//   commit with waitForDrawable / signalDrawable and presents.
// - Every commit carries MTL4CommitOptions with a feedback handler: GPU time and GPU errors are
//   counted (GetFeedback) and errors logged, as the D3D9 backend does (metal_backend.mm).
// - Pipeline archives: indexed write-once MTL4Archive segments (OpenArchiveStore); a lookup asks
//   only the segment whose .keys index names the pipeline, never every archive.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include "tessellator_tables.hpp"
#include "macky/gpu/gpu_device.hpp"
#include "macky/gpu/gpu_presenter.hpp"
#include "macky/shader_prep.hpp"
#include "../drawable_source.hpp"

#include <fcntl.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <thread>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

#if !__has_feature(objc_arc)
#error "gpu_metal4.mm must be compiled with -fobjc-arc"
#endif

namespace macky::gpu {

// ================================================================================================
// Private resource types
// ================================================================================================

namespace {

// Texture buffer over a buffer (GpuDevice::GetTextureBufferView), cached per range and format.
struct TextureBufferKey {
    uint64_t offset;
    uint32_t width;
    GpuFormat format;
    bool operator==(const TextureBufferKey& o) const { return offset == o.offset && width == o.width && format == o.format; }
    struct Hash {
        size_t operator()(const TextureBufferKey& k) const {
            uint64_t h = (k.offset ^ (uint64_t(k.width) << 34) ^ (uint64_t(k.format) << 24)) * 0x9E3779B97F4A7C15ull;
            return static_cast<size_t>(h ^ (h >> 32));
        }
    };
};

struct BufferImpl : GpuBuffer {
    id<MTLBuffer> buf;
    bool placed = false;   // a range of a heap's MTLBuffer: no residency or address range of its own
    std::unordered_map<TextureBufferKey, id<MTLTexture>, TextureBufferKey::Hash> tb_views;
};

struct TextureImpl : GpuTexture {
    id<MTLTexture> tex;
    id<MTLTexture> srgb;   // view of `tex` (desc.srgb_view); shares its allocation
    bool placed = false;   // lives in a placement MTLHeap, which is the resident allocation
    bool is_view = false;  // a GetTextureView view: owned by its parent's `views`
    // GetTextureView views (they share the allocation, so they need no residency of their own).
    std::vector<std::pair<GpuTextureViewDesc, std::unique_ptr<TextureImpl>>> views;
    id<MTLTexture> replaced;        // what `tex` was before AllowFormatViews: lists in flight may still use it
    bool replaced_placed = false;
};

struct HeapImpl : GpuHeap {
    id<MTLBuffer> buf;     // Buffers / SharedBuffers
    id<MTLHeap> heap;      // Textures (MTLHeapTypePlacement)
};

struct SamplerImpl : GpuSampler {
    GpuSamplerDesc desc;
    id<MTLSamplerState> state;
};

struct RingBlock {
    id<MTLBuffer> buf;
    uint64_t gpu = 0;
    uint8_t* cpu = nullptr;
    size_t size = 0;
    size_t offset = 0;
    GpuTimeline retire_at = 0;
};

// One MTL4CommandAllocator of the device pool. `open`: a list is recording into it (Metal 4 allows
// one open command buffer per allocator). `fence`: timeline of its last Submit; it may be reset
// once Completed() reaches it. `dirty`: it holds command buffers since its last reset.
struct AllocatorSlot {
    id<MTL4CommandAllocator> alloc;
    GpuTimeline fence = 0;
    uint64_t last_use = 0;   // GpuDevice::Impl::allocator_tick when it was last taken
    bool open = false;
    bool dirty = false;
};

struct PendingReadback {
    GpuTimeline t = 0;
    id<MTLBuffer> staging;
    void* dst = nullptr;
    size_t dst_pitch = 0;
    size_t src_pitch = 0;
    size_t row_bytes = 0;
    uint32_t rows = 0;
};

struct Deferred {
    GpuTimeline t = 0;
    BufferImpl* buffer = nullptr;
    TextureImpl* texture = nullptr;
    HeapImpl* heap = nullptr;
};

struct BufferRange {
    __unsafe_unretained id<MTLBuffer> buf;   // owner keeps it alive
    size_t size = 0;
};

inline MTLResourceID ToResourceID(uint64_t v) {
    MTLResourceID r;
    r._impl = v;
    return r;
}

inline size_t AlignUp(size_t v, size_t a) { return (v + a - 1) / a * a; }

// ---- gpu_types -> Metal ------------------------------------------------------------------------

MTLPixelFormat ToMtlFormat(GpuFormat f) {
    switch (f) {
        case GpuFormat::BGRA8: return MTLPixelFormatBGRA8Unorm;
        case GpuFormat::BGRA8_sRGB: return MTLPixelFormatBGRA8Unorm_sRGB;
        case GpuFormat::RGBA8: return MTLPixelFormatRGBA8Unorm;
        case GpuFormat::RGBA8_sRGB: return MTLPixelFormatRGBA8Unorm_sRGB;
        case GpuFormat::R8Uint: return MTLPixelFormatR8Uint;
        case GpuFormat::R16Uint: return MTLPixelFormatR16Uint;
        case GpuFormat::R16Float: return MTLPixelFormatR16Float;
        case GpuFormat::RG16Float: return MTLPixelFormatRG16Float;
        case GpuFormat::RGBA16Float: return MTLPixelFormatRGBA16Float;
        case GpuFormat::R32Float: return MTLPixelFormatR32Float;
        case GpuFormat::RGBA32Float: return MTLPixelFormatRGBA32Float;
        case GpuFormat::BGR10A2Unorm: return MTLPixelFormatBGR10A2Unorm;
        case GpuFormat::RGB10A2Unorm: return MTLPixelFormatRGB10A2Unorm;
        case GpuFormat::BC1: return MTLPixelFormatBC1_RGBA;
        case GpuFormat::BC1_sRGB: return MTLPixelFormatBC1_RGBA_sRGB;
        case GpuFormat::BC2: return MTLPixelFormatBC2_RGBA;
        case GpuFormat::BC2_sRGB: return MTLPixelFormatBC2_RGBA_sRGB;
        case GpuFormat::BC3: return MTLPixelFormatBC3_RGBA;
        case GpuFormat::BC3_sRGB: return MTLPixelFormatBC3_RGBA_sRGB;
        case GpuFormat::D32Float: return MTLPixelFormatDepth32Float;
        case GpuFormat::D32Float_S8: return MTLPixelFormatDepth32Float_Stencil8;
        case GpuFormat::BC4: return MTLPixelFormatBC4_RUnorm;
        case GpuFormat::BC4_Snorm: return MTLPixelFormatBC4_RSnorm;
        case GpuFormat::BC5: return MTLPixelFormatBC5_RGUnorm;
        case GpuFormat::BC5_Snorm: return MTLPixelFormatBC5_RGSnorm;
        case GpuFormat::BC6H_Ufloat: return MTLPixelFormatBC6H_RGBUfloat;
        case GpuFormat::BC6H_Sfloat: return MTLPixelFormatBC6H_RGBFloat;
        case GpuFormat::BC7: return MTLPixelFormatBC7_RGBAUnorm;
        case GpuFormat::BC7_sRGB: return MTLPixelFormatBC7_RGBAUnorm_sRGB;
        case GpuFormat::RG11B10Float: return MTLPixelFormatRG11B10Float;
        case GpuFormat::RGB9E5Float: return MTLPixelFormatRGB9E5Float;
        case GpuFormat::R8Unorm: return MTLPixelFormatR8Unorm;
        case GpuFormat::RG8Unorm: return MTLPixelFormatRG8Unorm;
        case GpuFormat::R32Uint: return MTLPixelFormatR32Uint;
        case GpuFormat::RG32Float: return MTLPixelFormatRG32Float;
        case GpuFormat::RGBA16Unorm: return MTLPixelFormatRGBA16Unorm;
        case GpuFormat::RG16Unorm: return MTLPixelFormatRG16Unorm;
        case GpuFormat::RGBA32Uint: return MTLPixelFormatRGBA32Uint;
        case GpuFormat::RG32Uint: return MTLPixelFormatRG32Uint;
        case GpuFormat::RGBA8Snorm: return MTLPixelFormatRGBA8Snorm;
        case GpuFormat::Invalid: break;
    }
    return MTLPixelFormatInvalid;
}

// Bytes per pixel for uncompressed formats; 0 for block-compressed / depth.
uint32_t BytesPerPixel(GpuFormat f) {
    switch (f) {
        case GpuFormat::R8Uint:
        case GpuFormat::R8Unorm: return 1;
        case GpuFormat::R16Uint:
        case GpuFormat::R16Float:
        case GpuFormat::RG8Unorm: return 2;
        case GpuFormat::RG11B10Float:
        case GpuFormat::RGB9E5Float:
        case GpuFormat::R32Uint:
        case GpuFormat::BGRA8:
        case GpuFormat::BGRA8_sRGB:
        case GpuFormat::RGBA8:
        case GpuFormat::RGBA8_sRGB:
        case GpuFormat::RG16Float:
        case GpuFormat::RG16Unorm:
        case GpuFormat::RGBA8Snorm:
        case GpuFormat::R32Float:
        case GpuFormat::BGR10A2Unorm:
        case GpuFormat::RGB10A2Unorm: return 4;
        case GpuFormat::RGBA16Float:
        case GpuFormat::RG32Float:
        case GpuFormat::RG32Uint:
        case GpuFormat::RGBA16Unorm: return 8;
        case GpuFormat::RGBA32Float:
        case GpuFormat::RGBA32Uint: return 16;
        default: return 0;
    }
}

bool HasStencil(GpuFormat f) { return f == GpuFormat::D32Float_S8; }

// sRGB variant for srgb_view. Already-sRGB formats map to themselves; Invalid = no variant.
MTLPixelFormat SrgbVariant(GpuFormat f) {
    switch (f) {
        case GpuFormat::BGRA8:
        case GpuFormat::BGRA8_sRGB: return MTLPixelFormatBGRA8Unorm_sRGB;
        case GpuFormat::RGBA8:
        case GpuFormat::RGBA8_sRGB: return MTLPixelFormatRGBA8Unorm_sRGB;
        case GpuFormat::BC1:
        case GpuFormat::BC1_sRGB: return MTLPixelFormatBC1_RGBA_sRGB;
        case GpuFormat::BC2:
        case GpuFormat::BC2_sRGB: return MTLPixelFormatBC2_RGBA_sRGB;
        case GpuFormat::BC3:
        case GpuFormat::BC3_sRGB: return MTLPixelFormatBC3_RGBA_sRGB;
        case GpuFormat::BC7:
        case GpuFormat::BC7_sRGB: return MTLPixelFormatBC7_RGBAUnorm_sRGB;
        default: return MTLPixelFormatInvalid;
    }
}

MTLVertexFormat ToMtlVertexFormat(GpuVertexFormat f) {
    switch (f) {
        case GpuVertexFormat::Float1: return MTLVertexFormatFloat;
        case GpuVertexFormat::Float2: return MTLVertexFormatFloat2;
        case GpuVertexFormat::Float3: return MTLVertexFormatFloat3;
        case GpuVertexFormat::Float4: return MTLVertexFormatFloat4;
        case GpuVertexFormat::UChar4N_BGRA: return MTLVertexFormatUChar4Normalized_BGRA;
        case GpuVertexFormat::UChar4N: return MTLVertexFormatUChar4Normalized;
        case GpuVertexFormat::UChar4: return MTLVertexFormatUChar4;
        case GpuVertexFormat::Char4N: return MTLVertexFormatChar4Normalized;
        case GpuVertexFormat::Char4: return MTLVertexFormatChar4;
        case GpuVertexFormat::Short2N: return MTLVertexFormatShort2Normalized;
        case GpuVertexFormat::Short4N: return MTLVertexFormatShort4Normalized;
        case GpuVertexFormat::Short2: return MTLVertexFormatShort2;
        case GpuVertexFormat::Short4: return MTLVertexFormatShort4;
        case GpuVertexFormat::UShort2N: return MTLVertexFormatUShort2Normalized;
        case GpuVertexFormat::UShort4N: return MTLVertexFormatUShort4Normalized;
        case GpuVertexFormat::Half2: return MTLVertexFormatHalf2;
        case GpuVertexFormat::Half4: return MTLVertexFormatHalf4;
        case GpuVertexFormat::Invalid: break;
    }
    return MTLVertexFormatInvalid;
}

MTLBlendFactor ToMtlBlend(GpuBlendFactor f) {
    switch (f) {
        case GpuBlendFactor::Zero: return MTLBlendFactorZero;
        case GpuBlendFactor::One: return MTLBlendFactorOne;
        case GpuBlendFactor::SrcColor: return MTLBlendFactorSourceColor;
        case GpuBlendFactor::OneMinusSrcColor: return MTLBlendFactorOneMinusSourceColor;
        case GpuBlendFactor::SrcAlpha: return MTLBlendFactorSourceAlpha;
        case GpuBlendFactor::OneMinusSrcAlpha: return MTLBlendFactorOneMinusSourceAlpha;
        case GpuBlendFactor::DstAlpha: return MTLBlendFactorDestinationAlpha;
        case GpuBlendFactor::OneMinusDstAlpha: return MTLBlendFactorOneMinusDestinationAlpha;
        case GpuBlendFactor::DstColor: return MTLBlendFactorDestinationColor;
        case GpuBlendFactor::OneMinusDstColor: return MTLBlendFactorOneMinusDestinationColor;
        case GpuBlendFactor::SrcAlphaSaturate: return MTLBlendFactorSourceAlphaSaturated;
        case GpuBlendFactor::BlendColor: return MTLBlendFactorBlendColor;
        case GpuBlendFactor::OneMinusBlendColor: return MTLBlendFactorOneMinusBlendColor;
        case GpuBlendFactor::BlendAlpha: return MTLBlendFactorBlendAlpha;
        case GpuBlendFactor::OneMinusBlendAlpha: return MTLBlendFactorOneMinusBlendAlpha;
    }
    return MTLBlendFactorOne;
}

MTLBlendOperation ToMtlBlendOp(GpuBlendOp op) {
    switch (op) {
        case GpuBlendOp::Add: return MTLBlendOperationAdd;
        case GpuBlendOp::Subtract: return MTLBlendOperationSubtract;
        case GpuBlendOp::ReverseSubtract: return MTLBlendOperationReverseSubtract;
        case GpuBlendOp::Min: return MTLBlendOperationMin;
        case GpuBlendOp::Max: return MTLBlendOperationMax;
    }
    return MTLBlendOperationAdd;
}

// write_mask follows D3D order: bit0 = R, bit1 = G, bit2 = B, bit3 = A.
MTLColorWriteMask ToMtlWriteMask(uint8_t m) {
    MTLColorWriteMask r = MTLColorWriteMaskNone;
    if (m & 1u) r |= MTLColorWriteMaskRed;
    if (m & 2u) r |= MTLColorWriteMaskGreen;
    if (m & 4u) r |= MTLColorWriteMaskBlue;
    if (m & 8u) r |= MTLColorWriteMaskAlpha;
    return r;
}

MTLCompareFunction ToMtlCompare(GpuCompare c) {
    switch (c) {
        case GpuCompare::Never: return MTLCompareFunctionNever;
        case GpuCompare::Less: return MTLCompareFunctionLess;
        case GpuCompare::Equal: return MTLCompareFunctionEqual;
        case GpuCompare::LessEqual: return MTLCompareFunctionLessEqual;
        case GpuCompare::Greater: return MTLCompareFunctionGreater;
        case GpuCompare::NotEqual: return MTLCompareFunctionNotEqual;
        case GpuCompare::GreaterEqual: return MTLCompareFunctionGreaterEqual;
        case GpuCompare::Always: return MTLCompareFunctionAlways;
    }
    return MTLCompareFunctionAlways;
}

MTLStencilOperation ToMtlStencilOp(GpuStencilOp op) {
    switch (op) {
        case GpuStencilOp::Keep: return MTLStencilOperationKeep;
        case GpuStencilOp::Zero: return MTLStencilOperationZero;
        case GpuStencilOp::Replace: return MTLStencilOperationReplace;
        case GpuStencilOp::IncrClamp: return MTLStencilOperationIncrementClamp;
        case GpuStencilOp::DecrClamp: return MTLStencilOperationDecrementClamp;
        case GpuStencilOp::Invert: return MTLStencilOperationInvert;
        case GpuStencilOp::IncrWrap: return MTLStencilOperationIncrementWrap;
        case GpuStencilOp::DecrWrap: return MTLStencilOperationDecrementWrap;
    }
    return MTLStencilOperationKeep;
}

MTLSamplerAddressMode ToMtlAddress(GpuAddress a) {
    switch (a) {
        case GpuAddress::Repeat: return MTLSamplerAddressModeRepeat;
        case GpuAddress::MirrorRepeat: return MTLSamplerAddressModeMirrorRepeat;
        case GpuAddress::ClampToEdge: return MTLSamplerAddressModeClampToEdge;
        case GpuAddress::ClampToBorder: return MTLSamplerAddressModeClampToBorderColor;
        case GpuAddress::MirrorClampToEdge: return MTLSamplerAddressModeMirrorClampToEdge;
    }
    return MTLSamplerAddressModeRepeat;
}

// Metal only has three border colors. border_rgba is RGBA8 in memory order (R = byte 0,
// G = byte 1, B = byte 2, A = byte 3; see gpu_types.hpp); any other value falls to the
// nearest of the three by alpha and luminance. Open deviation: arbitrary border colors
// need a shader-side clamp.
MTLSamplerBorderColor ToMtlBorder(uint32_t rgba) {
    const uint32_t r = rgba & 0xFF, g = (rgba >> 8) & 0xFF, b = (rgba >> 16) & 0xFF, a = rgba >> 24;
    if (a < 0x80) return MTLSamplerBorderColorTransparentBlack;
    return (r + g + b) >= 3 * 0x80 ? MTLSamplerBorderColorOpaqueWhite : MTLSamplerBorderColorOpaqueBlack;
}

MTLStages ToMtlStages(uint8_t s) {
    MTLStages r = 0;
    if (s & kStageVertex) r |= MTLStageVertex;
    if (s & kStageFragment) r |= MTLStageFragment;
    if (s & kStageCompute) r |= MTLStageDispatch;
    if (s & kStageBlit) r |= MTLStageBlit;
    if (s & kStageObject) r |= MTLStageObject;
    if (s & kStageMesh) r |= MTLStageMesh;
    return r;
}

MTLPrimitiveType ToMtlPrimitive(GpuPrimitive p) {
    switch (p) {
        case GpuPrimitive::Points: return MTLPrimitiveTypePoint;
        case GpuPrimitive::Lines: return MTLPrimitiveTypeLine;
        case GpuPrimitive::LineStrip: return MTLPrimitiveTypeLineStrip;
        case GpuPrimitive::Triangles: return MTLPrimitiveTypeTriangle;
        case GpuPrimitive::TriangleStrip: return MTLPrimitiveTypeTriangleStrip;
    }
    return MTLPrimitiveTypeTriangle;
}

MTLPrimitiveTopologyClass ToMtlTopologyClass(GpuPrimitive p) {
    switch (p) {
        case GpuPrimitive::Points: return MTLPrimitiveTopologyClassPoint;
        case GpuPrimitive::Lines:
        case GpuPrimitive::LineStrip: return MTLPrimitiveTopologyClassLine;
        case GpuPrimitive::Triangles:
        case GpuPrimitive::TriangleStrip: return MTLPrimitiveTopologyClassTriangle;
    }
    return MTLPrimitiveTopologyClassTriangle;
}

// Object and mesh: the draws of emulated hull / domain / geometry shaders. Left out of a barrier, they read buffers
// that a copy recorded before the pass is still writing.
constexpr MTLStages kRenderWork = MTLStageVertex | MTLStageFragment | MTLStageObject | MTLStageMesh;
constexpr MTLStages kAllWork = kRenderWork | MTLStageDispatch | MTLStageBlit;
constexpr GpuTimeline kQueryPending = ~GpuTimeline(0);

} // namespace

// Opaque public types.
struct GpuDepthStencilState {
    GpuDepthStencilDesc desc;
    id<MTLDepthStencilState> state;
};

struct GpuShader {
    uint64_t hash = 0;
    id<MTLLibrary> library;
    NSString* entry;
};

struct GpuPipeline {
    GpuPipelineDesc desc;
    id<MTLRenderPipelineState> pso;
    MTLPrimitiveType primitive = MTLPrimitiveTypeTriangle;
    bool mesh = false;               // emulation pipeline: DrawEmulated only
    GpuEmulationPipelineDesc emu{};  // mesh: its desc (draw configuration)
};

struct GpuComputePipeline {
    uint64_t shader = 0;
    uint32_t threads[3] = {1, 1, 1};
    id<MTLComputePipelineState> pso;
};

// ================================================================================================
// Device state
// ================================================================================================

struct RingPool;

// MACKY_GPU_TRACE_SLOW=<ms>: what each list drew and dispatched, printed when it takes longer on the GPU or fails. 0: off.
uint64_t TraceSlowNs() {
    static const uint64_t ns = [] {
        const char* e = std::getenv("MACKY_GPU_TRACE_SLOW");
        return e ? static_cast<uint64_t>(std::atof(e) * 1e6) : 0;
    }();
    return ns;
}

// MACKY_GPU_PASS_TIMES=<file>: once <file> exists, the GPU time of every pass and dispatch of the next frames, summed by
// name and printed once. A pass costs from the end of the work before it to its own end: encoders wait for each other
// (OpenBarrier), so the times add up. "(start of a list)" holds the time the GPU had nothing to do.
class PassClock {
public:
    static PassClock& Get() {
        static PassClock c;
        return c;
    }
    // Slot for a stamp named `name`, or -1 when not recording.
    int Take(id<MTLDevice> device, std::string name) {
        if (path_.empty() || done_.load(std::memory_order_relaxed)) return -1;
        const std::lock_guard<std::mutex> lock(mu_);
        if (!heap_) {
            if (::access(path_.c_str(), F_OK) != 0) return -1;
            MTL4CounterHeapDescriptor* d = [MTL4CounterHeapDescriptor new];
            d.type = MTL4CounterHeapTypeTimestamp;
            d.count = kStamps;
            NSError* err = nil;
            heap_ = [device newCounterHeapWithDescriptor:d error:&err];
            if (!heap_) {
                std::fprintf(stderr, "[gpu] pass times: no counter heap (%s)\n", err.localizedDescription.UTF8String);
                done_ = true;
                return -1;
            }
            [heap_ invalidateCounterRange:NSMakeRange(0, kStamps)];
            names_.reserve(kStamps);
            hz_ = static_cast<double>([device queryTimestampFrequency]);
        }
        if (names_.size() == kStamps) return -1;
        names_.push_back(std::move(name));
        return static_cast<int>(names_.size()) - 1;
    }
    id<MTL4CounterHeap> Heap() const { return heap_; }
    // The commit of timeline `t` ended on the GPU.
    void Finished(GpuTimeline t) {
        if (path_.empty() || done_.load(std::memory_order_relaxed)) return;
        const std::lock_guard<std::mutex> lock(mu_);
        if (names_.size() < kStamps) return;
        if (!last_) last_ = t + 64;   // lists still being recorded may hold stamps
        if (t < last_ || done_.exchange(true)) return;
        NSData* data = [heap_ resolveCounterRange:NSMakeRange(0, kStamps)];
        if (!data) return;
        const auto* e = static_cast<const MTL4TimestampHeapEntry*>(data.bytes);
        std::vector<std::pair<uint64_t, uint32_t>> order;
        for (uint32_t i = 0; i < kStamps; ++i)
            if (e[i].timestamp) order.emplace_back(e[i].timestamp, i);
        std::sort(order.begin(), order.end());
        std::map<std::string, std::pair<uint32_t, uint64_t>> sum;
        for (size_t i = 1; i < order.size(); ++i) {
            auto& s = sum[names_[order[i].second]];
            ++s.first;
            s.second += order[i].first - order[i - 1].first;
        }
        std::vector<std::pair<uint64_t, std::string>> by;
        for (const auto& [name, s] : sum) by.emplace_back(s.second, name);
        std::sort(by.rbegin(), by.rend());
        const double all = order.empty() ? 0.0 : double(order.back().first - order.front().first);
        std::fprintf(stderr, "[gpu] pass times: %zu stamps in %.1f ms\n", order.size(), all / hz_ * 1e3);
        for (const auto& [ticks, name] : by)
            std::fprintf(stderr, "[gpu] pass time %5.1f %% %8.3f ms each, %5u times: %s\n", 100.0 * double(ticks) / std::max(all, 1.0),
                         double(ticks) / hz_ * 1e3 / sum[name].first, sum[name].first, name.c_str());
    }

private:
    PassClock() {
        if (const char* e = std::getenv("MACKY_GPU_PASS_TIMES")) path_ = e;
    }
    static constexpr uint32_t kStamps = 4096;
    std::string path_;
    std::mutex mu_;
    std::atomic<bool> done_{false};
    id<MTL4CounterHeap> heap_;
    std::vector<std::string> names_;
    double hz_ = 1.0;
    GpuTimeline last_ = 0;
};

struct GpuDevice::Impl {
    // Several threads may record at once, each on its own list, while another creates views (D3D12). What lists share is
    // behind these two; everything else of the device still has one caller at a time. Leaves: nothing is called out from inside.
    mutable std::recursive_mutex shared_mu;   // residency, address ranges, ring pool, scratch and tessellator buffers
    std::mutex views_mu;                      // TextureImpl::views, BufferImpl::tb_views
    using Shared = std::lock_guard<std::recursive_mutex>;
    id<MTLDevice> device;
    id<MTL4CommandQueue> queue;
    // Allocator pool (see AcquireAllocator). Pointers stay valid: open slots are never collected.
    std::vector<std::unique_ptr<AllocatorSlot>> allocator_pool;
    uint64_t allocator_tick = 0;
    bool allocator_cap_warned = false;
    // Up to kAllocatorSoftCap a list that finds no completed allocator gets a new one; past it, it
    // appends to a closed in-flight one (no reset) and only an all-open pool grows further.
    static constexpr size_t kAllocatorSoftCap = 16;
    static constexpr size_t kAllocatorKeep = kFramesInFlight + 1;   // never collected below this
    static constexpr uint64_t kAllocatorIdleTicks = 256;            // lists begun since its last use
    GpuTimeline slot_fence[kFramesInFlight] = {};   // frame throttling only
    uint32_t slot = 0;
    bool frame_started = false;

    id<MTLSharedEvent> event;
    std::atomic<GpuTimeline> submitted{0};    // read by recording threads (Completed)
    // Lists submitted with `hold`: they go to Metal in one commit, which costs the CPU as much as that of a single list.
    std::vector<id<MTL4CommandBuffer>> held;
    std::string held_work;
    GpuTimeline committed = 0;
    static constexpr size_t kMostHeld = 16;
    void CommitHeld() {
        const GpuTimeline t = submitted;
        if (held.empty()) {
            // Only lists without work since the last commit: they end when the work before them does.
            if (t > committed && !lose_for_test) {
                [queue signalEvent:event value:t];
                committed = t;
            }
            return;
        }
        CommitResidency();
        [queue commit:held.data() count:held.size() options:CommitOptions(t, std::move(held_work))];
        [queue signalEvent:event value:t];
        held.clear();
        held_work.clear();
        committed = t;
    }

    id<MTLResidencySet> residency;
    bool residency_dirty = false;
    uint64_t resident_bytes = 0;              // allocatedSize of everything in `residency`
    bool working_set_warned = false;

    struct FeedbackCounters {
        std::atomic<uint64_t> completed{0}, errors{0}, ns_last{0}, ns_total{0};
        std::atomic<GpuTimeline> last_failed{0};
    };
    // Shared with the handler block: feedback may arrive after the device is gone.
    std::shared_ptr<FeedbackCounters> fb = std::make_shared<FeedbackCounters>();

    std::map<uint64_t, BufferRange> ranges;   // gpu base address -> buffer (resolves ring/buffer addresses)

    std::unique_ptr<RingPool> ring_pool;   // blocks shared by the per-list GpuRingBuffer views
    std::unique_ptr<GpuCompiler> compiler;
    std::vector<std::unique_ptr<GpuCommandList>> lists;   // all lists ever created
    std::vector<GpuCommandList*> free_lists;

    std::vector<std::unique_ptr<BufferImpl>> buffers;
    std::vector<std::unique_ptr<TextureImpl>> textures;
    std::vector<std::unique_ptr<HeapImpl>> heaps;
    std::deque<Deferred> deferred;
    // Intermediate of texture copies between pixel formats, reused by every list (encoders are ordered by queue
    // barriers). One it outgrows stays alive until the device goes: a list still open may use it.
    NSMutableArray<id<MTLBuffer>>* copy_scratch = nil;
    id<MTLBuffer> CopyScratch(size_t bytes) {
        const Shared lock(shared_mu);
        if (copy_scratch.lastObject && copy_scratch.lastObject.length >= bytes) return copy_scratch.lastObject;
        size_t size = 1u << 20;
        while (size < bytes) size *= 2;
        id<MTLBuffer> b = [device newBufferWithLength:size
                                              options:MTLResourceStorageModePrivate |
                                                      MTLResourceHazardTrackingModeUntracked];
        if (!b) return nil;
        b.label = @"macky.gpu.copy_scratch";
        AddResident(b);
        if (!copy_scratch) copy_scratch = [NSMutableArray array];
        [copy_scratch addObject:b];
        return b;
    }
    id<MTLBuffer> tess_tables = nil;
    id<MTLBuffer> TessTables() {
        const Shared lock(shared_mu);
        if (tess_tables || !TessellatorTablesSize()) return tess_tables;
        tess_tables = [device newBufferWithLength:TessellatorTablesSize()
                                          options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
        if (!tess_tables) return nil;
        tess_tables.label = @"macky.gpu.tessellator_tables";
        LoadTessellatorTables(tess_tables.contents);
        AddResident(tess_tables);
        return tess_tables;
    }
    std::deque<PendingReadback> readbacks;

    std::unordered_map<uint64_t, std::vector<std::unique_ptr<SamplerImpl>>> samplers;
    std::unordered_map<uint64_t, std::vector<std::unique_ptr<GpuDepthStencilState>>> depth_states;

    id<MTLBuffer> visibility;                 // kMaxOcclusionQueries uint64 counters (Shared)
    std::vector<GpuTimeline> query_done;      // timeline that ends each query; kQueryPending = not yet

    // After too many GPU hangs macOS revokes the process's access (MTL4CommandQueueErrorAccessRevoked): from then on every
    // submission fails and no signal of the queue lands, so a wait for one never ends. A single failed submission still
    // signals right after, hence the time.
    static constexpr uint64_t kLostNs = 2000000000;
    mutable std::atomic<bool> lost{false};
    mutable std::atomic<uint64_t> stuck_since{0};
    mutable std::atomic<GpuTimeline> stuck_at{0};
    bool lose_for_test = false;               // SimulateLossForTest: submissions fail without reaching the GPU

    // The timeline the GPU is past. Everything submitted, once the device is lost: nothing runs any more.
    GpuTimeline Completed() const {
        if (lost.load(std::memory_order_relaxed)) return submitted;
        const GpuTimeline done = event.signaledValue;
        if (fb->last_failed.load(std::memory_order_relaxed) <= done) return done;
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (stuck_since.load(std::memory_order_relaxed) == 0 || stuck_at.load(std::memory_order_relaxed) != done) {
            stuck_at.store(done, std::memory_order_relaxed);
            stuck_since.store(now, std::memory_order_relaxed);
            return done;
        }
        if (now - stuck_since.load(std::memory_order_relaxed) < kLostNs) return done;
        if (!lost.exchange(true))
            std::fprintf(stderr, "[gpu] device lost: macOS stopped this process's GPU work after repeated GPU hangs "
                                 "(completed %llu of %llu, %llu failed)\n",
                         static_cast<unsigned long long>(done), static_cast<unsigned long long>(submitted),
                         static_cast<unsigned long long>(fb->errors.load(std::memory_order_relaxed)));
        return submitted;
    }

    // Blocks until the GPU is past `t`, or the device is lost.
    void WaitFor(GpuTimeline t, const char* who) const {
        for (int i = 1; Completed() < t; ++i) {
            if ([event waitUntilSignaledValue:t timeoutMS:500]) return;
            if (i % 10 == 0)
                std::fprintf(stderr, "[gpu] %s: still waiting for timeline %llu (completed %llu)\n", who,
                             static_cast<unsigned long long>(t), static_cast<unsigned long long>(Completed()));
        }
    }

    // GPU feedback of one commit (VIvid gfx.rs L2224-2275 logs and counts failed command buffers; without a handler a GPU
    // fault on this path is invisible). A set of options reports once: each commit needs its own. The handler runs on a
    // Metal thread.
    MTL4CommitOptions* CommitOptions(GpuTimeline t, std::string work) {
        MTL4CommitOptions* o = [MTL4CommitOptions new];
        std::shared_ptr<FeedbackCounters> counters = fb;
        [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) {
            const double s = f.GPUEndTime - f.GPUStartTime;
            const uint64_t ns = s > 0 ? static_cast<uint64_t>(s * 1e9) : 0;
            counters->ns_last.store(ns, std::memory_order_relaxed);
            counters->ns_total.fetch_add(ns, std::memory_order_relaxed);
            counters->completed.fetch_add(1, std::memory_order_relaxed);
            PassClock::Get().Finished(t);
            if (f.error) {
                counters->last_failed.store(t, std::memory_order_relaxed);
                const uint64_t n = counters->errors.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 16 || (n & (n - 1)) == 0)
                    std::fprintf(stderr, "[gpu] command buffer %llu failed on the GPU after %.1f ms (%llu so far): %s (%s %ld)\n",
                                 static_cast<unsigned long long>(t), s * 1e3, static_cast<unsigned long long>(n),
                                 f.error.localizedDescription.UTF8String, f.error.domain.UTF8String, static_cast<long>(f.error.code));
            }
            if (TraceSlowNs() && (f.error || ns > TraceSlowNs()))
                std::fprintf(stderr, "[gpu] slow list %llu: %.1f ms, from %.4f to %.4f%s%s\n", static_cast<unsigned long long>(t), s * 1e3,
                             f.GPUStartTime, f.GPUEndTime, f.error ? ", failed" : "", work.c_str());
        }];
        return o;
    }

    void AddResident(id<MTLAllocation> a) {
        const Shared lock(shared_mu);
        [residency addAllocation:a];
        residency_dirty = true;
        resident_bytes += a.allocatedSize;
        if (!working_set_warned && resident_bytes > device.recommendedMaxWorkingSetSize) {
            working_set_warned = true;
            std::fprintf(stderr,
                         "[gpu] resident memory %.1f MiB passed recommendedMaxWorkingSetSize %.1f MiB "
                         "(one residency set for everything: consider per-command-buffer sets)\n",
                         resident_bytes / 1048576.0, device.recommendedMaxWorkingSetSize / 1048576.0);
        }
    }
    void RemoveResident(id<MTLAllocation> a) {
        const Shared lock(shared_mu);
        [residency removeAllocation:a];
        residency_dirty = true;
        const uint64_t n = a.allocatedSize;
        resident_bytes = resident_bytes > n ? resident_bytes - n : 0;
    }
    void AddRange(id<MTLBuffer> b) {
        const Shared lock(shared_mu);
        BufferRange r;
        r.buf = b;
        r.size = b.length;
        ranges[b.gpuAddress] = r;
    }
    void RemoveRange(id<MTLBuffer> b) {
        const Shared lock(shared_mu);
        ranges.erase(b.gpuAddress);
    }
    void CommitResidency() {
        const Shared lock(shared_mu);
        if (!residency_dirty) return;
        [residency commit];   // only removals of GPU-retired allocations or additions
        residency_dirty = false;
    }

    // Resolves a GPU address to (buffer, offset). nil if it does not belong to us.
    id<MTLBuffer> Resolve(uint64_t addr, size_t* offset) const {
        const Shared lock(shared_mu);
        auto it = ranges.upper_bound(addr);
        if (it == ranges.begin()) return nil;
        --it;
        if (addr - it->first >= it->second.size) return nil;
        *offset = static_cast<size_t>(addr - it->first);
        return it->second.buf;
    }

    void ReleaseBuffer(BufferImpl* b);
    void ReleaseTexture(TextureImpl* t);
    void ReleaseHeap(HeapImpl* h);
    void ProcessCompleted();
    void BeginFrame();
    AllocatorSlot* AcquireAllocator();
    void CollectIdleAllocator();
};

// ================================================================================================
// GpuRingBuffer
// ================================================================================================

// Blocks of every list's ring view. A block belongs to one view while it is `current` or `used`
// there, then to `retired` (timeline of that list's Submit), then to `free`.
struct RingPool {
    GpuDevice::Impl* dev = nullptr;
    std::vector<std::unique_ptr<RingBlock>> all;
    std::deque<RingBlock*> retired;    // waiting for the GPU (monotonic retire_at: Submit order)
    std::vector<RingBlock*> free;

    RingBlock* NewBlock(size_t size) {
        const GpuDevice::Impl::Shared lock(dev->shared_mu);
        auto blk = std::make_unique<RingBlock>();
        blk->buf = [dev->device newBufferWithLength:size
                                            options:MTLResourceStorageModeShared |
                                                    MTLResourceCPUCacheModeWriteCombined |
                                                    MTLResourceHazardTrackingModeUntracked];
        assert(blk->buf && "ring block allocation failed");
        blk->buf.label = @"macky.gpu.ring";
        blk->gpu = blk->buf.gpuAddress;
        blk->cpu = static_cast<uint8_t*>(blk->buf.contents);
        blk->size = size;
        dev->AddResident(blk->buf);
        dev->AddRange(blk->buf);
        all.push_back(std::move(blk));
        return all.back().get();
    }

    void Recycle() {
        const GpuDevice::Impl::Shared lock(dev->shared_mu);
        const GpuTimeline done = dev->Completed();
        while (!retired.empty() && retired.front()->retire_at <= done) {
            RingBlock* b = retired.front();
            retired.pop_front();
            if (b->size == GpuRingBuffer::kBlockSize) {
                b->offset = 0;
                free.push_back(b);
                continue;
            }
            // Dedicated oversized block: release.
            dev->RemoveResident(b->buf);
            dev->RemoveRange(b->buf);
            all.erase(std::remove_if(all.begin(), all.end(),
                                     [b](const std::unique_ptr<RingBlock>& p) { return p.get() == b; }),
                      all.end());
        }
    }

    RingBlock* TakeBlock() {
        const GpuDevice::Impl::Shared lock(dev->shared_mu);
        Recycle();
        if (!free.empty()) {
            RingBlock* b = free.back();
            free.pop_back();
            return b;
        }
        return NewBlock(GpuRingBuffer::kBlockSize);
    }
};

// The ring view of one command list: its current block and the blocks it touched since its last
// Submit. Another list's Submit does not retire them (with one shared `used` list it did, and a
// list kept open across that Submit had its constants overwritten once the GPU passed it).
struct GpuRingBuffer::Impl {
    RingPool* pool = nullptr;
    RingBlock* current = nullptr;
    std::vector<RingBlock*> used;      // touched since the last Retire

    GpuAllocation Allocate(size_t bytes, size_t align) {
        if (align == 0) align = 1;
        if (bytes == 0) bytes = 1;
        if (current) {
            const size_t off = AlignUp(current->offset, align);
            if (off + bytes <= current->size) {
                current->offset = off + bytes;
                return {current->cpu + off, current->gpu + off};
            }
        }
        if (bytes > kBlockSize) {
            pool->Recycle();
            RingBlock* b = pool->NewBlock(AlignUp(bytes, 4096));
            b->offset = b->size;
            used.push_back(b);
            return {b->cpu, b->gpu};
        }
        current = pool->TakeBlock();
        used.push_back(current);
        current->offset = bytes;
        return {current->cpu, current->gpu};   // block base is page aligned (>= 256)
    }

    void Retire(GpuTimeline t) {
        const GpuDevice::Impl::Shared lock(pool->dev->shared_mu);
        for (RingBlock* b : used) {
            b->retire_at = t;
            pool->retired.push_back(b);
        }
        used.clear();
        current = nullptr;
    }
};

GpuRingBuffer::GpuRingBuffer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
GpuRingBuffer::~GpuRingBuffer() = default;
GpuAllocation GpuRingBuffer::Allocate(size_t bytes, size_t align) { return impl_->Allocate(bytes, align); }
void GpuRingBuffer::Retire(GpuTimeline t) { impl_->Retire(t); }
size_t GpuRingBuffer::BlockCount() const { return impl_->pool->all.size(); }
size_t GpuRingBuffer::FreeBlockCount() const {
    impl_->pool->Recycle();
    return impl_->pool->free.size();
}

// ================================================================================================
// GpuCompiler
// ================================================================================================

namespace {
void RecordPipelineRefusal(prep::CompileGuard* guard, const std::string& key, const char* what,
                           const std::string& metal_error);
std::string RememberedPipelineReason(const prep::NegativeEntry& e, const char* what);
} // namespace

struct GpuCompiler::Impl {
    GpuDevice::Impl* dev = nullptr;
    id<MTL4Compiler> compiler;
    id<MTL4PipelineDataSetSerializer> serializer;   // captures every pipeline binary
    MTL4CompilerTaskOptions* task_options;          // lookupArchives = OpenArchive'd files (no index)
    NSMutableArray<id<MTL4Archive>>* archives;
    MTLCompileOptions* options;

    // Everything below is guarded by `mu`; Metal compiles run outside it.
    mutable std::mutex mu;
    std::unordered_map<uint64_t, std::unique_ptr<GpuShader>> shaders;
    std::unordered_map<uint64_t, std::vector<std::unique_ptr<GpuPipeline>>> pipelines;
    std::unordered_map<uint64_t, std::vector<std::unique_ptr<GpuPipeline>>> emu_pipelines;
    std::unordered_map<uint64_t, std::vector<std::unique_ptr<GpuComputePipeline>>> compute_pipelines;
    size_t pipeline_count = 0;
    size_t archive_hits = 0;

    // ---- indexed archive store ----
    struct Segment {
        std::string path;                 // .mtl4archive (index: path + ".keys")
        std::vector<uint64_t> ids;
        id<MTL4Archive> ar = nil;         // opened on first lookup
        bool open_failed = false;
    };
    std::string store_dir;
    std::string store_stamp;
    std::vector<Segment> segments;
    std::unordered_map<uint64_t, size_t> segment_of;   // identity -> segments index
    std::vector<uint64_t> unsaved;                     // compiled this session, in no segment
    uint32_t seq = 0;

    // ---- compile guard (macky::prep): crash memory + 60 s cap, SetCompileGuard ----
    std::shared_ptr<prep::CompileGuard> guard;
    // Guarded compiles still running in Metal (a compile past the cap keeps running after
    // GetPipeline gave up on it): no archive is serialized while any runs.
    std::shared_ptr<std::atomic<int>> inflight = std::make_shared<std::atomic<int>>(0);

    // A render pipeline (classic or mesh) not in the cache: the indexed archive segment that names
    // `identity`, the OpenArchive'd files, then the compile, guarded under `key_text` when a guard
    // is set. nil on failure with *why set (why may be null). Called without `mu` held.
    id<MTLRenderPipelineState> BuildRender(MTL4PipelineDescriptor* pd, uint64_t identity, const std::string& key_text,
                                           const char* stages, std::string* why, bool* from_archive) {
        // Fast path: the one segment whose index names this pipeline (never a loop over every
        // archive: Metal pays per archive asked). A miss falls through to the compiler.
        id<MTL4Archive> segment = nil;
        NSArray<id<MTL4Archive>>* explicit_archives = nil;
        std::shared_ptr<prep::CompileGuard> guard;
        {
            std::lock_guard<std::mutex> lock(mu);
            guard = this->guard;
            segment = SegmentFor(identity);
            if (!segment && archives.count) explicit_archives = [archives copy];
        }
        // A verdict of an earlier run on this macOS build (the compile crashed the process, ran
        // past the cap, or was refused): not compiled again, not even looked up.
        const std::string guard_key = guard ? key_text : std::string();
        if (guard && guard->Negative()) {
            if (const std::optional<prep::NegativeEntry> e = guard->Negative()->Find(guard_key)) {
                if (why) *why = RememberedPipelineReason(*e, "gpu pipeline build failed");
                return nil;
            }
        }
        id<MTLRenderPipelineState> pso = nil;
        *from_archive = false;
        if (segment) {
            pso = [segment newRenderPipelineStateWithDescriptor:pd error:nil];
            *from_archive = pso != nil;
        }
        // Un-indexed files the caller named with OpenArchive (whole-archive API, e.g. an AOT
        // archive): asked directly, as the caller chose them. The indexed store never loops.
        for (id<MTL4Archive> archive in explicit_archives) {
            if (pso) break;
            pso = [archive newRenderPipelineStateWithDescriptor:pd error:nil];
            *from_archive = pso != nil;
        }
        NSError* err = nil;
        std::string guard_error;
        if (!pso && guard) {
            // Guarded compile (macky::prep): a marker on disk while Metal compiles (a crash leaves
            // it, and the next start skips this key on this macOS build), and the wait stops at the
            // cap. The synchronous call runs on its own thread so a hung compile only costs that
            // thread; a late result is dropped. (The async MTL4Compiler call crashed inside Metal's
            // request hashing in testing (macOS 26, build 26C5056a), so it is not used.)
            struct Box {
                std::mutex mu;
                id<MTLRenderPipelineState> pso = nil;
            };
            auto box = std::make_shared<Box>();
            std::shared_ptr<std::atomic<int>> inflight = this->inflight;
            const prep::CompileGuard::Outcome outcome = guard->Run(
                guard_key, stages,
                [&](prep::CompileGuard::Done done) {
                    inflight->fetch_add(1);
                    id<MTL4Compiler> c = compiler;
                    MTL4CompilerTaskOptions* options = task_options;
                    MTL4PipelineDescriptor* desc_copy = pd;
                    std::thread([c, options, desc_copy, box, inflight, done] {
                        @autoreleasepool {
                            NSError* error = nil;
                            id<MTLRenderPipelineState> state = [c newRenderPipelineStateWithDescriptor:desc_copy
                                                                                          compilerTaskOptions:options
                                                                                                        error:&error];
                            {
                                std::lock_guard<std::mutex> lock(box->mu);
                                box->pso = state;
                            }
                            inflight->fetch_sub(1);   // before done(): a flush may follow it
                            done(state != nil, error ? error.localizedDescription.UTF8String : "unknown");
                        }
                    }).detach();
                },
                &guard_error);
            if (outcome == prep::CompileGuard::Outcome::Ok) {
                std::lock_guard<std::mutex> lock(box->mu);
                pso = box->pso;
            } else if (outcome == prep::CompileGuard::Outcome::Timeout) {
                std::fprintf(stderr, "[gpu] GetPipeline %s: compile past %.0f s, skipped on this macOS build\n",
                             guard_key.c_str(), prep::CompileGuard::kCapSeconds);
                if (why) *why = "compile timed out";
                return nil;
            } else if (outcome == prep::CompileGuard::Outcome::Skipped) {
                if (why) *why = "skipped by the compile guard";   // a verdict landed meanwhile
                return nil;
            }
        } else if (!pso) {
            pso = [compiler newRenderPipelineStateWithDescriptor:pd
                                                    compilerTaskOptions:task_options
                                                                  error:&err];
        }
        if (!pso) {
            const std::string metal_error = !guard_error.empty() ? guard_error
                                            : err               ? std::string(err.localizedDescription.UTF8String)
                                                                : std::string("unknown");
            std::fprintf(stderr, "[gpu] GetPipeline failed: %s\n", metal_error.c_str());
            RecordPipelineRefusal(guard.get(), guard_key, "gpu pipeline build failed", metal_error);
            if (why) *why = "gpu pipeline build failed";
            return nil;
        }
        return pso;
    }

    MTL4FunctionDescriptor* FunctionDesc(GpuShader* s, uint32_t specialization) {
        MTL4LibraryFunctionDescriptor* fd = [MTL4LibraryFunctionDescriptor new];
        fd.name = s->entry;
        fd.library = s->library;
        if (specialization == 0) return fd;
        MTLFunctionConstantValues* cv = [MTLFunctionConstantValues new];
        [cv setConstantValue:&specialization type:MTLDataTypeUInt atIndex:0];
        MTL4SpecializedFunctionDescriptor* sd = [MTL4SpecializedFunctionDescriptor new];
        sd.functionDescriptor = fd;
        sd.constantValues = cv;
        return sd;
    }

    GpuShader* Keep(uint64_t hash, id<MTLLibrary> lib, NSString* entry) {
        std::lock_guard<std::mutex> lock(mu);
        auto it = shaders.find(hash);
        if (it != shaders.end()) return it->second.get();   // another thread won the race
        auto sh = std::make_unique<GpuShader>();
        sh->hash = hash;
        sh->library = lib;
        sh->entry = entry;
        GpuShader* out = sh.get();
        shaders.emplace(hash, std::move(sh));
        return out;
    }

    // The segment holding `id`, opened (nil: none, or Metal rejected it). mu held.
    id<MTL4Archive> SegmentFor(uint64_t id) {
        auto it = segment_of.find(id);
        if (it == segment_of.end()) return nil;
        Segment& sg = segments[it->second];
        if (sg.ar || sg.open_failed) return sg.ar;
        NSError* err = nil;
        sg.ar = [dev->device newArchiveWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:sg.path.c_str()]]
                                         error:&err];
        if (!sg.ar) {
            sg.open_failed = true;
            std::fprintf(stderr, "[gpu] archive segment %s rejected by Metal (%s): removed\n", sg.path.c_str(),
                         err ? err.localizedDescription.UTF8String : "unknown");
            std::error_code ec;
            std::filesystem::remove(sg.path, ec);
            std::filesystem::remove(sg.path + ".keys", ec);
            for (uint64_t x : sg.ids) {
                auto j = segment_of.find(x);
                if (j != segment_of.end() && j->second == it->second) segment_of.erase(j);
            }
        }
        return sg.ar;
    }

    std::string FullStamp() const {
        NSString* os = [NSProcessInfo processInfo].operatingSystemVersionString;
        return std::string("# macky-gpu-archive 1 ") + os.UTF8String + " | " + dev->device.name.UTF8String + " | " +
               store_stamp;
    }
};

namespace {

// Mach-O fat header check (what Metal writes): a file that is not one can crash Metal when opened
// (metal_backend.mm ArchiveFileOk documents the same check for the D3D9 store).
bool ArchiveFileLooksValid(const std::string& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    const uint64_t size = static_cast<uint64_t>(f.tellg());
    unsigned char hdr[8];
    f.seekg(0);
    if (size < 28 || !f.read(reinterpret_cast<char*>(hdr), 8)) return false;
    const uint32_t magic = (uint32_t(hdr[0]) << 24) | (uint32_t(hdr[1]) << 16) | (uint32_t(hdr[2]) << 8) | hdr[3];
    const uint32_t narch = (uint32_t(hdr[4]) << 24) | (uint32_t(hdr[5]) << 16) | (uint32_t(hdr[6]) << 8) | hdr[7];
    const bool wide = magic == 0xCAFEBABFu;
    if ((magic != 0xCBFEBABEu && magic != 0xCAFEBABEu && !wide) || narch == 0 || narch > 8) return false;
    const uint32_t entry = wide ? 32u : 20u;
    for (uint32_t i = 0; i < narch; ++i) {
        unsigned char a[32];
        if (!f.read(reinterpret_cast<char*>(a), entry)) return false;
        auto be = [&a](int o) {
            return (uint64_t(a[o]) << 24) | (uint64_t(a[o + 1]) << 16) | (uint64_t(a[o + 2]) << 8) | a[o + 3];
        };
        const uint64_t off = wide ? ((be(8) << 32) | be(12)) : be(8);
        const uint64_t len = wide ? ((be(16) << 32) | be(20)) : be(12);
        if (off + len > size || len == 0) return false;
    }
    return true;
}

bool WriteFileAtomic(const std::string& path, const std::string& bytes) {
    const std::string tmp = path + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    bool ok = ::write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size());
    ok = ok && ::fcntl(fd, F_FULLFSYNC) == 0;
    ::close(fd);
    if (!ok || std::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

// A pipeline Metal refused with an error is remembered for this macOS build under its guard key,
// with `what` (the stable text callers group drops by) and Metal's message, so the next start
// neither prepares nor compiles it again. A new converter identity (the negative file's header)
// or another macOS build retries it.
void RecordPipelineRefusal(prep::CompileGuard* guard, const std::string& key, const char* what,
                           const std::string& metal_error) {
    if (!guard || !guard->Negative() || key.empty()) return;
    guard->Negative()->Add(key, prep::NegativeKind::Failed, std::string(what) + ": " + metal_error, prep::OsBuild());
}

// What a caller sees for a remembered verdict: crash / timeout as prep::RememberedReason says, a
// refusal as the same stable text a fresh refusal gives, marked "(remembered)".
std::string RememberedPipelineReason(const prep::NegativeEntry& e, const char* what) {
    if (e.kind != prep::NegativeKind::Failed) return prep::RememberedReason(e);
    return std::string(what) + " (remembered)";
}

} // namespace

GpuCompiler::GpuCompiler(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
GpuCompiler::~GpuCompiler() = default;

GpuShader* GpuCompiler::CompileMsl(const std::string& msl, const char* entry, uint64_t hash) {
    @autoreleasepool {
        {
            std::lock_guard<std::mutex> lock(impl_->mu);
            auto it = impl_->shaders.find(hash);
            if (it != impl_->shaders.end()) return it->second.get();
        }

        MTL4LibraryDescriptor* ld = [MTL4LibraryDescriptor new];
        ld.source = [[NSString alloc] initWithBytes:msl.data() length:msl.size() encoding:NSUTF8StringEncoding];
        ld.options = impl_->options;
        ld.name = [NSString stringWithFormat:@"macky.shader.%016llx", static_cast<unsigned long long>(hash)];
        NSError* err = nil;
        id<MTLLibrary> lib = [impl_->compiler newLibraryWithDescriptor:ld error:&err];
        if (!lib) {
            std::fprintf(stderr, "[gpu] CompileMsl %016llx failed: %s\n", static_cast<unsigned long long>(hash),
                         err ? err.localizedDescription.UTF8String : "unknown");
            return nullptr;
        }
        NSString* name = [NSString stringWithUTF8String:entry];
        if (![lib.functionNames containsObject:name]) {
            std::fprintf(stderr, "[gpu] CompileMsl %016llx: entry '%s' not found\n",
                         static_cast<unsigned long long>(hash), entry);
            return nullptr;
        }
        return impl_->Keep(hash, lib, name);
    }
}

GpuShader* GpuCompiler::LoadLibrary(const void* metallib, size_t size, const char* entry, uint64_t hash) {
    @autoreleasepool {
        {
            std::lock_guard<std::mutex> lock(impl_->mu);
            auto it = impl_->shaders.find(hash);
            if (it != impl_->shaders.end()) return it->second.get();
        }
        if (!metallib || !size || !entry) return nullptr;
        dispatch_data_t data = dispatch_data_create(metallib, size, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        NSError* err = nil;
        id<MTLLibrary> lib = [impl_->dev->device newLibraryWithData:data error:&err];
        if (!lib) {
            std::fprintf(stderr, "[gpu] LoadLibrary %016llx failed: %s\n", static_cast<unsigned long long>(hash),
                         err ? err.localizedDescription.UTF8String : "unknown");
            return nullptr;
        }
        NSString* name = [NSString stringWithUTF8String:entry];
        if (![lib.functionNames containsObject:name]) {
            std::fprintf(stderr, "[gpu] LoadLibrary %016llx: entry '%s' not found\n",
                         static_cast<unsigned long long>(hash), entry);
            return nullptr;
        }
        return impl_->Keep(hash, lib, name);
    }
}

bool GpuCompiler::HasShader(uint64_t hash) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->shaders.count(hash) != 0;
}

uint64_t GpuCompiler::PipelineIdentity(const GpuPipelineDesc& desc) {
    return HashBytesFnv1a(&desc, sizeof(desc)) | 1u;
}

void GpuCompiler::SetCompileGuard(std::shared_ptr<prep::CompileGuard> guard) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->guard = std::move(guard);
}

std::string GpuCompiler::GuardKey(const GpuPipelineDesc& desc) {
    return "pso:" + prep::Hex64(PipelineIdentity(desc));
}

GpuPipeline* GpuCompiler::GetPipeline(const GpuPipelineDesc& desc, std::string* why) {
    @autoreleasepool {
        if (why) why->clear();
        const uint64_t key = HashBytesFnv1a(&desc, sizeof(desc));
        GpuShader* vs = nullptr;
        GpuShader* fs = nullptr;
        {
            std::lock_guard<std::mutex> lock(impl_->mu);
            auto& bucket = impl_->pipelines[key];
            for (auto& p : bucket) {
                if (p->desc == desc) return p.get();
            }
            auto v = impl_->shaders.find(desc.vertex_shader);
            if (v == impl_->shaders.end()) {
                std::fprintf(stderr, "[gpu] GetPipeline: vertex shader %016llx not compiled\n",
                             static_cast<unsigned long long>(desc.vertex_shader));
                return nullptr;
            }
            vs = v->second.get();
            if (desc.fragment_shader != 0) {
                auto f = impl_->shaders.find(desc.fragment_shader);
                if (f == impl_->shaders.end()) {
                    std::fprintf(stderr, "[gpu] GetPipeline: fragment shader %016llx not compiled\n",
                                 static_cast<unsigned long long>(desc.fragment_shader));
                    return nullptr;
                }
                fs = f->second.get();
            }
        }

        MTL4RenderPipelineDescriptor* pd = [MTL4RenderPipelineDescriptor new];
        pd.label = [NSString stringWithFormat:@"vs:%016llx fs:%016llx", desc.vertex_shader, desc.fragment_shader];
        pd.vertexFunctionDescriptor = impl_->FunctionDesc(vs, desc.specialization);
        // Without a fragment shader the primitives still rasterize: that is how a depth prepass or a shadow map
        // writes depth and stencil (rasterizationEnabled = NO would discard them before the depth test).
        if (fs) pd.fragmentFunctionDescriptor = impl_->FunctionDesc(fs, desc.specialization);

        const GpuVertexLayout& L = desc.layout;
        if (L.attr_count > 0) {
            MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
            for (uint32_t i = 0; i < L.attr_count && i < 16; ++i) {
                const GpuVertexAttr& a = L.attrs[i];
                assert(a.stream < kMaxVertexStreams);
                MTLVertexAttributeDescriptor* ad = vd.attributes[a.location];
                ad.format = ToMtlVertexFormat(a.format);
                ad.offset = a.offset;
                ad.bufferIndex = kVertexBufferBase + a.stream;
            }
            for (uint32_t s = 0; s < kMaxVertexStreams; ++s) {
                if (!(L.stream_mask & (1u << s))) continue;
                MTLVertexBufferLayoutDescriptor* bl = vd.layouts[kVertexBufferBase + s];
                bl.stride = MTLBufferLayoutStrideDynamic;   // stride comes from SetVertexBuffer
                bl.stepFunction = MTLVertexStepFunctionPerVertex;
                bl.stepRate = 1;
            }
            pd.vertexDescriptor = vd;
        }

        for (uint32_t i = 0; i < desc.color_count && i < 8; ++i) {
            const GpuColorAttachmentDesc& c = desc.color[i];
            MTL4RenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[i];
            ca.pixelFormat = ToMtlFormat(c.format);
            ca.blendingState = c.blend_enable ? MTL4BlendStateEnabled : MTL4BlendStateDisabled;
            ca.sourceRGBBlendFactor = ToMtlBlend(c.src_rgb);
            ca.destinationRGBBlendFactor = ToMtlBlend(c.dst_rgb);
            ca.rgbBlendOperation = ToMtlBlendOp(c.op_rgb);
            ca.sourceAlphaBlendFactor = ToMtlBlend(c.src_alpha);
            ca.destinationAlphaBlendFactor = ToMtlBlend(c.dst_alpha);
            ca.alphaBlendOperation = ToMtlBlendOp(c.op_alpha);
            ca.writeMask = ToMtlWriteMask(c.write_mask);
        }
        pd.rasterSampleCount = desc.sample_count ? desc.sample_count : 1;
        pd.inputPrimitiveTopology = ToMtlTopologyClass(desc.topology);
        // Metal 4 pipelines take depth/stencil formats from the render pass, so
        // desc.depth_stencil_format only participates in the cache key.

        const uint64_t identity = PipelineIdentity(desc);
        char stages[64];
        std::snprintf(stages, sizeof(stages), "vs:%016llx fs:%016llx",
                      static_cast<unsigned long long>(desc.vertex_shader),
                      static_cast<unsigned long long>(desc.fragment_shader));
        bool from_archive = false;
        id<MTLRenderPipelineState> pso = impl_->BuildRender(pd, identity, GuardKey(desc), stages, why, &from_archive);
        if (!pso) return nullptr;
        std::lock_guard<std::mutex> lock(impl_->mu);
        auto& bucket = impl_->pipelines[key];
        for (auto& p : bucket) {
            if (p->desc == desc) return p.get();   // another thread built it meanwhile
        }
        if (from_archive) {
            ++impl_->archive_hits;
        } else if (!impl_->store_dir.empty() && !impl_->segment_of.count(identity)) {
            impl_->unsaved.push_back(identity);
        }
        auto p = std::make_unique<GpuPipeline>();
        p->desc = desc;
        p->pso = pso;
        p->primitive = ToMtlPrimitive(desc.topology);
        GpuPipeline* out = p.get();
        bucket.push_back(std::move(p));
        ++impl_->pipeline_count;
        return out;
    }
}

uint64_t GpuCompiler::EmulationPipelineIdentity(const GpuEmulationPipelineDesc& desc) {
    // Tagged like compute identities, so a mesh pipeline never collides with a classic one.
    uint64_t h = HashBytesFnv1a("mackymsh", 8);
    const auto* b = reinterpret_cast<const uint8_t*>(&desc);
    for (size_t i = 0; i < sizeof(desc); ++i) {
        h ^= b[i];
        h *= 1099511628211ull;
    }
    return h | 1u;
}

GpuPipeline* GpuCompiler::GetEmulationPipeline(const GpuEmulationPipelineDesc& desc, std::string* why) {
    @autoreleasepool {
        if (why) why->clear();
        const uint64_t identity = EmulationPipelineIdentity(desc);
        GpuShader *vs = nullptr, *fs = nullptr, *stage_in = nullptr, *hs = nullptr, *ds = nullptr, *gs = nullptr;
        {
            std::lock_guard<std::mutex> lock(impl_->mu);
            for (auto& p : impl_->emu_pipelines[identity])
                if (p->emu == desc) return p.get();
            auto find = [&](uint64_t hash, GpuShader** out, const char* what) {
                if (!hash) return true;
                auto it = impl_->shaders.find(hash);
                if (it == impl_->shaders.end()) {
                    std::fprintf(stderr, "[gpu] GetEmulationPipeline: %s %016llx not loaded\n", what,
                                 static_cast<unsigned long long>(hash));
                    return false;
                }
                *out = it->second.get();
                return true;
            };
            if (!desc.base.vertex_shader || !desc.stage_in || (!desc.geometry && !desc.domain) ||
                (desc.hull != 0) != (desc.domain != 0)) {
                if (why) *why = "emulation pipeline: incomplete stage set";
                return nullptr;
            }
            if (!find(desc.base.vertex_shader, &vs, "vertex shader") || !find(desc.stage_in, &stage_in, "stage-in") ||
                !find(desc.base.fragment_shader, &fs, "fragment shader") || !find(desc.hull, &hs, "hull shader") ||
                !find(desc.domain, &ds, "domain shader") || !find(desc.geometry, &gs, "geometry shader")) {
                if (why) *why = "emulation pipeline: shader not loaded";
                return nullptr;
            }
        }
        auto fn = [](id<MTLLibrary> lib, NSString* name, MTLFunctionConstantValues* cv) -> MTL4FunctionDescriptor* {
            MTL4LibraryFunctionDescriptor* fd = [MTL4LibraryFunctionDescriptor new];
            fd.library = lib;
            fd.name = name;
            if (!cv) return fd;
            MTL4SpecializedFunctionDescriptor* sd = [MTL4SpecializedFunctionDescriptor new];
            sd.functionDescriptor = fd;
            sd.constantValues = cv;
            return sd;
        };
        // Function constants as IRRuntimeNewGeometryEmulationPipeline /
        // IRRuntimeNewGeometryTessellationEmulationPipeline set them.
        const bool tess = desc.hull != 0;
        BOOL tess_enabled = tess ? YES : NO, stream_out = NO;
        int32_t vs_size = static_cast<int32_t>(desc.vs_output_size);
        float max_tf = desc.max_tess_factor;
        MTLFunctionConstantValues* object_cv = [MTLFunctionConstantValues new];
        [object_cv setConstantValue:&tess_enabled type:MTLDataTypeBool withName:@"tessellationEnabled"];

        MTL4MeshRenderPipelineDescriptor* pd = [MTL4MeshRenderPipelineDescriptor new];
        pd.objectFunctionDescriptor = fn(vs->library, vs->entry, object_cv);
        MTL4StaticLinkingDescriptor* object_link = [MTL4StaticLinkingDescriptor new];
        MTL4StaticLinkingDescriptor* mesh_link = [MTL4StaticLinkingDescriptor new];
        MTL4FunctionDescriptor* stage_in_fn = fn(stage_in->library, @"irconverter_stage_in_shader", nil);
        if (tess) {
            MTLFunctionConstantValues* hull_cv = [MTLFunctionConstantValues new];
            [hull_cv setConstantValue:&vs_size type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
            [hull_cv setConstantValue:&max_tf type:MTLDataTypeFloat withName:@"max_tessellation_factor_fc"];
            // The stage-in and hull functions are linked to the object stage, the tessellator and
            // the domain function to the mesh stage.
            object_link.functionDescriptors = @[ stage_in_fn, fn(hs->library, @"irconverter_hull_shader", hull_cv) ];
            mesh_link.functionDescriptors = @[ fn(hs->library, @"irconverter_tessellator", hull_cv),
                                               fn(ds->library, @"irconverter_dxil_domain_shader", nil) ];
            pd.meshStaticLinkingDescriptor = mesh_link;
            if (gs) {
                MTLFunctionConstantValues* gs_cv = [MTLFunctionConstantValues new];
                [gs_cv setConstantValue:&tess_enabled type:MTLDataTypeBool withName:@"tessellationEnabled"];
                [gs_cv setConstantValue:&stream_out type:MTLDataTypeBool withName:@"streamOutEnabled"];
                [gs_cv setConstantValue:&vs_size type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
                pd.meshFunctionDescriptor = fn(gs->library, gs->entry, gs_cv);
            } else {
                NSString* passthrough = desc.tess_output_primitive == 1   ? @"irconverter_domain_shader_point_passthrough"
                                        : desc.tess_output_primitive == 2 ? @"irconverter_domain_shader_line_passthrough"
                                                                          : @"irconverter_domain_shader_triangle_passthrough";
                pd.meshFunctionDescriptor = fn(ds->library, passthrough, nil);
            }
        } else {
            MTLFunctionConstantValues* gs_cv = [MTLFunctionConstantValues new];
            [gs_cv setConstantValue:&tess_enabled type:MTLDataTypeBool withName:@"tessellationEnabled"];
            [gs_cv setConstantValue:&vs_size type:MTLDataTypeInt withName:@"vertex_shader_output_size_fc"];
            pd.meshFunctionDescriptor = fn(gs->library, gs->entry, gs_cv);
            object_link.functionDescriptors = @[ stage_in_fn ];
        }
        pd.objectStaticLinkingDescriptor = object_link;
        if (fs) pd.fragmentFunctionDescriptor = fn(fs->library, fs->entry, nil);   // none: depth / stencil only
        const GpuPipelineDesc& b = desc.base;
        for (uint32_t i = 0; i < b.color_count && i < 8; ++i) {
            const GpuColorAttachmentDesc& c = b.color[i];
            MTL4RenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[i];
            ca.pixelFormat = ToMtlFormat(c.format);
            ca.blendingState = c.blend_enable ? MTL4BlendStateEnabled : MTL4BlendStateDisabled;
            ca.sourceRGBBlendFactor = ToMtlBlend(c.src_rgb);
            ca.destinationRGBBlendFactor = ToMtlBlend(c.dst_rgb);
            ca.rgbBlendOperation = ToMtlBlendOp(c.op_rgb);
            ca.sourceAlphaBlendFactor = ToMtlBlend(c.src_alpha);
            ca.destinationAlphaBlendFactor = ToMtlBlend(c.dst_alpha);
            ca.alphaBlendOperation = ToMtlBlendOp(c.op_alpha);
            ca.writeMask = ToMtlWriteMask(c.write_mask);
        }
        pd.rasterSampleCount = b.sample_count ? b.sample_count : 1;

        char stages[128];
        std::snprintf(stages, sizeof(stages), "vs:%016llx hs:%016llx ds:%016llx gs:%016llx fs:%016llx",
                      static_cast<unsigned long long>(desc.base.vertex_shader),
                      static_cast<unsigned long long>(desc.hull), static_cast<unsigned long long>(desc.domain),
                      static_cast<unsigned long long>(desc.geometry),
                      static_cast<unsigned long long>(desc.base.fragment_shader));
        bool from_archive = false;
        id<MTLRenderPipelineState> pso =
            impl_->BuildRender(pd, identity, "mpso:" + prep::Hex64(identity), stages, why, &from_archive);
        if (!pso) return nullptr;
        std::lock_guard<std::mutex> lock(impl_->mu);
        auto& bucket = impl_->emu_pipelines[identity];
        for (auto& p : bucket)
            if (p->emu == desc) return p.get();   // another thread built it meanwhile
        if (from_archive) {
            ++impl_->archive_hits;
        } else if (!impl_->store_dir.empty() && !impl_->segment_of.count(identity)) {
            impl_->unsaved.push_back(identity);
        }
        auto p = std::make_unique<GpuPipeline>();
        p->desc = desc.base;
        p->pso = pso;
        p->mesh = true;
        p->emu = desc;
        GpuPipeline* out = p.get();
        bucket.push_back(std::move(p));
        ++impl_->pipeline_count;
        return out;
    }
}

uint64_t GpuCompiler::ComputePipelineIdentity(uint64_t shader, const uint32_t threads_per_group[3]) {
    struct {
        uint64_t tag;   // keeps compute identities apart from render ones in the same store
        uint64_t shader;
        uint32_t t[4];
    } k{0x6d61636b79637330ull /* "mackycs0" */, shader, {1, 1, 1, 0}};
    for (int i = 0; i < 3; ++i) k.t[i] = threads_per_group && threads_per_group[i] ? threads_per_group[i] : 1u;
    return HashBytesFnv1a(&k, sizeof(k)) | 1u;
}

std::string GpuCompiler::ComputeGuardKey(uint64_t shader, const uint32_t threads_per_group[3]) {
    return "cpso:" + prep::Hex64(ComputePipelineIdentity(shader, threads_per_group));
}

GpuComputePipeline* GpuCompiler::GetComputePipeline(uint64_t shader, const uint32_t threads_per_group[3],
                                                    std::string* why) {
    @autoreleasepool {
        if (why) why->clear();
        uint32_t t[3];
        for (int i = 0; i < 3; ++i) t[i] = threads_per_group && threads_per_group[i] ? threads_per_group[i] : 1u;
        const uint64_t key = HashBytesFnv1a(t, sizeof(t)) ^ (shader * 0x100000001b3ull);
        GpuShader* cs = nullptr;
        {
            std::lock_guard<std::mutex> lock(impl_->mu);
            for (auto& p : impl_->compute_pipelines[key])
                if (p->shader == shader && std::equal(t, t + 3, p->threads)) return p.get();
            auto s = impl_->shaders.find(shader);
            if (s == impl_->shaders.end()) {
                if (why) *why = "compute shader not loaded";
                return nullptr;
            }
            cs = s->second.get();
        }
        MTL4ComputePipelineDescriptor* pd = [MTL4ComputePipelineDescriptor new];
        pd.label = [NSString stringWithFormat:@"cs:%016llx", shader];
        pd.computeFunctionDescriptor = impl_->FunctionDesc(cs, 0);
        // The size is fixed by the shader ([numthreads]); telling Metal lets it check and optimize.
        pd.requiredThreadsPerThreadgroup = MTLSizeMake(t[0], t[1], t[2]);

        // Same path as GetPipeline: the indexed segment that names it, the verdicts of the compile
        // guard, then a guarded compile the serializer captures for the next segment.
        const uint64_t identity = ComputePipelineIdentity(shader, t);
        id<MTL4Archive> segment = nil;
        NSArray<id<MTL4Archive>>* explicit_archives = nil;
        std::shared_ptr<prep::CompileGuard> guard;
        {
            std::lock_guard<std::mutex> lock(impl_->mu);
            guard = impl_->guard;
            segment = impl_->SegmentFor(identity);
            if (!segment && impl_->archives.count) explicit_archives = [impl_->archives copy];
        }
        const std::string guard_key = guard ? ComputeGuardKey(shader, t) : std::string();
        if (guard && guard->Negative()) {
            if (const std::optional<prep::NegativeEntry> e = guard->Negative()->Find(guard_key)) {
                if (why) *why = RememberedPipelineReason(*e, "gpu compute pipeline build failed");
                return nullptr;
            }
        }
        id<MTLComputePipelineState> pso = nil;
        bool from_archive = false;
        if (segment) {
            pso = [segment newComputePipelineStateWithDescriptor:pd error:nil];
            from_archive = pso != nil;
        }
        for (id<MTL4Archive> archive in explicit_archives) {
            if (pso) break;
            pso = [archive newComputePipelineStateWithDescriptor:pd error:nil];
            from_archive = pso != nil;
        }
        NSError* err = nil;
        std::string guard_error;
        if (!pso && guard) {
            // As in GetPipeline: marker on disk, synchronous compile on its own thread, wait capped.
            struct Box {
                std::mutex mu;
                id<MTLComputePipelineState> pso = nil;
            };
            auto box = std::make_shared<Box>();
            std::shared_ptr<std::atomic<int>> inflight = impl_->inflight;
            char stages[48];
            std::snprintf(stages, sizeof(stages), "cs:%016llx", static_cast<unsigned long long>(shader));
            const prep::CompileGuard::Outcome outcome = guard->Run(
                guard_key, stages,
                [&](prep::CompileGuard::Done done) {
                    inflight->fetch_add(1);
                    id<MTL4Compiler> compiler = impl_->compiler;
                    MTL4CompilerTaskOptions* options = impl_->task_options;
                    MTL4ComputePipelineDescriptor* desc_copy = pd;
                    std::thread([compiler, options, desc_copy, box, inflight, done] {
                        @autoreleasepool {
                            NSError* error = nil;
                            id<MTLComputePipelineState> state = [compiler newComputePipelineStateWithDescriptor:desc_copy
                                                                                            compilerTaskOptions:options
                                                                                                          error:&error];
                            {
                                std::lock_guard<std::mutex> lock(box->mu);
                                box->pso = state;
                            }
                            inflight->fetch_sub(1);   // before done(): a flush may follow it
                            done(state != nil, error ? error.localizedDescription.UTF8String : "unknown");
                        }
                    }).detach();
                },
                &guard_error);
            if (outcome == prep::CompileGuard::Outcome::Ok) {
                std::lock_guard<std::mutex> lock(box->mu);
                pso = box->pso;
            } else if (outcome == prep::CompileGuard::Outcome::Timeout) {
                std::fprintf(stderr, "[gpu] GetComputePipeline %s: compile past %.0f s, skipped on this macOS build\n",
                             guard_key.c_str(), prep::CompileGuard::kCapSeconds);
                if (why) *why = "compile timed out";
                return nullptr;
            } else if (outcome == prep::CompileGuard::Outcome::Skipped) {
                if (why) *why = "skipped by the compile guard";
                return nullptr;
            }
        } else if (!pso) {
            pso = [impl_->compiler newComputePipelineStateWithDescriptor:pd
                                                     compilerTaskOptions:impl_->task_options
                                                                   error:&err];
        }
        if (!pso) {
            const std::string metal_error = !guard_error.empty() ? guard_error
                                            : err               ? std::string(err.localizedDescription.UTF8String)
                                                                : std::string("unknown");
            std::fprintf(stderr, "[gpu] GetComputePipeline %016llx failed: %s\n", static_cast<unsigned long long>(shader),
                         metal_error.c_str());
            RecordPipelineRefusal(guard.get(), guard_key, "gpu compute pipeline build failed", metal_error);
            if (why) *why = "gpu compute pipeline build failed";
            return nullptr;
        }
        if (uint64_t(t[0]) * t[1] * t[2] > pso.maxTotalThreadsPerThreadgroup) {
            std::fprintf(stderr, "[gpu] GetComputePipeline %016llx: %ux%ux%u threads > %lu per threadgroup\n",
                         static_cast<unsigned long long>(shader), t[0], t[1], t[2],
                         static_cast<unsigned long>(pso.maxTotalThreadsPerThreadgroup));
            RecordPipelineRefusal(guard.get(), guard_key, "gpu compute pipeline build failed",
                                  "threadgroup larger than the pipeline allows");
            if (why) *why = "threadgroup larger than the pipeline allows";
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(impl_->mu);
        auto& bucket = impl_->compute_pipelines[key];
        for (auto& p : bucket)
            if (p->shader == shader && std::equal(t, t + 3, p->threads)) return p.get();   // built meanwhile
        if (from_archive) {
            ++impl_->archive_hits;
        } else if (!impl_->store_dir.empty() && !impl_->segment_of.count(identity)) {
            impl_->unsaved.push_back(identity);
        }
        auto p = std::make_unique<GpuComputePipeline>();
        p->shader = shader;
        std::copy(t, t + 3, p->threads);
        p->pso = pso;
        bucket.push_back(std::move(p));
        return bucket.back().get();
    }
}

size_t GpuCompiler::PrecompiledCount() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->pipeline_count;
}

bool GpuCompiler::OpenArchive(const std::string& path) {
    @autoreleasepool {
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
        NSError* err = nil;
        id<MTL4Archive> archive = [impl_->dev->device newArchiveWithURL:url error:&err];
        if (!archive) {
            std::fprintf(stderr, "[gpu] OpenArchive %s failed: %s\n", path.c_str(),
                         err ? err.localizedDescription.UTF8String : "unknown");
            return false;
        }
        archive.label = url.lastPathComponent;
        std::lock_guard<std::mutex> lock(impl_->mu);
        [impl_->archives addObject:archive];
        impl_->task_options.lookupArchives = impl_->archives;
        return true;
    }
}

bool GpuCompiler::SerializeArchive(const std::string& path) {
    @autoreleasepool {
        if (!impl_->serializer || impl_->inflight->load() > 0) return false;   // not mid-compile
        const std::string tmp = path + ".tmp";
        ::unlink(tmp.c_str());
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:tmp.c_str()]];
        NSError* err = nil;
        if (![impl_->serializer serializeAsArchiveAndFlushToURL:url error:&err]) {
            std::fprintf(stderr, "[gpu] SerializeArchive %s failed: %s\n", path.c_str(),
                         err ? err.localizedDescription.UTF8String : "unknown");
            ::unlink(tmp.c_str());
            return false;
        }
        // Force the bytes to disk before the rename makes them visible under `path`.
        const int fd = ::open(tmp.c_str(), O_RDONLY);
        const bool synced = fd >= 0 && ::fcntl(fd, F_FULLFSYNC) == 0;
        if (fd >= 0) ::close(fd);
        if (!synced || std::rename(tmp.c_str(), path.c_str()) != 0) {
            std::fprintf(stderr, "[gpu] SerializeArchive %s: fsync/rename failed\n", path.c_str());
            ::unlink(tmp.c_str());
            return false;
        }
        return true;
    }
}

bool GpuCompiler::OpenArchiveStore(const std::string& dir, const std::string& stamp) {
    if (dir.empty()) return false;
    std::lock_guard<std::mutex> lock(impl_->mu);
    Impl& I = *impl_;
    I.store_dir = dir;
    I.store_stamp = stamp;
    I.segments.clear();
    I.segment_of.clear();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string full = I.FullStamp();
    std::vector<std::string> names;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) names.push_back(e.path().filename().string());
    std::sort(names.begin(), names.end());
    auto ends = [](const std::string& n, const char* suf) {
        const size_t l = std::strlen(suf);
        return n.size() >= l && n.compare(n.size() - l, l, suf) == 0;
    };
    size_t removed = 0;
    for (const std::string& n : names) {
        const std::string path = dir + "/" + n;
        if (ends(n, ".mtl4archive.keys")) {
            if (!std::filesystem::exists(path.substr(0, path.size() - 5))) {
                std::filesystem::remove(path, ec);
                ++removed;
            }
            continue;
        }
        if (!ends(n, ".mtl4archive")) {   // leftovers (.tmp) of an interrupted write
            if (ends(n, ".tmp")) {
                std::filesystem::remove(path, ec);
                ++removed;
            }
            continue;
        }
        Impl::Segment sg;
        sg.path = path;
        std::ifstream idx(path + ".keys");
        std::string line;
        bool ok = idx && std::getline(idx, line) && line == full;
        while (ok && std::getline(idx, line)) {
            if (line.empty()) continue;
            char* end = nullptr;
            const uint64_t id = std::strtoull(line.c_str(), &end, 16);
            if (end == line.c_str() || *end != '\0') ok = false;
            else sg.ids.push_back(id);
        }
        if (ok && (sg.ids.empty() || !ArchiveFileLooksValid(path))) ok = false;
        if (!ok) {   // another macOS build / GPU / translator, or damaged: the list rebuilds it
            std::filesystem::remove(path, ec);
            std::filesystem::remove(path + ".keys", ec);
            ++removed;
            continue;
        }
        I.seq = std::max(I.seq, static_cast<uint32_t>(std::strtoul(n.c_str(), nullptr, 10)) + 1u);
        const size_t at = I.segments.size();
        for (uint64_t id : sg.ids) I.segment_of[id] = at;   // the newest segment wins a duplicate
        I.segments.push_back(std::move(sg));
    }
    std::fprintf(stderr, "[gpu] archive store %s: %zu segments, %zu pipelines indexed, %zu stale files removed\n",
                 dir.c_str(), I.segments.size(), I.segment_of.size(), removed);
    return true;
}

bool GpuCompiler::FlushArchiveStore() {
    @autoreleasepool {
        std::lock_guard<std::mutex> lock(impl_->mu);
        Impl& I = *impl_;
        if (I.store_dir.empty() || I.unsaved.empty() || !I.serializer) return false;
        if (I.inflight->load() > 0) {   // Metal crashes when a serializer flushes mid-compile
            std::fprintf(stderr, "[gpu] archive segment deferred: %d compile(s) past the cap still running\n",
                         I.inflight->load());
            return false;
        }
        char name[48];
        std::snprintf(name, sizeof(name), "%05u-%zu.mtl4archive", I.seq++, I.unsaved.size());
        const std::string path = I.store_dir + "/" + name, tmp = path + ".tmp";
        ::unlink(tmp.c_str());
        NSError* err = nil;
        // Write-once segment: the serializer flushes what it captured since the last flush.
        if (![I.serializer serializeAsArchiveAndFlushToURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:tmp.c_str()]]
                                                     error:&err]) {
            std::fprintf(stderr, "[gpu] archive segment %s not written (%s); its pipelines stay in the list\n",
                         path.c_str(), err ? err.localizedDescription.UTF8String : "unknown");
            ::unlink(tmp.c_str());
            I.unsaved.clear();
            return false;
        }
        const int fd = ::open(tmp.c_str(), O_RDONLY);
        const bool synced = fd >= 0 && ::fcntl(fd, F_FULLFSYNC) == 0;
        if (fd >= 0) ::close(fd);
        if (!synced || std::rename(tmp.c_str(), path.c_str()) != 0) {
            ::unlink(tmp.c_str());
            I.unsaved.clear();
            return false;
        }
        std::string index = I.FullStamp() + "\n";
        char buf[24];
        for (uint64_t id : I.unsaved) {
            std::snprintf(buf, sizeof(buf), "%016llx\n", static_cast<unsigned long long>(id));
            index += buf;
        }
        if (!WriteFileAtomic(path + ".keys", index)) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
            I.unsaved.clear();
            return false;
        }
        Impl::Segment sg;
        sg.path = path;
        sg.ids = I.unsaved;
        const size_t at = I.segments.size();
        for (uint64_t id : sg.ids) I.segment_of[id] = at;
        I.segments.push_back(std::move(sg));
        I.unsaved.clear();
        return true;
    }
}

size_t GpuCompiler::ArchiveSegmentCount() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->segments.size();
}

bool GpuCompiler::ArchiveHasPipeline(const GpuPipelineDesc& desc) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->segment_of.count(PipelineIdentity(desc)) != 0;
}

bool GpuCompiler::ArchiveHasComputePipeline(uint64_t shader, const uint32_t threads_per_group[3]) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->segment_of.count(ComputePipelineIdentity(shader, threads_per_group)) != 0;
}

size_t GpuCompiler::ArchiveCount() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->archives.count + impl_->segments.size();
}
size_t GpuCompiler::ArchiveHitCount() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->archive_hits;
}
int GpuCompiler::CompilesInFlight() const { return impl_->inflight->load(std::memory_order_relaxed); }

// ================================================================================================
// GpuCommandList
// ================================================================================================

struct GpuCommandList::Impl {
    GpuDevice::Impl* dev = nullptr;
    id<MTL4CommandBuffer> cb;
    id<MTL4RenderCommandEncoder> render;
    id<MTL4ComputeCommandEncoder> blit;
    id<MTL4ArgumentTable> vtable;   // supportAttributeStrides: vertex streams + vertex-stage buffers
    id<MTL4ArgumentTable> ftable;
    id<MTL4ArgumentTable> mtable;   // object + mesh stages (emulation pipelines); mirrors vtable bindings
    id<MTL4ArgumentTable> ctable;   // compute stage (the caller's bindings)
    id<MTL4ArgumentTable> itable;   // internal kernels (CompactIndirectArguments, FillBuffer, FillTexture)
    GpuPipeline* pipeline = nullptr;
    GpuComputePipeline* compute = nullptr;          // set by SetComputePipeline
    GpuComputePipeline* encoder_compute = nullptr;  // the one set on `blit`
    bool ctable_set = false;                        // ctable bound on `blit`
    MTLStages encoder_work = 0;   // Blit / Dispatch work in `blit` since its last barrier
    MTLStages pending_after = 0;
    MTLStages pending_before = 0;
    std::vector<PendingReadback> readbacks;
    std::unique_ptr<GpuRingBuffer> ring;     // this list's view of the device ring pool
    AllocatorSlot* allocator = nullptr;      // held from BeginCommandList to Submit
    int64_t active_query = -1;               // occlusion query counting right now
    std::vector<uint32_t> ended_queries;     // get their timeline at Submit
    id<CAMetalDrawable> drawable;            // GpuPresenter target, presented by Submit
    double drawable_min_duration = 0.0;      // presentAfterMinimumDuration (SyncInterval >= 2)
    std::string work;                        // MACKY_GPU_TRACE_SLOW: passes and dispatches of this list
    bool has_work = false;                   // an encoder was opened since BeginCommandList
    int pass_stamp = -1;                     // MACKY_GPU_PASS_TIMES: slot of the open render pass

    void Note(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
        char b[256];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(b, sizeof b, fmt, ap);
        va_end(ap);
        if (work.size() < 60000) work += b;
    }

    void StampDispatch() {
        char name[48];
        std::snprintf(name, sizeof(name), "dispatch cs:%016llx", static_cast<unsigned long long>(compute->shader));
        const int i = PassClock::Get().Take(dev->device, name);
        if (i >= 0) [blit writeTimestampWithGranularity:MTL4TimestampGranularityPrecise intoHeap:PassClock::Get().Heap() atIndex:NSUInteger(i)];
    }

    void OpenBarrier(id<MTL4CommandEncoder> enc, MTLStages before) {
        // Conservative: wait for all prior queue work before this encoder's stages.
        [enc barrierAfterQueueStages:(kAllWork | pending_after)
                        beforeStages:(before | pending_before)
                   visibilityOptions:MTL4VisibilityOptionDevice];
        pending_after = 0;
        pending_before = 0;
    }

    void EndBlit() {
        if (blit) {
            [blit endEncoding];
            blit = nil;
        }
    }

    // The shared transfer / compute encoder, opened after a queue barrier.
    void OpenCompute() {
        assert(!render && "transfer and compute commands are not allowed inside a render pass");
        if (blit) return;
        blit = [cb computeCommandEncoder];
        has_work = true;
        OpenBarrier(blit, MTLStageBlit | MTLStageDispatch);
        encoder_work = 0;
        encoder_compute = nullptr;
        ctable_set = false;
    }

    // Orders `next` (Blit or Dispatch) after work of the other kind already in the encoder.
    void OrderAfterOtherWork(MTLStages next) {
        const MTLStages other = encoder_work & ~next;
        if (other) {
            [blit barrierAfterEncoderStages:other beforeEncoderStages:next visibilityOptions:MTL4VisibilityOptionDevice];
            encoder_work = 0;
        }
        encoder_work |= next;
    }

    void EnsureBlit() {
        OpenCompute();
        OrderAfterOtherWork(MTLStageBlit);
    }

    // Ready for a dispatch of `p` with the caller's compute table.
    void EnsureDispatch(GpuComputePipeline* p) {
        OpenCompute();
        OrderAfterOtherWork(MTLStageDispatch);
        if (!ctable_set) {
            [blit setArgumentTable:ctable];
            ctable_set = true;
        }
        if (encoder_compute != p) {
            [blit setComputePipelineState:p->pso];
            encoder_compute = p;
        }
    }

    // Metal 4 runs commands of one encoder concurrently: order dependent transfers.
    void BlitBarrier() {
        [blit barrierAfterEncoderStages:MTLStageBlit | MTLStageDispatch
                    beforeEncoderStages:MTLStageBlit | MTLStageDispatch
                      visibilityOptions:MTL4VisibilityOptionDevice];
    }

    void SetQueryMode() {
        if (!render) return;
        if (active_query >= 0)
            [render setVisibilityResultMode:MTLVisibilityResultModeCounting offset:NSUInteger(active_query) * 8u];
        else
            [render setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
    }
};

GpuCommandList::GpuCommandList(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
GpuCommandList::~GpuCommandList() = default;

void GpuCommandList::BeginRenderPass(const GpuRenderPassDesc& d) {
    Impl& L = *impl_;
    assert(!L.render && "BeginRenderPass while a render pass is open");
    L.EndBlit();
    @autoreleasepool {
        MTL4RenderPassDescriptor* rp = [MTL4RenderPassDescriptor new];
        uint32_t w = 0, h = 0;
        for (uint32_t i = 0; i < d.color_count && i < 8; ++i) {
            const auto& c = d.color[i];
            if (!c.tex) continue;
            MTLRenderPassColorAttachmentDescriptor* ca = rp.colorAttachments[i];
            ca.texture = static_cast<TextureImpl*>(c.tex)->tex;
            ca.loadAction = c.clear ? MTLLoadActionClear : MTLLoadActionLoad;
            ca.clearColor = MTLClearColorMake(c.rgba[0], c.rgba[1], c.rgba[2], c.rgba[3]);
            ca.storeAction = c.store ? MTLStoreActionStore : MTLStoreActionDontCare;
            w = c.tex->desc.width;
            h = c.tex->desc.height;
        }
        if (d.depth_stencil) {
            id<MTLTexture> ds = static_cast<TextureImpl*>(d.depth_stencil)->tex;
            rp.depthAttachment.texture = ds;
            rp.depthAttachment.loadAction = d.clear_depth ? MTLLoadActionClear : MTLLoadActionLoad;
            rp.depthAttachment.clearDepth = d.depth;
            rp.depthAttachment.storeAction = MTLStoreActionStore;
            if (HasStencil(d.depth_stencil->desc.format)) {
                rp.stencilAttachment.texture = ds;
                rp.stencilAttachment.loadAction = d.clear_stencil ? MTLLoadActionClear : MTLLoadActionLoad;
                rp.stencilAttachment.clearStencil = d.stencil;
                rp.stencilAttachment.storeAction = MTLStoreActionStore;
            }
            w = d.depth_stencil->desc.width;
            h = d.depth_stencil->desc.height;
        }
        rp.renderTargetWidth = w;
        rp.renderTargetHeight = h;
        rp.visibilityResultBuffer = L.dev->visibility;
        rp.visibilityResultType = MTLVisibilityResultTypeAccumulate;   // queries may span passes
        L.render = [L.cb renderCommandEncoderWithDescriptor:rp];
        L.has_work = true;
        assert(L.render && "renderCommandEncoderWithDescriptor failed");
    }
    if (TraceSlowNs()) {
        const GpuTexture* t = d.color_count && d.color[0].tex ? d.color[0].tex : d.depth_stencil;
        L.Note("\n  pass %s %ux%u colors %u depth %d", t ? static_cast<const TextureImpl*>(t)->tex.label.UTF8String : "none",
               t ? t->desc.width : 0, t ? t->desc.height : 0, d.color_count, d.depth_stencil != nullptr);
    }
    L.OpenBarrier(L.render, kRenderWork);
    {
        const GpuTexture* t = d.color_count && d.color[0].tex ? d.color[0].tex : d.depth_stencil;
        NSString* label = t ? static_cast<const TextureImpl*>(t)->tex.label : nil;
        L.pass_stamp = PassClock::Get().Take(L.dev->device, std::string("pass ") + (label ? label.UTF8String : "?") + " " +
                                                                std::to_string(t ? t->desc.width : 0) + " colors " +
                                                                std::to_string(d.color_count) + (d.depth_stencil ? " depth" : ""));
    }
    [L.render setArgumentTable:L.vtable atStages:MTLRenderStageVertex];
    [L.render setArgumentTable:L.ftable atStages:MTLRenderStageFragment];
    [L.render setArgumentTable:L.mtable atStages:MTLRenderStageObject | MTLRenderStageMesh];
    L.pipeline = nullptr;
    if (L.active_query >= 0) L.SetQueryMode();
}

void GpuCommandList::SetPipeline(GpuPipeline* p) {
    assert(impl_->render && p);
    if (impl_->pipeline == p) return;
    [impl_->render setRenderPipelineState:p->pso];
    impl_->pipeline = p;
}

void GpuCommandList::SetDepthStencil(GpuDepthStencilState* s, uint32_t front_ref, uint32_t back_ref) {
    assert(impl_->render);
    [impl_->render setDepthStencilState:s ? s->state : nil];
    [impl_->render setStencilFrontReferenceValue:front_ref backReferenceValue:back_ref];
}

void GpuCommandList::SetRasterState(GpuCull cull, GpuWinding winding, float depth_bias, float slope_bias,
                                    bool wireframe) {
    assert(impl_->render);
    id<MTL4RenderCommandEncoder> r = impl_->render;
    [r setCullMode:cull == GpuCull::Front ? MTLCullModeFront : cull == GpuCull::Back ? MTLCullModeBack : MTLCullModeNone];
    [r setFrontFacingWinding:winding == GpuWinding::Clockwise ? MTLWindingClockwise : MTLWindingCounterClockwise];
    [r setDepthBias:depth_bias slopeScale:slope_bias clamp:0.0f];
    [r setTriangleFillMode:wireframe ? MTLTriangleFillModeLines : MTLTriangleFillModeFill];
}

void GpuCommandList::SetBlendColor(const float c[4]) {
    assert(impl_->render);
    [impl_->render setBlendColorRed:c[0] green:c[1] blue:c[2] alpha:c[3]];
}

void GpuCommandList::SetViewport(const float v[6]) {
    assert(impl_->render);
    MTLViewport vp = {v[0], v[1], v[2], v[3], v[4], v[5]};
    [impl_->render setViewport:vp];
}

void GpuCommandList::SetScissor(int32_t x, int32_t y, uint32_t w, uint32_t h) {
    assert(impl_->render);
    MTLScissorRect r;
    r.x = static_cast<NSUInteger>(std::max(x, 0));
    r.y = static_cast<NSUInteger>(std::max(y, 0));
    r.width = w;
    r.height = h;
    [impl_->render setScissorRect:r];
}

void GpuCommandList::SetVertexBuffer(uint32_t stream, uint64_t gpu_address, uint32_t stride) {
    assert(stream < kMaxVertexStreams);
    [impl_->vtable setAddress:gpu_address attributeStride:stride atIndex:kVertexBufferBase + stream];
}

void GpuCommandList::SetBuffer(uint8_t stages, uint32_t slot, uint64_t gpu_address) {
    assert(slot < kVertexBufferBase);
    if (stages & kStageVertex)
        [impl_->vtable setAddress:gpu_address attributeStride:MTLAttributeStrideStatic atIndex:slot];
    if (stages & (kStageVertex | kStageObject | kStageMesh)) [impl_->mtable setAddress:gpu_address atIndex:slot];
    if (stages & kStageFragment) [impl_->ftable setAddress:gpu_address atIndex:slot];
    if (stages & kStageCompute) [impl_->ctable setAddress:gpu_address atIndex:slot];
}

void GpuCommandList::SetTexture(uint8_t stages, uint32_t slot, const GpuTexture* tex, bool use_srgb) {
    assert(slot < kMaxTextureSlots && tex);
    const MTLResourceID id = ToResourceID(use_srgb && tex->srgb_resource_id ? tex->srgb_resource_id
                                                                            : tex->resource_id);
    if (stages & kStageVertex) [impl_->vtable setTexture:id atIndex:slot];
    if (stages & (kStageVertex | kStageObject | kStageMesh)) [impl_->mtable setTexture:id atIndex:slot];
    if (stages & kStageFragment) [impl_->ftable setTexture:id atIndex:slot];
}

void GpuCommandList::SetSampler(uint8_t stages, uint32_t slot, const GpuSampler* s) {
    assert(slot < kMaxSamplerSlots && s);
    const MTLResourceID id = ToResourceID(s->resource_id);
    if (stages & kStageVertex) [impl_->vtable setSamplerState:id atIndex:slot];
    if (stages & (kStageVertex | kStageObject | kStageMesh)) [impl_->mtable setSamplerState:id atIndex:slot];
    if (stages & kStageFragment) [impl_->ftable setSamplerState:id atIndex:slot];
}

void GpuCommandList::Draw(uint32_t first, uint32_t count, uint32_t instances, uint32_t base_instance) {
    assert(impl_->render && impl_->pipeline && !impl_->pipeline->mesh);
    if (TraceSlowNs()) impl_->Note("\n    draw %u x%u vs:%016llx fs:%016llx", count, instances, impl_->pipeline->desc.vertex_shader, impl_->pipeline->desc.fragment_shader);
    [impl_->render drawPrimitives:impl_->pipeline->primitive
                      vertexStart:first
                      vertexCount:count
                    instanceCount:instances
                     baseInstance:base_instance];
}

void GpuCommandList::DrawIndexed(uint64_t index_address, bool index32, uint32_t count, int32_t base_vertex,
                                 uint32_t instances, uint32_t base_instance) {
    assert(impl_->render && impl_->pipeline);
    if (TraceSlowNs()) impl_->Note("\n    indexed %u x%u vs:%016llx fs:%016llx", count, instances, impl_->pipeline->desc.vertex_shader, impl_->pipeline->desc.fragment_shader);
    [impl_->render drawIndexedPrimitives:impl_->pipeline->primitive
                              indexCount:count
                               indexType:index32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                             indexBuffer:index_address
                       indexBufferLength:static_cast<NSUInteger>(count) * (index32 ? 4u : 2u)
                           instanceCount:instances
                              baseVertex:base_vertex
                            baseInstance:base_instance];
}

void GpuCommandList::DrawIndirect(uint64_t args) {
    assert(impl_->render && impl_->pipeline && (args & 3) == 0);
    if (TraceSlowNs()) impl_->Note("\n    indirect vs:%016llx fs:%016llx", impl_->pipeline->desc.vertex_shader, impl_->pipeline->desc.fragment_shader);
    [impl_->render drawPrimitives:impl_->pipeline->primitive indirectBuffer:args];
}

void GpuCommandList::DrawIndexedIndirect(uint64_t index_address, bool index32, uint64_t index_bytes, uint64_t args) {
    assert(impl_->render && impl_->pipeline && (args & 3) == 0);
    if (TraceSlowNs()) impl_->Note("\n    indexed indirect vs:%016llx fs:%016llx", impl_->pipeline->desc.vertex_shader, impl_->pipeline->desc.fragment_shader);
    [impl_->render drawIndexedPrimitives:impl_->pipeline->primitive
                               indexType:index32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                             indexBuffer:index_address
                       indexBufferLength:static_cast<NSUInteger>(index_bytes & ~uint64_t(index32 ? 3 : 1))
                          indirectBuffer:args];
}

void GpuCommandList::SetComputePipeline(GpuComputePipeline* pipeline) {
    assert(pipeline);
    impl_->compute = pipeline;
}

void GpuCommandList::Dispatch(uint32_t groups_x, uint32_t groups_y, uint32_t groups_z) {
    Impl& L = *impl_;
    assert(L.compute && "Dispatch without SetComputePipeline");
    if (!L.compute || !groups_x || !groups_y || !groups_z) return;
    L.EnsureDispatch(L.compute);
    const uint32_t* t = L.compute->threads;
    if (TraceSlowNs()) L.Note("\n  dispatch %ux%ux%u of %ux%ux%u cs:%016llx", groups_x, groups_y, groups_z, t[0], t[1], t[2], L.compute->shader);
    [L.blit dispatchThreadgroups:MTLSizeMake(groups_x, groups_y, groups_z)
           threadsPerThreadgroup:MTLSizeMake(t[0], t[1], t[2])];
    L.StampDispatch();
}

void GpuCommandList::DispatchIndirect(uint64_t args) {
    Impl& L = *impl_;
    assert(L.compute && (args & 3) == 0);
    if (!L.compute) return;
    L.EnsureDispatch(L.compute);
    const uint32_t* t = L.compute->threads;
    if (TraceSlowNs()) L.Note("\n  dispatch indirect of %ux%ux%u cs:%016llx", t[0], t[1], t[2], L.compute->shader);
    [L.blit dispatchThreadgroupsWithIndirectBuffer:args threadsPerThreadgroup:MTLSizeMake(t[0], t[1], t[2])];
    L.StampDispatch();
}

namespace {

// dst[i] = i < count ? src[i] : 0, one thread per 32-bit word of the packed output.
const char* kCompactIndirectMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct Params {
    device const uint* src;
    device uint* dst;
    device const uint* count;
    uint src_stride_words;
    uint words;
    uint total;
};
kernel void macky_compact_indirect(constant Params& p [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
    if (gid >= p.total) return;
    const uint i = gid / p.words, w = gid % p.words;
    p.dst[gid] = i < p.count[0] ? p.src[i * p.src_stride_words + w] : 0u;
}
)MSL";
constexpr uint64_t kCompactIndirectHash = 0x6d61636b79636d70ull;   // fixed key: the source never changes
constexpr uint32_t kCompactThreads = 64;

} // namespace

void GpuCommandList::CompactIndirectArguments(uint64_t dst, uint64_t src, uint32_t src_stride, uint32_t arg_bytes,
                                              uint32_t max_count, uint64_t count_address) {
    Impl& L = *impl_;
    assert(!(src & 3) && !(dst & 3) && !(count_address & 3) && !(src_stride & 3) && !(arg_bytes & 3));
    if (!max_count || !arg_bytes) return;
    GpuCompiler& c = *L.dev->compiler;
    const uint32_t threads[3] = {kCompactThreads, 1, 1};
    GpuComputePipeline* p = nullptr;
    if (c.CompileMsl(kCompactIndirectMsl, "macky_compact_indirect", kCompactIndirectHash))
        p = c.GetComputePipeline(kCompactIndirectHash, threads);
    assert(p && "CompactIndirectArguments: internal kernel failed to build");
    if (!p) return;
    struct Params {
        uint64_t src, dst, count;
        uint32_t src_stride_words, words, total, pad;
    };
    const uint32_t words = arg_bytes / 4;
    const Params prm{src, dst, count_address, src_stride / 4, words, words * max_count, 0};
    GpuAllocation a = L.ring->Allocate(sizeof(prm), 16);
    std::memcpy(a.cpu, &prm, sizeof(prm));
    L.OpenCompute();
    // The arguments and the count may come from any earlier work of this encoder.
    [L.blit barrierAfterEncoderStages:MTLStageBlit | MTLStageDispatch
                  beforeEncoderStages:MTLStageDispatch
                    visibilityOptions:MTL4VisibilityOptionDevice];
    [L.itable setAddress:a.gpu_address atIndex:0];
    [L.blit setArgumentTable:L.itable];
    [L.blit setComputePipelineState:p->pso];
    [L.blit dispatchThreads:MTLSizeMake(prm.total, 1, 1) threadsPerThreadgroup:MTLSizeMake(kCompactThreads, 1, 1)];
    // Indirect commands later in this encoder read `dst`; draws get the next pass's queue barrier.
    [L.blit barrierAfterEncoderStages:MTLStageDispatch
                  beforeEncoderStages:MTLStageBlit | MTLStageDispatch
                    visibilityOptions:MTL4VisibilityOptionDevice];
    L.encoder_work = 0;
    L.ctable_set = false;
    L.encoder_compute = nullptr;
}

namespace {

// UAV clears (D3D12 ClearUnorderedAccessView*): one thread per texel / 32-bit word. Compiled at
// runtime like kCompactIndirectMsl (no Metal Toolchain needed). The value comes as raw bits.
const char* kFillMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct FillTex {
    uint4 value;
    uint x, y, w, h;
    uint slice, slices, level, pad;
};
struct FillBuf {
    device uint* dst;
    uint words;
    uint value;
};
kernel void macky_fill_buffer(constant FillBuf& p [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
    if (gid < p.words) p.dst[gid] = p.value;
}
struct FillElem {
    device uchar* dst;
    uint count;
    uint bytes;
    uint4 value;
};
kernel void macky_fill_elements(constant FillElem& p [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
    if (gid >= p.count) return;
    if (p.bytes == 1) { p.dst[gid] = uchar(p.value.x); return; }
    if (p.bytes == 2) { ((device ushort*)p.dst)[gid] = ushort(p.value.x); return; }
    const uint n = p.bytes / 4;
    for (uint i = 0; i < n; ++i) ((device uint*)p.dst)[gid * n + i] = p.value[i];
}
#define FILL_GUARD if (g.x >= p.w || g.y >= p.h || g.z >= p.slices) return; const uint2 c = uint2(p.x + g.x, p.y + g.y);
kernel void macky_fill_2d_f(texture2d<float, access::write> t [[texture(0)]], constant FillTex& p [[buffer(0)]],
                            uint3 g [[thread_position_in_grid]]) {
    FILL_GUARD t.write(as_type<float4>(p.value), c, p.level);
}
kernel void macky_fill_2d_u(texture2d<uint, access::write> t [[texture(0)]], constant FillTex& p [[buffer(0)]],
                            uint3 g [[thread_position_in_grid]]) {
    FILL_GUARD t.write(p.value, c, p.level);
}
kernel void macky_fill_2da_f(texture2d_array<float, access::write> t [[texture(0)]], constant FillTex& p [[buffer(0)]],
                             uint3 g [[thread_position_in_grid]]) {
    FILL_GUARD t.write(as_type<float4>(p.value), c, p.slice + g.z, p.level);
}
kernel void macky_fill_2da_u(texture2d_array<uint, access::write> t [[texture(0)]], constant FillTex& p [[buffer(0)]],
                             uint3 g [[thread_position_in_grid]]) {
    FILL_GUARD t.write(p.value, c, p.slice + g.z, p.level);
}
kernel void macky_fill_3d_f(texture3d<float, access::write> t [[texture(0)]], constant FillTex& p [[buffer(0)]],
                            uint3 g [[thread_position_in_grid]]) {
    FILL_GUARD t.write(as_type<float4>(p.value), uint3(c, p.slice + g.z), p.level);
}
kernel void macky_fill_3d_u(texture3d<uint, access::write> t [[texture(0)]], constant FillTex& p [[buffer(0)]],
                            uint3 g [[thread_position_in_grid]]) {
    FILL_GUARD t.write(p.value, uint3(c, p.slice + g.z), p.level);
}
)MSL";
// Fixed keys: the source never changes. 0x6d61636b7966.. = "mackyf" + kernel index.
constexpr uint64_t kFillHashBase = 0x6d61636b79660000ull;
constexpr uint32_t kFillBufferThreads = 64;

GpuComputePipeline* FillPipeline(GpuCompiler& c, uint32_t index, const char* entry, const uint32_t threads[3]) {
    const uint64_t hash = kFillHashBase + index;
    if (!c.CompileMsl(kFillMsl, entry, hash)) return nullptr;
    return c.GetComputePipeline(hash, threads);
}

bool IsIntegerFormat(GpuFormat f) {
    return f == GpuFormat::R8Uint || f == GpuFormat::R16Uint || f == GpuFormat::R32Uint || f == GpuFormat::RG32Uint ||
           f == GpuFormat::RGBA32Uint;
}

// metal_irconverter_runtime.h (MSC 4.0.3) structures and helpers, rebuilt here so the gpu core does
// not depend on the converter: IRRuntimeDrawInfo, IRRuntimePrimitiveTypeVertexCount / Overlap,
// IRRuntimeCalculateDrawInfoForGSEmulation / ForGSTSEmulation and the threadgroup counts.
struct EmuDrawInfo {
    uint16_t index_type;           // 0 non-indexed, 1 uint16, 2 uint32 (MTLIndexType + 1)
    uint8_t primitive_topology;    // IRRuntimePrimitiveType
    uint8_t threads_per_patch;
    uint16_t max_input_prims_per_mesh_tg;
    uint16_t object_tg_vertex_stride;
    uint16_t mesh_tg_primitive_stride;
    uint16_t gs_instance_count;
    uint16_t patches_per_object_tg;
    uint16_t input_control_points_per_patch;
    uint64_t index_buffer;
};
static_assert(sizeof(EmuDrawInfo) == 24, "IRRuntimeDrawInfo layout");

uint32_t EmuPrimitiveVertexCount(uint8_t p) {
    static const uint8_t k[8] = {1, 2, 2, 3, 3, 4, 6, 4};   // point, line, line strip, tri, tri strip, line adj, tri adj, line strip adj
    return p < 8 ? k[p] : 0;
}
uint32_t EmuPrimitiveOverlap(uint8_t p) {
    return p == 2 ? 1u : p == 4 ? 2u : p == 7 ? 3u : 0u;   // strips only
}

} // namespace

void GpuCommandList::FillBuffer(uint64_t dst, size_t bytes, uint32_t pattern) {
    Impl& L = *impl_;
    assert(!(dst & 3) && !(bytes & 3));
    if (!bytes) return;
    size_t off = 0;
    id<MTLBuffer> buf = L.dev->Resolve(dst, &off);
    assert(buf && "FillBuffer: address is not a GPU allocation of this device");
    if (!buf) return;
    const uint8_t b0 = pattern & 0xFF;
    const bool bytewise = pattern == b0 * 0x01010101u;
    GpuComputePipeline* p = nullptr;
    if (!bytewise) {
        const uint32_t threads[3] = {kFillBufferThreads, 1, 1};
        p = FillPipeline(*L.dev->compiler, 0, "macky_fill_buffer", threads);
        assert(p && "FillBuffer: internal kernel failed to build");
        if (!p) return;
    }
    L.OpenCompute();
    // Earlier transfers and dispatches may touch the range (D3D12 orders a clear like a copy).
    [L.blit barrierAfterEncoderStages:MTLStageBlit | MTLStageDispatch
                  beforeEncoderStages:MTLStageBlit | MTLStageDispatch
                    visibilityOptions:MTL4VisibilityOptionDevice];
    if (bytewise) {
        [L.blit fillBuffer:buf range:NSMakeRange(off, bytes) value:b0];
    } else {
        struct Params {
            uint64_t dst;
            uint32_t words, value;
        };
        const Params prm{dst, static_cast<uint32_t>(bytes / 4), pattern};
        GpuAllocation a = L.ring->Allocate(sizeof(prm), 16);
        std::memcpy(a.cpu, &prm, sizeof(prm));
        [L.itable setAddress:a.gpu_address atIndex:0];
        [L.blit setArgumentTable:L.itable];
        [L.blit setComputePipelineState:p->pso];
        [L.blit dispatchThreads:MTLSizeMake(prm.words, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(kFillBufferThreads, 1, 1)];
    }
    [L.blit barrierAfterEncoderStages:MTLStageBlit | MTLStageDispatch
                  beforeEncoderStages:MTLStageBlit | MTLStageDispatch
                    visibilityOptions:MTL4VisibilityOptionDevice];
    L.encoder_work = 0;
    L.ctable_set = false;
    L.encoder_compute = nullptr;
}

void GpuCommandList::FillBufferElements(uint64_t dst, uint32_t count, uint32_t element_bytes, const uint32_t pattern[4]) {
    Impl& L = *impl_;
    assert(element_bytes == 1 || element_bytes == 2 || element_bytes == 4 || element_bytes == 8 || element_bytes == 16);
    assert(!(dst % std::min(element_bytes, 4u)));
    if (!count) return;
    // One repeated 32-bit word over a word-aligned range is FillBuffer's case (blit for a zero clear).
    uint32_t word = pattern[0];
    if (element_bytes == 1) word = (word & 0xFFu) * 0x01010101u;
    if (element_bytes == 2) word = (word & 0xFFFFu) * 0x00010001u;
    bool one_word = true;
    for (uint32_t i = 1; i < element_bytes / 4; ++i) one_word = one_word && pattern[i] == word;
    const uint64_t bytes = uint64_t(count) * element_bytes;
    if (one_word && !((dst | bytes) & 3)) return FillBuffer(dst, static_cast<size_t>(bytes), word);
    const uint32_t threads[3] = {kFillBufferThreads, 1, 1};
    GpuComputePipeline* p = FillPipeline(*L.dev->compiler, 7, "macky_fill_elements", threads);
    assert(p && "FillBufferElements: internal kernel failed to build");
    if (!p) return;
    struct Params {
        uint64_t dst;
        uint32_t count, bytes;
        uint32_t value[4];
    };
    const Params prm{dst, count, element_bytes, {pattern[0], pattern[1], pattern[2], pattern[3]}};
    GpuAllocation a = L.ring->Allocate(sizeof(prm), 16);
    std::memcpy(a.cpu, &prm, sizeof(prm));
    L.OpenCompute();
    [L.blit barrierAfterEncoderStages:MTLStageBlit | MTLStageDispatch
                  beforeEncoderStages:MTLStageDispatch
                    visibilityOptions:MTL4VisibilityOptionDevice];
    [L.itable setAddress:a.gpu_address atIndex:0];
    [L.blit setArgumentTable:L.itable];
    [L.blit setComputePipelineState:p->pso];
    [L.blit dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(kFillBufferThreads, 1, 1)];
    [L.blit barrierAfterEncoderStages:MTLStageDispatch
                  beforeEncoderStages:MTLStageBlit | MTLStageDispatch
                    visibilityOptions:MTL4VisibilityOptionDevice];
    L.encoder_work = 0;
    L.ctable_set = false;
    L.encoder_compute = nullptr;
}

bool GpuCommandList::FillTexture(GpuTexture* tex, uint32_t level, uint32_t slice, uint32_t slices, uint32_t x,
                                 uint32_t y, uint32_t w, uint32_t h, const uint32_t value[4]) {
    Impl& L = *impl_;
    assert(tex && value);
    if (!tex || !value) return false;
    const GpuTextureDesc& d = tex->desc;
    if (IsBlockCompressed(d.format) || d.format == GpuFormat::D32Float || d.format == GpuFormat::D32Float_S8 ||
        d.format == GpuFormat::RGB9E5Float || d.sample_count > 1 || !(d.usage & kUsageStorage))
        return false;
    if (d.type == GpuTextureType::Cube) return false;   // D3D12 has no cube UAVs
    if (!w || !h || !slices) return true;
    const bool integer = IsIntegerFormat(d.format);
    uint32_t index = 0;
    const char* entry = nullptr;
    switch (d.type) {
        case GpuTextureType::Tex2D: index = integer ? 2 : 1; entry = integer ? "macky_fill_2d_u" : "macky_fill_2d_f"; break;
        case GpuTextureType::Tex2DArray:
            index = integer ? 4 : 3;
            entry = integer ? "macky_fill_2da_u" : "macky_fill_2da_f";
            break;
        case GpuTextureType::Tex3D: index = integer ? 6 : 5; entry = integer ? "macky_fill_3d_u" : "macky_fill_3d_f"; break;
        default: return false;
    }
    const uint32_t threads[3] = {8, 8, 1};
    GpuComputePipeline* p = FillPipeline(*L.dev->compiler, index, entry, threads);
    assert(p && "FillTexture: internal kernel failed to build");
    if (!p) return false;
    struct Params {
        uint32_t value[4];
        uint32_t x, y, w, h;
        uint32_t slice, slices, level, pad;
    };
    Params prm{{value[0], value[1], value[2], value[3]}, x, y, w, h, slice, slices, level, 0};
    GpuAllocation a = L.ring->Allocate(sizeof(prm), 16);
    std::memcpy(a.cpu, &prm, sizeof(prm));
    L.OpenCompute();
    [L.blit barrierAfterEncoderStages:MTLStageBlit | MTLStageDispatch
                  beforeEncoderStages:MTLStageDispatch
                    visibilityOptions:MTL4VisibilityOptionDevice];
    [L.itable setAddress:a.gpu_address atIndex:0];
    [L.itable setTexture:ToResourceID(tex->resource_id) atIndex:0];
    [L.blit setArgumentTable:L.itable];
    [L.blit setComputePipelineState:p->pso];
    [L.blit dispatchThreads:MTLSizeMake(w, h, slices) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [L.blit barrierAfterEncoderStages:MTLStageDispatch
                  beforeEncoderStages:MTLStageBlit | MTLStageDispatch
                    visibilityOptions:MTL4VisibilityOptionDevice];
    L.encoder_work = 0;
    L.ctable_set = false;
    L.encoder_compute = nullptr;
    return true;
}

// Patches one object threadgroup may take. The object function of Metal Shader Converter asks for
// ceil(strip vertices of its patches / mesh stride) mesh threadgroups and clamps that to 1024: past it, the last
// patches of the group are not drawn. The converter's reflection (and its runtime) only count threads and payload:
// 32 quad patches with factor 64 need 1,430 groups of 190. A quad patch with every factor F takes at most
// 2F^2 + 8F + 32 strip vertices (8,491 with F = 64); triangles and isolines take fewer.
static uint32_t TessPatchesPerObjectGroup(const GpuEmulationPipelineDesc& e, uint32_t mesh_stride) {
    constexpr uint32_t kMaxMeshGroups = 1024;
    uint32_t f = 1;
    while (f < 64 && float(f) < e.max_tess_factor) f *= 2;   // pow2 partitioning rounds up; no declared maximum is 0
    if (!(e.max_tess_factor > 0.0f)) f = 64;
    f = std::min(64u, f + 1);                                // fractional_odd: the next odd factor
    const uint32_t vertices = 2 * f * f + 8 * f + 32;
    const uint32_t groups = kMaxMeshGroups / std::max(1u, e.gs_instance_count);
    const uint32_t fit = groups * mesh_stride / vertices;
    if (!fit) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            std::fprintf(stderr, "[gpu] tessellation: one patch with factor %g may need more than %u mesh threadgroups; "
                                 "part of it may be missing\n", e.max_tess_factor, kMaxMeshGroups);
    }
    return std::min(e.hs_patches_per_object_tg, std::max(1u, fit));
}

void GpuCommandList::DrawEmulated(const GpuEmulatedDraw& d) {
    Impl& L = *impl_;
    assert(L.render && L.pipeline && L.pipeline->mesh);
    const GpuEmulationPipelineDesc& e = L.pipeline->emu;
    const bool tess = e.hull != 0;
    EmuDrawInfo info{};
    info.index_type = d.indexed ? (d.index32 ? 2 : 1) : 0;
    info.primitive_topology = d.primitive;
    info.index_buffer = d.indexed ? d.index_buffer : 0;
    uint32_t object_tg_threads = 0, mesh_tg_threads = 0, stride = 0, non_provoking = 0;
    if (tess) {
        // IRRuntimeCalculateDrawInfoForGSTSEmulation: the mesh threadgroup overlaps tessellated
        // primitives by 0 (points), 1 (lines) or 2 (triangles).
        const uint32_t overlap = e.tess_output_primitive == 1 ? 0u : e.tess_output_primitive == 2 ? 1u : 2u;
        info.mesh_tg_primitive_stride = static_cast<uint16_t>(e.max_input_prims_per_mesh_tg - overlap);
        const uint32_t patches = TessPatchesPerObjectGroup(e, info.mesh_tg_primitive_stride);
        stride = patches * e.hs_input_control_points;
        info.object_tg_vertex_stride = static_cast<uint16_t>(stride);
        info.patches_per_object_tg = static_cast<uint16_t>(patches);
        info.threads_per_patch = static_cast<uint8_t>(e.hs_object_threads_per_patch);
        info.input_control_points_per_patch = static_cast<uint16_t>(e.hs_input_control_points);
        info.gs_instance_count = static_cast<uint16_t>(e.gs_instance_count);
        info.max_input_prims_per_mesh_tg = static_cast<uint16_t>(e.max_input_prims_per_mesh_tg);
        object_tg_threads = patches * e.hs_object_threads_per_patch;
        mesh_tg_threads = e.max_input_prims_per_mesh_tg;
    } else {
        // IRRuntimeCalculateDrawInfoForGSEmulation: 16 KB of payload (32 for metadata) and 256
        // object threads bound the primitives one object threadgroup takes.
        const uint32_t pv = EmuPrimitiveVertexCount(d.primitive);
        if (!pv || !e.vs_output_size) return;
        const uint32_t max_vertices_by_payload = ((16384u - 32u) / e.vs_output_size) / pv * pv;
        uint32_t prims = std::min(max_vertices_by_payload / pv, 1024u * e.max_input_prims_per_mesh_tg);
        prims = std::min(prims, 256u / pv);
        stride = prims * pv;
        info.threads_per_patch = static_cast<uint8_t>(pv);
        info.max_input_prims_per_mesh_tg = static_cast<uint16_t>(e.max_input_prims_per_mesh_tg);
        info.object_tg_vertex_stride = static_cast<uint16_t>(stride);
        info.mesh_tg_primitive_stride = static_cast<uint16_t>(e.max_input_prims_per_mesh_tg);
        info.gs_instance_count = static_cast<uint16_t>(d.instances);   // as the runtime passes it
        info.patches_per_object_tg = static_cast<uint16_t>(prims);
        info.input_control_points_per_patch = static_cast<uint16_t>(pv);
        non_provoking = EmuPrimitiveOverlap(d.primitive);
        object_tg_threads = stride + non_provoking;
        mesh_tg_threads = e.max_input_prims_per_mesh_tg;
    }
    if (!stride || !object_tg_threads || !mesh_tg_threads || d.count <= non_provoking || !d.instances) return;
    const uint32_t groups = (d.count - non_provoking + stride - 1) / stride;

    // IRRuntimeDrawParams (IRRuntimeDrawArgument or IRRuntimeDrawIndexedArgument) then the info.
    uint32_t dp[6] = {};
    dp[0] = d.count;
    dp[1] = d.instances;
    dp[2] = d.start;
    if (d.indexed) {
        std::memcpy(&dp[3], &d.base_vertex, 4);
        dp[4] = d.base_instance;
    } else {
        dp[3] = d.base_instance;
    }
    GpuAllocation a = L.ring->Allocate(sizeof(dp) + sizeof(info), 16);
    std::memcpy(a.cpu, dp, sizeof(dp));
    std::memcpy(static_cast<uint8_t*>(a.cpu) + sizeof(dp), &info, sizeof(info));
    [L.mtable setAddress:a.gpu_address atIndex:4];                   // kIRArgumentBufferDrawArgumentsBindPoint
    [L.mtable setAddress:a.gpu_address + sizeof(dp) atIndex:5];      // kIRArgumentBufferUniformsBindPoint
    if (d.vertex_buffers) [L.mtable setAddress:d.vertex_buffers atIndex:6];   // kIRVertexBufferBindPoint
    if (tess) {
        id<MTLBuffer> tables = L.dev->TessTables();
        if (!tables) return;
        [L.mtable setAddress:tables.gpuAddress atIndex:kTessellatorTablesSlot];
        [L.render setObjectThreadgroupMemoryLength:15360 atIndex:0];
    }
    [L.render drawMeshThreadgroups:MTLSizeMake(groups, d.instances, 1)
       threadsPerObjectThreadgroup:MTLSizeMake(object_tg_threads, 1, 1)
         threadsPerMeshThreadgroup:MTLSizeMake(mesh_tg_threads, 1, 1)];
}

void GpuCommandList::EndRenderPass() {
    if (!impl_->render) return;
    if (impl_->pass_stamp >= 0)
        [impl_->render writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                                          afterStage:MTLRenderStageFragment
                                            intoHeap:PassClock::Get().Heap()
                                             atIndex:NSUInteger(impl_->pass_stamp)];
    impl_->pass_stamp = -1;
    [impl_->render endEncoding];
    impl_->render = nil;
    impl_->pipeline = nullptr;
}

void GpuCommandList::BeginOcclusionQuery(uint32_t index) {
    Impl& L = *impl_;
    assert(index < kMaxOcclusionQueries && L.active_query < 0);
    if (index >= kMaxOcclusionQueries) return;
    // Accumulate mode adds to the counter, so it starts at zero. The GPU no longer touches
    // it: the caller does not reuse an index that is still in flight.
    static_cast<uint64_t*>(L.dev->visibility.contents)[index] = 0;
    L.dev->query_done[index] = kQueryPending;
    L.active_query = index;
    L.SetQueryMode();
}

void GpuCommandList::EndOcclusionQuery() {
    Impl& L = *impl_;
    assert(L.active_query >= 0);
    if (L.active_query < 0) return;
    L.ended_queries.push_back(static_cast<uint32_t>(L.active_query));
    L.active_query = -1;
    L.SetQueryMode();
}

void GpuCommandList::UploadTexture(GpuTexture* tex, uint32_t level, uint32_t slice, GpuAllocation src,
                                   uint32_t pitch, uint32_t slice_pitch) {
    assert(tex);
    size_t offset = 0;
    id<MTLBuffer> buf = impl_->dev->Resolve(src.gpu_address, &offset);
    assert(buf && "UploadTexture: source is not a GPU allocation of this device");
    if (!buf) return;
    impl_->EnsureBlit();
    const GpuTextureDesc& d = tex->desc;
    assert(level < std::max(1u, d.mip_levels));
    assert(d.type != GpuTextureType::Cube || slice < 6);
    assert(d.type != GpuTextureType::Tex3D || slice == 0);
    const uint32_t w = std::max(1u, d.width >> level);
    const uint32_t h = std::max(1u, d.height >> level);
    const uint32_t depth = d.type == GpuTextureType::Tex3D ? std::max(1u, d.depth >> level) : 1u;
    [impl_->blit copyFromBuffer:buf
                   sourceOffset:offset
              sourceBytesPerRow:pitch
            sourceBytesPerImage:(d.type == GpuTextureType::Tex3D ? slice_pitch : 0)
                     sourceSize:MTLSizeMake(w, h, depth)
                      toTexture:static_cast<TextureImpl*>(tex)->tex
               destinationSlice:slice
               destinationLevel:level
              destinationOrigin:MTLOriginMake(0, 0, 0)];
}

void GpuCommandList::GenerateMipmaps(GpuTexture* tex) {
    assert(tex);
    if (!tex || tex->desc.mip_levels < 2) return;
    impl_->EnsureBlit();
    impl_->BlitBarrier();   // after uploads to mip 0 in this encoder
    [impl_->blit generateMipmapsForTexture:static_cast<TextureImpl*>(tex)->tex];
    impl_->BlitBarrier();   // before readbacks/copies of the new mips
}

void GpuCommandList::CopyBuffer(uint64_t dst, uint64_t src, size_t bytes) {
    size_t doff = 0, soff = 0;
    id<MTLBuffer> dbuf = impl_->dev->Resolve(dst, &doff);
    id<MTLBuffer> sbuf = impl_->dev->Resolve(src, &soff);
    assert(dbuf && sbuf && "CopyBuffer: address is not a GPU allocation of this device");
    if (!dbuf || !sbuf) return;
    impl_->EnsureBlit();
    [impl_->blit copyFromBuffer:sbuf sourceOffset:soff toBuffer:dbuf destinationOffset:doff size:bytes];
}

namespace {

// Depth and stencil of a combined format travel separately to and from buffers.
MTLBlitOption PlaneOption(const GpuTexture* t, bool stencil) {
    if (!HasStencil(t->desc.format)) return MTLBlitOptionNone;
    return stencil ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil;
}

// Bytes of one texel of the plane a copy moves; 0 for block-compressed formats.
uint32_t PlaneBytes(const GpuTexture* t, bool stencil) {
    const GpuFormat f = t->desc.format;
    if (f == GpuFormat::D32Float || f == GpuFormat::D32Float_S8) return stencil ? 1u : 4u;
    return IsBlockCompressed(f) ? 0u : BytesPerPixel(f);
}

bool RegionFits(const GpuTexture* t, const GpuTextureRegion& r) {
    const GpuTextureDesc& d = t->desc;
    if (r.level >= std::max(1u, d.mip_levels) || !r.w || !r.h || !r.d) return false;
    const uint32_t w = std::max(1u, d.width >> r.level), h = std::max(1u, d.height >> r.level);
    const bool is3d = d.type == GpuTextureType::Tex3D;
    const uint32_t depth = is3d ? std::max(1u, d.depth >> r.level) : 1u;
    const uint32_t slices = d.type == GpuTextureType::Cube ? 6u : d.type == GpuTextureType::Tex2DArray ? std::max(1u, d.depth) : 1u;
    return r.slice < slices && r.x <= w && r.w <= w - r.x && r.y <= h && r.h <= h - r.y && r.z <= depth &&
           r.d <= depth - r.z;
}

} // namespace

void GpuCommandList::CopyBufferToTexture(uint64_t src, uint32_t pitch, uint32_t image_pitch, GpuTexture* dst,
                                         const GpuTextureRegion& r) {
    assert(dst);
    size_t offset = 0;
    id<MTLBuffer> buf = impl_->dev->Resolve(src, &offset);
    assert(buf && "CopyBufferToTexture: source is not a GPU allocation of this device");
    assert(RegionFits(dst, r) && "CopyBufferToTexture: region outside the subresource");
    if (!buf || !RegionFits(dst, r)) return;
    const bool is3d = dst->desc.type == GpuTextureType::Tex3D;
    impl_->EnsureBlit();
    [impl_->blit copyFromBuffer:buf
                   sourceOffset:offset
              sourceBytesPerRow:pitch
            sourceBytesPerImage:(is3d ? image_pitch : 0)
                     sourceSize:MTLSizeMake(r.w, r.h, is3d ? r.d : 1)
                      toTexture:static_cast<TextureImpl*>(dst)->tex
               destinationSlice:(is3d ? 0 : r.slice)
               destinationLevel:r.level
              destinationOrigin:MTLOriginMake(r.x, r.y, is3d ? r.z : 0)
                        options:PlaneOption(dst, r.stencil)];
}

void GpuCommandList::CopyTextureToBuffer(GpuTexture* src, const GpuTextureRegion& r, uint64_t dst, uint32_t pitch,
                                         uint32_t image_pitch) {
    assert(src);
    size_t offset = 0;
    id<MTLBuffer> buf = impl_->dev->Resolve(dst, &offset);
    assert(buf && "CopyTextureToBuffer: destination is not a GPU allocation of this device");
    assert(RegionFits(src, r) && "CopyTextureToBuffer: region outside the subresource");
    if (!buf || !RegionFits(src, r)) return;
    const bool is3d = src->desc.type == GpuTextureType::Tex3D;
    const uint32_t rows = IsBlockCompressed(src->desc.format) ? (r.h + 3) / 4 : r.h;
    impl_->EnsureBlit();
    [impl_->blit copyFromTexture:static_cast<TextureImpl*>(src)->tex
                     sourceSlice:(is3d ? 0 : r.slice)
                     sourceLevel:r.level
                    sourceOrigin:MTLOriginMake(r.x, r.y, is3d ? r.z : 0)
                      sourceSize:MTLSizeMake(r.w, r.h, is3d ? r.d : 1)
                        toBuffer:buf
               destinationOffset:offset
          destinationBytesPerRow:pitch
        destinationBytesPerImage:(is3d ? image_pitch : static_cast<NSUInteger>(pitch) * rows)
                         options:PlaneOption(src, r.stencil)];
}

void GpuCommandList::CopyTextureToTexture(GpuTexture* src, const GpuTextureRegion& r, GpuTexture* dst,
                                          uint32_t dst_level, uint32_t dst_slice, uint32_t dst_x, uint32_t dst_y,
                                          uint32_t dst_z) {
    assert(src && dst);
    auto* s = static_cast<TextureImpl*>(src);
    auto* d = static_cast<TextureImpl*>(dst);
    id<MTLTexture> from = s->tex, to = d->tex;
    if (from.pixelFormat != to.pixelFormat) {   // sRGB / linear pair through the view that matches
        if (s->srgb && s->srgb.pixelFormat == to.pixelFormat) from = s->srgb;
        else if (d->srgb && d->srgb.pixelFormat == from.pixelFormat) to = d->srgb;
    }
    GpuTextureRegion dr = r;
    dr.level = dst_level;
    dr.slice = dst_slice;
    dr.x = dst_x;
    dr.y = dst_y;
    dr.z = dst_z;
    const bool fits = RegionFits(src, r) && RegionFits(dst, dr);
    assert(fits && "CopyTextureToTexture: region outside a subresource");
    if (!fits) return;
    const bool src3d = src->desc.type == GpuTextureType::Tex3D, dst3d = dst->desc.type == GpuTextureType::Tex3D;
    if (from.pixelFormat != to.pixelFormat) {
        // Metal copies texture to texture only within one pixel format. Formats of one size are the same bits
        // (D3D12: the formats of a typeless family, such as D32_FLOAT -> R32_FLOAT): through a buffer.
        const uint32_t texel = PlaneBytes(src, r.stencil);
        dr.stencil = HasStencil(dst->desc.format) && texel == 1;
        if (!texel || texel != PlaneBytes(dst, dr.stencil)) {
            static bool logged = false;
            if (!logged) std::fprintf(stderr, "[gpu] CopyTextureToTexture between formats %d and %d: not supported, skipped\n",
                                      static_cast<int>(src->desc.format), static_cast<int>(dst->desc.format));
            logged = true;
            return;
        }
        const uint32_t depth = src3d || dst3d ? r.d : 1u;
        const size_t pitch = AlignUp(static_cast<size_t>(r.w) * texel, 256), image = pitch * r.h;
        id<MTLBuffer> scratch = impl_->dev->CopyScratch(image * depth);
        if (!scratch) return;
        impl_->EnsureBlit();
        impl_->BlitBarrier();   // after earlier transfers of this encoder (they may use the same scratch)
        [impl_->blit copyFromTexture:s->tex
                         sourceSlice:(src3d ? 0 : r.slice)
                         sourceLevel:r.level
                        sourceOrigin:MTLOriginMake(r.x, r.y, src3d ? r.z : 0)
                          sourceSize:MTLSizeMake(r.w, r.h, depth)
                            toBuffer:scratch
                   destinationOffset:0
              destinationBytesPerRow:pitch
            destinationBytesPerImage:image
                             options:PlaneOption(src, r.stencil)];
        impl_->BlitBarrier();
        [impl_->blit copyFromBuffer:scratch
                       sourceOffset:0
                  sourceBytesPerRow:pitch
                sourceBytesPerImage:(dst3d ? image : 0)
                         sourceSize:MTLSizeMake(r.w, r.h, depth)
                          toTexture:d->tex
                   destinationSlice:(dst3d ? 0 : dst_slice)
                   destinationLevel:dst_level
                  destinationOrigin:MTLOriginMake(dst_x, dst_y, dst3d ? dst_z : 0)
                            options:PlaneOption(dst, dr.stencil)];
        return;
    }
    impl_->EnsureBlit();
    [impl_->blit copyFromTexture:from
                     sourceSlice:(src3d ? 0 : r.slice)
                     sourceLevel:r.level
                    sourceOrigin:MTLOriginMake(r.x, r.y, src3d ? r.z : 0)
                      sourceSize:MTLSizeMake(r.w, r.h, src3d ? r.d : 1)
                       toTexture:to
                destinationSlice:(dst3d ? 0 : dst_slice)
                destinationLevel:dst_level
               destinationOrigin:MTLOriginMake(dst_x, dst_y, dst3d ? dst_z : 0)];
}

void GpuCommandList::CopyTexture(GpuTexture* src, GpuTexture* dst) {
    assert(src && dst);
    impl_->EnsureBlit();
    [impl_->blit copyFromTexture:static_cast<TextureImpl*>(src)->tex toTexture:static_cast<TextureImpl*>(dst)->tex];
}

void GpuCommandList::ReadbackTexture(GpuTexture* tex, void* dst, size_t dst_pitch, uint32_t level,
                                     uint32_t slice) {
    assert(tex && dst);
    const uint32_t bpp = BytesPerPixel(tex->desc.format);
    assert(bpp && "ReadbackTexture: compressed/depth formats are not supported");
    if (!bpp) return;
    assert(level < std::max(1u, tex->desc.mip_levels));
    const uint32_t w = std::max(1u, tex->desc.width >> level), h = std::max(1u, tex->desc.height >> level);
    const bool is3d = tex->desc.type == GpuTextureType::Tex3D;
    PendingReadback rb;
    rb.row_bytes = static_cast<size_t>(w) * bpp;
    rb.src_pitch = AlignUp(rb.row_bytes, 256);
    rb.rows = h;
    rb.dst = dst;
    rb.dst_pitch = dst_pitch;
    rb.staging = [impl_->dev->device newBufferWithLength:rb.src_pitch * h
                                                 options:MTLResourceStorageModeShared |
                                                         MTLResourceHazardTrackingModeUntracked];
    assert(rb.staging);
    rb.staging.label = @"macky.gpu.readback";
    impl_->dev->AddResident(rb.staging);
    impl_->EnsureBlit();
    impl_->BlitBarrier();   // after earlier transfers of this encoder (uploads, mip generation)
    [impl_->blit copyFromTexture:static_cast<TextureImpl*>(tex)->tex
                     sourceSlice:is3d ? 0 : slice
                     sourceLevel:level
                    sourceOrigin:MTLOriginMake(0, 0, is3d ? slice : 0)
                      sourceSize:MTLSizeMake(w, h, 1)
                        toBuffer:rb.staging
               destinationOffset:0
          destinationBytesPerRow:rb.src_pitch
        destinationBytesPerImage:rb.src_pitch * h];
    impl_->readbacks.push_back(rb);
}

void GpuCommandList::Barrier(uint8_t after_stages, uint8_t before_stages) {
    const MTLStages after = ToMtlStages(after_stages), before = ToMtlStages(before_stages);
    id<MTL4CommandEncoder> enc = impl_->render ? (id<MTL4CommandEncoder>)impl_->render
                                               : (id<MTL4CommandEncoder>)impl_->blit;
    if (enc) {
        [enc barrierAfterEncoderStages:after beforeEncoderStages:before visibilityOptions:MTL4VisibilityOptionDevice];
        if (!impl_->render) impl_->encoder_work &= ~after;
    }
    // Also carried to the next encoder as a queue barrier.
    impl_->pending_after |= after;
    impl_->pending_before |= before;
}

GpuRingBuffer& GpuCommandList::Ring() { return *impl_->ring; }

// ================================================================================================
// GpuDevice
// ================================================================================================

void GpuDevice::Impl::ReleaseBuffer(BufferImpl* b) {
    if (!b->placed) {
        RemoveResident(b->buf);
        RemoveRange(b->buf);
    }
    buffers.erase(std::remove_if(buffers.begin(), buffers.end(),
                                 [b](const std::unique_ptr<BufferImpl>& p) { return p.get() == b; }),
                  buffers.end());
}

void GpuDevice::Impl::ReleaseTexture(TextureImpl* t) {
    if (!t->placed) RemoveResident(t->tex);
    if (t->replaced && !t->replaced_placed) RemoveResident(t->replaced);
    textures.erase(std::remove_if(textures.begin(), textures.end(),
                                  [t](const std::unique_ptr<TextureImpl>& p) { return p.get() == t; }),
                   textures.end());
}

void GpuDevice::Impl::ReleaseHeap(HeapImpl* h) {
    if (h->buf) {
        RemoveResident(h->buf);
        RemoveRange(h->buf);
    }
    if (h->heap) RemoveResident(h->heap);
    heaps.erase(std::remove_if(heaps.begin(), heaps.end(),
                               [h](const std::unique_ptr<HeapImpl>& p) { return p.get() == h; }),
                heaps.end());
}

void GpuDevice::Impl::ProcessCompleted() {
    const GpuTimeline done = Completed();
    while (!readbacks.empty() && readbacks.front().t <= done) {
        PendingReadback& rb = readbacks.front();
        const auto* src = static_cast<const uint8_t*>(rb.staging.contents);
        auto* dst = static_cast<uint8_t*>(rb.dst);
        for (uint32_t y = 0; y < rb.rows; ++y)
            std::memcpy(dst + y * rb.dst_pitch, src + y * rb.src_pitch, std::min(rb.row_bytes, rb.dst_pitch));
        RemoveResident(rb.staging);
        readbacks.pop_front();
    }
    while (!deferred.empty() && deferred.front().t <= done && deferred.front().t <= submitted) {
        Deferred d = deferred.front();
        deferred.pop_front();
        if (d.buffer) ReleaseBuffer(d.buffer);
        if (d.texture) ReleaseTexture(d.texture);
        if (d.heap) ReleaseHeap(d.heap);
    }
    ring_pool->Recycle();
    CommitResidency();
}

void GpuDevice::Impl::BeginFrame() {
    if (frame_started) slot = (slot + 1) % kFramesInFlight;
    frame_started = true;
    const GpuTimeline fence = slot_fence[slot];
    if (fence > committed) CommitHeld();
    WaitFor(fence, "BeginFrame");
    ProcessCompleted();
    CollectIdleAllocator();
}

// Pool of MTL4CommandAllocators, one per open list. Same idea as vkd3d-proton, which refuses a
// second open list per ID3D12CommandAllocator (command.c:2230) and caches up to 8 recycled pools
// (vkd3d_private.h:5554, command.c:2796/3177); DXMT keys reuse on the completed sequence id
// (dxmt_ring_bump_allocator.hpp:16-35, last_used_seq_id + time to live for idle blocks).
AllocatorSlot* GpuDevice::Impl::AcquireAllocator() {
    ++allocator_tick;
    const GpuTimeline done = Completed();
    AllocatorSlot* pick = nullptr;
    for (auto& a : allocator_pool) {   // lowest index first: the tail goes idle and is collected
        if (!a->open && a->fence <= done) {
            pick = a.get();
            break;
        }
    }
    if (pick && pick->dirty) {
        [pick->alloc reset];   // every command buffer it holds has completed
        pick->dirty = false;
    }
    if (!pick && allocator_pool.size() >= kAllocatorSoftCap) {
        // At the cap: append to the closed allocator whose work ends first (no reset; Metal 4
        // allows several command buffers per allocator, one open at a time).
        for (auto& a : allocator_pool)
            if (!a->open && (!pick || a->fence < pick->fence)) pick = a.get();
    }
    if (!pick) {
        id<MTL4CommandAllocator> na = [device newCommandAllocator];
        if (!na) return nullptr;
        if (allocator_pool.size() >= kAllocatorSoftCap && !allocator_cap_warned) {
            allocator_cap_warned = true;
            std::fprintf(stderr, "[gpu] %zu command lists open at once: command allocator pool past %zu\n",
                         allocator_pool.size() + 1, kAllocatorSoftCap);
        }
        auto slot = std::make_unique<AllocatorSlot>();
        slot->alloc = na;
        allocator_pool.push_back(std::move(slot));
        pick = allocator_pool.back().get();
    }
    pick->open = true;
    pick->dirty = true;
    pick->last_use = allocator_tick;
    CollectIdleAllocator();
    return pick;
}

// Releases at most one allocator that is closed, completed and unused for kAllocatorIdleTicks list
// beginnings, keeping kAllocatorKeep (a burst of open lists does not pin its memory forever).
void GpuDevice::Impl::CollectIdleAllocator() {
    if (allocator_pool.size() <= kAllocatorKeep) return;
    const GpuTimeline done = Completed();
    for (size_t i = allocator_pool.size(); i-- > 0;) {
        const AllocatorSlot& a = *allocator_pool[i];
        if (!a.open && a.fence <= done && allocator_tick - a.last_use > kAllocatorIdleTicks) {
            allocator_pool.erase(allocator_pool.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
    }
}

GpuDevice::GpuDevice(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

GpuDevice::~GpuDevice() {
    if (!impl_) return;
    if (impl_->submitted) Wait(impl_->submitted);
    impl_->ProcessCompleted();
    if (impl_->queue && impl_->residency) [impl_->queue removeResidencySet:impl_->residency];
}

std::unique_ptr<GpuDevice> GpuDevice::Create() {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev || ![dev supportsFamily:MTLGPUFamilyMetal4]) {
            std::fprintf(stderr, "[gpu] no Metal 4 device available\n");
            return nullptr;
        }
        auto impl = std::make_unique<Impl>();
        Impl& I = *impl;
        I.device = dev;

        MTL4CommandQueueDescriptor* qd = [MTL4CommandQueueDescriptor new];
        qd.label = @"macky.gpu.queue";
        NSError* err = nil;
        I.queue = [dev newMTL4CommandQueueWithDescriptor:qd error:&err];
        if (!I.queue) {
            std::fprintf(stderr, "[gpu] newMTL4CommandQueue failed: %s\n",
                         err ? err.localizedDescription.UTF8String : "unknown");
            return nullptr;
        }
        for (size_t i = 0; i < Impl::kAllocatorKeep; ++i) {
            auto slot = std::make_unique<AllocatorSlot>();
            slot->alloc = [dev newCommandAllocator];
            if (!slot->alloc) return nullptr;
            I.allocator_pool.push_back(std::move(slot));
        }
        I.event = [dev newSharedEvent];
        I.event.signaledValue = 0;
        I.event.label = @"macky.gpu.timeline";

        // Memory line at start (VIvid glue.rs L231-262): what Metal recommends vs what the Mac has.
        {
            uint64_t memsize = 0;
            size_t len = sizeof(memsize);
            sysctlbyname("hw.memsize", &memsize, &len, nullptr, 0);
            std::fprintf(stderr,
                         "[gpu] %s: recommendedMaxWorkingSetSize %.0f MiB, hw.memsize %.0f MiB, "
                         "currentAllocatedSize %.0f MiB\n",
                         dev.name.UTF8String, dev.recommendedMaxWorkingSetSize / 1048576.0, memsize / 1048576.0,
                         dev.currentAllocatedSize / 1048576.0);
        }

        MTLResidencySetDescriptor* rd = [MTLResidencySetDescriptor new];
        rd.label = @"macky.gpu.residency";
        rd.initialCapacity = 256;
        I.residency = [dev newResidencySetWithDescriptor:rd error:&err];
        if (!I.residency) {
            std::fprintf(stderr, "[gpu] newResidencySet failed: %s\n",
                         err ? err.localizedDescription.UTF8String : "unknown");
            return nullptr;
        }
        [I.queue addResidencySet:I.residency];

        I.visibility = [dev newBufferWithLength:kMaxOcclusionQueries * sizeof(uint64_t)
                                        options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
        if (!I.visibility) return nullptr;
        I.visibility.label = @"macky.gpu.visibility";
        std::memset(I.visibility.contents, 0, I.visibility.length);
        I.query_done.assign(kMaxOcclusionQueries, kQueryPending);
        I.AddResident(I.visibility);

        auto ci = std::make_unique<GpuCompiler::Impl>();
        ci->dev = &I;
        MTL4PipelineDataSetSerializerDescriptor* sd = [MTL4PipelineDataSetSerializerDescriptor new];
        sd.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
        ci->serializer = [dev newPipelineDataSetSerializerWithDescriptor:sd];
        ci->task_options = [MTL4CompilerTaskOptions new];
        ci->archives = [NSMutableArray array];
        MTL4CompilerDescriptor* cd = [MTL4CompilerDescriptor new];
        cd.label = @"macky.gpu.compiler";
        cd.pipelineDataSetSerializer = ci->serializer;
        ci->compiler = [dev newCompilerWithDescriptor:cd error:&err];
        if (!ci->compiler) {
            std::fprintf(stderr, "[gpu] newCompiler failed: %s\n",
                         err ? err.localizedDescription.UTF8String : "unknown");
            return nullptr;
        }
        ci->options = [MTLCompileOptions new];
        ci->options.mathMode = MTLMathModeSafe;   // action A3: IEEE semantics like D3D
        I.compiler.reset(new GpuCompiler(std::move(ci)));

        I.ring_pool = std::make_unique<RingPool>();
        I.ring_pool->dev = &I;

        return std::unique_ptr<GpuDevice>(new GpuDevice(std::move(impl)));
    }
}

GpuBuffer* GpuDevice::CreateBuffer(size_t bytes, bool cpu_visible) {
    Impl& I = *impl_;
    auto b = std::make_unique<BufferImpl>();
    const MTLResourceOptions opts = (cpu_visible ? MTLResourceStorageModeShared : MTLResourceStorageModePrivate) |
                                    MTLResourceHazardTrackingModeUntracked;
    b->buf = [I.device newBufferWithLength:std::max<size_t>(bytes, 16) options:opts];
    if (!b->buf) return nullptr;
    b->gpu_address = b->buf.gpuAddress;
    b->cpu = cpu_visible ? b->buf.contents : nullptr;
    b->size = bytes;
    I.AddResident(b->buf);
    I.AddRange(b->buf);
    I.buffers.push_back(std::move(b));
    return I.buffers.back().get();
}

size_t GpuDevice::HostPageSize() { return static_cast<size_t>(getpagesize()); }

GpuBuffer* GpuDevice::CreateBufferNoCopy(void* host, size_t bytes) {
    Impl& I = *impl_;
    const size_t page = HostPageSize();
    if (!host || !bytes || reinterpret_cast<uintptr_t>(host) % page || bytes % page) return nullptr;
    auto b = std::make_unique<BufferImpl>();
    b->buf = [I.device newBufferWithBytesNoCopy:host
                                         length:bytes
                                        options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked
                                    deallocator:nil];   // the caller owns the memory
    if (!b->buf) return nullptr;
    b->buf.label = @"macky.gpu.nocopy";
    b->gpu_address = b->buf.gpuAddress;
    b->cpu = b->buf.contents;
    b->size = bytes;
    I.AddResident(b->buf);
    I.AddRange(b->buf);
    I.buffers.push_back(std::move(b));
    return I.buffers.back().get();
}

namespace {

// Metal descriptor of a GpuTextureDesc (private, untracked). nil when Metal has no equivalent.
// `srgb_format` receives the sRGB view format when d.srgb_view (Invalid otherwise).
MTLTextureDescriptor* MakeTextureDescriptor(const GpuTextureDesc& d, MTLPixelFormat* srgb_format) {
    *srgb_format = MTLPixelFormatInvalid;
    MTLTextureDescriptor* td = [MTLTextureDescriptor new];
    switch (d.type) {
        case GpuTextureType::Tex2D:
            td.textureType = d.sample_count > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
            break;
        case GpuTextureType::Tex2DArray:
            td.textureType = MTLTextureType2DArray;
            td.arrayLength = std::max(1u, d.depth);
            break;
        case GpuTextureType::Cube:
            if (d.width != d.height) {
                std::fprintf(stderr, "[gpu] CreateTexture: cube faces must be square (%ux%u)\n", d.width, d.height);
                return nil;
            }
            td.textureType = MTLTextureTypeCube;
            break;
        case GpuTextureType::Tex3D:
            td.textureType = MTLTextureType3D;
            td.depth = std::max(1u, d.depth);
            break;
    }
    if (d.sample_count > 1 && (d.type != GpuTextureType::Tex2D || d.mip_levels > 1)) {
        std::fprintf(stderr, "[gpu] CreateTexture: multisampled textures are single 2D levels\n");
        return nil;
    }
    td.pixelFormat = ToMtlFormat(d.format);
    if (td.pixelFormat == MTLPixelFormatInvalid) return nil;
    td.width = std::max(1u, d.width);
    td.height = std::max(1u, d.height);
    td.mipmapLevelCount = std::max(1u, d.mip_levels);
    td.sampleCount = std::max<uint8_t>(1, d.sample_count);
    MTLTextureUsage usage = 0;
    if (d.usage & kUsageSampled) usage |= MTLTextureUsageShaderRead;
    if (d.usage & kUsageRenderTarget) usage |= MTLTextureUsageRenderTarget;
    if (d.usage & kUsageStorage) usage |= MTLTextureUsageShaderWrite;
    td.usage = usage ? usage : MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    td.hazardTrackingMode = MTLHazardTrackingModeUntracked;
    if (d.srgb_view) {
        *srgb_format = SrgbVariant(d.format);
        if (*srgb_format == MTLPixelFormatInvalid) {
            std::fprintf(stderr, "[gpu] CreateTexture: srgb_view on a format without an sRGB variant\n");
            return nil;
        }
    }
    if (d.format_views) td.usage |= MTLTextureUsagePixelFormatView;
    return td;
}

// Fills the public fields of `t` (whose `tex` is set) and its sRGB view. false if the view fails.
bool FinishTexture(TextureImpl* t, const GpuTextureDesc& d, MTLPixelFormat srgb_format) {
    t->resource_id = t->tex.gpuResourceID._impl;
    if (d.srgb_view) {
        if (srgb_format == t->tex.pixelFormat) {
            t->srgb_resource_id = t->resource_id;
        } else {
            t->srgb = [t->tex newTextureViewWithPixelFormat:srgb_format];
            if (!t->srgb) return false;
            t->srgb_resource_id = t->srgb.gpuResourceID._impl;
        }
    }
    t->desc = d;
    return true;
}

} // namespace

GpuTexture* GpuDevice::CreateTexture(const GpuTextureDesc& d) {
    Impl& I = *impl_;
    @autoreleasepool {
        MTLPixelFormat srgb_format;
        MTLTextureDescriptor* td = MakeTextureDescriptor(d, &srgb_format);
        if (!td) return nullptr;
        auto t = std::make_unique<TextureImpl>();
        t->tex = [I.device newTextureWithDescriptor:td];
        if (!t->tex || !FinishTexture(t.get(), d, srgb_format)) return nullptr;
        I.AddResident(t->tex);
        I.textures.push_back(std::move(t));
        return I.textures.back().get();
    }
}

GpuHeap* GpuDevice::CreateHeap(GpuHeapKind kind, size_t bytes) {
    Impl& I = *impl_;
    if (!bytes) return nullptr;
    auto h = std::make_unique<HeapImpl>();
    h->kind = kind;
    if (kind == GpuHeapKind::Textures) {
        MTLHeapDescriptor* hd = [MTLHeapDescriptor new];
        hd.type = MTLHeapTypePlacement;
        hd.storageMode = MTLStorageModePrivate;
        hd.hazardTrackingMode = MTLHazardTrackingModeUntracked;
        hd.size = bytes;
        h->heap = [I.device newHeapWithDescriptor:hd];
        if (!h->heap) return nullptr;
        h->heap.label = @"macky.gpu.heap.textures";
        h->size = bytes;
        I.AddResident(h->heap);
    } else {
        const bool shared = kind == GpuHeapKind::SharedBuffers;
        h->buf = [I.device newBufferWithLength:AlignUp(bytes, 16)
                                       options:(shared ? MTLResourceStorageModeShared : MTLResourceStorageModePrivate) |
                                               MTLResourceHazardTrackingModeUntracked];
        if (!h->buf) return nullptr;
        h->buf.label = shared ? @"macky.gpu.heap.shared" : @"macky.gpu.heap.buffers";
        h->size = bytes;
        h->gpu_address = h->buf.gpuAddress;
        h->cpu = shared ? h->buf.contents : nullptr;
        I.AddResident(h->buf);
        I.AddRange(h->buf);
    }
    I.heaps.push_back(std::move(h));
    return I.heaps.back().get();
}

GpuHeap* GpuDevice::CreateHeapNoCopy(void* host, size_t bytes) {
    Impl& I = *impl_;
    const size_t page = HostPageSize();
    if (!host || !bytes || reinterpret_cast<uintptr_t>(host) % page || bytes % page) return nullptr;
    auto h = std::make_unique<HeapImpl>();
    h->kind = GpuHeapKind::SharedBuffers;
    h->buf = [I.device newBufferWithBytesNoCopy:host
                                         length:bytes
                                        options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked
                                    deallocator:nil];   // the caller owns the memory
    if (!h->buf) return nullptr;
    h->buf.label = @"macky.gpu.heap.nocopy";
    h->size = bytes;
    h->gpu_address = h->buf.gpuAddress;
    h->cpu = h->buf.contents;
    I.AddResident(h->buf);
    I.AddRange(h->buf);
    I.heaps.push_back(std::move(h));
    return I.heaps.back().get();
}

GpuBuffer* GpuDevice::CreatePlacedBuffer(GpuHeap* heap, size_t offset, size_t bytes) {
    Impl& I = *impl_;
    auto* h = static_cast<HeapImpl*>(heap);
    if (!h || !h->buf || !bytes || offset > h->size || bytes > h->size - offset) return nullptr;
    auto b = std::make_unique<BufferImpl>();
    b->buf = h->buf;
    b->placed = true;
    b->gpu_address = h->gpu_address + offset;
    b->cpu = h->cpu ? static_cast<uint8_t*>(h->cpu) + offset : nullptr;
    b->size = bytes;
    I.buffers.push_back(std::move(b));
    return I.buffers.back().get();
}

GpuTexture* GpuDevice::CreatePlacedTexture(GpuHeap* heap, size_t offset, const GpuTextureDesc& d) {
    Impl& I = *impl_;
    auto* h = static_cast<HeapImpl*>(heap);
    if (!h || !h->heap) return nullptr;
    @autoreleasepool {
        MTLPixelFormat srgb_format;
        MTLTextureDescriptor* td = MakeTextureDescriptor(d, &srgb_format);
        if (!td) return nullptr;
        const MTLSizeAndAlign sa = [I.device heapTextureSizeAndAlignWithDescriptor:td];
        if (!sa.align || offset % sa.align || offset > h->size || sa.size > h->size - offset) return nullptr;
        auto t = std::make_unique<TextureImpl>();
        t->tex = [h->heap newTextureWithDescriptor:td offset:offset];
        if (!t->tex || !FinishTexture(t.get(), d, srgb_format)) return nullptr;
        t->placed = true;
        I.textures.push_back(std::move(t));
        return I.textures.back().get();
    }
}

namespace {

MTLTextureType ToMtlTextureType(GpuTextureType t, uint8_t samples) {
    switch (t) {
        case GpuTextureType::Tex2D: return samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
        case GpuTextureType::Tex2DArray: return MTLTextureType2DArray;
        case GpuTextureType::Cube: return MTLTextureTypeCube;
        case GpuTextureType::Tex3D: return MTLTextureType3D;
    }
    return MTLTextureType2D;
}

uint32_t SliceCount(const GpuTextureDesc& d) {
    switch (d.type) {
        case GpuTextureType::Tex2DArray: return std::max(1u, d.depth);
        case GpuTextureType::Cube: return 6;
        default: return 1;
    }
}

} // namespace

void GpuDevice::SetLabel(GpuBuffer* b, const char* name) {
    if (b && name) static_cast<BufferImpl*>(b)->buf.label = [NSString stringWithUTF8String:name];
}

void GpuDevice::SetLabel(GpuTexture* t, const char* name) {
    if (t && name) static_cast<TextureImpl*>(t)->tex.label = [NSString stringWithUTF8String:name];
}

std::string GpuDevice::LabelOf(const GpuTexture* t) const {
    NSString* s = t ? static_cast<const TextureImpl*>(t)->tex.label : nil;
    return s ? s.UTF8String : "";
}

size_t GpuDevice::AddressableBytes(uint64_t va, void** cpu) const {
    size_t offset = 0;
    id<MTLBuffer> b = impl_->Resolve(va, &offset);
    if (!b || offset >= b.length) return 0;
    if (cpu && b.storageMode != MTLStorageModePrivate) *cpu = static_cast<uint8_t*>(b.contents) + offset;
    return b.length - offset;
}

namespace {

// What Metal asks to see a texture of one format as another. Same size class only (its rule for
// MTLTextureUsagePixelFormatView); an sRGB toggle needs no flag. Depth formats are never reinterpreted.
enum class Reinterpretation { Free, NeedsFlag, Impossible };
Reinterpretation ReinterpretationOf(GpuFormat from, GpuFormat to) {
    if (from == to) return Reinterpretation::Free;
    auto depth = [](GpuFormat f) { return f == GpuFormat::D32Float || f == GpuFormat::D32Float_S8; };
    if (depth(from) || depth(to)) return Reinterpretation::Impossible;
    if (SrgbVariant(from) == ToMtlFormat(to) || SrgbVariant(to) == ToMtlFormat(from)) return Reinterpretation::Free;
    const bool same_class = (BytesPerPixel(from) && BytesPerPixel(from) == BytesPerPixel(to)) ||
                            (BlockBytes(from) && BlockBytes(from) == BlockBytes(to));
    return same_class ? Reinterpretation::NeedsFlag : Reinterpretation::Impossible;
}

// `v` with its counts filled in.
id<MTLTexture> MakeView(const TextureImpl* t, const GpuTextureViewDesc& v) {
    const GpuTextureDesc& td = t->desc;
    const MTLPixelFormat pf = ToMtlFormat(v.format);
    const bool whole = v.type == td.type && v.base_level == 0 && v.level_count == std::max(1u, td.mip_levels) &&
                       v.base_slice == 0 && v.slice_count == SliceCount(td);
    if (whole && t->srgb && t->srgb.pixelFormat == pf) return t->srgb;   // made at creation (srgb_resource_id)
    return [t->tex newTextureViewWithPixelFormat:pf
                                     textureType:ToMtlTextureType(v.type, td.sample_count)
                                          levels:NSMakeRange(v.base_level, v.level_count)
                                          slices:NSMakeRange(v.base_slice, v.slice_count)];
}

} // namespace

bool GpuDevice::AllowFormatViews(GpuTexture* texture, GpuFormat format, std::vector<std::pair<uint64_t, uint64_t>>* moved) {
    auto* t = static_cast<TextureImpl*>(texture);
    if (!t || !t->tex || t->is_view) return false;
    Impl& I = *impl_;
    const std::lock_guard<std::mutex> lock(I.views_mu);
    if (t->desc.format_views || ReinterpretationOf(t->desc.format, format) != Reinterpretation::NeedsFlag) return false;
    @autoreleasepool {
        GpuTextureDesc d = t->desc;
        d.format_views = true;
        MTLPixelFormat srgb_format;
        MTLTextureDescriptor* td = MakeTextureDescriptor(d, &srgb_format);
        id<MTLTexture> next = td ? [I.device newTextureWithDescriptor:td] : nil;
        if (!next) return false;
        next.label = t->tex.label;
        // A queue of its own: this runs on whatever thread creates the view, while others record and submit.
        [I.event waitUntilSignaledValue:I.committed timeoutMS:2000];
        id<MTLCommandBuffer> cb = [[I.device newCommandQueue] commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:t->tex toTexture:next];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        const uint64_t old_id = t->resource_id, old_srgb = t->srgb_resource_id;
        t->replaced = t->tex;
        t->replaced_placed = t->placed;
        t->tex = next;
        t->placed = false;
        t->srgb = nil;
        if (!FinishTexture(t, d, srgb_format)) std::fprintf(stderr, "[gpu] AllowFormatViews: no sRGB view\n");
        I.AddResident(t->tex);
        auto note = [&](uint64_t from, uint64_t to) {
            if (moved && from && from != to) moved->emplace_back(from, to);
        };
        note(old_id, t->resource_id);
        if (old_srgb != old_id) note(old_srgb, t->srgb_resource_id);
        for (auto& [v, view] : t->views) {
            const uint64_t before = view->resource_id;
            view->tex = MakeView(t, v);
            view->resource_id = view->tex.gpuResourceID._impl;
            note(before, view->resource_id);
        }
    }
    return true;
}

GpuTexture* GpuDevice::GetTextureView(GpuTexture* texture, const GpuTextureViewDesc& in) {
    auto* t = static_cast<TextureImpl*>(texture);
    if (!t) return nullptr;
    if (t->is_view) {
        std::fprintf(stderr, "[gpu] GetTextureView: a view of a view is not supported\n");
        return nullptr;
    }
    const GpuTextureDesc& td = t->desc;
    GpuTextureViewDesc v = in;
    if (v.format == GpuFormat::Invalid) v.format = td.format;
    const uint32_t mips = std::max(1u, td.mip_levels), slices = SliceCount(td);
    if (v.base_level >= mips || v.base_slice >= slices) return nullptr;
    if (!v.level_count || v.level_count > mips - v.base_level) v.level_count = mips - v.base_level;
    if (!v.slice_count || v.slice_count > slices - v.base_slice) v.slice_count = slices - v.base_slice;
    if (v.format == td.format && v.type == td.type && v.base_level == 0 && v.level_count == mips &&
        v.base_slice == 0 && v.slice_count == slices)
        return t;
    if (v.format != td.format) {
        const Reinterpretation r = ReinterpretationOf(td.format, v.format);
        if (r == Reinterpretation::Impossible || (r == Reinterpretation::NeedsFlag && !td.format_views)) {
            std::fprintf(stderr, "[gpu] GetTextureView: format %u cannot be viewed as %u%s\n", unsigned(td.format),
                         unsigned(v.format), td.format_views ? "" : " (texture without format_views)");
            return nullptr;
        }
    }
    const std::lock_guard<std::mutex> lock(impl_->views_mu);
    for (auto& e : t->views)
        if (e.first == v) return e.second.get();
    @autoreleasepool {
        const MTLPixelFormat pf = ToMtlFormat(v.format);
        if (pf == MTLPixelFormatInvalid) return nullptr;
        id<MTLTexture> view = MakeView(t, v);
        if (!view) {
            std::fprintf(stderr, "[gpu] GetTextureView: Metal refused a view (format %u -> %u, type %u -> %u)\n",
                         unsigned(td.format), unsigned(v.format), unsigned(td.type), unsigned(v.type));
            return nullptr;
        }
        auto vi = std::make_unique<TextureImpl>();
        vi->tex = view;
        vi->is_view = true;
        vi->placed = true;   // never resident on its own
        vi->resource_id = view.gpuResourceID._impl;
        vi->srgb_resource_id = 0;
        vi->desc = td;
        vi->desc.format = v.format;
        vi->desc.type = v.type;
        vi->desc.width = std::max(1u, td.width >> v.base_level);
        vi->desc.height = std::max(1u, td.height >> v.base_level);
        vi->desc.depth = v.type == GpuTextureType::Tex3D ? std::max(1u, td.depth >> v.base_level)
                         : v.type == GpuTextureType::Tex2DArray ? v.slice_count
                                                                 : 1u;
        vi->desc.mip_levels = v.level_count;
        vi->desc.srgb_view = false;
        t->views.emplace_back(v, std::move(vi));
        return t->views.back().second.get();
    }
}

uint64_t GpuDevice::GetTextureBufferView(GpuBuffer* buffer, uint64_t offset, GpuFormat format, uint32_t elements,
                                         uint32_t* first_element) {
    auto* b = static_cast<BufferImpl*>(buffer);
    if (first_element) *first_element = 0;
    const uint32_t bpe = BytesPerPixel(format);
    if (!b || !b->buf || !bpe || !elements || offset > b->size || uint64_t(elements) * bpe > b->size - offset) return 0;
    Impl& I = *impl_;
    const MTLPixelFormat pf = ToMtlFormat(format);
    if (pf == MTLPixelFormatInvalid) return 0;
    // Byte offset inside the MTLBuffer (placed buffers are ranges of their heap's buffer).
    const uint64_t abs = (b->gpu_address - b->buf.gpuAddress) + offset;
    const uint64_t align = std::max<uint64_t>(16, [I.device minimumTextureBufferAlignmentForPixelFormat:pf]);
    const uint64_t aligned = abs / align * align;
    const uint64_t pad_bytes = abs - aligned;
    if (pad_bytes % bpe || pad_bytes / bpe > 0xFF) return 0;   // the metadata keeps 8 bits of element offset
    const uint32_t pad = static_cast<uint32_t>(pad_bytes / bpe);
    const uint32_t width = elements + pad;
    if (aligned + uint64_t(width) * bpe > b->buf.length) return 0;
    if (first_element) *first_element = pad;
    const std::lock_guard<std::mutex> lock(I.views_mu);
    const TextureBufferKey key{aligned, width, format};
    if (const auto it = b->tb_views.find(key); it != b->tb_views.end()) return it->second.gpuResourceID._impl;
    @autoreleasepool {
        // Interlocked* on an RWBuffer<uint> becomes an atomic on the texture buffer.
        // The BGR orders and the shared exponent are read-only as texture buffers (Metal validation).
        const bool read_only = pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGR10A2Unorm || pf == MTLPixelFormatRGB9E5Float;
        MTLTextureUsage usage = MTLTextureUsageShaderRead;
        if (!read_only) usage |= MTLTextureUsageShaderWrite;
        if (pf == MTLPixelFormatR32Uint || pf == MTLPixelFormatR32Sint) usage |= MTLTextureUsageShaderAtomic;
        MTLTextureDescriptor* td = [MTLTextureDescriptor
            textureBufferDescriptorWithPixelFormat:pf
                                             width:width
                                   resourceOptions:b->buf.resourceOptions
                                             usage:usage];
        id<MTLTexture> tex = [b->buf newTextureWithDescriptor:td offset:aligned bytesPerRow:AlignUp(uint64_t(width) * bpe, align)];
        if (!tex) return 0;
        b->tb_views.emplace(key, tex);
        return tex.gpuResourceID._impl;
    }
}

GpuSizeAndAlign GpuDevice::TextureSizeAndAlign(const GpuTextureDesc& d) const {
    @autoreleasepool {
        MTLPixelFormat srgb_format;
        MTLTextureDescriptor* td = MakeTextureDescriptor(d, &srgb_format);
        if (!td) return {};
        const MTLSizeAndAlign sa = [impl_->device heapTextureSizeAndAlignWithDescriptor:td];
        return {sa.size, sa.align};
    }
}

bool GpuDevice::SupportsSampleCount(uint32_t count) const {
    return count >= 1 && [impl_->device supportsTextureSampleCount:count];
}

GpuSampler* GpuDevice::GetSampler(const GpuSamplerDesc& d) {
    Impl& I = *impl_;
    auto& bucket = I.samplers[HashBytesFnv1a(&d, sizeof(d))];
    for (auto& s : bucket)
        if (s->desc == d) return s.get();
    @autoreleasepool {
        MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
        sd.sAddressMode = ToMtlAddress(d.u);
        sd.tAddressMode = ToMtlAddress(d.v);
        sd.rAddressMode = ToMtlAddress(d.w);
        sd.magFilter = d.mag == GpuFilter::Linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        sd.minFilter = d.min == GpuFilter::Linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
        switch (d.mip) {
            case GpuMipFilter::None: sd.mipFilter = MTLSamplerMipFilterNotMipmapped; break;
            case GpuMipFilter::Nearest: sd.mipFilter = MTLSamplerMipFilterNearest; break;
            case GpuMipFilter::Linear: sd.mipFilter = MTLSamplerMipFilterLinear; break;
        }
        sd.maxAnisotropy = std::clamp<NSUInteger>(d.max_anisotropy, 1, 16);
        sd.lodMinClamp = d.lod_min_clamp;
        sd.lodMaxClamp = FLT_MAX;
        sd.lodBias = d.lod_bias;   // macOS 26: closes D3DSAMP_MIPMAPLODBIAS
        sd.borderColor = ToMtlBorder(d.border_rgba);
        sd.compareFunction = ToMtlCompare(d.compare);
        sd.supportArgumentBuffers = YES;   // required to bind via MTL4ArgumentTable
        auto s = std::make_unique<SamplerImpl>();
        s->state = [I.device newSamplerStateWithDescriptor:sd];
        if (!s->state) return nullptr;
        s->resource_id = s->state.gpuResourceID._impl;
        s->desc = d;
        bucket.push_back(std::move(s));
        return bucket.back().get();
    }
}

GpuDepthStencilState* GpuDevice::GetDepthStencil(const GpuDepthStencilDesc& d) {
    Impl& I = *impl_;
    auto& bucket = I.depth_states[HashBytesFnv1a(&d, sizeof(d))];
    for (auto& s : bucket)
        if (s->desc == d) return s.get();
    @autoreleasepool {
        MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = d.depth_test ? ToMtlCompare(d.depth_compare) : MTLCompareFunctionAlways;
        dd.depthWriteEnabled = d.depth_write;
        if (d.stencil_enable) {
            auto face = [&](const GpuStencilFaceDesc& f) {
                MTLStencilDescriptor* s = [MTLStencilDescriptor new];
                s.stencilCompareFunction = ToMtlCompare(f.compare);
                s.stencilFailureOperation = ToMtlStencilOp(f.fail_op);
                s.depthFailureOperation = ToMtlStencilOp(f.depth_fail_op);
                s.depthStencilPassOperation = ToMtlStencilOp(f.pass_op);
                s.readMask = d.stencil_read_mask;
                s.writeMask = d.stencil_write_mask;
                return s;
            };
            dd.frontFaceStencil = face(d.front);
            dd.backFaceStencil = face(d.back);
        }
        auto s = std::make_unique<GpuDepthStencilState>();
        s->desc = d;
        s->state = [I.device newDepthStencilStateWithDescriptor:dd];
        if (!s->state) return nullptr;
        bucket.push_back(std::move(s));
        return bucket.back().get();
    }
}

void GpuDevice::Destroy(GpuBuffer* buffer) {
    if (!buffer) return;
    Deferred d;
    d.t = impl_->submitted + 1;   // may still be referenced by the list being recorded
    d.buffer = static_cast<BufferImpl*>(buffer);
    impl_->deferred.push_back(d);
}

void GpuDevice::Destroy(GpuTexture* texture) {
    if (!texture) return;
    Deferred d;
    d.t = impl_->submitted + 1;
    d.texture = static_cast<TextureImpl*>(texture);
    impl_->deferred.push_back(d);
}

void GpuDevice::Destroy(GpuHeap* heap) {
    if (!heap) return;
    Deferred d;
    d.t = impl_->submitted + 1;
    d.heap = static_cast<HeapImpl*>(heap);
    impl_->deferred.push_back(d);
}

GpuCompiler& GpuDevice::Compiler() { return *impl_->compiler; }

void GpuDevice::BeginFrame() { impl_->BeginFrame(); }

GpuCommandList* GpuDevice::BeginCommandList() {
    Impl& I = *impl_;
    if (!I.frame_started) I.BeginFrame();
    GpuCommandList* list = nullptr;
    if (!I.free_lists.empty()) {
        list = I.free_lists.back();
        I.free_lists.pop_back();
    } else {
        auto li = std::make_unique<GpuCommandList::Impl>();
        li->dev = &I;
        MTL4ArgumentTableDescriptor* ad = [MTL4ArgumentTableDescriptor new];
        ad.maxBufferBindCount = kMaxBufferSlots;
        ad.maxTextureBindCount = kMaxTextureSlots;
        ad.maxSamplerStateBindCount = kMaxSamplerSlots;
        ad.initializeBindings = YES;
        ad.supportAttributeStrides = YES;
        ad.label = @"macky.gpu.vtable";
        NSError* err = nil;
        li->vtable = [I.device newArgumentTableWithDescriptor:ad error:&err];
        ad.supportAttributeStrides = NO;
        ad.label = @"macky.gpu.ftable";
        li->ftable = [I.device newArgumentTableWithDescriptor:ad error:&err];
        ad.label = @"macky.gpu.mtable";
        li->mtable = [I.device newArgumentTableWithDescriptor:ad error:&err];
        ad.label = @"macky.gpu.ctable";
        li->ctable = [I.device newArgumentTableWithDescriptor:ad error:&err];
        ad.maxBufferBindCount = 1;
        ad.maxTextureBindCount = 1;   // FillTexture
        ad.maxSamplerStateBindCount = 0;
        ad.label = @"macky.gpu.itable";
        li->itable = [I.device newArgumentTableWithDescriptor:ad error:&err];
        if (!li->vtable || !li->ftable || !li->mtable || !li->ctable || !li->itable) {
            std::fprintf(stderr, "[gpu] newArgumentTable failed: %s\n",
                         err ? err.localizedDescription.UTF8String : "unknown");
            return nullptr;
        }
        auto ri = std::make_unique<GpuRingBuffer::Impl>();
        ri->pool = I.ring_pool.get();
        li->ring.reset(new GpuRingBuffer(std::move(ri)));
        I.lists.emplace_back(new GpuCommandList(std::move(li)));
        list = I.lists.back().get();
    }
    GpuCommandList::Impl& L = *list->impl_;
    L.allocator = I.AcquireAllocator();
    if (!L.allocator) {
        std::fprintf(stderr, "[gpu] newCommandAllocator failed\n");
        I.free_lists.push_back(list);
        return nullptr;
    }
    L.cb = [I.device newCommandBuffer];
    L.cb.label = [NSString stringWithFormat:@"macky.gpu.cb.%llu", static_cast<unsigned long long>(I.submitted + 1)];
    [L.cb beginCommandBufferWithAllocator:L.allocator->alloc];
    if (const int i = PassClock::Get().Take(I.device, "(start of a list)"); i >= 0)
        [L.cb writeTimestampIntoHeap:PassClock::Get().Heap() atIndex:NSUInteger(i)];
    L.has_work = false;
    L.pending_after = 0;
    L.pending_before = 0;
    L.pipeline = nullptr;
    L.compute = nullptr;
    return list;
}

GpuTimeline GpuDevice::Submit(GpuCommandList* list, bool hold) {
    Impl& I = *impl_;
    assert(list);
    GpuCommandList::Impl& L = *list->impl_;
    if (L.render) {
        [L.render endEncoding];
        L.render = nil;
    }
    L.EndBlit();
    [L.cb endCommandBuffer];
    assert(L.active_query < 0 && "occlusion query still active at Submit");
    if (L.active_query >= 0) {
        L.ended_queries.push_back(static_cast<uint32_t>(L.active_query));
        L.active_query = -1;
    }
    if (L.drawable) {
        I.CommitHeld(); // only this list waits for the screen
        [I.queue waitForDrawable:L.drawable];
    }
    const GpuTimeline t = ++I.submitted;
    if (I.lose_for_test) {
        I.fb->errors.fetch_add(1, std::memory_order_relaxed);
        I.fb->last_failed.store(t, std::memory_order_relaxed);
    } else {
        // A list that opened no encoder is not sent: the GPU spends about 15 us on each one, and AoM closes some 60 a frame (0.73 ms for 48 lists
        // in a micro-test; in the match, median 17.89 -> 17.69 ms with about 1 ms of noise: not proven there).
        if (L.has_work || L.drawable) I.held.push_back(L.cb);
        if (I.held_work.size() < 60000) I.held_work += L.work;
        if (!hold || L.drawable || t - I.committed >= Impl::kMostHeld) I.CommitHeld();
    }
    L.work.clear();
    if (L.drawable) {
        [I.queue signalDrawable:L.drawable];
        if (L.drawable_min_duration > 0.0) [L.drawable presentAfterMinimumDuration:L.drawable_min_duration];
        else [L.drawable present];
        L.drawable = nil;
        L.drawable_min_duration = 0.0;
    }
    for (uint32_t q : L.ended_queries) I.query_done[q] = t;
    L.ended_queries.clear();
    I.slot_fence[I.slot] = t;
    L.allocator->open = false;
    L.allocator->fence = t;
    L.allocator = nullptr;
    L.ring->Retire(t);
    for (auto& rb : L.readbacks) {
        rb.t = t;
        I.readbacks.push_back(std::move(rb));
    }
    L.readbacks.clear();
    L.cb = nil;
    L.pipeline = nullptr;
    I.free_lists.push_back(list);
    return t;
}

GpuTimeline GpuDevice::CompletedValue() const { return impl_->Completed(); }
bool GpuDevice::Lost() const { return impl_->Completed(), impl_->lost.load(std::memory_order_relaxed); }
void GpuDevice::SimulateLossForTest() { impl_->lose_for_test = true; }
GpuTimeline GpuDevice::SubmittedValue() const { return impl_->submitted; }
void GpuDevice::Flush(bool only_if_idle) {
    if (!only_if_idle || impl_->Completed() >= impl_->committed) impl_->CommitHeld();
}

void GpuDevice::Wait(GpuTimeline t) {
    Impl& I = *impl_;
    assert(t <= I.submitted && "Wait on a timeline value that was never submitted");
    if (t > I.submitted) t = I.submitted;
    if (t > I.committed) I.CommitHeld();
    I.WaitFor(t, "Wait");
    I.ProcessCompleted();
}

bool GpuDevice::WaitReached(GpuTimeline t, uint32_t ms) const {
    return impl_->Completed() >= t || [impl_->event waitUntilSignaledValue:t timeoutMS:ms];
}

std::string GpuDevice::Name() const { return impl_->device.name.UTF8String; }
uint64_t GpuDevice::RecommendedWorkingSet() const { return impl_->device.recommendedMaxWorkingSetSize; }
bool GpuDevice::SupportsBC() const { return impl_->device.supportsBCTextureCompression; }

GpuDevice::Feedback GpuDevice::GetFeedback() const {
    Feedback f;
    const Impl::FeedbackCounters& c = *impl_->fb;
    f.completed = c.completed.load(std::memory_order_relaxed);
    f.errors = c.errors.load(std::memory_order_relaxed);
    f.gpu_ms_last = c.ns_last.load(std::memory_order_relaxed) / 1e6;
    f.gpu_ms_total = c.ns_total.load(std::memory_order_relaxed) / 1e6;
    return f;
}
size_t GpuDevice::PendingDestroyCount() const { return impl_->deferred.size(); }
size_t GpuDevice::CommandAllocatorCount() const { return impl_->allocator_pool.size(); }
size_t GpuDevice::RingBlockCount() const { return impl_->ring_pool->all.size(); }

bool GpuDevice::ReadOcclusionResult(uint32_t index, uint64_t* samples) const {
    assert(index < kMaxOcclusionQueries && samples);
    if (index >= kMaxOcclusionQueries || !samples) return false;
    const GpuTimeline t = impl_->query_done[index];
    if (t == kQueryPending || t > impl_->Completed()) return false;
    *samples = static_cast<const uint64_t*>(impl_->visibility.contents)[index];
    return true;
}

// ================================================================================================
// GpuPresenter
// ================================================================================================

namespace {

const char* kPresentMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct PVOut { float4 pos [[position]]; float2 uv; };
// Fullscreen triangle; the viewport places it on the letterboxed rectangle.
vertex PVOut macky_present_vs(uint vid [[vertex_id]]) {
    const float2 p = float2(float((vid << 1) & 2u), float(vid & 2u));
    PVOut o;
    o.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = p;
    return o;
}
fragment float4 macky_present_ps(PVOut in [[stage_in]], texture2d<float> src [[texture(0)]],
                                 sampler smp [[sampler(0)]]) {
    return src.sample(smp, in.uv);
}
)MSL";

} // namespace

struct GpuPresenter::Impl {
    GpuDevice& device;
    CAMetalLayer* layer = nil;
    id<MTLLibrary> library;
    id<MTL4ArgumentTable> table;
    const GpuSampler* nearest = nullptr;
    const GpuSampler* linear = nullptr;
    std::unordered_map<NSUInteger, id<MTLRenderPipelineState>> pipelines;   // by drawable format
    present::DrawableSource drawables;   // nextDrawable off the caller's thread, hidden window, interval

    explicit Impl(GpuDevice& d) : device(d) {}
};

GpuPresenter::GpuPresenter(GpuDevice& device) : impl_(std::make_unique<Impl>(device)) {}

GpuPresenter::~GpuPresenter() {
    impl_->drawables.SetLayer(nil);
    if (!impl_->layer) return;
    GpuDevice::Impl& D = *impl_->device.impl_;
    if (D.submitted) impl_->device.Wait(D.submitted);   // drawables still in flight use the set
    [D.queue removeResidencySet:impl_->layer.residencySet];
}

bool GpuPresenter::Attach(void* ca_metal_layer) {
    GpuDevice::Impl& D = *impl_->device.impl_;
    id obj = (__bridge id)ca_metal_layer;
    if (!obj || ![obj isKindOfClass:[CAMetalLayer class]]) return false;
    CAMetalLayer* layer = (CAMetalLayer*)obj;
    if (impl_->layer == layer) return true;
    @autoreleasepool {
        if (!impl_->library) {
            MTL4LibraryDescriptor* ld = [MTL4LibraryDescriptor new];
            ld.source = [NSString stringWithUTF8String:kPresentMsl];
            ld.options = D.compiler->impl_->options;
            ld.name = @"macky.gpu.present";
            NSError* err = nil;
            impl_->library = [D.compiler->impl_->compiler newLibraryWithDescriptor:ld error:&err];
            if (!impl_->library) {
                std::fprintf(stderr, "[gpu] GpuPresenter: shader failed: %s\n",
                             err ? err.localizedDescription.UTF8String : "unknown");
                return false;
            }
            MTL4ArgumentTableDescriptor* ad = [MTL4ArgumentTableDescriptor new];
            ad.maxBufferBindCount = 1;
            ad.maxTextureBindCount = 1;
            ad.maxSamplerStateBindCount = 1;
            ad.label = @"macky.gpu.present";
            impl_->table = [D.device newArgumentTableWithDescriptor:ad error:&err];
            if (!impl_->table) return false;
            GpuSamplerDesc sd;
            sd.u = sd.v = sd.w = GpuAddress::ClampToEdge;
            sd.mag = sd.min = GpuFilter::Nearest;
            impl_->nearest = impl_->device.GetSampler(sd);
            sd.mag = sd.min = GpuFilter::Linear;
            impl_->linear = impl_->device.GetSampler(sd);
            if (!impl_->nearest || !impl_->linear) return false;
        }
        if (impl_->layer) {
            if (D.submitted) impl_->device.Wait(D.submitted);
            [D.queue removeResidencySet:impl_->layer.residencySet];
        }
        layer.device = D.device;
        impl_->layer = layer;
        [D.queue addResidencySet:layer.residencySet];   // Metal 4: drawables are not implicit
        impl_->drawables.SetLayer(layer);
        impl_->drawables.Prefetch();   // the first Present finds its drawable ready
    }
    return true;
}

void GpuPresenter::FitRect(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, GpuScale scale, float out[4]) {
    sw = std::max(1u, sw);
    sh = std::max(1u, sh);
    double w = 0.0, h = 0.0;
    const uint32_t k = std::min(dw / sw, dh / sh);
    if (scale == GpuScale::Integer && k >= 1) {
        w = double(sw) * k;
        h = double(sh) * k;
    } else {
        const double f = std::min(double(dw) / sw, double(dh) / sh);
        w = std::max(1.0, std::floor(sw * f + 0.5));
        h = std::max(1.0, std::floor(sh * f + 0.5));
    }
    out[0] = float(std::floor((dw - w) / 2.0));
    out[1] = float(std::floor((dh - h) / 2.0));
    out[2] = float(w);
    out[3] = float(h);
}

bool GpuPresenter::Present(GpuCommandList* list, const GpuTexture* src, GpuScale scale) {
    Impl& P = *impl_;
    if (!P.layer || !list || !src) return false;
    GpuCommandList::Impl& L = *list->impl_;
    assert(!L.render && "GpuPresenter::Present inside a render pass");
    assert(!L.drawable && "one Present per command list");
    if (L.render || L.drawable) return false;
    @autoreleasepool {
        // Never nextDrawable on the caller's thread (DrawableSource): nil = frame skipped
        // (hidden window, or no drawable in time). The next one is requested right away in the
        // background; it does not depend on this list's Submit.
        id<CAMetalDrawable> drawable = P.drawables.Acquire();
        if (!drawable) return false;
        P.drawables.Prefetch();
        id<MTLTexture> target = drawable.texture;

        __strong id<MTLRenderPipelineState>& pso = P.pipelines[target.pixelFormat];
        if (!pso) {
            MTL4LibraryFunctionDescriptor* vs = [MTL4LibraryFunctionDescriptor new];
            vs.library = P.library;
            vs.name = @"macky_present_vs";
            MTL4LibraryFunctionDescriptor* fs = [MTL4LibraryFunctionDescriptor new];
            fs.library = P.library;
            fs.name = @"macky_present_ps";
            MTL4RenderPipelineDescriptor* pd = [MTL4RenderPipelineDescriptor new];
            pd.vertexFunctionDescriptor = vs;
            pd.fragmentFunctionDescriptor = fs;
            pd.colorAttachments[0].pixelFormat = target.pixelFormat;
            pd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
            NSError* err = nil;
            GpuCompiler::Impl& C = *P.device.impl_->compiler->impl_;
            pso = [C.compiler newRenderPipelineStateWithDescriptor:pd compilerTaskOptions:C.task_options error:&err];
            if (!pso) {
                std::fprintf(stderr, "[gpu] GpuPresenter: pipeline failed: %s\n",
                             err ? err.localizedDescription.UTF8String : "unknown");
                P.pipelines.erase(target.pixelFormat);
                return false;
            }
        }

        L.EndBlit();
        MTL4RenderPassDescriptor* rp = [MTL4RenderPassDescriptor new];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;   // letterbox bars
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.renderTargetWidth = target.width;
        rp.renderTargetHeight = target.height;
        id<MTL4RenderCommandEncoder> enc = [L.cb renderCommandEncoderWithDescriptor:rp];
        L.has_work = true;
        if (!enc) return false;
        L.OpenBarrier(enc, MTLStageVertex | MTLStageFragment);

        float r[4];
        FitRect(src->desc.width, src->desc.height, uint32_t(target.width), uint32_t(target.height), scale, r);
        const MTLViewport vp = {r[0], r[1], r[2], r[3], 0.0, 1.0};
        const GpuSampler* smp = scale == GpuScale::Bilinear ? P.linear : P.nearest;
        [P.table setTexture:ToResourceID(src->resource_id) atIndex:0];
        [P.table setSamplerState:ToResourceID(smp->resource_id) atIndex:0];
        [enc setRenderPipelineState:pso];
        [enc setArgumentTable:P.table atStages:MTLRenderStageFragment];
        [enc setViewport:vp];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        L.drawable = drawable;
        L.drawable_min_duration = P.drawables.MinPresentDuration();
    }
    return true;
}

void GpuPresenter::SetInterval(uint32_t sync_interval) { impl_->drawables.SetInterval(sync_interval); }

void GpuPresenter::SetWindowHidden(int hidden) { impl_->drawables.SetHiddenOverride(hidden); }

GpuPresenter::Stats GpuPresenter::GetStats() const {
    const present::DrawableSource::Stats d = impl_->drawables.GetStats();
    return {d.acquired, d.skipped_hidden, d.skipped_busy, d.waited};
}

} // namespace macky::gpu
