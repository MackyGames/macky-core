// render_core/gpu/ over Metal 4 (macOS 26+). Objective-C++ with ARC (-fobjc-arc).
// Design: docs/dxmt-metal4-estudio.md, section 2.
//
// - One MTL4CommandQueue, kFramesInFlight MTL4CommandAllocators (one per frame slot).
// - One MTLSharedEvent as the only timeline: Submit signals ++value, Wait waits on it.
//   Everything that must outlive the GPU (ring blocks, destroyed resources, readback
//   staging) is released when the event passes its value.
// - One long-lived MTLResidencySet attached to the queue: every buffer, texture and
//   ring block enters on creation and leaves on deferred release.
// - MTL4ArgumentTable per stage (vertex, fragment); vertex streams use dynamic strides.
// - Metal 4 does not track hazards: every encoder opens with a conservative queue
//   barrier (all prior work -> this encoder's stages). Tighten with Metal System Trace.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "macky/gpu/gpu_device.hpp"

#include <algorithm>
#include <cassert>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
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

struct BufferImpl : GpuBuffer {
    id<MTLBuffer> buf;
};

struct TextureImpl : GpuTexture {
    id<MTLTexture> tex;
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
        case GpuFormat::Invalid: break;
    }
    return MTLPixelFormatInvalid;
}

// Bytes per pixel for uncompressed formats; 0 for block-compressed / depth.
uint32_t BytesPerPixel(GpuFormat f) {
    switch (f) {
        case GpuFormat::R8Uint: return 1;
        case GpuFormat::R16Uint:
        case GpuFormat::R16Float: return 2;
        case GpuFormat::BGRA8:
        case GpuFormat::BGRA8_sRGB:
        case GpuFormat::RGBA8:
        case GpuFormat::RGBA8_sRGB:
        case GpuFormat::RG16Float:
        case GpuFormat::R32Float:
        case GpuFormat::BGR10A2Unorm:
        case GpuFormat::RGB10A2Unorm: return 4;
        case GpuFormat::RGBA16Float: return 8;
        case GpuFormat::RGBA32Float: return 16;
        default: return 0;
    }
}

bool HasStencil(GpuFormat f) { return f == GpuFormat::D32Float_S8; }

