// DirectDraw zero-copy presentation on Metal. See include/macky/ddraw_presenter.hpp.
// Compile with -fobjc-arc (Objective-C++ with ARC, like metal_backend.mm).

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include "macky/ddraw_presenter.hpp"
#include "metal_library.hpp"

#include <unistd.h>

#include <array>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#if !__has_feature(objc_arc)
#error "ddraw_presenter.mm must be compiled with -fobjc-arc"
#endif

namespace macky::ddraw {

namespace {

// Must match DDrawPresentParams in ddraw_present.metal (uint4 members are 16-byte aligned).
struct DDrawPresentParams {
    uint32_t mode;
    uint32_t scaling;
    uint32_t src_width;
    uint32_t src_height;
    uint32_t src_pitch;
    uint32_t bytes_per_pixel;
    uint32_t dst_width;
    uint32_t dst_height;
    uint32_t ckey_enabled;
    uint32_t ckey_low;
    uint32_t ckey_high;
    uint32_t reserved;
    uint32_t mask[4];
    uint32_t shift[4];
    uint32_t maxv[4];
};
static_assert(sizeof(DDrawPresentParams) == 96, "DDrawPresentParams must match the MSL layout");

constexpr uint32_t kModeP8 = 0;
constexpr uint32_t kMode16 = 1;
constexpr uint32_t kModeRGB = 2;
constexpr size_t kPaletteBytes = 256 * sizeof(uint32_t);

const char* const kEmbeddedSource =
    R"MSL(// DirectDraw zero-copy presentation (macky::ddraw::DDrawPresenter).
//
// The guest surface is read straight from a linear MTLBuffer (the surface memory itself when
// it is page aligned, see ddraw_presenter.mm), so no texture upload or format conversion runs
// on the CPU. Pixels are decoded here, after the fetch:
//   mode 0  P8:     8-bit index -> 256-entry palette of PALETTEENTRY (wingdi.h: peRed byte 0,
//                   peGreen byte 1, peBlue byte 2, peFlags byte 3).
//   mode 1  16-bit: raw uint16 decoded with the DDPIXELFORMAT RGB masks (565, 555, any mask).
//   mode 2  24/32:  raw value decoded with the DDPIXELFORMAT masks (X8R8G8B8 = BGRA in memory,
//                   X8B8G8R8 = RGBA in memory, R8G8B8 for 24-bit).
// Channel expansion is exact: c / (2^bits - 1), so 31/31 and 63/63 give 1.0.
// Color key (DDCOLORKEY, ddraw.h): inclusive range on the raw value (the index for P8);
// keyed pixels are discarded and keep the render target clear colour.
// Scaling: 0 nearest (stretch to the target), 1 integer (largest whole factor, centred,
// black letterbox), 2 bilinear (taps are decoded first, then filtered).
//
// DDrawPresentParams must match the C++ struct in ddraw_presenter.mm byte for byte.

#include <metal_stdlib>
using namespace metal;

struct DDrawPresentParams {
    uint mode;            // 0 = P8, 1 = 16-bit, 2 = 24/32-bit
    uint scaling;         // 0 = nearest, 1 = integer, 2 = bilinear
    uint src_width;
    uint src_height;
    uint src_pitch;       // bytes per row of the guest surface
    uint bytes_per_pixel; // 1, 2, 3 or 4
    uint dst_width;
    uint dst_height;
    uint ckey_enabled;
    uint ckey_low;
    uint ckey_high;
    uint reserved;
    uint4 mask;           // r, g, b, unused
    uint4 shift;          // trailing zero count of each mask
    uint4 maxv;           // mask >> shift (2^bits - 1 for contiguous masks)
};

struct DDrawVaryings {
    float4 position [[position]];
};

// Fullscreen triangle without a vertex buffer: ids 0..2 -> (-1,-1), (3,-1), (-1,3).
vertex DDrawVaryings ddraw_present_vertex(uint vid [[vertex_id]]) {
    const float2 uv = float2(float((vid << 1) & 2u), float(vid & 2u));
    DDrawVaryings out;
    out.position = float4(uv * 2.0 - 1.0, 0.0, 1.0);
    return out;
}

// Byte-wise little-endian fetch: works for any pitch and any buffer alignment.
static uint ddraw_fetch(device const uchar* src, constant DDrawPresentParams& p, uint x, uint y) {
    const uint o = y * p.src_pitch + x * p.bytes_per_pixel;
    uint v = uint(src[o]);
    if (p.bytes_per_pixel > 1u) v |= uint(src[o + 1u]) << 8;
    if (p.bytes_per_pixel > 2u) v |= uint(src[o + 2u]) << 16;
    if (p.bytes_per_pixel > 3u) v |= uint(src[o + 3u]) << 24;
    return v;
}

static bool ddraw_keyed(constant DDrawPresentParams& p, uint raw) {
    return p.ckey_enabled != 0u && raw >= p.ckey_low && raw <= p.ckey_high;
}

static float ddraw_channel(uint raw, uint mask, uint shift, uint maxv) {
    if (maxv == 0u) return 0.0;
    return precise::divide(float((raw & mask) >> shift), float(maxv));
}

static float3 ddraw_decode(constant DDrawPresentParams& p, device const uint* palette, uint raw) {
    if (p.mode == 0u) {
        const uint e = palette[raw & 0xFFu];
        return float3(float(e & 0xFFu), float((e >> 8) & 0xFFu), float((e >> 16) & 0xFFu)) / 255.0;
    }
    return float3(ddraw_channel(raw, p.mask.x, p.shift.x, p.maxv.x),
                  ddraw_channel(raw, p.mask.y, p.shift.y, p.maxv.y),
                  ddraw_channel(raw, p.mask.z, p.shift.z, p.maxv.z));
}

fragment float4 ddraw_present_fragment(DDrawVaryings in [[stage_in]],
                                       constant DDrawPresentParams& p [[buffer(0)]],
                                       device const uchar* src [[buffer(1)]],
                                       device const uint* palette [[buffer(2)]]) {
    const uint2 px = uint2(in.position.xy);
    const uint2 src_size = uint2(p.src_width, p.src_height);

    if (p.scaling == 2u) {
        // Bilinear on decoded colours, texel centres at +0.5, edges clamped.
        float2 uv = (float2(px) + 0.5) * float2(src_size) / float2(p.dst_width, p.dst_height) - 0.5;
        uv = clamp(uv, float2(0.0), float2(src_size - 1u));
        const uint2 i0 = uint2(floor(uv));
        const uint2 i1 = min(i0 + 1u, src_size - 1u);
        const float2 t = uv - float2(i0);
        // The nearest tap decides the colour key, so keyed edges stay where nearest puts them.
        const uint2 n = uint2(uv + 0.5);
        if (ddraw_keyed(p, ddraw_fetch(src, p, n.x, n.y))) discard_fragment();

        const uint2 taps[4] = {uint2(i0.x, i0.y), uint2(i1.x, i0.y), uint2(i0.x, i1.y), uint2(i1.x, i1.y)};
        const float weights[4] = {(1.0 - t.x) * (1.0 - t.y), t.x * (1.0 - t.y), (1.0 - t.x) * t.y, t.x * t.y};
        float3 acc = float3(0.0);
        float wsum = 0.0;
        for (uint k = 0u; k < 4u; ++k) {
            const uint raw = ddraw_fetch(src, p, taps[k].x, taps[k].y);
            if (ddraw_keyed(p, raw)) continue; // keyed taps do not bleed into their neighbours
            acc += weights[k] * ddraw_decode(p, palette, raw);
            wsum += weights[k];
        }
        return float4(acc / wsum, 1.0); // wsum > 0: the nearest tap is unkeyed and weighs >= 0.25
    }

    uint2 s;
    if (p.scaling == 1u) {
        // Largest whole factor that fits (at least 1); a source larger than the target is
        // cropped around its centre.
        const uint f = max(1u, min(p.dst_width / p.src_width, p.dst_height / p.src_height));
        const int2 scaled = int2(src_size * f);
        const int2 origin = (int2(p.dst_width, p.dst_height) - scaled) / 2;
        const int2 local = int2(px) - origin;
        if (any(local < 0) || any(local >= scaled)) return float4(0.0, 0.0, 0.0, 1.0);
        s = uint2(local) / f;
    } else {
        // Nearest: exact integer mapping of the target pixel centre onto the source.
        s = ((2u * px + 1u) * src_size) / (2u * uint2(p.dst_width, p.dst_height));
        s = min(s, src_size - 1u);
    }

    const uint raw = ddraw_fetch(src, p, s.x, s.y);
    if (ddraw_keyed(p, raw)) discard_fragment();
    return float4(ddraw_decode(p, palette, raw), 1.0);
}
)MSL";

size_t PageSize() {
    static const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE)); // 16 KB on Apple Silicon
    return page;
}

