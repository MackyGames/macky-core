#pragma once

#include "macky/gpu/gpu_types.hpp"

#include <cstdint>

namespace macky::dxgi {

// DXGI vocabulary in pure C++17 (values from dxgiformat.h / dxgi1_2.h of the Windows SDK, so a
// recompiled game passes them through unchanged). Frontend over macky::gpu: zero Metal here.

using HRESULT = int32_t;
constexpr HRESULT S_OK = 0;
constexpr HRESULT E_FAIL = static_cast<HRESULT>(0x80004005u);
constexpr HRESULT E_INVALIDARG = static_cast<HRESULT>(0x80070057u);
constexpr HRESULT E_OUTOFMEMORY = static_cast<HRESULT>(0x8007000Eu);
constexpr HRESULT DXGI_ERROR_INVALID_CALL = static_cast<HRESULT>(0x887A0001u);
constexpr HRESULT DXGI_ERROR_NOT_FOUND = static_cast<HRESULT>(0x887A0002u);
constexpr HRESULT DXGI_ERROR_MORE_DATA = static_cast<HRESULT>(0x887A0003u);
constexpr HRESULT DXGI_ERROR_UNSUPPORTED = static_cast<HRESULT>(0x887A0004u);
constexpr HRESULT DXGI_ERROR_DEVICE_REMOVED = static_cast<HRESULT>(0x887A0005u);
constexpr HRESULT DXGI_ERROR_DEVICE_HUNG = static_cast<HRESULT>(0x887A0006u);
constexpr HRESULT DXGI_STATUS_OCCLUDED = static_cast<HRESULT>(0x087A0001u);

inline bool Succeeded(HRESULT hr) { return hr >= 0; }

enum DXGI_FORMAT : uint32_t {
    DXGI_FORMAT_UNKNOWN = 0,
    DXGI_FORMAT_R32G32B32A32_FLOAT = 2,
    DXGI_FORMAT_R32G32B32A32_UINT = 3,
    DXGI_FORMAT_R32G32B32_FLOAT = 6,
    DXGI_FORMAT_R16G16B16A16_FLOAT = 10,
    DXGI_FORMAT_R16G16B16A16_UNORM = 11,
    DXGI_FORMAT_R16G16B16A16_SNORM = 13,
    DXGI_FORMAT_R16G16B16A16_SINT = 14,
    DXGI_FORMAT_R32G32_FLOAT = 16,
    DXGI_FORMAT_R32G32_UINT = 17,
    DXGI_FORMAT_D32_FLOAT_S8X24_UINT = 20,
    DXGI_FORMAT_R10G10B10A2_UNORM = 24,
    DXGI_FORMAT_R8G8B8A8_UNORM = 28,
    DXGI_FORMAT_R8G8B8A8_UNORM_SRGB = 29,
    DXGI_FORMAT_R8G8B8A8_UINT = 30,
    DXGI_FORMAT_R8G8B8A8_SNORM = 31,
    DXGI_FORMAT_R8G8B8A8_SINT = 32,
    DXGI_FORMAT_R16G16_FLOAT = 34,
    DXGI_FORMAT_R16G16_UNORM = 35,
    DXGI_FORMAT_R16G16_SNORM = 37,
    DXGI_FORMAT_R16G16_SINT = 38,
    DXGI_FORMAT_D32_FLOAT = 40,
    DXGI_FORMAT_R32_FLOAT = 41,
    DXGI_FORMAT_R32_UINT = 42,
    DXGI_FORMAT_D24_UNORM_S8_UINT = 45,
    DXGI_FORMAT_R16_FLOAT = 54,
    DXGI_FORMAT_R16_UINT = 57,
    DXGI_FORMAT_R8_UINT = 62,
    DXGI_FORMAT_BC1_UNORM = 71,
    DXGI_FORMAT_BC1_UNORM_SRGB = 72,
    DXGI_FORMAT_BC2_UNORM = 74,
    DXGI_FORMAT_BC2_UNORM_SRGB = 75,
    DXGI_FORMAT_BC3_UNORM = 77,
    DXGI_FORMAT_BC3_UNORM_SRGB = 78,
    DXGI_FORMAT_R11G11B10_FLOAT = 26,
    DXGI_FORMAT_R8G8_UNORM = 49,
    DXGI_FORMAT_R8_UNORM = 61,
    DXGI_FORMAT_R9G9B9E5_SHAREDEXP = 67,
    DXGI_FORMAT_BC4_UNORM = 80,
    DXGI_FORMAT_BC4_SNORM = 81,
    DXGI_FORMAT_BC5_UNORM = 83,
    DXGI_FORMAT_BC5_SNORM = 84,
    DXGI_FORMAT_B8G8R8A8_UNORM = 87,
    DXGI_FORMAT_B8G8R8A8_UNORM_SRGB = 91,
    DXGI_FORMAT_BC6H_UF16 = 95,   // unsigned half float: MTLPixelFormatBC6H_RGBUfloat (VIvid had the two swapped)
    DXGI_FORMAT_BC6H_SF16 = 96,   // signed: MTLPixelFormatBC6H_RGBFloat
    DXGI_FORMAT_BC7_UNORM = 98,
    DXGI_FORMAT_BC7_UNORM_SRGB = 99,
    // TYPELESS and depth-plane formats (resources whose views pick the type).
    DXGI_FORMAT_R32G32B32A32_TYPELESS = 1,
    DXGI_FORMAT_R16G16B16A16_TYPELESS = 9,
    DXGI_FORMAT_R32G32_TYPELESS = 15,
    DXGI_FORMAT_R32G8X24_TYPELESS = 19,
    DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS = 21,
    DXGI_FORMAT_X32_TYPELESS_G8X24_UINT = 22,
    DXGI_FORMAT_R10G10B10A2_TYPELESS = 23,
    DXGI_FORMAT_R8G8B8A8_TYPELESS = 27,
    DXGI_FORMAT_R16G16_TYPELESS = 33,
    DXGI_FORMAT_R32_TYPELESS = 39,
    DXGI_FORMAT_R24G8_TYPELESS = 44,
    DXGI_FORMAT_R24_UNORM_X8_TYPELESS = 46,
    DXGI_FORMAT_X24_TYPELESS_G8_UINT = 47,
    DXGI_FORMAT_R8G8_TYPELESS = 48,
    DXGI_FORMAT_R16_TYPELESS = 53,
    DXGI_FORMAT_D16_UNORM = 55,
    DXGI_FORMAT_R16_UNORM = 56,
    DXGI_FORMAT_R8_TYPELESS = 60,
    DXGI_FORMAT_BC1_TYPELESS = 70,
    DXGI_FORMAT_BC2_TYPELESS = 73,
    DXGI_FORMAT_BC3_TYPELESS = 76,
    DXGI_FORMAT_BC4_TYPELESS = 79,
    DXGI_FORMAT_BC5_TYPELESS = 82,
    DXGI_FORMAT_B8G8R8A8_TYPELESS = 90,
    DXGI_FORMAT_BC6H_TYPELESS = 94,
    DXGI_FORMAT_BC7_TYPELESS = 97,
};

// Texture/render-target format. Invalid when the core has no equivalent. Apple GPUs have no
// 24-bit depth: D24_UNORM_S8_UINT allocates Depth32Float_Stencil8, as the D3D9 frontend does
// (d3d9_to_gpu.cpp, D3DFMT_D24S8). A TYPELESS format maps to the storage of its family (views
// reinterpret it: RGBA8/BGRA8/BC1-3/BC7 resources get an sRGB view, see ToGpuResourceFormat);
// the depth-plane typeless formats (R24G8, R24_UNORM_X8, R32G8X24, ...) map to the depth texture
// their SRVs read, so a view with that format binds the resource itself.
constexpr gpu::GpuFormat ToGpuFormat(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return gpu::GpuFormat::RGBA32Float;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return gpu::GpuFormat::RGBA16Float;
        case DXGI_FORMAT_R10G10B10A2_UNORM: return gpu::GpuFormat::RGB10A2Unorm;
        case DXGI_FORMAT_R8G8B8A8_UNORM: return gpu::GpuFormat::RGBA8;
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return gpu::GpuFormat::RGBA8_sRGB;
        case DXGI_FORMAT_R16G16_FLOAT: return gpu::GpuFormat::RG16Float;
        case DXGI_FORMAT_R32_FLOAT: return gpu::GpuFormat::R32Float;
        case DXGI_FORMAT_D32_FLOAT: return gpu::GpuFormat::D32Float;
        case DXGI_FORMAT_D16_UNORM: return gpu::GpuFormat::D32Float;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return gpu::GpuFormat::D32Float_S8;
        case DXGI_FORMAT_D24_UNORM_S8_UINT: return gpu::GpuFormat::D32Float_S8;
        case DXGI_FORMAT_R16_FLOAT: return gpu::GpuFormat::R16Float;
        case DXGI_FORMAT_R16_UINT: return gpu::GpuFormat::R16Uint;
        case DXGI_FORMAT_R8_UINT: return gpu::GpuFormat::R8Uint;
        case DXGI_FORMAT_B8G8R8A8_UNORM: return gpu::GpuFormat::BGRA8;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return gpu::GpuFormat::BGRA8_sRGB;
        case DXGI_FORMAT_BC1_UNORM: return gpu::GpuFormat::BC1;
        case DXGI_FORMAT_BC1_UNORM_SRGB: return gpu::GpuFormat::BC1_sRGB;
        case DXGI_FORMAT_BC2_UNORM: return gpu::GpuFormat::BC2;
        case DXGI_FORMAT_BC2_UNORM_SRGB: return gpu::GpuFormat::BC2_sRGB;
        case DXGI_FORMAT_BC3_UNORM: return gpu::GpuFormat::BC3;
        case DXGI_FORMAT_BC3_UNORM_SRGB: return gpu::GpuFormat::BC3_sRGB;
        case DXGI_FORMAT_BC4_UNORM: return gpu::GpuFormat::BC4;
        case DXGI_FORMAT_BC4_SNORM: return gpu::GpuFormat::BC4_Snorm;
        case DXGI_FORMAT_BC5_UNORM: return gpu::GpuFormat::BC5;
        case DXGI_FORMAT_BC5_SNORM: return gpu::GpuFormat::BC5_Snorm;
        case DXGI_FORMAT_BC6H_UF16: return gpu::GpuFormat::BC6H_Ufloat;
        case DXGI_FORMAT_BC6H_SF16: return gpu::GpuFormat::BC6H_Sfloat;
        case DXGI_FORMAT_BC7_UNORM: return gpu::GpuFormat::BC7;
        case DXGI_FORMAT_BC7_UNORM_SRGB: return gpu::GpuFormat::BC7_sRGB;
        case DXGI_FORMAT_R11G11B10_FLOAT: return gpu::GpuFormat::RG11B10Float;
        case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: return gpu::GpuFormat::RGB9E5Float;
        case DXGI_FORMAT_R8_UNORM: return gpu::GpuFormat::R8Unorm;
        case DXGI_FORMAT_R8G8_UNORM: return gpu::GpuFormat::RG8Unorm;
        case DXGI_FORMAT_R32_UINT: return gpu::GpuFormat::R32Uint;
        case DXGI_FORMAT_R32G32_FLOAT: return gpu::GpuFormat::RG32Float;
        case DXGI_FORMAT_R16G16B16A16_UNORM: return gpu::GpuFormat::RGBA16Unorm;
        case DXGI_FORMAT_R16G16_UNORM: return gpu::GpuFormat::RG16Unorm;
        case DXGI_FORMAT_R32G32B32A32_UINT: return gpu::GpuFormat::RGBA32Uint;
        case DXGI_FORMAT_R32G32_UINT: return gpu::GpuFormat::RG32Uint;
        case DXGI_FORMAT_R8G8B8A8_SNORM: return gpu::GpuFormat::RGBA8Snorm;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return gpu::GpuFormat::RGBA32Float;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return gpu::GpuFormat::RGBA16Float;
        case DXGI_FORMAT_R32G32_TYPELESS: return gpu::GpuFormat::RG32Float;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_X24_TYPELESS_G8_UINT: return gpu::GpuFormat::D32Float_S8;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return gpu::GpuFormat::RGB10A2Unorm;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return gpu::GpuFormat::RGBA8;
        case DXGI_FORMAT_R16G16_TYPELESS: return gpu::GpuFormat::RG16Float;
        case DXGI_FORMAT_R32_TYPELESS: return gpu::GpuFormat::R32Float;
        case DXGI_FORMAT_R8G8_TYPELESS: return gpu::GpuFormat::RG8Unorm;
        case DXGI_FORMAT_R16_TYPELESS: return gpu::GpuFormat::R16Float;
        case DXGI_FORMAT_R8_TYPELESS: return gpu::GpuFormat::R8Unorm;
        case DXGI_FORMAT_BC1_TYPELESS: return gpu::GpuFormat::BC1;
        case DXGI_FORMAT_BC2_TYPELESS: return gpu::GpuFormat::BC2;
        case DXGI_FORMAT_BC3_TYPELESS: return gpu::GpuFormat::BC3;
        case DXGI_FORMAT_BC4_TYPELESS: return gpu::GpuFormat::BC4;
        case DXGI_FORMAT_BC5_TYPELESS: return gpu::GpuFormat::BC5;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return gpu::GpuFormat::BGRA8;
        case DXGI_FORMAT_BC6H_TYPELESS: return gpu::GpuFormat::BC6H_Ufloat;
        case DXGI_FORMAT_BC7_TYPELESS: return gpu::GpuFormat::BC7;
        default: return gpu::GpuFormat::Invalid;
    }
}

