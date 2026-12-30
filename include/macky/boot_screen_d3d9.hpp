#pragma once

// The boot screen (boot_screen.hpp) shown through the host's own D3D9 device, taken from sims2-mac (2026-12-09).
// The screen is drawn on the CPU (tens of MB at Retina size): Draw() redraws only when the text or the progress
// changes, and the pulse animates at most ~20 times per second (~30 when State::time_s runs); it presents every call.

#include "macky/boot_screen.hpp"
#include "macky/d3d9.hpp"

#include <chrono>
#include <cstdint>

namespace macky {

// Clears to black and draws `tex` on a centered quad covering `half_w` x `half_h` in NDC, sampling the texture from
// (0, 0) to (`u_max`, `v_max`), then presents.
void PresentTexturedQuad(IDirect3DDevice9* device, IDirect3DTexture9* tex, float half_w, float half_h,
                         float u_max = 1.0f, float v_max = 1.0f);

class BootScreenD3D9 {
public:
    // px_w x px_h: the back buffer in pixels; scale: pixels per point (2 on Retina).
    BootScreenD3D9(IDirect3DDevice9* device, uint32_t px_w, uint32_t px_h, float scale, boot_screen::Style style);
    ~BootScreenD3D9();
    BootScreenD3D9(const BootScreenD3D9&) = delete;
    BootScreenD3D9& operator=(const BootScreenD3D9&) = delete;

    void Draw(const boot_screen::State& state);

private:
    IDirect3DDevice9* device_;
    IDirect3DTexture9* tex_ = nullptr;
    uint32_t w_, h_;
    float scale_;
    boot_screen::Style style_;
    boot_screen::State last_;
    bool drawn_ = false;
    std::chrono::steady_clock::time_point last_render_{};
};

} // namespace macky