void MaskToShiftMax(uint32_t mask, uint32_t& shift, uint32_t& maxv) {
    if (mask == 0) {
        shift = 0;
        maxv = 0;
        return;
    }
    shift = static_cast<uint32_t>(__builtin_ctz(mask));
    maxv = mask >> shift;
}

id<MTLLibrary> LoadLibraryFromMetallib(id<MTLDevice> device, NSString* path) {
    if (!path || ![[NSFileManager defaultManager] fileExistsAtPath:path]) return nil;
    NSError* error = nil;
    id<MTLLibrary> lib = OpenOwnMetalLibrary(device, path, &error);
    if (!lib) {
        std::cerr << "[macky-core] ddraw presenter: cannot load " << path.UTF8String << ": "
                  << (error ? error.localizedDescription.UTF8String : "unknown") << "\n";
    }
    return lib;
}

id<MTLLibrary> CompileSource(id<MTLDevice> device, NSString* source, const char* origin) {
    if (!source) return nil;
    NSError* error = nil;
    MTLCompileOptions* options = [[MTLCompileOptions alloc] init];
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:options error:&error];
    if (!lib) {
        std::cerr << "[macky-core] ddraw presenter: cannot compile " << origin << ": "
                  << (error ? error.localizedDescription.UTF8String : "unknown") << "\n";
    }
    return lib;
}