constexpr bool IsTypeless(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC7_TYPELESS: return true;
        default: return false;
    }
}

// Storage of a D3D12 resource of format `f` (D3D12_RESOURCE_DESC::Format). `depth_stencil` is
// D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL: R32_TYPELESS then allocates Depth32Float, and the 16-bit
// depth formats (R16_TYPELESS, D16_UNORM) are widened to Depth32Float as D24 is (Apple GPUs keep
// Depth16Unorm, but one depth format per family keeps the PSO DSV formats simple). `srgb_view` is
// set for TYPELESS families with an sRGB member, so an SRGB view of the resource binds
// GpuTexture::srgb_resource_id and an UNORM one resource_id. Invalid when unsupported.
constexpr gpu::GpuFormat ToGpuResourceFormat(DXGI_FORMAT f, bool depth_stencil, bool* srgb_view = nullptr) {
    if (srgb_view)
        *srgb_view = f == DXGI_FORMAT_R8G8B8A8_TYPELESS || f == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                     f == DXGI_FORMAT_BC1_TYPELESS || f == DXGI_FORMAT_BC2_TYPELESS ||
                     f == DXGI_FORMAT_BC3_TYPELESS || f == DXGI_FORMAT_BC7_TYPELESS;
    if (depth_stencil) {
        switch (f) {
            case DXGI_FORMAT_R32_TYPELESS:
            case DXGI_FORMAT_D32_FLOAT:
            case DXGI_FORMAT_R16_TYPELESS:
            case DXGI_FORMAT_D16_UNORM: return gpu::GpuFormat::D32Float;
            default: break;
        }
    }
    return ToGpuFormat(f);
}

