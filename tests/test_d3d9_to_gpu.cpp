// Pure D3D9 -> macky::gpu translation: every mapping, no GPU.
#include "render_core/frontends/d3d9/d3d9_to_gpu.hpp"

#undef NDEBUG
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>

using namespace macky::gpu;
using namespace macky::d3d9;

namespace {

uint32_t FloatBits(float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, sizeof(u));
    return u;
}

void TestFormats() {
    assert(ToGpuFormat(21u) == GpuFormat::BGRA8);
    assert(ToGpuFormat(22u) == GpuFormat::BGRA8);
    assert(ToGpuFormat(21u, true) == GpuFormat::BGRA8_sRGB);
    assert(ToGpuFormat(22u, true) == GpuFormat::BGRA8_sRGB);
    assert(ToGpuFormat(32u) == GpuFormat::RGBA8);
    assert(ToGpuFormat(33u, true) == GpuFormat::RGBA8_sRGB);
    assert(ToGpuFormat(35u) == GpuFormat::BGR10A2Unorm);       // A2R10G10B10
    assert(ToGpuFormat(35u, true) == GpuFormat::BGR10A2Unorm); // no sRGB variant
    assert(ToGpuFormat(31u) == GpuFormat::RGB10A2Unorm);       // A2B10G10R10
    assert(ToGpuFormat(111u) == GpuFormat::R16Float);
    assert(ToGpuFormat(112u) == GpuFormat::RG16Float);
    assert(ToGpuFormat(113u) == GpuFormat::RGBA16Float);
    assert(ToGpuFormat(114u) == GpuFormat::R32Float);
    assert(ToGpuFormat(116u) == GpuFormat::RGBA32Float);

    const uint32_t dxt1 = MakeFourCC('D', 'X', 'T', '1');
    const uint32_t dxt2 = MakeFourCC('D', 'X', 'T', '2');
    const uint32_t dxt3 = MakeFourCC('D', 'X', 'T', '3');
    const uint32_t dxt4 = MakeFourCC('D', 'X', 'T', '4');
    const uint32_t dxt5 = MakeFourCC('D', 'X', 'T', '5');
    assert(dxt1 == 0x31545844u);
    assert(ToGpuFormat(dxt1) == GpuFormat::BC1);
    assert(ToGpuFormat(dxt1, true) == GpuFormat::BC1_sRGB);
    assert(ToGpuFormat(dxt2) == GpuFormat::BC2);
    assert(ToGpuFormat(dxt3) == GpuFormat::BC2);
    assert(ToGpuFormat(dxt3, true) == GpuFormat::BC2_sRGB);
    assert(ToGpuFormat(dxt4) == GpuFormat::BC3);
    assert(ToGpuFormat(dxt5) == GpuFormat::BC3);
    assert(ToGpuFormat(dxt5, true) == GpuFormat::BC3_sRGB);

    assert(ToGpuFormat(75u) == GpuFormat::D32Float_S8); // D24S8
    assert(ToGpuFormat(73u) == GpuFormat::D32Float_S8); // D15S1
    assert(ToGpuFormat(79u) == GpuFormat::D32Float_S8); // D24X4S4
    assert(ToGpuFormat(83u) == GpuFormat::D32Float_S8); // D24FS8
    assert(ToGpuFormat(80u) == GpuFormat::D32Float);    // D16
    assert(ToGpuFormat(77u) == GpuFormat::D32Float);    // D24X8
    assert(ToGpuFormat(71u) == GpuFormat::D32Float);    // D32
    assert(ToGpuFormat(70u) == GpuFormat::D32Float);    // D16_LOCKABLE
    assert(ToGpuFormat(82u) == GpuFormat::D32Float);    // D32F_LOCKABLE
    assert(ToGpuFormat(75u, true) == GpuFormat::D32Float_S8);

    assert(ToGpuFormat(0u) == GpuFormat::Invalid);
    assert(ToGpuFormat(20u) == GpuFormat::Invalid);  // R8G8B8: no 24-bit format
    assert(ToGpuFormat(102u) == GpuFormat::Invalid); // INDEX32 is not a pixel format
    assert(ToGpuFormat(MakeFourCC('A', 'T', 'I', '2')) == GpuFormat::Invalid);
}

