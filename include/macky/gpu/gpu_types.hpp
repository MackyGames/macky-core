#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace macky::gpu {

// Pure C++17 vocabulary for render_core/gpu/ (Metal 4 / macOS 26).
// Zero Direct3D enums and zero Objective-C / Metal types in public headers.

enum class GpuFormat : uint16_t {
    Invalid = 0,
    BGRA8,
    BGRA8_sRGB,
    RGBA8,
    RGBA8_sRGB,
    R8Uint,
    R16Uint,
    R16Float,
    RG16Float,
    RGBA16Float,
    R32Float,
    RGBA32Float,
    BGR10A2Unorm,
    RGB10A2Unorm,
    BC1,
    BC1_sRGB,
    BC2,
    BC2_sRGB,
    BC3,
    BC3_sRGB,
    D32Float,
    D32Float_S8,
    // Appended (values are part of pipeline identities): D3D12 / DXGI formats.
    BC4,            // BC4_UNORM
    BC4_Snorm,
    BC5,            // BC5_UNORM
    BC5_Snorm,
    BC6H_Ufloat,    // DXGI_FORMAT_BC6H_UF16 (95)
    BC6H_Sfloat,    // DXGI_FORMAT_BC6H_SF16 (96)
    BC7,
    BC7_sRGB,
    RG11B10Float,
    RGB9E5Float,
    R8Unorm,
    RG8Unorm,
    R32Uint,
    RG32Float,
    RGBA16Unorm,
};

// Block-compressed (4x4 blocks): BC1..BC7.
constexpr bool IsBlockCompressed(GpuFormat f) {
    switch (f) {
        case GpuFormat::BC1: case GpuFormat::BC1_sRGB: case GpuFormat::BC2: case GpuFormat::BC2_sRGB:
        case GpuFormat::BC3: case GpuFormat::BC3_sRGB: case GpuFormat::BC4: case GpuFormat::BC4_Snorm:
        case GpuFormat::BC5: case GpuFormat::BC5_Snorm: case GpuFormat::BC6H_Ufloat: case GpuFormat::BC6H_Sfloat:
        case GpuFormat::BC7: case GpuFormat::BC7_sRGB: return true;
        default: return false;
    }
}

// Bytes per 4x4 block of a block-compressed format (BC1/BC4: 8, the rest: 16); 0 otherwise.
constexpr uint32_t BlockBytes(GpuFormat f) {
    switch (f) {
        case GpuFormat::BC1: case GpuFormat::BC1_sRGB: case GpuFormat::BC4: case GpuFormat::BC4_Snorm: return 8;
        default: return IsBlockCompressed(f) ? 16u : 0u;
    }
}

enum class GpuVertexFormat : uint8_t {
    Invalid = 0,
    Float1,
    Float2,
    Float3,
    Float4,
    UChar4N_BGRA,
    UChar4N,
    UChar4,
    Char4N,
    Char4,
    Short2N,
    Short4N,
    Short2,
    Short4,
    UShort2N,
    UShort4N,
    Half2,
    Half4,
};

enum class GpuBlendFactor : uint8_t {
    Zero = 0,
    One,
    SrcColor,
    OneMinusSrcColor,
    SrcAlpha,
    OneMinusSrcAlpha,
    DstAlpha,
    OneMinusDstAlpha,
    DstColor,
    OneMinusDstColor,
    SrcAlphaSaturate,
    BlendColor,
    OneMinusBlendColor,
    BlendAlpha,
    OneMinusBlendAlpha,
};

enum class GpuBlendOp : uint8_t {
    Add = 0,
    Subtract,
    ReverseSubtract,
    Min,
    Max,
};

enum class GpuCompare : uint8_t {
    Never = 0,
    Less,
    Equal,
    LessEqual,
    Greater,
    NotEqual,
    GreaterEqual,
    Always,
};

enum class GpuStencilOp : uint8_t {
    Keep = 0,
    Zero,
    Replace,
    IncrClamp,
    DecrClamp,
    Invert,
    IncrWrap,
    DecrWrap,
};

enum class GpuCull : uint8_t {
    None = 0,
    Front,
    Back,
};

enum class GpuWinding : uint8_t {
    Clockwise = 0,
    CounterClockwise,
};

enum class GpuAddress : uint8_t {
    Repeat = 0,
    MirrorRepeat,
    ClampToEdge,
    ClampToBorder,
    MirrorClampToEdge,
};

enum class GpuFilter : uint8_t {
    Nearest = 0,
    Linear,
};

enum class GpuMipFilter : uint8_t {
    None = 0,
    Nearest,
    Linear,
};

enum class GpuPrimitive : uint8_t {
    Points = 0,
    Lines,
    LineStrip,
    Triangles,
    TriangleStrip,
};

enum class GpuTextureType : uint8_t {
    Tex2D = 0,
    Tex2DArray,
    Cube,
    Tex3D,
};

enum GpuUsage : uint8_t {
    kUsageSampled = 1u << 0,
    kUsageRenderTarget = 1u << 1,
    kUsageStorage = 1u << 2,
};

enum GpuStage : uint8_t {
    kStageVertex = 1u << 0,
    kStageFragment = 1u << 1,
    kStageCompute = 1u << 2,
    kStageBlit = 1u << 3,
    kStageObject = 1u << 4,
    kStageMesh = 1u << 5,
};

using GpuTimeline = uint64_t;