// Copy layout of one plane of a DXGI format (GetCopyableFootprints): bytes per element and the
// element's width/height in texels (4 for BC). Depth-stencil formats have two planes, depth
// (R32_TYPELESS, 4 bytes) and stencil (R8_TYPELESS, 1 byte), as vkd3d-proton lays them out
// (libs/vkd3d/utils.c:149, depth_stencil_copy_footprints). bytes == 0: unknown or not copyable.
struct DxgiPlaneLayout {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;   // footprint format of the plane
    uint32_t bytes = 0;
    uint32_t block = 1;
};

constexpr uint32_t DxgiPlaneCount(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_X24_TYPELESS_G8_UINT: return 2;
        default: return 1;
    }
}

constexpr DxgiPlaneLayout DxgiPlane(DXGI_FORMAT f, uint32_t plane) {
    if (DxgiPlaneCount(f) == 2)
        return plane == 0 ? DxgiPlaneLayout{DXGI_FORMAT_R32_TYPELESS, 4, 1} : DxgiPlaneLayout{DXGI_FORMAT_R8_TYPELESS, 1, 1};
    if (plane != 0) return {};
    const uint32_t v = static_cast<uint32_t>(f);
    uint32_t bytes = 0, block = 1;
    if (v >= 1 && v <= 4) bytes = 16;          // R32G32B32A32
    else if (v >= 5 && v <= 8) bytes = 12;     // R32G32B32
    else if (v >= 9 && v <= 18) bytes = 8;     // R16G16B16A16, R32G32
    else if (v >= 23 && v <= 43) bytes = 4;    // R10G10B10A2, R11G11B10, R8G8B8A8, R16G16, R32
    else if (v >= 48 && v <= 59) bytes = 2;    // R8G8, R16, D16
    else if (v >= 60 && v <= 65) bytes = 1;    // R8, A8
    else if (v == 67) bytes = 4;               // R9G9B9E5
    else if ((v >= 70 && v <= 72) || (v >= 79 && v <= 81)) { bytes = 8; block = 4; }    // BC1, BC4
    else if ((v >= 73 && v <= 78) || (v >= 82 && v <= 84) || (v >= 94 && v <= 99)) { bytes = 16; block = 4; }
    else if (v == 85 || v == 86 || v == 115) bytes = 2;   // B5G6R5, B5G5R5A1, B4G4R4A4
    else if (v >= 87 && v <= 93) bytes = 4;    // B8G8R8A8, B8G8R8X8, R10G10B10_XR_BIAS_A2
    if (!bytes) return {};
    return {f, bytes, block};
}

