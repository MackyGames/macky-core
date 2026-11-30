#pragma once

#include "macky/gpu/gpu_device.hpp"

#include <cstdint>
#include <memory>

namespace macky::gpu {

// Presents a GpuTexture on a CAMetalLayer with the Metal 4 drawable API, without a CPU
// readback: the blit is a render pass inside the caller's command list and GpuDevice::Submit
// orders it with waitForDrawable / signalDrawable before presenting.
// Pure C++17: the layer travels as void* (CAMetalLayer*). Implementation in gpu_metal4.mm.

enum class GpuScale : uint8_t {
    Nearest = 0,   // fit keeping aspect ratio, nearest sampling
    Integer,       // largest integer factor that fits, centered (falls back to Nearest if < 1)
    Bilinear,      // fit keeping aspect ratio, linear sampling
};

class GpuPresenter {
public:
    explicit GpuPresenter(GpuDevice& device);
    ~GpuPresenter();
    GpuPresenter(const GpuPresenter&) = delete;
    GpuPresenter& operator=(const GpuPresenter&) = delete;

    // Binds the layer to the device (device, pixel format, residency set). The caller keeps
    // the layer alive and owns its drawableSize. false if the layer is not a CAMetalLayer.
    bool Attach(void* ca_metal_layer);

    // Records the blit of `src` (mip 0) into the next drawable, letterboxed in black. Call
    // outside a render pass; the drawable is presented by the Submit of `list`.
    // false if there is no layer or no drawable is available (frame dropped).
    bool Present(GpuCommandList* list, const GpuTexture* src, GpuScale scale);

    // Destination rectangle (x, y, w, h in drawable pixels) for a src_w x src_h image.
    static void FitRect(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h, GpuScale scale,
                        float out_xywh[4]);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace macky::gpu