NSString* ReadText(const std::string& path) {
    if (path.empty()) return nil;
    return [NSString stringWithContentsOfFile:[NSString stringWithUTF8String:path.c_str()]
                                     encoding:NSUTF8StringEncoding
                                        error:nil];
}

// Precompiled metallib first (no shader compilation at play time); runtime compilation is a
// development fallback until CMake builds macky_ddraw_present.metallib.
id<MTLLibrary> LoadPresentLibrary(id<MTLDevice> device) {
    if (const char* env = std::getenv("MACKY_DDRAW_METALLIB_PATH"); env && *env) {
        if (id<MTLLibrary> lib = LoadLibraryFromMetallib(device, [NSString stringWithUTF8String:env])) return lib;
    }
#ifdef MACKY_DDRAW_METALLIB_PATH
    if (id<MTLLibrary> lib = LoadLibraryFromMetallib(device, @MACKY_DDRAW_METALLIB_PATH)) return lib;
#endif
    if (id<MTLLibrary> lib = LoadLibraryFromMetallib(
            device, [[NSBundle mainBundle] pathForResource:@"macky_ddraw_present" ofType:@"metallib"])) {
        return lib;
    }
    if (const char* env = std::getenv("MACKY_DDRAW_METAL_SOURCE"); env && *env) {
        if (id<MTLLibrary> lib = CompileSource(device, ReadText(env), env)) return lib;
    }
    {
        std::string here = __FILE__;
        const size_t slash = here.find_last_of('/');
        if (slash != std::string::npos) {
            const std::string path = here.substr(0, slash) + "/shaders/ddraw_present.metal";
            if (NSString* src = ReadText(path)) {
                if (id<MTLLibrary> lib = CompileSource(device, src, path.c_str())) return lib;
            }
        }
    }
    return CompileSource(device, [NSString stringWithUTF8String:kEmbeddedSource], "embedded ddraw_present.metal");
}

} // namespace

