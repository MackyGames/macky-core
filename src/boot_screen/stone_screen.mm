#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include "macky/stone_screen.hpp"
#include "stone_fracture.hpp"
#include "stone_shaders.hpp"

#include <algorithm>
#include <mutex>
#include <cmath>
#include <cstring>
#include <simd/simd.h>

namespace macky::boot_screen {
namespace {

constexpr double kOpenSeconds = 2.2, kOpenCalmSeconds = 0.8;
constexpr float kPieceDepth = 0.032f;
constexpr double kThere = -1e18; // a piece still in the wall
constexpr int kMaxStages = 16;
constexpr int kGrit = 260;
constexpr NSUInteger kFrames = 3;

// Layouts shared with stone_shaders.hpp.
struct Uniforms {
    simd_float4 bar;
    simd_float4 seg[kMaxStages];
    simd_float2 origin;
    float aspect, px;
    float progress, time, opening, breath;
    float hero_aspect, hero_ready, hero_alpha, calm;
    float text_top, text_height, pt;
    int segments;
};
struct Vertex {
    float x, y, z, nx, ny;
    uint32_t shard;
};
struct Piece {
    simd_float4 offset, axis;
    simd_float2 center, tilt;
    float fade, hidden;
    simd_float2 pad;
};
struct GpuCrack {
    simd_float2 a, b;
    float ta, tb, width;
};

float Smooth(float a, float b, float x) {
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}

// Points from the bottom of the window.
constexpr float kBarBottom = 86, kBarHeight = 13, kTextTop = 142, kTextBottom = 44, kQuiet = 158;

void DrawLine(CGContextRef ctx, const std::string& text, CGFloat size, bool strong, CGFloat cx, CGFloat y, CGFloat max_w, CGFloat s) {
    NSString* str = text.empty() ? nil : [NSString stringWithUTF8String:text.c_str()];
    if (!str) return;
    CTFontRef font = CTFontCreateWithName(strong ? CFSTR("Optima-Bold") : CFSTR("Optima-Regular"), size, nullptr);
    CGColorRef color = CGColorCreateSRGB(strong ? 0.99 : 0.93, strong ? 0.95 : 0.88, strong ? 0.86 : 0.78, 1);
    NSDictionary* attrs = @{(__bridge NSString*)kCTFontAttributeName : (__bridge id)font,
                            (__bridge NSString*)kCTForegroundColorAttributeName : (__bridge id)color,
                            (__bridge NSString*)kCTKernAttributeName : @(size * 0.015)};
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)[[NSAttributedString alloc] initWithString:str attributes:attrs]);
    if (CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr) > max_w) {
        CTLineRef dots = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)[[NSAttributedString alloc] initWithString:@"…" attributes:attrs]);
        if (CTLineRef cut = CTLineCreateTruncatedLine(line, max_w, kCTLineTruncationMiddle, dots)) {
            CFRelease(line);
            line = cut;
        }
        CFRelease(dots);
    }
    const CGFloat w = CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr);
    CGColorRef shade = CGColorCreateSRGB(0.04, 0.03, 0.02, 1);
    CGContextSetShadowWithColor(ctx, CGSizeMake(0, -1 * s), 3 * s, shade);
    CGContextSetTextPosition(ctx, cx - w / 2, y);
    CTLineDraw(line, ctx);
    CGColorRelease(shade);
    CFRelease(line);
    CGColorRelease(color);
    CFRelease(font);
}

} // namespace

struct StoneScreen::Impl {
    Options options;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLComputePipelineState> bake;
    id<MTLRenderPipelineState> light_back, light_stone, rays, hero_back, stone, rays_over, grit;
    id<MTLDepthStencilState> depth_on, depth_off;
    dispatch_semaphore_t frames = dispatch_semaphore_create(kFrames);
    dispatch_queue_t loader = dispatch_queue_create("macky.stone.hero", DISPATCH_QUEUE_SERIAL);

