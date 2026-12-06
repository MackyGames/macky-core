// The only Metal call of the DXGI frontend: QueryVideoMemoryInfo's CurrentUsage
// (PROVISIONAL, aomretold-mac/docs/vram-analisis.md §6).
#include "macky/dxgi/dxgi_device.hpp"

#import <Metal/Metal.h>

namespace macky::dxgi {

uint64_t MetalCurrentAllocatedSize() {
    // MTLCreateSystemDefaultDevice returns the same MTLDevice every time, the one gpu::GpuDevice
    // allocates from, so its currentAllocatedSize counts every buffer, texture and heap of the game.
    static id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    return device ? static_cast<uint64_t>(device.currentAllocatedSize) : 0;
}

} // namespace macky::dxgi