// Canonical DXGI format for a core format (D32Float_S8 -> D32_FLOAT_S8X24_UINT, the lossless one).
constexpr DXGI_FORMAT FromGpuFormat(gpu::GpuFormat f) {
    switch (f) {
        case gpu::GpuFormat::BGRA8: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case gpu::GpuFormat::BGRA8_sRGB: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case gpu::GpuFormat::RGBA8: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case gpu::GpuFormat::RGBA8_sRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case gpu::GpuFormat::R8Uint: return DXGI_FORMAT_R8_UINT;
        case gpu::GpuFormat::R16Uint: return DXGI_FORMAT_R16_UINT;
        case gpu::GpuFormat::R16Float: return DXGI_FORMAT_R16_FLOAT;
        case gpu::GpuFormat::RG16Float: return DXGI_FORMAT_R16G16_FLOAT;
        case gpu::GpuFormat::RGBA16Float: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case gpu::GpuFormat::R32Float: return DXGI_FORMAT_R32_FLOAT;
        case gpu::GpuFormat::RGBA32Float: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case gpu::GpuFormat::RGB10A2Unorm: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case gpu::GpuFormat::BC1: return DXGI_FORMAT_BC1_UNORM;
        case gpu::GpuFormat::BC1_sRGB: return DXGI_FORMAT_BC1_UNORM_SRGB;
        case gpu::GpuFormat::BC2: return DXGI_FORMAT_BC2_UNORM;
        case gpu::GpuFormat::BC2_sRGB: return DXGI_FORMAT_BC2_UNORM_SRGB;
        case gpu::GpuFormat::BC3: return DXGI_FORMAT_BC3_UNORM;
        case gpu::GpuFormat::BC3_sRGB: return DXGI_FORMAT_BC3_UNORM_SRGB;
        case gpu::GpuFormat::BC4: return DXGI_FORMAT_BC4_UNORM;
        case gpu::GpuFormat::BC4_Snorm: return DXGI_FORMAT_BC4_SNORM;
        case gpu::GpuFormat::BC5: return DXGI_FORMAT_BC5_UNORM;
        case gpu::GpuFormat::BC5_Snorm: return DXGI_FORMAT_BC5_SNORM;
        case gpu::GpuFormat::BC6H_Ufloat: return DXGI_FORMAT_BC6H_UF16;
        case gpu::GpuFormat::BC6H_Sfloat: return DXGI_FORMAT_BC6H_SF16;
        case gpu::GpuFormat::BC7: return DXGI_FORMAT_BC7_UNORM;
        case gpu::GpuFormat::BC7_sRGB: return DXGI_FORMAT_BC7_UNORM_SRGB;
        case gpu::GpuFormat::RG11B10Float: return DXGI_FORMAT_R11G11B10_FLOAT;
        case gpu::GpuFormat::RGB9E5Float: return DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
        case gpu::GpuFormat::R8Unorm: return DXGI_FORMAT_R8_UNORM;
        case gpu::GpuFormat::RG8Unorm: return DXGI_FORMAT_R8G8_UNORM;
        case gpu::GpuFormat::R32Uint: return DXGI_FORMAT_R32_UINT;
        case gpu::GpuFormat::RG32Float: return DXGI_FORMAT_R32G32_FLOAT;
        case gpu::GpuFormat::RGBA16Unorm: return DXGI_FORMAT_R16G16B16A16_UNORM;
        case gpu::GpuFormat::RG16Unorm: return DXGI_FORMAT_R16G16_UNORM;
        case gpu::GpuFormat::RGBA32Uint: return DXGI_FORMAT_R32G32B32A32_UINT;
        case gpu::GpuFormat::RG32Uint: return DXGI_FORMAT_R32G32_UINT;
        case gpu::GpuFormat::RGBA8Snorm: return DXGI_FORMAT_R8G8B8A8_SNORM;
        case gpu::GpuFormat::D32Float: return DXGI_FORMAT_D32_FLOAT;
        case gpu::GpuFormat::D32Float_S8: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        default: return DXGI_FORMAT_UNKNOWN;   // Invalid, BGR10A2Unorm (no DXGI equivalent)
    }
}