    // Per size and stage layout.
    uint32_t w = 0, h = 0;
    float scale = 1;
    std::vector<float> starts;
    stone::Fracture fracture;
    float quiet_y = 1; // under this line live the bar and its text
    id<MTLTexture> stone_tex, crack_tex, light_tex, light_depth, ray_tex[2], depth_tex, text_tex;
    id<MTLBuffer> vertices, pieces, cracks;
    NSUInteger vertex_count = 0;
    uint32_t crack_count = 0;
    std::string status, detail;

    std::mutex hero_mutex; // the loader hands the finished texture over
    id<MTLTexture> hero_pending;
    id<MTLTexture> hero, no_hero;
    double hero_since = -1;

    float shown = -1; // progress as drawn: eases towards the real one, never ahead of it
    double last_time = 0, open_at = -1;
    bool open_asked = false, opened = false;
    std::vector<double> fell_at; // when each piece came loose
    NSUInteger frame = 0;

    bool Init(std::string* error) {
        device = MTLCreateSystemDefaultDevice();
        queue = [device newCommandQueue];
        if (!queue) return Fail(error, "no Metal device");
        NSError* e = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:@(stone::kShaders) options:nil error:&e];
        if (!lib) return Fail(error, e.localizedDescription.UTF8String);
        bake = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"bake"] error:&e];
        if (!bake) return Fail(error, e.localizedDescription.UTF8String);
        enum Blend { kOpaque, kOver, kScreen };
        auto make = [&](NSString* vs, NSString* fs, MTLPixelFormat color, bool depth, Blend blend) -> id<MTLRenderPipelineState> {
            MTLRenderPipelineDescriptor* d = [MTLRenderPipelineDescriptor new];
            d.vertexFunction = [lib newFunctionWithName:vs];
            d.fragmentFunction = [lib newFunctionWithName:fs];
            MTLRenderPipelineColorAttachmentDescriptor* c = d.colorAttachments[0];
            c.pixelFormat = color;
            c.blendingEnabled = blend != kOpaque;
            c.sourceRGBBlendFactor = c.sourceAlphaBlendFactor = MTLBlendFactorOne;
            c.destinationRGBBlendFactor = blend == kScreen ? MTLBlendFactorOneMinusSourceColor : MTLBlendFactorOneMinusSourceAlpha;
            c.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            if (depth) d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            id<MTLRenderPipelineState> p = [device newRenderPipelineStateWithDescriptor:d error:&e];
            if (!p) Fail(error, e.localizedDescription.UTF8String);
            return p;
        };
        const MTLPixelFormat hdr = MTLPixelFormatRGBA16Float, screen = MTLPixelFormatBGRA8Unorm;
        light_back = make(@"fullVertex", @"lightBack", hdr, true, kOpaque);
        light_stone = make(@"stoneVertex", @"lightStone", hdr, true, kOpaque);
        rays = make(@"fullVertex", @"rays", hdr, false, kOpaque);
        hero_back = make(@"fullVertex", @"heroBack", screen, true, kOpaque);
        stone = make(@"stoneVertex", @"stoneFragment", screen, true, kOver);
        rays_over = make(@"fullVertex", @"raysOver", screen, true, kScreen);
        grit = make(@"gritVertex", @"gritFragment", screen, true, kOver);
        if (!light_back || !light_stone || !rays || !hero_back || !stone || !rays_over || !grit) return false;
        MTLDepthStencilDescriptor* z = [MTLDepthStencilDescriptor new];
        z.depthCompareFunction = MTLCompareFunctionLessEqual;
        z.depthWriteEnabled = YES;
        depth_on = [device newDepthStencilStateWithDescriptor:z];
        depth_off = [device newDepthStencilStateWithDescriptor:[MTLDepthStencilDescriptor new]];
        no_hero = Texture(1, 1, screen, false, false);
        const uint32_t gold = 0xffe8b870;
        [no_hero replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&gold bytesPerRow:4];
        hero = no_hero;
        LoadHero(options.hero_image);
        return true;
    }
    static bool Fail(std::string* error, const char* what) {
        if (error) *error = what ? what : "Metal error";
        return false;
    }

    id<MTLTexture> Texture(NSUInteger tw, NSUInteger th, MTLPixelFormat f, bool mips, bool target) {
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:std::max<NSUInteger>(tw, 1) height:std::max<NSUInteger>(th, 1) mipmapped:mips];
        d.usage = MTLTextureUsageShaderRead | (target ? MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite : 0);
        d.storageMode = target ? MTLStorageModePrivate : MTLStorageModeShared;
        return [device newTextureWithDescriptor:d];
    }
    id<MTLTexture> Depth(NSUInteger tw, NSUInteger th) {
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:tw height:th mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModeMemoryless;
        return [device newTextureWithDescriptor:d];
    }

    // The image is decoded off the drawing thread: the wall shows at once and the light takes its colour later.
    void LoadHero(const std::string& path) {
        if (path.empty()) return;
        dispatch_async(loader, ^{
            @autoreleasepool {
                NSURL* url = [NSURL fileURLWithPath:@(path.c_str())];
                CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, nullptr);
                CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, nullptr) : nullptr;
                if (src) CFRelease(src);
                if (!img) return;
                const size_t iw = CGImageGetWidth(img), ih = CGImageGetHeight(img);
                NSMutableData* px = [NSMutableData dataWithLength:iw * ih * 4];
                CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
                CGContextRef ctx = CGBitmapContextCreate(px.mutableBytes, iw, ih, 8, iw * 4, cs, kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst);
                CGContextDrawImage(ctx, CGRectMake(0, 0, iw, ih), img);
                CGContextRelease(ctx);
                CGColorSpaceRelease(cs);
                CGImageRelease(img);
                id<MTLTexture> t = Texture(iw, ih, MTLPixelFormatBGRA8Unorm, true, false);
                [t replaceRegion:MTLRegionMake2D(0, 0, iw, ih) mipmapLevel:0 withBytes:px.bytes bytesPerRow:iw * 4];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                [b generateMipmapsForTexture:t];
                [b endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                std::lock_guard<std::mutex> lock(hero_mutex);
                hero_pending = t;
            }
        });
    }

    Uniforms Layout() const {
        Uniforms u{};
        u.px = 1.0f / static_cast<float>(h);
        u.aspect = static_cast<float>(w) / static_cast<float>(h);
        u.pt = scale * u.px;
        const float bw = std::min(u.aspect * 0.72f, 980 * u.pt);
        u.bar = {(u.aspect - bw) / 2, 1 - (kBarBottom + kBarHeight) * u.pt, bw, kBarHeight * u.pt};
        if (options.wall_only) u.bar.y = 4;  // far under the picture
        u.origin = {fracture.origin.x, fracture.origin.y};
        u.text_top = 1 - kTextTop * u.pt;
        u.text_height = (kTextTop - kTextBottom) * u.pt;
        return u;
    }

    void Resize(const State& st, uint32_t nw, uint32_t nh, float ns) {
        std::vector<float> now{0};
        for (size_t i = 1; i < st.stages.size() && i < kMaxStages; ++i) now.push_back(st.stages[i].start);
        const bool size = nw != w || nh != h || ns != scale;
        if (!size && now == starts) return;
        w = nw, h = nh, scale = ns, starts = now;
        if (size) {
            const float quiet = 1 - kQuiet * scale / static_cast<float>(h);
            quiet_y = quiet;
            fracture = stone::BuildFracture(static_cast<float>(w) / static_cast<float>(h), quiet, options.seed);
            std::vector<Vertex> v;
            for (uint32_t i = 0; i < fracture.shards.size(); ++i) {
                const stone::Shard& s = fracture.shards[i];
                for (size_t k = 0; k < s.outline.size(); ++k) {
                    const stone::P2 a = s.outline[k], b = s.outline[(k + 1) % s.outline.size()], c = s.center;
                    v.push_back({c.x, c.y, 0, 0, 0, i});
                    v.push_back({a.x, a.y, 0, 0, 0, i});
                    v.push_back({b.x, b.y, 0, 0, 0, i});
                    const float len = std::max(std::hypot(b.x - a.x, b.y - a.y), 1e-6f), nx = (b.y - a.y) / len, ny = -(b.x - a.x) / len;
                    const Vertex q[4] = {{a.x, a.y, 0, nx, ny, i}, {b.x, b.y, 0, nx, ny, i}, {b.x, b.y, -kPieceDepth, nx, ny, i}, {a.x, a.y, -kPieceDepth, nx, ny, i}};
                    for (int j : {0, 1, 2, 0, 2, 3}) v.push_back(q[j]);
                }
            }
            vertex_count = v.size();
            vertices = [device newBufferWithBytes:v.data() length:v.size() * sizeof(Vertex) options:MTLResourceStorageModeShared];
            std::vector<GpuCrack> c;
            for (const auto& k : fracture.cracks) c.push_back({{k.a.x, k.a.y}, {k.b.x, k.b.y}, k.ta, k.tb, k.width});
            crack_count = static_cast<uint32_t>(c.size());
            cracks = [device newBufferWithBytes:c.data() length:c.size() * sizeof(GpuCrack) options:MTLResourceStorageModeShared];
            pieces = [device newBufferWithLength:kFrames * fracture.shards.size() * sizeof(Piece) options:MTLResourceStorageModeShared];
            fell_at.assign(fracture.shards.size(), kThere);
            stone_tex = Texture(w, h, MTLPixelFormatRGBA16Float, false, true);
            crack_tex = Texture(w, h, MTLPixelFormatRGBA16Float, false, true);
            light_tex = Texture(w / 4, h / 4, MTLPixelFormatRGBA16Float, false, true);
            light_depth = Depth(light_tex.width, light_tex.height);
            for (auto& t : ray_tex) t = Texture(light_tex.width, light_tex.height, MTLPixelFormatRGBA16Float, true, true);
            depth_tex = Depth(w, h);
            text_tex = nil;
        }
        Uniforms u = Layout();
        u.segments = static_cast<int>(starts.size());
        for (size_t i = 0; i < starts.size(); ++i) u.seg[i].x = starts[i];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:bake];
        [e setTexture:stone_tex atIndex:0];
        [e setTexture:crack_tex atIndex:1];
        [e setBytes:&u length:sizeof(u) atIndex:0];
        [e setBuffer:cracks offset:0 atIndex:1];
        [e setBytes:&crack_count length:4 atIndex:2];
        [e dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [e endEncoding];
        [cb commit];
    }

    void Text(const State& st) {
        const std::string second = st.hint.empty() || st.detail.empty() ? st.detail + st.hint : st.detail + " · " + st.hint;
        if (text_tex && status == st.status && detail == second) return;
        status = st.status, detail = second;
        const size_t th = static_cast<size_t>(std::lround((kTextTop - kTextBottom) * scale));
        std::vector<uint32_t> px(static_cast<size_t>(w) * th, 0);
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef ctx = CGBitmapContextCreate(px.data(), w, th, 8, w * 4, cs, kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
        const CGFloat s = scale, cx = w / 2.0, max_w = w * 0.86;
        auto shade = [&](CGFloat y, CGFloat half_h, const std::string& t) { // a soft dark hollow behind each line
            if (t.empty()) return;
            const CGFloat locs[2] = {0, 1}, cols[8] = {0.05, 0.04, 0.03, 0.62, 0.05, 0.04, 0.03, 0};
            CGGradientRef g = CGGradientCreateWithColorComponents(cs, cols, locs, 2);
            CGContextSaveGState(ctx);
            CGContextTranslateCTM(ctx, cx, y);
            CGContextScaleCTM(ctx, std::min<CGFloat>(max_w, (t.size() * 9.0 + 260) * s) / (2 * half_h), 1);
            CGContextDrawRadialGradient(ctx, g, CGPointZero, 0, CGPointZero, half_h, 0);
            CGContextRestoreGState(ctx);
            CGGradientRelease(g);
        };
        const CGFloat status_y = (kBarBottom + kBarHeight + 16 - kTextBottom) * s, detail_y = (kBarBottom - 26 - kTextBottom) * s;
        shade(status_y + 6 * s, 25 * s, status);
        shade(detail_y + 4 * s, 19 * s, detail);
        DrawLine(ctx, status, 19 * s, true, cx, status_y, max_w, s);
        DrawLine(ctx, detail, 14 * s, false, cx, detail_y, max_w, s);
        CGContextRelease(ctx);
        CGColorSpaceRelease(cs);
        text_tex = Texture(w, th, MTLPixelFormatBGRA8Unorm, false, false);
        [text_tex replaceRegion:MTLRegionMake2D(0, 0, w, th) mipmapLevel:0 withBytes:px.data() bytesPerRow:w * 4];
    }

    // Where every piece is now.
    void Pieces(Piece* out, float p, double now, float opening, bool calm, bool settled) {
        for (size_t i = 0; i < fracture.shards.size(); ++i) {
            const stone::Shard& s = fracture.shards[i];
            Piece q{};
            q.center = {s.center.x, s.center.y};
            q.fade = 1;
            const float loose = Smooth(0.02f, 0.3f, p - s.cracked);
            q.tilt = simd_make_float2(s.random[1] - 0.5f, s.random[2] - 0.5f) * 0.30f * loose;
            if (p >= s.release && fell_at[i] == kThere) fell_at[i] = settled ? now - 100 : now;
            const float dx = s.center.x - fracture.origin.x, dy = s.center.y - fracture.origin.y, r = std::hypot(dx, dy) + 1e-4f;
            const simd_float3 axis = simd_normalize(simd_make_float3(s.random[1] - 0.5f + dy / r, s.random[2] - 0.5f - dx / r, 0.5f * (s.random[3] - 0.5f)));
            if (fell_at[i] != kThere) {
                const float t = static_cast<float>(now - fell_at[i]);
                if (calm) {
                    q.fade = 1 - Smooth(0, 0.6f, t);
                } else {
                    const float drop = std::max(0.0f, t - 0.12f);
                    q.offset = simd_make_float4(dx / r * 0.03f * t, 0.55f * drop * drop - 0.004f * t, 0.16f * t, 0);
                    q.axis = simd_make_float4(axis, (0.7f + 1.4f * s.random[3]) * t);
                    q.fade = 1 - Smooth(quiet_y - 0.16f, quiet_y - 0.05f, s.center.y + q.offset.y); // never over the text
                }
                if (q.fade <= 0) q.hidden = 1;
            } else if (opening >= 0) {
                if (calm) {
                    q.fade = 1 - Smooth(0, static_cast<float>(kOpenCalmSeconds), opening);
                } else {
                    const float t = std::max(0.0f, opening - 0.10f - 0.42f * r);
                    const float push = (0.42f + 0.35f * s.random[0]) * t;
                    q.offset = simd_make_float4(dx / r * push, dy / r * push + 0.62f * t * t, (0.35f + 0.75f * s.random[1]) * t, 0);
                    q.axis = simd_make_float4(axis, (0.6f + 1.6f * s.random[3]) * t);
                    q.fade = 1 - Smooth(1.35f, 2.0f, opening);
                    if (q.offset.z > 1.8f || q.fade <= 0) q.hidden = 1;
                }
            }
            out[i] = q;
        }
    }

    id<MTLCommandBuffer> Encode(const State& st, uint32_t nw, uint32_t nh, float ns, id<MTLTexture> target, bool settled) {
        Resize(st, nw, nh, ns);
        Text(st);
        const double now = st.time_s;
        const float dt = shown < 0 ? 0 : static_cast<float>(std::clamp(now - last_time, 0.0, 0.1));
        last_time = now;
        const float real = std::clamp(st.progress, 0.0f, 1.0f);
        if (shown < 0 || settled || st.reduce_motion || real < shown) shown = real;
        else shown += (real - shown) * (1 - std::exp(-dt * 2.2f));
        if (open_asked && open_at < 0) open_at = now;
        const float opening = open_at < 0 ? -1.0f : static_cast<float>(now - open_at);
        const double length = st.reduce_motion ? kOpenCalmSeconds : kOpenSeconds;
        opened = opening >= length;
        {
            std::lock_guard<std::mutex> lock(hero_mutex);
            if (hero_pending) hero = hero_pending, hero_pending = nil, hero_since = now;
        }

        Uniforms u = Layout();
        u.progress = shown;
        u.time = static_cast<float>(now);
        u.opening = opening;
        u.calm = st.reduce_motion ? 1 : 0;
        u.hero_aspect = static_cast<float>(hero.width) / static_cast<float>(hero.height);
        u.hero_ready = hero == no_hero ? 0 : settled ? 1 : Smooth(0, 0.8f, static_cast<float>(now - hero_since));
        if (hero == no_hero) u.hero_aspect = u.aspect;
        u.hero_alpha = options.reveal_live && opening >= 0 ? 1 - Smooth(static_cast<float>(length) * 0.4f, static_cast<float>(length) * 0.9f, opening) : 1;
        u.breath = 0.5f;
        u.segments = static_cast<int>(starts.size());
        u.seg[0] = {0, 1, real, 2};
        for (size_t i = 0; i < st.stages.size() && i < kMaxStages; ++i) {
            const auto& s = st.stages[i];
            using S = progress::StageState;
            const bool blind = s.state == S::Active && !s.counted;
            u.seg[i] = {s.start, s.end, s.fill, s.state == S::Pending ? 0.0f : s.state == S::Failed ? 4.0f : blind ? 3.0f : s.state == S::Active ? 2.0f : 1.0f};
            if (blind && !st.reduce_motion) u.breath = 0.5f + 0.5f * static_cast<float>(std::sin(now * 1.7)); // 0.27 per second
        }

        dispatch_semaphore_wait(frames, DISPATCH_TIME_FOREVER);
        const NSUInteger at = (frame++ % kFrames) * fracture.shards.size() * sizeof(Piece);
        Pieces(reinterpret_cast<Piece*>(static_cast<char*>(pieces.contents) + at), shown, now, opening, st.reduce_motion, settled);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        dispatch_semaphore_t done = frames;
        [cb addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(done); }];
        auto pass = [&](id<MTLTexture> color, id<MTLTexture> depth) {
            MTLRenderPassDescriptor* d = [MTLRenderPassDescriptor new];
            d.colorAttachments[0].texture = color;
            d.colorAttachments[0].loadAction = MTLLoadActionClear;
            d.colorAttachments[0].storeAction = MTLStoreActionStore;
            d.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            d.depthAttachment.texture = depth;
            d.depthAttachment.loadAction = MTLLoadActionClear;
            d.depthAttachment.storeAction = MTLStoreActionDontCare;
            d.depthAttachment.clearDepth = 1;
            return [cb renderCommandEncoderWithDescriptor:d];
        };
        auto full = [&](id<MTLRenderCommandEncoder> e, id<MTLRenderPipelineState> p) {
            [e setRenderPipelineState:p];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        };
        auto wall = [&](id<MTLRenderCommandEncoder> e, id<MTLRenderPipelineState> p) {
            [e setRenderPipelineState:p];
            [e setDepthStencilState:depth_on];
            [e setVertexBuffer:vertices offset:0 atIndex:0];
            [e setVertexBytes:&u length:sizeof(u) atIndex:1];
            [e setVertexBuffer:pieces offset:at atIndex:2];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:vertex_count];
            [e setDepthStencilState:depth_off];
        };

        id<MTLRenderCommandEncoder> e = pass(light_tex, light_depth);
        [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e setFragmentTexture:stone_tex atIndex:0];
        [e setFragmentTexture:crack_tex atIndex:1];
        [e setFragmentTexture:hero atIndex:2];
        full(e, light_back);
        wall(e, light_stone);
        [e endEncoding];
        const simd_float2 reach[2] = {{0.16f, 0.6f}, {0.72f, 1.5f}};
        for (int i = 0; i < 2; ++i) {
            e = pass(ray_tex[i], nil);
            [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [e setFragmentBytes:&reach[i] length:sizeof(reach[i]) atIndex:1];
            [e setFragmentTexture:i ? ray_tex[0] : light_tex atIndex:0];
            full(e, rays);
            [e endEncoding];
        }
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b generateMipmapsForTexture:ray_tex[1]];
        [b endEncoding];

        e = pass(target, depth_tex);
        [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e setFragmentTexture:stone_tex atIndex:0];
        [e setFragmentTexture:crack_tex atIndex:1];
        [e setFragmentTexture:hero atIndex:2];
        [e setFragmentTexture:ray_tex[1] atIndex:3];
        [e setFragmentTexture:text_tex atIndex:4];
        full(e, hero_back);
        wall(e, stone);
        if (!st.reduce_motion && !settled) {
            [e setRenderPipelineState:grit];
            [e setVertexBytes:&u length:sizeof(u) atIndex:0];
            [e setVertexBuffer:cracks offset:0 atIndex:1];
            [e setVertexBytes:&crack_count length:4 atIndex:2];
            [e drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:kGrit];
        }
        full(e, rays_over);
        [e endEncoding];
        return cb;
    }
};

