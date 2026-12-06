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
    DXGI_FORMAT_D32_FLOAT_S8X24_UINT = 20,
    DXGI_FORMAT_R10G10B10A2_UNORM = 24,
    DXGI_FORMAT_R8G8B8A8_UNORM = 28,
    DXGI_FORMAT_R8G8B8A8_UNORM_SRGB = 29,
    DXGI_FORMAT_R8G8B8A8_UINT = 30,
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
};

// Texture/render-target format. Invalid when the core has no equivalent. Apple GPUs have no
// 24-bit depth: D24_UNORM_S8_UINT allocates Depth32Float_Stencil8, as the D3D9 frontend does
// (d3d9_to_gpu.cpp, D3DFMT_D24S8).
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
        default: return gpu::GpuFormat::Invalid;
    }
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
