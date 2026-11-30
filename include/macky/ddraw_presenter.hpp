#pragma once

// GPU presentation of a DirectDraw surface on Metal, without CPU conversion.
//
// The guest surface memory is bound as a linear MTLBuffer: wrapped without copying
// (newBufferWithBytesNoCopy) when pointer and size are page aligned, or copied once into a
// reusable shared buffer otherwise. ddraw_present.metal decodes P8 (palette), 16-bit
// (DDPIXELFORMAT masks) and 24/32-bit surfaces, applies the optional source colour key and
// scales to the target. The palette lives in a shared MTLBuffer, so SetPalette() animates
// colours on the next frame without re-uploading the surface (IDirectDrawPalette::SetEntries).
//
// Pure C++17 header (pImpl); the Objective-C++ side is ddraw_presenter.mm.
//
// Shader lookup order: $MACKY_DDRAW_METALLIB_PATH, the MACKY_DDRAW_METALLIB_PATH compile
// definition, macky_ddraw_present.metallib in the main bundle, then runtime compilation of
// $MACKY_DDRAW_METAL_SOURCE / the source file next to ddraw_presenter.mm / the embedded copy.

#include <cstdint>
#include <memory>
#include <vector>

namespace macky::ddraw {

// Nearest is what DirectDraw itself does when it stretches (HEL point sampling); Integer and
// Bilinear only change how the finished frame fits a Mac window or Retina display.
enum class ScalingMode : uint32_t {
    Nearest = 0,
    Integer = 1,  // largest whole factor, centred, black letterbox
    Bilinear = 2, // filtered after palette / mask decoding
};

struct PresenterStats {
    uint64_t zero_copy_binds = 0;     // uploads served by wrapping guest memory
    uint64_t copy_uploads = 0;        // uploads that memcpy'd into the staging buffer
    uint64_t staging_allocations = 0; // staging MTLBuffer (re)allocations
    uint64_t frames = 0;              // successful presents
    uint64_t zero_copy_cache_misses = 0; // bytesNoCopy MTLBuffers created (cache of 4 wrappers missed)
    uint64_t detaches = 0;            // DetachSurface() calls
};

class DDrawPresenter {
public:
    DDrawPresenter();
    ~DDrawPresenter();
    DDrawPresenter(const DDrawPresenter&) = delete;
    DDrawPresenter& operator=(const DDrawPresenter&) = delete;

    // Default Metal device, no window. PresentToTexture() only.
    bool InitializeHeadless();
    // ca_metal_layer is a CAMetalLayer*. Uses the layer's device (or the default one) and sets
    // its pixel format to BGRA8Unorm.
    bool InitializeForLayer(void* ca_metal_layer);
    bool IsReady() const;

    // 256 PALETTEENTRY values (R byte 0, G byte 1, B byte 2, flags byte 3).
    void SetPalette(const uint32_t entries[256]);
    // Source colour key over the raw pixel value (the index in P8), inclusive range.
    void SetColorKey(bool enabled, uint32_t low, uint32_t high);

    // bpp: 8 (P8, masks ignored), 16, 24 or 32 (masks required). pitch in bytes.
    // Zero-copy contract: when the call returns true and LastUploadWasZeroCopy() is true, the
    // GPU reads `pixels` directly and later writes to it show up on the next present. The
    // wrapper MTLBuffer is kept in a 4-entry LRU cache keyed by (pointer, pitch * height), so a
    // Flip() ring of up to 4 buffers alternates without creating buffers. That memory must stay
    // valid until DetachSurface() or the destruction of the presenter, even after other
    // uploads: free it only after DetachSurface().
    bool UploadOrBindSurface(const void* pixels, uint32_t width, uint32_t height, uint32_t pitch,
                             uint32_t bpp, uint32_t r_mask, uint32_t g_mask, uint32_t b_mask);
    bool LastUploadWasZeroCopy() const;
    // Drops the bound surface and every cached bytesNoCopy wrapper, after waiting for the frame
    // in flight. Call it before the guest memory behind a zero-copy surface is freed (primary
    // surface released). Presents fail until the next UploadOrBindSurface().
    void DetachSurface();
    bool HasBoundSurface() const;
    // bytesNoCopy MTLBuffers created so far (Stats().zero_copy_cache_misses).
    uint64_t ZeroCopyCacheMissCount() const;

    // Renders into an offscreen dst_w x dst_h target and reads it back. out_rgba holds one
    // uint32 per pixel, R in byte 0 ... A in byte 3, rows top to bottom.
    bool PresentToTexture(uint32_t dst_w, uint32_t dst_h, ScalingMode mode, std::vector<uint32_t>& out_rgba);
    // Renders into the layer's next drawable (drawableSize) and presents it.
    bool PresentToLayer(ScalingMode mode);

    const PresenterStats& Stats() const;

    // The copy of ddraw_present.metal compiled into the binary (last-resort shader source).
    static const char* EmbeddedShaderSource();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace macky::ddraw
