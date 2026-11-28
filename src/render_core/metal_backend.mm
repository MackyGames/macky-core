#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <SDL2/SDL.h>

#include "macky/render_core.hpp"
#include "macky/win32_system.hpp"

#include <algorithm>
#include <cstring>
#include <iostream>
#include <unordered_map>

namespace macky {

struct MetalBackend::Impl {
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> command_queue = nil;
    id<MTLRenderPipelineState> pipeline = nil;
    id<MTLSamplerState> sampler = nil;
    id<MTLTexture> fallback_white_tex = nil;
    CAMetalLayer* metal_layer = nil;
    SDL_MetalView metal_view = nullptr;

    id<CAMetalDrawable> current_drawable = nil;
    id<MTLCommandBuffer> current_cmd_buffer = nil;
    id<MTLRenderCommandEncoder> current_encoder = nil;

    uint64_t next_tex_id = 1;
    std::unordered_map<uint64_t, id<MTLTexture>> textures;
    uint64_t bound_textures[8]{};
};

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
        NSString* bundle_metallib = [[NSBundle mainBundle] pathForResource:@"macky_basic" ofType:@"metallib"];
        NSString* path = bundle_metallib ? bundle_metallib : [NSString stringWithUTF8String:metallib_path.c_str()];
        NSURL* url = [NSURL fileURLWithPath:path];
        id<MTLLibrary> library = [impl_->device newLibraryWithURL:url error:&error];
        if (!library) {
            std::cerr << "[macky-core] Failed to load metallib (" << metallib_path << "): "
                      << (error ? error.localizedDescription.UTF8String : "unknown") << "\n";
            return false;
        }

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

        MTLTextureDescriptor* white_desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                             width:1
                                                                                            height:1
                                                                                         mipmapped:NO];
        impl_->fallback_white_tex = [impl_->device newTextureWithDescriptor:white_desc];
        const uint8_t white_px[4] = {255, 255, 255, 255};
        [impl_->fallback_white_tex replaceRegion:MTLRegionMake2D(0, 0, 1, 1)
                                     mipmapLevel:0
                                       withBytes:white_px
                                     bytesPerRow:4];
    }

    return true;
}

void MetalBackend::Shutdown() {
    if (!impl_) {
        return;
    }

    @autoreleasepool {
        impl_->textures.clear();
        impl_->fallback_white_tex = nil;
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
    impl_->textures.erase(handle);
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

    @autoreleasepool {
        [impl_->current_encoder endEncoding];
        [impl_->current_cmd_buffer presentDrawable:impl_->current_drawable];
        [impl_->current_cmd_buffer commit];

        impl_->current_encoder = nil;
        impl_->current_cmd_buffer = nil;
        impl_->current_drawable = nil;
    }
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