StoneScreen::StoneScreen(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
StoneScreen::~StoneScreen() {
    dispatch_sync(impl_->loader, ^{}); // the decode in flight uses this object
    id<MTLCommandBuffer> last = [impl_->queue commandBuffer];
    [last commit];
    [last waitUntilCompleted];
}

std::unique_ptr<StoneScreen> StoneScreen::Create(const Options& options, std::string* error) {
    @autoreleasepool {
        auto impl = std::make_unique<Impl>();
        impl->options = options;
        if (!impl->Init(error)) return nullptr;
        return std::unique_ptr<StoneScreen>(new StoneScreen(std::move(impl)));
    }
}

void StoneScreen::SetHeroImage(const std::string& path) { impl_->LoadHero(path); }

void StoneScreen::Draw(void* ca_metal_layer, const State& state, uint32_t width, uint32_t height, float scale) {
    if (!ca_metal_layer || !width || !height) return;
    @autoreleasepool {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)ca_metal_layer;
        if (layer.device != impl_->device) {
            layer.device = impl_->device;
            layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            layer.opaque = !impl_->options.reveal_live;
            CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            layer.colorspace = cs;
            CGColorSpaceRelease(cs);
        }
        const CGSize size = CGSizeMake(width, height);
        if (!CGSizeEqualToSize(layer.drawableSize, size)) layer.drawableSize = size;
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        if (!drawable) return;
        id<MTLCommandBuffer> cb = impl_->Encode(state, width, height, scale, drawable.texture, false);
        [cb presentDrawable:drawable];
        [cb commit];
    }
}

bool StoneScreen::DrawToPixels(const State& state, uint32_t width, uint32_t height, float scale, bool settled, std::vector<uint32_t>* out) {
    if (!width || !height || !out) return false;
    @autoreleasepool {
        if (settled) dispatch_sync(impl_->loader, ^{});
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:width height:height mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [impl_->device newTextureWithDescriptor:d];
        id<MTLCommandBuffer> cb = impl_->Encode(state, width, height, scale, t, settled);
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return false;
        out->resize(static_cast<size_t>(width) * height);
        [t getBytes:out->data() bytesPerRow:width * 4 fromRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0];
        return true;
    }
}

void StoneScreen::Open() { impl_->open_asked = true; }
bool StoneScreen::Opened() const { return impl_->opened; }
void StoneScreen::Reset() {
    impl_->open_asked = impl_->opened = false;
    impl_->open_at = -1;
    impl_->shown = -1;
    std::fill(impl_->fell_at.begin(), impl_->fell_at.end(), kThere);
}

} // namespace macky::boot_screen