struct DDrawPresenter::Impl {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLRenderPipelineState> pipeline = nil;
    CAMetalLayer* layer = nil;

    id<MTLBuffer> palette = nil;   // 256 PALETTEENTRY, shared storage
    id<MTLBuffer> staging = nil;   // copy path, reused while large enough
    // bytesNoCopy wrappers of guest memory, keyed by (ptr, len), least recently used evicted.
    // A Flip() chain alternates 2 (or 3) addresses: each gets its wrapper once and keeps it.
    struct ZeroCopySlot {
        id<MTLBuffer> buffer = nil;
        const void* ptr = nullptr;
        size_t len = 0;
        uint64_t last_use = 0;
    };
    static constexpr size_t kZeroCopySlots = 4;
    std::array<ZeroCopySlot, kZeroCopySlots> zero_copy{};
    uint64_t zero_copy_clock = 0;
    id<MTLBuffer> bound = nil;     // the surface the next present reads
    bool last_zero_copy = false;

    id<MTLTexture> target = nil;   // headless render target, reused while the size holds
    id<MTLCommandBuffer> last_cb = nil;

    DDrawPresentParams params{};
    PresenterStats stats;

    // Wrapper for (ptr, len): a cached one, or a new one in the empty / least recently used slot.
    // nil when Metal refuses the memory (the caller falls back to the copy path).
    id<MTLBuffer> ZeroCopyBuffer(const void* ptr, size_t len) {
        ++zero_copy_clock;
        ZeroCopySlot* victim = &zero_copy[0];
        for (ZeroCopySlot& slot : zero_copy) {
            if (slot.buffer && slot.ptr == ptr && slot.len == len) {
                slot.last_use = zero_copy_clock;
                return slot.buffer;
            }
            if (!slot.buffer) {
                if (victim->buffer) victim = &slot;
            } else if (victim->buffer && slot.last_use < victim->last_use) {
                victim = &slot;
            }
        }
        // deallocator nil: the guest owns the memory (see the header contract). An evicted
        // wrapper that a committed frame still uses stays alive through that command buffer.
        id<MTLBuffer> buf = [device newBufferWithBytesNoCopy:const_cast<void*>(ptr)
                                                      length:len
                                                     options:MTLResourceStorageModeShared
                                                 deallocator:nil];
        ++stats.zero_copy_cache_misses;
        if (!buf) return nil;
        *victim = ZeroCopySlot{buf, ptr, len, zero_copy_clock};
        return buf;
    }

    // CPU writes to shared buffers the GPU may still be reading wait for the last frame.
    void WaitForGpu() {
        if (last_cb) {
            [last_cb waitUntilCompleted];
            last_cb = nil;
        }
    }

    bool Setup(id<MTLDevice> dev) {
        device = dev;
        if (!device) return false;
        queue = [device newCommandQueue];
        id<MTLLibrary> lib = LoadPresentLibrary(device);
        if (!queue || !lib) return false;
        id<MTLFunction> vs = [lib newFunctionWithName:@"ddraw_present_vertex"];
        id<MTLFunction> fs = [lib newFunctionWithName:@"ddraw_present_fragment"];
        if (!vs || !fs) {
            std::cerr << "[macky-core] ddraw presenter: library lacks ddraw_present_vertex/fragment\n";
            return false;
        }
        MTLRenderPipelineDescriptor* d = [[MTLRenderPipelineDescriptor alloc] init];
        d.label = @"ddraw_present";
        d.vertexFunction = vs;
        d.fragmentFunction = fs;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        NSError* error = nil;
        pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
        if (!pipeline) {
            std::cerr << "[macky-core] ddraw presenter pipeline: "
                      << (error ? error.localizedDescription.UTF8String : "unknown") << "\n";
            return false;
        }
        palette = [device newBufferWithLength:kPaletteBytes options:MTLResourceStorageModeShared];
        if (!palette) return false;
        std::memset(palette.contents, 0, kPaletteBytes);
        return true;
    }