// Vertex attribute format for D3D12_INPUT_ELEMENT_DESC::Format. Invalid when unsupported.
constexpr gpu::GpuVertexFormat ToGpuVertexFormat(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_FLOAT: return gpu::GpuVertexFormat::Float1;
        case DXGI_FORMAT_R32G32_FLOAT: return gpu::GpuVertexFormat::Float2;
        case DXGI_FORMAT_R32G32B32_FLOAT: return gpu::GpuVertexFormat::Float3;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return gpu::GpuVertexFormat::Float4;
        case DXGI_FORMAT_B8G8R8A8_UNORM: return gpu::GpuVertexFormat::UChar4N_BGRA;
        case DXGI_FORMAT_R8G8B8A8_UNORM: return gpu::GpuVertexFormat::UChar4N;
        case DXGI_FORMAT_R8G8B8A8_UINT: return gpu::GpuVertexFormat::UChar4;
        case DXGI_FORMAT_R8G8B8A8_SNORM: return gpu::GpuVertexFormat::Char4N;
        case DXGI_FORMAT_R8G8B8A8_SINT: return gpu::GpuVertexFormat::Char4;
        case DXGI_FORMAT_R16G16_SNORM: return gpu::GpuVertexFormat::Short2N;
        case DXGI_FORMAT_R16G16B16A16_SNORM: return gpu::GpuVertexFormat::Short4N;
        case DXGI_FORMAT_R16G16_SINT: return gpu::GpuVertexFormat::Short2;
        case DXGI_FORMAT_R16G16B16A16_SINT: return gpu::GpuVertexFormat::Short4;
        case DXGI_FORMAT_R16G16_UNORM: return gpu::GpuVertexFormat::UShort2N;
        case DXGI_FORMAT_R16G16B16A16_UNORM: return gpu::GpuVertexFormat::UShort4N;
        case DXGI_FORMAT_R16G16_FLOAT: return gpu::GpuVertexFormat::Half2;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return gpu::GpuVertexFormat::Half4;
        default: return gpu::GpuVertexFormat::Invalid;
    }
}