void TestVertexFormats() {
    const GpuVertexFormat expect[18] = {
        GpuVertexFormat::Float1,  GpuVertexFormat::Float2,   GpuVertexFormat::Float3,   GpuVertexFormat::Float4,
        GpuVertexFormat::UChar4N_BGRA, GpuVertexFormat::UChar4, GpuVertexFormat::Short2, GpuVertexFormat::Short4,
        GpuVertexFormat::UChar4N, GpuVertexFormat::Short2N,  GpuVertexFormat::Short4N,  GpuVertexFormat::UShort2N,
        GpuVertexFormat::UShort4N, GpuVertexFormat::Invalid, GpuVertexFormat::Invalid,  GpuVertexFormat::Half2,
        GpuVertexFormat::Half4,   GpuVertexFormat::Invalid,
    };
    for (uint8_t t = 0; t < 18; ++t) assert(ToGpuVertexFormat(t) == expect[t]);
    assert(ToGpuVertexFormat(255) == GpuVertexFormat::Invalid);
}

void TestBlend() {
    assert(ToGpuBlendFactor(1) == GpuBlendFactor::Zero);
    assert(ToGpuBlendFactor(2) == GpuBlendFactor::One);
    assert(ToGpuBlendFactor(3) == GpuBlendFactor::SrcColor);
    assert(ToGpuBlendFactor(4) == GpuBlendFactor::OneMinusSrcColor);
    assert(ToGpuBlendFactor(5) == GpuBlendFactor::SrcAlpha);
    assert(ToGpuBlendFactor(6) == GpuBlendFactor::OneMinusSrcAlpha);
    assert(ToGpuBlendFactor(7) == GpuBlendFactor::DstAlpha);
    assert(ToGpuBlendFactor(8) == GpuBlendFactor::OneMinusDstAlpha);
    assert(ToGpuBlendFactor(9) == GpuBlendFactor::DstColor);
    assert(ToGpuBlendFactor(10) == GpuBlendFactor::OneMinusDstColor);
    assert(ToGpuBlendFactor(11) == GpuBlendFactor::SrcAlphaSaturate);
    assert(ToGpuBlendFactor(12) == GpuBlendFactor::One); // BOTHSRCALPHA: resolved by the caller
    assert(ToGpuBlendFactor(13) == GpuBlendFactor::One); // BOTHINVSRCALPHA
    assert(ToGpuBlendFactor(14) == GpuBlendFactor::BlendColor);
    assert(ToGpuBlendFactor(15) == GpuBlendFactor::OneMinusBlendColor);
    assert(ToGpuBlendFactor(0) == GpuBlendFactor::One);

    assert(ToGpuBlendOp(1) == GpuBlendOp::Add);
    assert(ToGpuBlendOp(2) == GpuBlendOp::Subtract);
    assert(ToGpuBlendOp(3) == GpuBlendOp::ReverseSubtract);
    assert(ToGpuBlendOp(4) == GpuBlendOp::Min);
    assert(ToGpuBlendOp(5) == GpuBlendOp::Max);
    assert(ToGpuBlendOp(0) == GpuBlendOp::Add);
}

