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

} // namespace macky