// Size in bytes of a vertex attribute format (D3D12_APPEND_ALIGNED_ELEMENT). 0 if unsupported.
constexpr uint32_t VertexFormatSize(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32_FLOAT: return 4;
        case DXGI_FORMAT_R32G32_FLOAT: return 8;
        case DXGI_FORMAT_R32G32B32_FLOAT: return 12;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R16G16_FLOAT: return 4;
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return 8;
        default: return 0;
    }
}

struct DXGI_SAMPLE_DESC {
    uint32_t Count = 1;
    uint32_t Quality = 0;
};

enum DXGI_SWAP_EFFECT : uint32_t {
    DXGI_SWAP_EFFECT_DISCARD = 0,
    DXGI_SWAP_EFFECT_SEQUENTIAL = 1,
    DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL = 3,
    DXGI_SWAP_EFFECT_FLIP_DISCARD = 4,
};

enum DXGI_SCALING : uint32_t {
    DXGI_SCALING_STRETCH = 0,
    DXGI_SCALING_NONE = 1,
    DXGI_SCALING_ASPECT_RATIO_STRETCH = 2,
};

enum DXGI_ALPHA_MODE : uint32_t {
    DXGI_ALPHA_MODE_UNSPECIFIED = 0,
    DXGI_ALPHA_MODE_PREMULTIPLIED = 1,
    DXGI_ALPHA_MODE_STRAIGHT = 2,
    DXGI_ALPHA_MODE_IGNORE = 3,
};

// DXGI_USAGE
constexpr uint32_t DXGI_USAGE_SHADER_INPUT = 0x00000010u;
constexpr uint32_t DXGI_USAGE_RENDER_TARGET_OUTPUT = 0x00000020u;
constexpr uint32_t DXGI_USAGE_BACK_BUFFER = 0x00000040u;