    void Encode(id<MTLCommandBuffer> cb, id<MTLTexture> dst, ScalingMode mode) {
        params.scaling = static_cast<uint32_t>(mode);
        params.dst_width = static_cast<uint32_t>(dst.width);
        params.dst_height = static_cast<uint32_t>(dst.height);

        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = dst;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pipeline];
        [enc setFragmentBytes:&params length:sizeof(params) atIndex:0];
        [enc setFragmentBuffer:bound offset:0 atIndex:1];
        [enc setFragmentBuffer:palette offset:0 atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }
};

DDrawPresenter::DDrawPresenter() : impl_(std::make_unique<Impl>()) {}

DDrawPresenter::~DDrawPresenter() {
    if (impl_) impl_->WaitForGpu(); // the zero-copy buffer must not outlive a frame in flight
}

bool DDrawPresenter::InitializeHeadless() {
    @autoreleasepool {
        if (!impl_->Setup(MTLCreateSystemDefaultDevice())) {
            impl_ = std::make_unique<Impl>();
            return false;
        }
    }
    return true;
}

bool DDrawPresenter::InitializeForLayer(void* ca_metal_layer) {
    if (!ca_metal_layer) return false;
    @autoreleasepool {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)ca_metal_layer;
        id<MTLDevice> dev = layer.device ? layer.device : MTLCreateSystemDefaultDevice();
        if (!impl_->Setup(dev)) {
            impl_ = std::make_unique<Impl>();
            return false;
        }
        layer.device = dev;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = YES;
        impl_->layer = layer;
    }
    return true;
}

bool DDrawPresenter::IsReady() const {
    return impl_->pipeline != nil;
}

void DDrawPresenter::SetPalette(const uint32_t entries[256]) {
    if (!impl_->palette || !entries) return;
    impl_->WaitForGpu();
    std::memcpy(impl_->palette.contents, entries, kPaletteBytes);
}

void DDrawPresenter::SetColorKey(bool enabled, uint32_t low, uint32_t high) {
    impl_->params.ckey_enabled = enabled ? 1u : 0u;
    impl_->params.ckey_low = low;
    impl_->params.ckey_high = high;
}

bool DDrawPresenter::UploadOrBindSurface(const void* pixels, uint32_t width, uint32_t height, uint32_t pitch,
                                         uint32_t bpp, uint32_t r_mask, uint32_t g_mask, uint32_t b_mask) {
    Impl& s = *impl_;
    if (!s.device || !pixels || width == 0 || height == 0) return false;
    uint32_t mode = 0;
    switch (bpp) {
    case 8: mode = kModeP8; break;
    case 16: mode = kMode16; break;
    case 24:
    case 32: mode = kModeRGB; break;
    default: return false;
    }
    const uint32_t bytes_pp = bpp / 8;
    if (static_cast<uint64_t>(pitch) < static_cast<uint64_t>(width) * bytes_pp) return false;
    // A 16/24/32-bit surface without masks has no defined decoding; refuse rather than guess.
    if (mode != kModeP8 && (r_mask | g_mask | b_mask) == 0) return false;

    // Last row only needs width * bytes_pp, but the guest allocation spans pitch * height.
    const size_t len = static_cast<size_t>(pitch) * height;
    const size_t page = PageSize();
    const bool aligned = (reinterpret_cast<uintptr_t>(pixels) % page) == 0 && (len % page) == 0;

    @autoreleasepool {
        id<MTLBuffer> wrapped = aligned ? s.ZeroCopyBuffer(pixels, len) : nil;
        if (wrapped) {
            s.bound = wrapped;
            s.last_zero_copy = true;
            ++s.stats.zero_copy_binds;
        } else {
            s.WaitForGpu();
            if (!s.staging || s.staging.length < len) {
                s.staging = [s.device newBufferWithLength:len options:MTLResourceStorageModeShared];
                if (!s.staging) return false;
                ++s.stats.staging_allocations;
            }
            std::memcpy(s.staging.contents, pixels, len);
            s.bound = s.staging;
            s.last_zero_copy = false;
            ++s.stats.copy_uploads;
        }
    }

    DDrawPresentParams& p = s.params;
    p.mode = mode;
    p.src_width = width;
    p.src_height = height;
    p.src_pitch = pitch;
    p.bytes_per_pixel = bytes_pp;
    const uint32_t masks[3] = {r_mask, g_mask, b_mask};
    for (int i = 0; i < 3; ++i) {
        p.mask[i] = mode == kModeP8 ? 0 : masks[i];
        MaskToShiftMax(p.mask[i], p.shift[i], p.maxv[i]);
    }
    p.mask[3] = p.shift[3] = p.maxv[3] = 0;
    return true;
}

