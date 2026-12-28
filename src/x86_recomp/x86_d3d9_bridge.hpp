#pragma once

#include "macky/x86_hybrid.hpp"

#include <cstdint>
#include <functional>

namespace macky {

/**
 * Everything the guest IDirect3DDevice9 needs from IDirect3D9::CreateDevice.
 * `pp` is the guest D3DPRESENT_PARAMETERS (14 DWORDs, 56 bytes) after defaults were applied.
 */
struct GuestD3d9DeviceInit {
    uint32_t d3d9_self = 0;
    uint32_t adapter = 0;
    uint32_t dev_type = 1;
    uint32_t focus_hwnd = 0;
    uint32_t behavior_flags = 0;
    uint32_t pp[14]{};
    // Writes the guest-layout D3DCAPS9 (304 bytes) at caps_va.
    std::function<void(X86HybridExecutor&, uint32_t caps_va)> write_caps;
};

/**
 * Phase 1 guest device: a complete IDirect3DDevice9 COM object (119 methods) whose
 * resources (textures, surfaces, buffers, shaders, queries, state blocks, swap chain)
 * are real guest COM objects with lockable guest memory. It records state and answers
 * every Get*; nothing is presented to Metal yet. Returns the guest object VA (0 on failure).
 */
uint32_t CreateGuestD3d9Device(X86HybridExecutor& exec, const GuestD3d9DeviceInit& init);

/**
 * Windowed D3DPRESENT_PARAMETERS with BackBufferWidth / BackBufferHeight 0 mean "the client area of
 * hDeviceWindow" (the focus window when that is 0; 8 px when the client area is empty, as
 * wined3d_swapchain_state_init does). Fills only the zero fields, and only when the window exists.
 */
void FillWindowedBackBufferSize(X86HybridExecutor& exec, uint32_t* pp, uint32_t focus_hwnd);

/**
 * FMT-01: Metal sample count of a surface of D3DFORMAT `d3dfmt` (0 = the implicit back buffer,
 * X8R8G8B8) with D3DMULTISAMPLE_TYPE `type` and quality `quality`; 0 = not supported. NONE is 1.
 * Types 2 / 4 / 8 are that many samples with one quality level; NONMASKABLE (1) offers one quality
 * level per supported count, lowest first (quality 0 = 2 samples). `quality_levels` (optional)
 * gets the levels of `type` (0 when unsupported): what CheckDeviceMultiSampleType reports.
 */
uint32_t D3d9SampleCount(uint32_t d3dfmt, uint32_t type, uint32_t quality, uint32_t* quality_levels = nullptr);

} // namespace macky