void TestCompareStencilCull() {
    const GpuCompare cmp[9] = {GpuCompare::Always, GpuCompare::Never,   GpuCompare::Less,
                               GpuCompare::Equal,  GpuCompare::LessEqual, GpuCompare::Greater,
                               GpuCompare::NotEqual, GpuCompare::GreaterEqual, GpuCompare::Always};
    for (uint32_t i = 0; i < 9; ++i) assert(ToGpuCompare(i) == cmp[i]);
    assert(ToGpuCompare(99) == GpuCompare::Always);

    const GpuStencilOp ops[9] = {GpuStencilOp::Keep,      GpuStencilOp::Keep,   GpuStencilOp::Zero,
                                 GpuStencilOp::Replace,   GpuStencilOp::IncrClamp, GpuStencilOp::DecrClamp,
                                 GpuStencilOp::Invert,    GpuStencilOp::IncrWrap, GpuStencilOp::DecrWrap};
    for (uint32_t i = 0; i < 9; ++i) assert(ToGpuStencilOp(i) == ops[i]);
    assert(ToGpuStencilOp(99) == GpuStencilOp::Keep);

    assert(ToGpuCull(1) == GpuCull::None);
    assert(ToGpuCull(2) == GpuCull::Front);
    assert(ToGpuCull(3) == GpuCull::Back);
    assert(ToGpuCull(0) == GpuCull::None);
}

void TestSamplerEnums() {
    assert(ToGpuAddress(1) == GpuAddress::Repeat);
    assert(ToGpuAddress(2) == GpuAddress::MirrorRepeat);
    assert(ToGpuAddress(3) == GpuAddress::ClampToEdge);
    assert(ToGpuAddress(4) == GpuAddress::ClampToBorder);
    assert(ToGpuAddress(5) == GpuAddress::MirrorClampToEdge);
    assert(ToGpuAddress(0) == GpuAddress::Repeat);

    assert(ToGpuFilter(0) == GpuFilter::Nearest);
    assert(ToGpuFilter(1) == GpuFilter::Nearest);
    assert(ToGpuFilter(2) == GpuFilter::Linear);
    assert(ToGpuFilter(3) == GpuFilter::Linear); // ANISOTROPIC
    assert(ToGpuFilter(6) == GpuFilter::Linear); // PYRAMIDALQUAD
    assert(ToGpuFilter(7) == GpuFilter::Linear); // GAUSSIANQUAD

    assert(ToGpuMipFilter(0) == GpuMipFilter::None);
    assert(ToGpuMipFilter(1) == GpuMipFilter::Nearest);
    assert(ToGpuMipFilter(2) == GpuMipFilter::Linear);
    assert(ToGpuMipFilter(3) == GpuMipFilter::Linear);

    assert(ToGpuPrimitive(1) == GpuPrimitive::Points);
    assert(ToGpuPrimitive(2) == GpuPrimitive::Lines);
    assert(ToGpuPrimitive(3) == GpuPrimitive::LineStrip);
    assert(ToGpuPrimitive(4) == GpuPrimitive::Triangles);
    assert(ToGpuPrimitive(5) == GpuPrimitive::TriangleStrip);
    assert(ToGpuPrimitive(6) == GpuPrimitive::Triangles);
}

void DefaultSamplerStates(uint32_t s[kSampStateCount]) {
    std::memset(s, 0, sizeof(uint32_t) * kSampStateCount);
    s[kSampAddressU] = s[kSampAddressV] = s[kSampAddressW] = 1; // WRAP
    s[kSampBorderColor] = 0;
    s[kSampMagFilter] = s[kSampMinFilter] = 1; // POINT
    s[kSampMipFilter] = 0;                     // NONE
    s[kSampMipMapLodBias] = 0;
    s[kSampMaxMipLevel] = 0;
    s[kSampMaxAnisotropy] = 1;
}

