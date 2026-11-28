#pragma once

#include "macky/d3d9_types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

struct SDL_Window;

namespace macky {

/**
 * Pure C++17 interface to the Objective-C++ Metal backend (MTLDevice, CAMetalLayer, MTLRenderPipelineState).
 */
class MetalBackend {
public:
    MetalBackend();
    ~MetalBackend();

    MetalBackend(const MetalBackend&) = delete;
    MetalBackend& operator=(const MetalBackend&) = delete;

    bool Initialize(SDL_Window* window, uint32_t width, uint32_t height, const std::string& metallib_path);
    void Shutdown();

    void BeginFrame(float clear_r, float clear_g, float clear_b, float clear_a);
    uint64_t CreateTexture2D(uint32_t width, uint32_t height);
    void UpdateTexture2D(uint64_t handle, uint32_t width, uint32_t height, const void* bgra_pixels, uint32_t pitch);
    void DestroyTexture2D(uint64_t handle);
    void BindTexture2D(uint32_t stage, uint64_t handle);
    void DrawVertices(const void* data, size_t byte_size, uint32_t vertex_count);
    void EndFrameAndPresent();

    std::string DeviceName() const;
    uint64_t RecommendedVramBytes() const;

private:
    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace macky