// DXGI_PRESENT flags
constexpr uint32_t DXGI_PRESENT_TEST = 0x00000001u;
constexpr uint32_t DXGI_PRESENT_DO_NOT_SEQUENCE = 0x00000002u;
constexpr uint32_t DXGI_PRESENT_RESTART = 0x00000004u;
constexpr uint32_t DXGI_PRESENT_DO_NOT_WAIT = 0x00000008u;
constexpr uint32_t DXGI_PRESENT_ALLOW_TEARING = 0x00000200u;

// DXGI_SWAP_CHAIN_FLAG
constexpr uint32_t DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT = 64u;
constexpr uint32_t DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING = 2048u;

// ---- Outputs (dxgi1_2.h): DXGI_MODE_DESC1 has the Windows x64 layout (32 bytes); its first
// 28 bytes are a DXGI_MODE_DESC. ----
struct DXGI_RATIONAL {
    uint32_t Numerator = 0;
    uint32_t Denominator = 0;
};
constexpr uint32_t DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED = 0, DXGI_MODE_SCANLINE_ORDER_PROGRESSIVE = 1;
constexpr uint32_t DXGI_MODE_SCALING_UNSPECIFIED = 0, DXGI_MODE_SCALING_CENTERED = 1, DXGI_MODE_SCALING_STRETCHED = 2;
constexpr uint32_t DXGI_MODE_ROTATION_IDENTITY = 1, DXGI_MODE_ROTATION_ROTATE90 = 2, DXGI_MODE_ROTATION_ROTATE180 = 3,
                   DXGI_MODE_ROTATION_ROTATE270 = 4;
constexpr uint32_t DXGI_ENUM_MODES_INTERLACED = 1u, DXGI_ENUM_MODES_SCALING = 2u, DXGI_ENUM_MODES_STEREO = 4u;
struct DXGI_MODE_DESC1 {
    uint32_t Width = 0;
    uint32_t Height = 0;
    DXGI_RATIONAL RefreshRate{};
    DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN;
    uint32_t ScanlineOrdering = DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED;
    uint32_t Scaling = DXGI_MODE_SCALING_UNSPECIFIED;
    int32_t Stereo = 0;   // BOOL
};

// ---- IDXGIAdapter3::QueryVideoMemoryInfo ----
constexpr uint32_t DXGI_MEMORY_SEGMENT_GROUP_LOCAL = 0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL = 1;
struct DXGI_QUERY_VIDEO_MEMORY_INFO {
    uint64_t Budget = 0;
    uint64_t CurrentUsage = 0;
    uint64_t AvailableForReservation = 0;
    uint64_t CurrentReservation = 0;
};

struct DXGI_SWAP_CHAIN_DESC1 {
    uint32_t Width = 0;
    uint32_t Height = 0;
    DXGI_FORMAT Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    int32_t Stereo = 0;   // BOOL
    DXGI_SAMPLE_DESC SampleDesc{};
    uint32_t BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    uint32_t BufferCount = 2;
    DXGI_SCALING Scaling = DXGI_SCALING_STRETCH;
    DXGI_SWAP_EFFECT SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    DXGI_ALPHA_MODE AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    uint32_t Flags = 0;
};

struct LUID {
    uint32_t LowPart = 0;
    int32_t HighPart = 0;
};

// DXGI_ADAPTER_FLAG
constexpr uint32_t DXGI_ADAPTER_FLAG_NONE = 0;
constexpr uint32_t DXGI_ADAPTER_FLAG_SOFTWARE = 2;

// Description is UTF-16 (WCHAR[128]) as on Windows; wchar_t is 32-bit on macOS.
struct DXGI_ADAPTER_DESC1 {
    char16_t Description[128]{};
    uint32_t VendorId = 0;
    uint32_t DeviceId = 0;
    uint32_t SubSysId = 0;
    uint32_t Revision = 0;
    uint64_t DedicatedVideoMemory = 0;   // SIZE_T
    uint64_t DedicatedSystemMemory = 0;
    uint64_t SharedSystemMemory = 0;
    LUID AdapterLuid{};
    uint32_t Flags = DXGI_ADAPTER_FLAG_NONE;
};

} // namespace macky::dxgi