MTLVertexFormat ToMtlVertexFormat(GpuVertexFormat f) {
    switch (f) {
        case GpuVertexFormat::Float1: return MTLVertexFormatFloat;
        case GpuVertexFormat::Float2: return MTLVertexFormatFloat2;
        case GpuVertexFormat::Float3: return MTLVertexFormatFloat3;
        case GpuVertexFormat::Float4: return MTLVertexFormatFloat4;
        case GpuVertexFormat::UChar4N_BGRA: return MTLVertexFormatUChar4Normalized_BGRA;
        case GpuVertexFormat::UChar4N: return MTLVertexFormatUChar4Normalized;
        case GpuVertexFormat::UChar4: return MTLVertexFormatUChar4;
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

// Metal only has three border colors. border_rgba is 0xAARRGGBB (D3DCOLOR); any other
// value falls to the nearest of the three by alpha and luminance. Open deviation:
// arbitrary border colors need a shader-side clamp.
MTLSamplerBorderColor ToMtlBorder(uint32_t argb) {
    const uint32_t a = argb >> 24;
    if (a < 0x80) return MTLSamplerBorderColorTransparentBlack;
    const uint32_t r = (argb >> 16) & 0xFF, g = (argb >> 8) & 0xFF, b = argb & 0xFF;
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

constexpr MTLStages kAllWork = MTLStageVertex | MTLStageFragment | MTLStageDispatch | MTLStageBlit;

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
};

// ================================================================================================
// Device state
// ================================================================================================

struct GpuDevice::Impl {
    id<MTLDevice> device;
    id<MTL4CommandQueue> queue;
    id<MTL4CommandAllocator> allocators[kFramesInFlight];
    GpuTimeline slot_fence[kFramesInFlight] = {};
    uint32_t slot = 0;
    bool frame_started = false;

    id<MTLSharedEvent> event;
    GpuTimeline submitted = 0;

    id<MTLResidencySet> residency;
    bool residency_dirty = false;

    std::map<uint64_t, BufferRange> ranges;   // gpu base address -> buffer (resolves ring/buffer addresses)

    std::unique_ptr<GpuRingBuffer> ring;
    std::unique_ptr<GpuCompiler> compiler;
    std::vector<std::unique_ptr<GpuCommandList>> lists;   // all lists ever created
    std::vector<GpuCommandList*> free_lists;

    std::vector<std::unique_ptr<BufferImpl>> buffers;
    std::vector<std::unique_ptr<TextureImpl>> textures;
    std::deque<Deferred> deferred;
    std::deque<PendingReadback> readbacks;

    std::unordered_map<uint64_t, std::vector<std::unique_ptr<SamplerImpl>>> samplers;
    std::unordered_map<uint64_t, std::vector<std::unique_ptr<GpuDepthStencilState>>> depth_states;

    GpuTimeline Completed() const { return event.signaledValue; }

    void AddResident(id<MTLAllocation> a) {
        [residency addAllocation:a];
        residency_dirty = true;
    }
    void RemoveResident(id<MTLAllocation> a) {
        [residency removeAllocation:a];
        residency_dirty = true;
    }
    void AddRange(id<MTLBuffer> b) {
        BufferRange r;
        r.buf = b;
        r.size = b.length;
        ranges[b.gpuAddress] = r;
    }
    void RemoveRange(id<MTLBuffer> b) { ranges.erase(b.gpuAddress); }

    // Resolves a GPU address to (buffer, offset). nil if it does not belong to us.
    id<MTLBuffer> Resolve(uint64_t addr, size_t* offset) const {
        auto it = ranges.upper_bound(addr);
        if (it == ranges.begin()) return nil;
        --it;
        if (addr - it->first >= it->second.size) return nil;
        *offset = static_cast<size_t>(addr - it->first);
        return it->second.buf;
    }

    void ReleaseBuffer(BufferImpl* b);
    void ReleaseTexture(TextureImpl* t);
    void ProcessCompleted();
    void BeginFrame();
};

// ================================================================================================
// GpuRingBuffer
// ================================================================================================

struct GpuRingBuffer::Impl {
    GpuDevice::Impl* dev = nullptr;
    std::vector<std::unique_ptr<RingBlock>> all;
    RingBlock* current = nullptr;
    std::vector<RingBlock*> used;      // touched since the last Retire
    std::deque<RingBlock*> retired;    // waiting for the GPU (monotonic retire_at)
    std::vector<RingBlock*> free;

    RingBlock* NewBlock(size_t size) {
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
        const GpuTimeline done = dev->Completed();
        while (!retired.empty() && retired.front()->retire_at <= done) {
            RingBlock* b = retired.front();
            retired.pop_front();
            if (b->size == kBlockSize) {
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

    GpuAllocation Allocate(size_t bytes, size_t align) {
        if (align == 0) align = 1;
        if (bytes == 0) bytes = 1;
        Recycle();
        if (current) {
            const size_t off = AlignUp(current->offset, align);
            if (off + bytes <= current->size) {
                current->offset = off + bytes;
                return {current->cpu + off, current->gpu + off};
            }
        }
        if (bytes > kBlockSize) {
            RingBlock* b = NewBlock(AlignUp(bytes, 4096));
            b->offset = b->size;
            used.push_back(b);
            return {b->cpu, b->gpu};
        }
        if (!free.empty()) {
            current = free.back();
            free.pop_back();
        } else {
            current = NewBlock(kBlockSize);
        }
        used.push_back(current);
        current->offset = bytes;
        return {current->cpu, current->gpu};   // block base is page aligned (>= 256)
    }

    void Retire(GpuTimeline t) {
        for (RingBlock* b : used) {
            b->retire_at = t;
            retired.push_back(b);
        }
        used.clear();
        current = nullptr;
    }
};

GpuRingBuffer::GpuRingBuffer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
GpuRingBuffer::~GpuRingBuffer() = default;
GpuAllocation GpuRingBuffer::Allocate(size_t bytes, size_t align) { return impl_->Allocate(bytes, align); }
void GpuRingBuffer::Retire(GpuTimeline t) { impl_->Retire(t); }
size_t GpuRingBuffer::BlockCount() const { return impl_->all.size(); }
size_t GpuRingBuffer::FreeBlockCount() const {
    impl_->Recycle();
    return impl_->free.size();
}

// ================================================================================================
// GpuCompiler
// ================================================================================================

struct GpuCompiler::Impl {
    GpuDevice::Impl* dev = nullptr;
    id<MTL4Compiler> compiler;
    MTLCompileOptions* options;
    std::unordered_map<uint64_t, std::unique_ptr<GpuShader>> shaders;
    std::unordered_map<uint64_t, std::vector<std::unique_ptr<GpuPipeline>>> pipelines;
    size_t pipeline_count = 0;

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
};

GpuCompiler::GpuCompiler(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
GpuCompiler::~GpuCompiler() = default;

GpuShader* GpuCompiler::CompileMsl(const std::string& msl, const char* entry, uint64_t hash) {
    @autoreleasepool {
        auto it = impl_->shaders.find(hash);
        if (it != impl_->shaders.end()) return it->second.get();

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
        auto sh = std::make_unique<GpuShader>();
        sh->hash = hash;
        sh->library = lib;
        sh->entry = name;
        GpuShader* out = sh.get();
        impl_->shaders.emplace(hash, std::move(sh));
        return out;
    }
}

GpuPipeline* GpuCompiler::GetPipeline(const GpuPipelineDesc& desc) {
    @autoreleasepool {
        const uint64_t key = HashBytesFnv1a(&desc, sizeof(desc));
        auto& bucket = impl_->pipelines[key];
        for (auto& p : bucket) {
            if (p->desc == desc) return p.get();
        }

        auto vs = impl_->shaders.find(desc.vertex_shader);
        if (vs == impl_->shaders.end()) {
            std::fprintf(stderr, "[gpu] GetPipeline: vertex shader %016llx not compiled\n",
                         static_cast<unsigned long long>(desc.vertex_shader));
            return nullptr;
        }
        GpuShader* fs = nullptr;
        if (desc.fragment_shader != 0) {
            auto f = impl_->shaders.find(desc.fragment_shader);
            if (f == impl_->shaders.end()) {
                std::fprintf(stderr, "[gpu] GetPipeline: fragment shader %016llx not compiled\n",
                             static_cast<unsigned long long>(desc.fragment_shader));
                return nullptr;
            }
            fs = f->second.get();
        }

        MTL4RenderPipelineDescriptor* pd = [MTL4RenderPipelineDescriptor new];
        pd.vertexFunctionDescriptor = impl_->FunctionDesc(vs->second.get(), desc.specialization);
        if (fs) {
            pd.fragmentFunctionDescriptor = impl_->FunctionDesc(fs, desc.specialization);
        } else {
            pd.rasterizationEnabled = NO;
        }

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

        for (uint32_t i = 0; i < desc.color_count && i < 4; ++i) {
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

        NSError* err = nil;
        id<MTLRenderPipelineState> pso = [impl_->compiler newRenderPipelineStateWithDescriptor:pd
                                                                          compilerTaskOptions:nil
                                                                                        error:&err];
        if (!pso) {
            std::fprintf(stderr, "[gpu] GetPipeline failed: %s\n",
                         err ? err.localizedDescription.UTF8String : "unknown");
            return nullptr;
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

size_t GpuCompiler::PrecompiledCount() const { return impl_->pipeline_count; }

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
    GpuPipeline* pipeline = nullptr;
    MTLStages pending_after = 0;
    MTLStages pending_before = 0;
    std::vector<PendingReadback> readbacks;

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

    void EnsureBlit() {
        assert(!render && "transfer commands are not allowed inside a render pass");
        if (blit) return;
        blit = [cb computeCommandEncoder];
        OpenBarrier(blit, MTLStageBlit | MTLStageDispatch);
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
        for (uint32_t i = 0; i < d.color_count && i < 4; ++i) {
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
        L.render = [L.cb renderCommandEncoderWithDescriptor:rp];
        assert(L.render && "renderCommandEncoderWithDescriptor failed");
    }
    L.OpenBarrier(L.render, MTLStageVertex | MTLStageFragment);
    [L.render setArgumentTable:L.vtable atStages:MTLRenderStageVertex];
    [L.render setArgumentTable:L.ftable atStages:MTLRenderStageFragment];
    L.pipeline = nullptr;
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
    if (stages & kStageFragment) [impl_->ftable setAddress:gpu_address atIndex:slot];
}

void GpuCommandList::SetTexture(uint8_t stages, uint32_t slot, const GpuTexture* tex) {
    assert(slot < kMaxTextureSlots && tex);
    const MTLResourceID id = ToResourceID(tex->resource_id);
    if (stages & kStageVertex) [impl_->vtable setTexture:id atIndex:slot];
    if (stages & kStageFragment) [impl_->ftable setTexture:id atIndex:slot];
}

void GpuCommandList::SetSampler(uint8_t stages, uint32_t slot, const GpuSampler* s) {
    assert(slot < kMaxSamplerSlots && s);
    const MTLResourceID id = ToResourceID(s->resource_id);
    if (stages & kStageVertex) [impl_->vtable setSamplerState:id atIndex:slot];
    if (stages & kStageFragment) [impl_->ftable setSamplerState:id atIndex:slot];
}

void GpuCommandList::Draw(uint32_t first, uint32_t count, uint32_t instances) {
    assert(impl_->render && impl_->pipeline);
    [impl_->render drawPrimitives:impl_->pipeline->primitive
                      vertexStart:first
                      vertexCount:count
                    instanceCount:instances];
}

void GpuCommandList::DrawIndexed(uint64_t index_address, bool index32, uint32_t count, int32_t base_vertex,
                                 uint32_t instances) {
    assert(impl_->render && impl_->pipeline);
    [impl_->render drawIndexedPrimitives:impl_->pipeline->primitive
                              indexCount:count
                               indexType:index32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                             indexBuffer:index_address
                       indexBufferLength:static_cast<NSUInteger>(count) * (index32 ? 4u : 2u)
                           instanceCount:instances
                              baseVertex:base_vertex
                            baseInstance:0];
}

void GpuCommandList::EndRenderPass() {
    if (!impl_->render) return;
    [impl_->render endEncoding];
    impl_->render = nil;
    impl_->pipeline = nullptr;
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

void GpuCommandList::CopyBuffer(uint64_t dst, uint64_t src, size_t bytes) {
    size_t doff = 0, soff = 0;
    id<MTLBuffer> dbuf = impl_->dev->Resolve(dst, &doff);
    id<MTLBuffer> sbuf = impl_->dev->Resolve(src, &soff);
    assert(dbuf && sbuf && "CopyBuffer: address is not a GPU allocation of this device");
    if (!dbuf || !sbuf) return;
    impl_->EnsureBlit();
    [impl_->blit copyFromBuffer:sbuf sourceOffset:soff toBuffer:dbuf destinationOffset:doff size:bytes];
}

void GpuCommandList::ReadbackTexture(GpuTexture* tex, void* dst, size_t dst_pitch) {
    assert(tex && dst);
    const uint32_t bpp = BytesPerPixel(tex->desc.format);
    assert(bpp && "ReadbackTexture: compressed/depth formats are not supported");
    if (!bpp) return;
    const uint32_t w = tex->desc.width, h = tex->desc.height;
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
    [impl_->blit copyFromTexture:static_cast<TextureImpl*>(tex)->tex
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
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
    }
    // Also carried to the next encoder as a queue barrier.
    impl_->pending_after |= after;
    impl_->pending_before |= before;
}

GpuRingBuffer& GpuCommandList::Ring() { return *impl_->dev->ring; }

// ================================================================================================
// GpuDevice
// ================================================================================================

void GpuDevice::Impl::ReleaseBuffer(BufferImpl* b) {
    RemoveResident(b->buf);
    RemoveRange(b->buf);
    buffers.erase(std::remove_if(buffers.begin(), buffers.end(),
                                 [b](const std::unique_ptr<BufferImpl>& p) { return p.get() == b; }),
                  buffers.end());
}

void GpuDevice::Impl::ReleaseTexture(TextureImpl* t) {
    RemoveResident(t->tex);
    textures.erase(std::remove_if(textures.begin(), textures.end(),
                                  [t](const std::unique_ptr<TextureImpl>& p) { return p.get() == t; }),
                   textures.end());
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
    }
    ring->impl_->Recycle();
    if (residency_dirty) {
        [residency commit];   // only removals of GPU-retired allocations or additions
        residency_dirty = false;
    }
}

void GpuDevice::Impl::BeginFrame() {
    if (frame_started) slot = (slot + 1) % kFramesInFlight;
    frame_started = true;
    const GpuTimeline fence = slot_fence[slot];
    if (fence > Completed()) {
        while (![event waitUntilSignaledValue:fence timeoutMS:5000]) {
            std::fprintf(stderr, "[gpu] BeginFrame: still waiting for timeline %llu\n",
                         static_cast<unsigned long long>(fence));
        }
    }
    [allocators[slot] reset];
    ProcessCompleted();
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
        for (uint32_t i = 0; i < kFramesInFlight; ++i) {
            I.allocators[i] = [dev newCommandAllocator];
            if (!I.allocators[i]) return nullptr;
        }
        I.event = [dev newSharedEvent];
        I.event.signaledValue = 0;
        I.event.label = @"macky.gpu.timeline";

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

        auto ci = std::make_unique<GpuCompiler::Impl>();
        ci->dev = &I;
        MTL4CompilerDescriptor* cd = [MTL4CompilerDescriptor new];
        cd.label = @"macky.gpu.compiler";
        ci->compiler = [dev newCompilerWithDescriptor:cd error:&err];
        if (!ci->compiler) {
            std::fprintf(stderr, "[gpu] newCompiler failed: %s\n",
                         err ? err.localizedDescription.UTF8String : "unknown");
            return nullptr;
        }
        ci->options = [MTLCompileOptions new];
        ci->options.mathMode = MTLMathModeSafe;   // acción A3: IEEE semantics like D3D
        I.compiler.reset(new GpuCompiler(std::move(ci)));

        auto ri = std::make_unique<GpuRingBuffer::Impl>();
        ri->dev = &I;
        I.ring.reset(new GpuRingBuffer(std::move(ri)));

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

GpuTexture* GpuDevice::CreateTexture(const GpuTextureDesc& d) {
    Impl& I = *impl_;
    @autoreleasepool {
        MTLTextureDescriptor* td = [MTLTextureDescriptor new];
        switch (d.type) {
            case GpuTextureType::Tex2D:
                td.textureType = d.sample_count > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
                break;
            case GpuTextureType::Tex2DArray:
                td.textureType = MTLTextureType2DArray;
                td.arrayLength = std::max(1u, d.depth);
                break;
            case GpuTextureType::Cube: td.textureType = MTLTextureTypeCube; break;
            case GpuTextureType::Tex3D:
                td.textureType = MTLTextureType3D;
                td.depth = std::max(1u, d.depth);
                break;
        }
        td.pixelFormat = ToMtlFormat(d.format);
        if (td.pixelFormat == MTLPixelFormatInvalid) return nullptr;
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
        // TODO(gpu): srgb_view (MTLTextureUsagePixelFormatView + second resource id) is pending.

        auto t = std::make_unique<TextureImpl>();
        t->tex = [I.device newTextureWithDescriptor:td];
        if (!t->tex) return nullptr;
        t->resource_id = t->tex.gpuResourceID._impl;
        t->desc = d;
        I.AddResident(t->tex);
        I.textures.push_back(std::move(t));
        return I.textures.back().get();
    }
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
        if (!li->vtable || !li->ftable) {
            std::fprintf(stderr, "[gpu] newArgumentTable failed: %s\n",
                         err ? err.localizedDescription.UTF8String : "unknown");
            return nullptr;
        }
        I.lists.emplace_back(new GpuCommandList(std::move(li)));
        list = I.lists.back().get();
    }
    GpuCommandList::Impl& L = *list->impl_;
    L.cb = [I.device newCommandBuffer];
    [L.cb beginCommandBufferWithAllocator:I.allocators[I.slot]];
    L.pending_after = 0;
    L.pending_before = 0;
    L.pipeline = nullptr;
    return list;
}

GpuTimeline GpuDevice::Submit(GpuCommandList* list) {
    Impl& I = *impl_;
    assert(list);
    GpuCommandList::Impl& L = *list->impl_;
    if (L.render) {
        [L.render endEncoding];
        L.render = nil;
    }
    L.EndBlit();
    [L.cb endCommandBuffer];
    if (I.residency_dirty) {
        [I.residency commit];
        I.residency_dirty = false;
    }
    id<MTL4CommandBuffer> bufs[1] = {L.cb};
    [I.queue commit:bufs count:1];
    const GpuTimeline t = ++I.submitted;
    [I.queue signalEvent:I.event value:t];
    I.slot_fence[I.slot] = t;
    I.ring->Retire(t);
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

void GpuDevice::Wait(GpuTimeline t) {
    Impl& I = *impl_;
    assert(t <= I.submitted && "Wait on a timeline value that was never submitted");
    if (t > I.submitted) t = I.submitted;
    while (![I.event waitUntilSignaledValue:t timeoutMS:5000]) {
        std::fprintf(stderr, "[gpu] Wait: still waiting for timeline %llu (completed %llu)\n",
                     static_cast<unsigned long long>(t), static_cast<unsigned long long>(I.Completed()));
    }
    I.ProcessCompleted();
}

std::string GpuDevice::Name() const { return impl_->device.name.UTF8String; }
uint64_t GpuDevice::RecommendedWorkingSet() const { return impl_->device.recommendedMaxWorkingSetSize; }
bool GpuDevice::SupportsBC() const { return impl_->device.supportsBCTextureCompression; }
size_t GpuDevice::PendingDestroyCount() const { return impl_->deferred.size(); }

} // namespace macky::gpu
