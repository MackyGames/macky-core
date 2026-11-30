#include "render_core/frontends/d3d9/d3d9_to_gpu.hpp"

#include <algorithm>
#include <cstring>

namespace macky::d3d9 {

using namespace macky::gpu;

GpuFormat ToGpuFormat(uint32_t d3dfmt, bool srgb) {
    switch (d3dfmt) {
        // X8R8G8B8 shares the BGRA8 layout; ignoring alpha is the sampler/blend side's job.
        case 21u: case 22u: return srgb ? GpuFormat::BGRA8_sRGB : GpuFormat::BGRA8; // A8R8G8B8, X8R8G8B8
        case 32u: case 33u: return srgb ? GpuFormat::RGBA8_sRGB : GpuFormat::RGBA8; // A8B8G8R8, X8B8G8R8
        case 35u: return GpuFormat::BGR10A2Unorm; // A2R10G10B10: same bits as MTLPixelFormatBGR10A2Unorm
        case 31u: return GpuFormat::RGB10A2Unorm; // A2B10G10R10
        case 111u: return GpuFormat::R16Float;    // R16F
        case 112u: return GpuFormat::RG16Float;   // G16R16F
        case 113u: return GpuFormat::RGBA16Float; // A16B16G16R16F
        case 114u: return GpuFormat::R32Float;    // R32F
        case 116u: return GpuFormat::RGBA32Float; // A32B32G32R32F
        // Depth: the backend allocates Depth32Float_Stencil8 for every stencil format.
        case 75u: case 73u: case 79u: case 83u: return GpuFormat::D32Float_S8; // D24S8, D15S1, D24X4S4, D24FS8
        case 70u: case 71u: case 77u: case 80u: case 82u: return GpuFormat::D32Float; // D16_LOCKABLE, D32, D24X8, D16, D32F_LOCKABLE
        default: break;
    }
    // DXT2/DXT4 (premultiplied) decode as DXT3/DXT5, as x86_d3d9_bridge does.
    if (d3dfmt == MakeFourCC('D', 'X', 'T', '1')) return srgb ? GpuFormat::BC1_sRGB : GpuFormat::BC1;
    if (d3dfmt == MakeFourCC('D', 'X', 'T', '2') || d3dfmt == MakeFourCC('D', 'X', 'T', '3'))
        return srgb ? GpuFormat::BC2_sRGB : GpuFormat::BC2;
    if (d3dfmt == MakeFourCC('D', 'X', 'T', '4') || d3dfmt == MakeFourCC('D', 'X', 'T', '5'))
        return srgb ? GpuFormat::BC3_sRGB : GpuFormat::BC3;
    return GpuFormat::Invalid;
}

GpuVertexFormat ToGpuVertexFormat(uint8_t d3ddecltype) {
    switch (d3ddecltype) {
        case 0: return GpuVertexFormat::Float1;       // FLOAT1
        case 1: return GpuVertexFormat::Float2;       // FLOAT2
        case 2: return GpuVertexFormat::Float3;       // FLOAT3
        case 3: return GpuVertexFormat::Float4;       // FLOAT4
        case 4: return GpuVertexFormat::UChar4N_BGRA; // D3DCOLOR
        case 5: return GpuVertexFormat::UChar4;       // UBYTE4
        case 6: return GpuVertexFormat::Short2;       // SHORT2
        case 7: return GpuVertexFormat::Short4;       // SHORT4
        case 8: return GpuVertexFormat::UChar4N;      // UBYTE4N
        case 9: return GpuVertexFormat::Short2N;      // SHORT2N
        case 10: return GpuVertexFormat::Short4N;     // SHORT4N
        case 11: return GpuVertexFormat::UShort2N;    // USHORT2N
        case 12: return GpuVertexFormat::UShort4N;    // USHORT4N
        case 15: return GpuVertexFormat::Half2;       // FLOAT16_2
        case 16: return GpuVertexFormat::Half4;       // FLOAT16_4
        default: return GpuVertexFormat::Invalid;     // UDEC3 (13), DEC3N (14), UNUSED (17)
    }
}

GpuBlendFactor ToGpuBlendFactor(uint32_t d3dblend) {
    switch (d3dblend) {
        case 1: return GpuBlendFactor::Zero;
        case 2: return GpuBlendFactor::One;
        case 3: return GpuBlendFactor::SrcColor;
        case 4: return GpuBlendFactor::OneMinusSrcColor;
        case 5: return GpuBlendFactor::SrcAlpha;
        case 6: return GpuBlendFactor::OneMinusSrcAlpha;
        case 7: return GpuBlendFactor::DstAlpha;
        case 8: return GpuBlendFactor::OneMinusDstAlpha;
        case 9: return GpuBlendFactor::DstColor;
        case 10: return GpuBlendFactor::OneMinusDstColor;
        case 11: return GpuBlendFactor::SrcAlphaSaturate;
        case 14: return GpuBlendFactor::BlendColor;         // BLENDFACTOR
        case 15: return GpuBlendFactor::OneMinusBlendColor; // INVBLENDFACTOR
        default: return GpuBlendFactor::One; // BOTHSRCALPHA (12) / BOTHINVSRCALPHA (13): caller resolves
    }
}

GpuBlendOp ToGpuBlendOp(uint32_t d3dblendop) {
    switch (d3dblendop) {
        case 2: return GpuBlendOp::Subtract;
        case 3: return GpuBlendOp::ReverseSubtract; // REVSUBTRACT
        case 4: return GpuBlendOp::Min;
        case 5: return GpuBlendOp::Max;
        default: return GpuBlendOp::Add;
    }
}

GpuCompare ToGpuCompare(uint32_t d3dcmp) {
    switch (d3dcmp) {
        case 1: return GpuCompare::Never;
        case 2: return GpuCompare::Less;
        case 3: return GpuCompare::Equal;
        case 4: return GpuCompare::LessEqual;
        case 5: return GpuCompare::Greater;
        case 6: return GpuCompare::NotEqual;
        case 7: return GpuCompare::GreaterEqual;
        default: return GpuCompare::Always;
    }
}

GpuStencilOp ToGpuStencilOp(uint32_t d3dstencilop) {
    switch (d3dstencilop) {
        case 2: return GpuStencilOp::Zero;
        case 3: return GpuStencilOp::Replace;
        case 4: return GpuStencilOp::IncrClamp; // INCRSAT
        case 5: return GpuStencilOp::DecrClamp; // DECRSAT
        case 6: return GpuStencilOp::Invert;
        case 7: return GpuStencilOp::IncrWrap;  // INCR
        case 8: return GpuStencilOp::DecrWrap;  // DECR
        default: return GpuStencilOp::Keep;
    }
}

GpuCull ToGpuCull(uint32_t d3dcull) {
    switch (d3dcull) {
        case 2: return GpuCull::Front; // D3DCULL_CW: clockwise faces are the front faces
        case 3: return GpuCull::Back;  // D3DCULL_CCW
        default: return GpuCull::None;
    }
}

GpuAddress ToGpuAddress(uint32_t d3dtaddress) {
    switch (d3dtaddress) {
        case 2: return GpuAddress::MirrorRepeat;      // MIRROR
        case 3: return GpuAddress::ClampToEdge;       // CLAMP
        case 4: return GpuAddress::ClampToBorder;     // BORDER
        case 5: return GpuAddress::MirrorClampToEdge; // MIRRORONCE
        default: return GpuAddress::Repeat;           // WRAP
    }
}

GpuFilter ToGpuFilter(uint32_t d3dtexf) {
    // LINEAR (2), ANISOTROPIC (3), PYRAMIDALQUAD (6), GAUSSIANQUAD (7) all filter linearly.
    return d3dtexf >= 2 ? GpuFilter::Linear : GpuFilter::Nearest;
}

GpuMipFilter ToGpuMipFilter(uint32_t d3dtexf) {
    if (d3dtexf == 0) return GpuMipFilter::None;
    return d3dtexf == 1 ? GpuMipFilter::Nearest : GpuMipFilter::Linear;
}

GpuPrimitive ToGpuPrimitive(uint32_t d3dpt) {
    switch (d3dpt) {
        case 1: return GpuPrimitive::Points;
        case 2: return GpuPrimitive::Lines;
        case 3: return GpuPrimitive::LineStrip;
        case 5: return GpuPrimitive::TriangleStrip;
        default: return GpuPrimitive::Triangles; // TRIANGLELIST (4), TRIANGLEFAN (6, expanded by the caller)
    }
}

GpuSamplerDesc BuildGpuSamplerDesc(const uint32_t sampler_states[kSampStateCount], uint32_t texture_lod) {
    GpuSamplerDesc s{};
    const uint32_t au = sampler_states[kSampAddressU];
    const uint32_t av = sampler_states[kSampAddressV];
    const uint32_t aw = sampler_states[kSampAddressW];
    s.u = ToGpuAddress(au);
    s.v = ToGpuAddress(av);
    s.w = ToGpuAddress(aw);
    const uint32_t mag = sampler_states[kSampMagFilter];
    const uint32_t min = sampler_states[kSampMinFilter];
    s.mag = ToGpuFilter(mag);
    s.min = ToGpuFilter(min);
    s.mip = ToGpuMipFilter(sampler_states[kSampMipFilter]);
    // D3DSAMP_MAXANISOTROPY only counts when a filter is D3DTEXF_ANISOTROPIC (3), as in D3D9.
    const bool aniso = mag == 3u || min == 3u;
    s.max_anisotropy = aniso ? static_cast<uint8_t>(std::clamp<uint32_t>(sampler_states[kSampMaxAnisotropy], 1u, 16u)) : 1u;
    // D3DSAMP_MAXMIPLEVEL and SetLOD both name the most detailed level sampled; the larger wins.
    s.lod_min_clamp = static_cast<float>(std::max(sampler_states[kSampMaxMipLevel], texture_lod));
    // D3DSAMP_MIPMAPLODBIAS is a float stored in the DWORD's bits.
    float bias = 0.0f;
    std::memcpy(&bias, &sampler_states[kSampMipMapLodBias], sizeof(bias));
    s.lod_bias = bias;
    // Border colour only matters with D3DTADDRESS_BORDER; 0 otherwise keeps one sampler per state set.
    // D3DCOLOR is ARGB; border_rgba is RGBA8 in memory order (R in the low byte).
    if (au == 4u || av == 4u || aw == 4u) {
        const uint32_t argb = sampler_states[kSampBorderColor];
        const uint32_t a = argb >> 24, r = (argb >> 16) & 0xFFu, g = (argb >> 8) & 0xFFu, b = argb & 0xFFu;
        s.border_rgba = r | (g << 8) | (b << 16) | (a << 24);
    }
    // D3D9 samplers have no comparison mode: compare stays at its default.
    return s;
}

GpuDepthStencilDesc BuildGpuDepthStencilDesc(const uint32_t* render_states_256) {
    const uint32_t* rs = render_states_256;
    GpuDepthStencilDesc d{};
    // D3DRS_ZENABLE: D3DZB_TRUE (1) or D3DZB_USEW (2). Without a depth test nothing is written either.
    d.depth_test = rs[kRsZEnable] != 0u;
    d.depth_write = d.depth_test && rs[kRsZWriteEnable] != 0u;
    d.depth_compare = d.depth_test ? ToGpuCompare(rs[kRsZFunc]) : GpuCompare::Always;
    d.stencil_enable = rs[kRsStencilEnable] != 0u;
    if (!d.stencil_enable) return d; // canonical defaults: one cache entry for "stencil off"
    d.stencil_read_mask = static_cast<uint8_t>(rs[kRsStencilMask] & 0xFFu);
    d.stencil_write_mask = static_cast<uint8_t>(rs[kRsStencilWriteMask] & 0xFFu);
    // D3D9 front = clockwise. D3DRS_CCW_* is the back face only under TWOSIDEDSTENCILMODE;
    // otherwise both faces use the CW state. D3DRS_STENCILREF is encoder state, not part of this.
    d.front.compare = ToGpuCompare(rs[kRsStencilFunc]);
    d.front.fail_op = ToGpuStencilOp(rs[kRsStencilFail]);
    d.front.depth_fail_op = ToGpuStencilOp(rs[kRsStencilZFail]);
    d.front.pass_op = ToGpuStencilOp(rs[kRsStencilPass]);
    if (rs[kRsTwoSidedStencilMode] != 0u) {
        d.back.compare = ToGpuCompare(rs[kRsCcwStencilFunc]);
        d.back.fail_op = ToGpuStencilOp(rs[kRsCcwStencilFail]);
        d.back.depth_fail_op = ToGpuStencilOp(rs[kRsCcwStencilZFail]);
        d.back.pass_op = ToGpuStencilOp(rs[kRsCcwStencilPass]);
    } else {
        d.back = d.front;
    }
    return d;
}

} // namespace macky::d3d9