void TestSamplerDesc() {
    uint32_t s[kSampStateCount];
    DefaultSamplerStates(s);
    GpuSamplerDesc d = BuildGpuSamplerDesc(s, 0);
    assert(d.u == GpuAddress::Repeat && d.v == GpuAddress::Repeat && d.w == GpuAddress::Repeat);
    assert(d.mag == GpuFilter::Nearest && d.min == GpuFilter::Nearest && d.mip == GpuMipFilter::None);
    assert(d.max_anisotropy == 1 && d.lod_min_clamp == 0.0f && d.lod_bias == 0.0f && d.border_rgba == 0);
    assert(d.compare == GpuCompare::Never);
    assert(d == BuildGpuSamplerDesc(s, 0)); // deterministic bytes (memcmp equality)

    // Negative / positive LOD bias decoded from the DWORD bits.
    s[kSampMipMapLodBias] = FloatBits(-1.5f);
    assert(BuildGpuSamplerDesc(s, 0).lod_bias == -1.5f);
    s[kSampMipMapLodBias] = FloatBits(0.75f);
    assert(BuildGpuSamplerDesc(s, 0).lod_bias == 0.75f);
    s[kSampMipMapLodBias] = 0;

    // MAXMIPLEVEL vs SetLOD: the larger wins.
    s[kSampMaxMipLevel] = 2;
    assert(BuildGpuSamplerDesc(s, 0).lod_min_clamp == 2.0f);
    assert(BuildGpuSamplerDesc(s, 5).lod_min_clamp == 5.0f);
    s[kSampMaxMipLevel] = 7;
    assert(BuildGpuSamplerDesc(s, 3).lod_min_clamp == 7.0f);
    s[kSampMaxMipLevel] = 0;

    // Anisotropy: ignored without an ANISOTROPIC filter, clamped to 1..16 with one.
    s[kSampMaxAnisotropy] = 8;
    s[kSampMinFilter] = s[kSampMagFilter] = 2;
    assert(BuildGpuSamplerDesc(s, 0).max_anisotropy == 1);
    s[kSampMinFilter] = 3;
    d = BuildGpuSamplerDesc(s, 0);
    assert(d.max_anisotropy == 8 && d.min == GpuFilter::Linear && d.mag == GpuFilter::Linear);
    s[kSampMaxAnisotropy] = 64;
    assert(BuildGpuSamplerDesc(s, 0).max_anisotropy == 16);
    s[kSampMaxAnisotropy] = 0;
    assert(BuildGpuSamplerDesc(s, 0).max_anisotropy == 1);
    s[kSampMinFilter] = 1;
    s[kSampMagFilter] = 3;
    s[kSampMaxAnisotropy] = 4;
    assert(BuildGpuSamplerDesc(s, 0).max_anisotropy == 4);

    // Mip filter and addresses.
    DefaultSamplerStates(s);
    s[kSampMipFilter] = 2;
    s[kSampAddressU] = 3;
    s[kSampAddressV] = 2;
    s[kSampAddressW] = 5;
    d = BuildGpuSamplerDesc(s, 0);
    assert(d.mip == GpuMipFilter::Linear);
    assert(d.u == GpuAddress::ClampToEdge && d.v == GpuAddress::MirrorRepeat && d.w == GpuAddress::MirrorClampToEdge);

    // Border colour: only with BORDER addressing, ARGB -> RGBA8 (R in the low byte).
    DefaultSamplerStates(s);
    s[kSampBorderColor] = 0x80112233u; // A=0x80 R=0x11 G=0x22 B=0x33
    assert(BuildGpuSamplerDesc(s, 0).border_rgba == 0);
    s[kSampAddressV] = 4;
    d = BuildGpuSamplerDesc(s, 0);
    assert(d.v == GpuAddress::ClampToBorder);
    assert(d.border_rgba == 0x80332211u);

    // States Metal does not express (SRGBTEXTURE, ELEMENTINDEX, DMAPOFFSET) do not change the desc.
    DefaultSamplerStates(s);
    const GpuSamplerDesc base = BuildGpuSamplerDesc(s, 0);
    s[kSampSrgbTexture] = 1;
    s[kSampElementIndex] = 3;
    s[kSampDmapOffset] = 9;
    assert(BuildGpuSamplerDesc(s, 0) == base);
}