bool DDrawPresenter::LastUploadWasZeroCopy() const {
    return impl_->last_zero_copy;
}

void DDrawPresenter::DetachSurface() {
    Impl& s = *impl_;
    s.WaitForGpu(); // a frame in flight may still read the memory the caller is about to free
    s.bound = nil;
    s.last_zero_copy = false;
    s.zero_copy.fill(Impl::ZeroCopySlot{});
    ++s.stats.detaches;
}

bool DDrawPresenter::HasBoundSurface() const {
    return impl_->bound != nil;
}

uint64_t DDrawPresenter::ZeroCopyCacheMissCount() const {
    return impl_->stats.zero_copy_cache_misses;
}

bool DDrawPresenter::PresentToTexture(uint32_t dst_w, uint32_t dst_h, ScalingMode mode, std::vector<uint32_t>& out_rgba) {
    Impl& s = *impl_;
    if (!s.pipeline || !s.bound || dst_w == 0 || dst_h == 0) return false;
    @autoreleasepool {
        if (!s.target || s.target.width != dst_w || s.target.height != dst_h) {
            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:dst_w
                                                                                         height:dst_h
                                                                                      mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget;
            td.storageMode = MTLStorageModeShared;
            s.target = [s.device newTextureWithDescriptor:td];
            if (!s.target) return false;
        }
        id<MTLCommandBuffer> cb = [s.queue commandBuffer];
        s.Encode(cb, s.target, mode);
        [cb commit];
        [cb waitUntilCompleted];
        s.last_cb = nil;
        if (cb.status != MTLCommandBufferStatusCompleted) return false;

        out_rgba.resize(static_cast<size_t>(dst_w) * dst_h);
        [s.target getBytes:out_rgba.data()
               bytesPerRow:dst_w * 4u
                fromRegion:MTLRegionMake2D(0, 0, dst_w, dst_h)
               mipmapLevel:0];
        for (uint32_t& px : out_rgba) { // BGRA -> RGBA (swap bytes 0 and 2)
            px = (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) | ((px & 0x000000FFu) << 16);
        }
    }
    ++s.stats.frames;
    return true;
}

bool DDrawPresenter::PresentToLayer(ScalingMode mode) {
    Impl& s = *impl_;
    if (!s.pipeline || !s.layer || !s.bound) return false;
    @autoreleasepool {
        CGSize size = s.layer.drawableSize;
        if (size.width < 1 || size.height < 1) {
            const CGFloat scale = s.layer.contentsScale;
            s.layer.drawableSize = CGSizeMake(s.layer.bounds.size.width * scale, s.layer.bounds.size.height * scale);
        }
        id<CAMetalDrawable> drawable = [s.layer nextDrawable];
        if (!drawable) return false;
        id<MTLCommandBuffer> cb = [s.queue commandBuffer];
        s.Encode(cb, drawable.texture, mode);
        [cb presentDrawable:drawable];
        [cb commit];
        s.last_cb = cb;
    }
    ++s.stats.frames;
    return true;
}

const PresenterStats& DDrawPresenter::Stats() const {
    return impl_->stats;
}

const char* DDrawPresenter::EmbeddedShaderSource() {
    return kEmbeddedSource;
}

} // namespace macky::ddraw
