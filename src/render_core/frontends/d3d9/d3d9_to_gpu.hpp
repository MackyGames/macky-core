#pragma once

// Pure D3D9 -> macky::gpu translation (no Metal, no Objective-C++, no GPU).
// Every mapping mirrors what render_core/metal_backend.mm and x86_recomp/x86_d3d9_bridge.cpp
// already do today, so the Metal 4 core sees the same state the current backend sees.
// Inputs are the raw D3D9 DWORD values (D3DFMT_*, D3DBLEND_*, D3DCMP_*, ...).

#include "macky/gpu/gpu_types.hpp"

#include <cstdint>

namespace macky::d3d9 {

// D3DSAMPLERSTATETYPE indices (sampler_states[] is indexed by these; [0] is unused).
constexpr uint32_t kSampAddressU = 1;
constexpr uint32_t kSampAddressV = 2;
constexpr uint32_t kSampAddressW = 3;
constexpr uint32_t kSampBorderColor = 4;
constexpr uint32_t kSampMagFilter = 5;
constexpr uint32_t kSampMinFilter = 6;
constexpr uint32_t kSampMipFilter = 7;
constexpr uint32_t kSampMipMapLodBias = 8;
constexpr uint32_t kSampMaxMipLevel = 9;
constexpr uint32_t kSampMaxAnisotropy = 10;
constexpr uint32_t kSampSrgbTexture = 11;
constexpr uint32_t kSampElementIndex = 12;
constexpr uint32_t kSampDmapOffset = 13;
constexpr uint32_t kSampStateCount = 14;

// D3DRENDERSTATETYPE indices used by BuildGpuDepthStencilDesc (render_states_256[] is indexed by these).
constexpr uint32_t kRsZEnable = 7;
constexpr uint32_t kRsZWriteEnable = 14;
constexpr uint32_t kRsCullMode = 22;
constexpr uint32_t kRsZFunc = 23;
constexpr uint32_t kRsStencilEnable = 52;
constexpr uint32_t kRsStencilFail = 53;
constexpr uint32_t kRsStencilZFail = 54;
constexpr uint32_t kRsStencilPass = 55;
constexpr uint32_t kRsStencilFunc = 56;
constexpr uint32_t kRsStencilRef = 57;
constexpr uint32_t kRsStencilMask = 58;
constexpr uint32_t kRsStencilWriteMask = 59;
constexpr uint32_t kRsTwoSidedStencilMode = 185;
constexpr uint32_t kRsCcwStencilFail = 186;
constexpr uint32_t kRsCcwStencilZFail = 187;
constexpr uint32_t kRsCcwStencilPass = 188;
constexpr uint32_t kRsCcwStencilFunc = 189;
constexpr uint32_t kRenderStateCount = 256;

constexpr uint32_t MakeFourCC(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) | (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) | (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

// D3DFORMAT -> GpuFormat. `srgb` (D3DSAMP_SRGBTEXTURE / D3DRS_SRGBWRITEENABLE) picks the _sRGB
// variant where one exists (BGRA8, RGBA8, BC1-3); other formats ignore it. Unknown -> Invalid.
gpu::GpuFormat ToGpuFormat(uint32_t d3dfmt, bool srgb = false);
// D3DDECLTYPE -> GpuVertexFormat. UDEC3, DEC3N and UNUSED -> Invalid (as GpuFormatFromDecl).
gpu::GpuVertexFormat ToGpuVertexFormat(uint8_t d3ddecltype);
// D3DBLEND -> GpuBlendFactor. BOTHSRCALPHA / BOTHINVSRCALPHA are resolved by the caller (-> One).
gpu::GpuBlendFactor ToGpuBlendFactor(uint32_t d3dblend);
gpu::GpuBlendOp ToGpuBlendOp(uint32_t d3dblendop);
gpu::GpuCompare ToGpuCompare(uint32_t d3dcmp);
gpu::GpuStencilOp ToGpuStencilOp(uint32_t d3dstencilop);
// D3DCULL -> GpuCull with D3D9 front = clockwise winding (GpuWinding::Clockwise).
gpu::GpuCull ToGpuCull(uint32_t d3dcull);
gpu::GpuAddress ToGpuAddress(uint32_t d3dtaddress);
// D3DTEXF for MAG/MINFILTER: POINT (and NONE) -> Nearest; LINEAR and above -> Linear.
gpu::GpuFilter ToGpuFilter(uint32_t d3dtexf);
// D3DTEXF for MIPFILTER: NONE -> None, POINT -> Nearest, LINEAR and above -> Linear.
gpu::GpuMipFilter ToGpuMipFilter(uint32_t d3dtexf);
// D3DPRIMITIVETYPE -> GpuPrimitive. TRIANGLEFAN -> Triangles: the caller expands fans to lists.
gpu::GpuPrimitive ToGpuPrimitive(uint32_t d3dpt);

// D3DSAMP_* (indexed by D3DSAMPLERSTATETYPE) + IDirect3DBaseTexture9::SetLOD -> GpuSamplerDesc.
gpu::GpuSamplerDesc BuildGpuSamplerDesc(const uint32_t sampler_states[kSampStateCount], uint32_t texture_lod);
// Depth and stencil D3DRS_* (indexed by D3DRENDERSTATETYPE, 256 entries) -> GpuDepthStencilDesc.
gpu::GpuDepthStencilDesc BuildGpuDepthStencilDesc(const uint32_t* render_states_256);

} // namespace macky::d3d9