struct GpuTextureDesc {
    GpuTextureType type = GpuTextureType::Tex2D;
    GpuFormat format = GpuFormat::BGRA8;
    uint32_t width = 1;
    uint32_t height = 1;
    uint32_t depth = 1;
    uint32_t mip_levels = 1;
    uint8_t sample_count = 1;
    uint8_t usage = kUsageSampled;
    // Also create an sRGB view of a linear format (BGRA8, RGBA8, BC1, BC2, BC3) and expose it as
    // GpuTexture::srgb_resource_id (D3DSAMP_SRGBTEXTURE toggles per draw on the same texture).
    // Formats without an sRGB variant fail CreateTexture; *_sRGB formats reuse resource_id.
    bool srgb_view = false;
};

struct GpuSamplerDesc {
    GpuAddress u = GpuAddress::Repeat;
    GpuAddress v = GpuAddress::Repeat;
    GpuAddress w = GpuAddress::Repeat;
    GpuFilter mag = GpuFilter::Linear;
    GpuFilter min = GpuFilter::Linear;
    GpuMipFilter mip = GpuMipFilter::None;
    uint8_t max_anisotropy = 1;
    uint8_t pad0 = 0;
    float lod_min_clamp = 0.0f;
    float lod_bias = 0.0f;
    // RGBA8 in memory order: R in the low byte, A in the high byte (0xAABBGGRR), the same
    // packing d3d9_to_gpu.cpp produces from a D3DCOLOR (0xAARRGGBB).
    uint32_t border_rgba = 0;
    GpuCompare compare = GpuCompare::Never;
    uint8_t pad1[3]{};

    bool operator==(const GpuSamplerDesc& o) const {
        return std::memcmp(this, &o, sizeof(*this)) == 0;
    }
};
static_assert(sizeof(GpuSamplerDesc) == 24, "GpuSamplerDesc must have no uninitialized padding");

struct GpuStencilFaceDesc {
    GpuCompare compare = GpuCompare::Always;
    GpuStencilOp fail_op = GpuStencilOp::Keep;
    GpuStencilOp depth_fail_op = GpuStencilOp::Keep;
    GpuStencilOp pass_op = GpuStencilOp::Keep;
};

struct GpuDepthStencilDesc {
    bool depth_test = false;
    bool depth_write = false;
    GpuCompare depth_compare = GpuCompare::LessEqual;
    bool stencil_enable = false;
    uint8_t stencil_read_mask = 0xFF;
    uint8_t stencil_write_mask = 0xFF;
    uint8_t pad[2]{};
    GpuStencilFaceDesc front{};
    GpuStencilFaceDesc back{};

    bool operator==(const GpuDepthStencilDesc& o) const {
        return std::memcmp(this, &o, sizeof(*this)) == 0;
    }
};
static_assert(sizeof(GpuDepthStencilDesc) == 16, "GpuDepthStencilDesc must have no uninitialized padding");

struct GpuVertexAttr {
    uint8_t location = 0;
    uint8_t stream = 0;
    GpuVertexFormat format = GpuVertexFormat::Invalid;
    uint8_t pad = 0;
    uint16_t offset = 0;
    uint16_t pad2 = 0;
};
static_assert(sizeof(GpuVertexAttr) == 8, "GpuVertexAttr must be 8 bytes");

struct GpuVertexLayout {
    GpuVertexAttr attrs[16]{};
    uint16_t strides[16]{};
    uint16_t stream_mask = 0;
    uint8_t attr_count = 0;
    uint8_t pad = 0;

    bool operator==(const GpuVertexLayout& o) const {
        return std::memcmp(this, &o, sizeof(*this)) == 0;
    }
};
static_assert(sizeof(GpuVertexLayout) == 164, "GpuVertexLayout must have no uninitialized padding");

struct GpuColorAttachmentDesc {
    GpuFormat format = GpuFormat::Invalid;
    uint8_t blend_enable = 0;
    GpuBlendFactor src_rgb = GpuBlendFactor::One;
    GpuBlendFactor dst_rgb = GpuBlendFactor::Zero;
    GpuBlendOp op_rgb = GpuBlendOp::Add;
    GpuBlendFactor src_alpha = GpuBlendFactor::One;
    GpuBlendFactor dst_alpha = GpuBlendFactor::Zero;
    GpuBlendOp op_alpha = GpuBlendOp::Add;
    uint8_t write_mask = 0xFu;
    uint8_t pad[2]{};
};
static_assert(sizeof(GpuColorAttachmentDesc) == 12, "GpuColorAttachmentDesc must be 12 bytes");

struct GpuPipelineDesc {
    uint64_t vertex_shader = 0;
    uint64_t fragment_shader = 0;
    uint32_t specialization = 0;
    uint8_t color_count = 1;
    uint8_t sample_count = 1;
    GpuPrimitive topology = GpuPrimitive::Triangles;
    uint8_t pad0 = 0;
    GpuFormat depth_stencil_format = GpuFormat::Invalid;
    uint16_t pad1 = 0;
    GpuColorAttachmentDesc color[8]{};
    GpuVertexLayout layout{};

    bool operator==(const GpuPipelineDesc& o) const {
        return std::memcmp(this, &o, sizeof(*this)) == 0;
    }
};
static_assert(sizeof(GpuPipelineDesc) == 288, "GpuPipelineDesc must have no uninitialized padding");

inline uint64_t HashBytesFnv1a(const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

} // namespace macky::gpu