void TestDepthStencilDesc() {
    uint32_t rs[kRenderStateCount] = {};
    // Depth off: no test, no write, Always, stencil defaults.
    GpuDepthStencilDesc d = BuildGpuDepthStencilDesc(rs);
    assert(!d.depth_test && !d.depth_write && d.depth_compare == GpuCompare::Always && !d.stencil_enable);

    // ZWRITEENABLE without ZENABLE writes nothing.
    rs[kRsZWriteEnable] = 1;
    rs[kRsZFunc] = 2;
    d = BuildGpuDepthStencilDesc(rs);
    assert(!d.depth_test && !d.depth_write && d.depth_compare == GpuCompare::Always);

    rs[kRsZEnable] = 1;
    rs[kRsZFunc] = 4; // LESSEQUAL
    d = BuildGpuDepthStencilDesc(rs);
    assert(d.depth_test && d.depth_write && d.depth_compare == GpuCompare::LessEqual);
    rs[kRsZWriteEnable] = 0;
    rs[kRsZEnable] = 2; // D3DZB_USEW
    rs[kRsZFunc] = 2;
    d = BuildGpuDepthStencilDesc(rs);
    assert(d.depth_test && !d.depth_write && d.depth_compare == GpuCompare::Less);

    // Stencil off ignores every stencil state (canonical desc for caching).
    rs[kRsStencilFunc] = 3;
    rs[kRsStencilMask] = 0x0F;
    const GpuDepthStencilDesc off = BuildGpuDepthStencilDesc(rs);
    assert(!off.stencil_enable && off.stencil_read_mask == 0xFF && off.stencil_write_mask == 0xFF);
    assert(off.front.compare == GpuCompare::Always && off.back.compare == GpuCompare::Always);

    // Single-sided: CCW states are ignored, back mirrors front.
    rs[kRsStencilEnable] = 1;
    rs[kRsStencilFail] = 2;  // ZERO
    rs[kRsStencilZFail] = 7; // INCR
    rs[kRsStencilPass] = 3;  // REPLACE
    rs[kRsStencilFunc] = 5;  // GREATER
    rs[kRsStencilRef] = 0x42;
    rs[kRsStencilMask] = 0x1F3;     // only the low 8 bits count
    rs[kRsStencilWriteMask] = 0x7Fu;
    rs[kRsCcwStencilFail] = 6;
    rs[kRsCcwStencilZFail] = 8;
    rs[kRsCcwStencilPass] = 4;
    rs[kRsCcwStencilFunc] = 6;
    d = BuildGpuDepthStencilDesc(rs);
    assert(d.stencil_enable && d.stencil_read_mask == 0xF3 && d.stencil_write_mask == 0x7F);
    assert(d.front.compare == GpuCompare::Greater && d.front.fail_op == GpuStencilOp::Zero);
    assert(d.front.depth_fail_op == GpuStencilOp::IncrWrap && d.front.pass_op == GpuStencilOp::Replace);
    assert(std::memcmp(&d.front, &d.back, sizeof(d.front)) == 0);

    // STENCILREF is encoder state: it does not change the desc.
    rs[kRsStencilRef] = 0x99;
    assert(BuildGpuDepthStencilDesc(rs) == d);

    // Two-sided: back face from D3DRS_CCW_*.
    rs[kRsTwoSidedStencilMode] = 1;
    d = BuildGpuDepthStencilDesc(rs);
    assert(d.front.compare == GpuCompare::Greater && d.front.fail_op == GpuStencilOp::Zero);
    assert(d.back.compare == GpuCompare::NotEqual && d.back.fail_op == GpuStencilOp::Invert);
    assert(d.back.depth_fail_op == GpuStencilOp::DecrWrap && d.back.pass_op == GpuStencilOp::IncrClamp);
    assert(d.stencil_read_mask == 0xF3 && d.stencil_write_mask == 0x7F);
    assert(!(BuildGpuDepthStencilDesc(rs) == off));
}

} // namespace

int main() {
    TestFormats();
    TestVertexFormats();
    TestBlend();
    TestCompareStencilCull();
    TestSamplerEnums();
    TestSamplerDesc();
    TestDepthStencilDesc();
    std::cout << "test_d3d9_to_gpu: OK\n";
    return 0;
}
