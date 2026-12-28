#include "macky/d3d9.hpp"
#include "macky/d3d9_shader_translator.hpp"
#include "macky/d3d9_softraster.hpp"
#include "macky/game_launch.hpp"
#include "macky/pe_loader.hpp"
#include "macky/prepare.hpp"
#include "macky/render_core.hpp"
#include "macky/shader_prep.hpp"

#include <algorithm>
#include <cassert>
#include <cfloat>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <vector>

#include <unistd.h>

namespace fs = std::filesystem;

namespace {

void CompileMslWithMetalToolchain(const std::string& msl_source, const std::string& name) {
    const fs::path tmp = fs::temp_directory_path() / ("macky_shader_test_" + std::to_string(getpid()));
    fs::create_directories(tmp);
    const fs::path src = tmp / (name + ".metal");
    const fs::path air = tmp / (name + ".air");
    {
        std::ofstream out(src);
        out << msl_source;
    }
    const std::string cmd = "xcrun -sdk macosx metal -c \"" + src.string() + "\" -o \"" + air.string() + "\"";
    const int rc = std::system(cmd.c_str());
    assert(rc == 0);
    fs::remove_all(tmp);
}

void TestSims2RoofVertexShader() {
    // Real Sims 2 vs_1_1 roof shader from Materials.package (with resolved numeric constant)
    const char* sims2_vs = R"(
        vs_1_1
        def c4, 0.25, -0.25, 0, 1
        dcl_position v0
        m4x4 oPos, v0, c0
        mad oT0.xy, v0, c4.xy, c4.zw
    )";

    macky::D3D9ShaderTranslator translator;
    auto res = translator.TranslateAsm(sims2_vs, "sims2_roof_vs");
    assert(res.success);
    assert(res.stage == macky::ShaderStage::Vertex);
    assert(res.profile == "vs_1_1");
    assert(res.default_constants.size() == 1);
    assert(res.default_constants[0].reg_index == 4);
    assert(res.source_hash != 0);

    CompileMslWithMetalToolchain(res.msl_source, "sims2_roof_vs");
}

void TestSims2PixelShader() {
    const char* sims2_ps = R"(
        ps_2_0
        def c0, 0, 0.5, 1, 2
        dcl t0.xy
        dcl_2d s0
        texld r0, t0, s0
        mul r0.rgb, r0, c0.z
        mov oC0, r0
    )";

    macky::D3D9ShaderTranslator translator;
    auto res = translator.TranslateAsm(sims2_ps, "sims2_basic_ps");
    assert(res.success);
    assert(res.stage == macky::ShaderStage::Pixel);
    assert(res.profile == "ps_2_0");

    CompileMslWithMetalToolchain(res.msl_source, "sims2_basic_ps");
}

void TestSims2Ps11AndModifiers() {
    const char* ps11 = R"(
        ps_1_1
        def c0, 0.5, 0.5, 0.5, 1.0
        tex t0
        dp3_sat r0, t0_bx2, c0
        +mul_x2 r0.a, t0.a, c0.a
        mov oC0, r0
    )";

    macky::D3D9ShaderTranslator translator;
    auto res = translator.TranslateAsm(ps11, "sims2_ps11");
    assert(res.success);
    assert(res.profile == "ps_1_1");
    CompileMslWithMetalToolchain(res.msl_source, "sims2_ps11");
}

// P0.4: dcl_cube / dcl_volume declare texturecube / texture3d and sample with .xyz (asm and bytecode).
void TestCubeAndVolumeSamplers() {
    const char* asm_ps = R"(
        ps_2_0
        dcl t0
        dcl_2d s0
        dcl_cube s1
        dcl_volume s2
        texld r0, t0, s0
        texld r1, t0, s1
        texld r2, t0, s2
        mul r0, r0, r1
        mul r0, r0, r2
        mov oC0, r0
    )";
    macky::D3D9ShaderTranslator translator;
    auto res = translator.TranslateAsm(asm_ps, "cube_volume_ps");
    assert(res.success);
    assert(res.msl_source.find("texture2d<float> tex0") != std::string::npos);
    assert(res.msl_source.find("texturecube<float> tex1") != std::string::npos);
    assert(res.msl_source.find("texture3d<float> tex2") != std::string::npos);
    assert(res.msl_source.find("tex1.sample(smp1, (t0).xyz)") != std::string::npos);
    assert(res.msl_source.find("tex2.sample(smp2, (t0).xyz)") != std::string::npos);
    assert(res.msl_source.find("tex0.sample(smp0, (t0).xy)") != std::string::npos);
    CompileMslWithMetalToolchain(res.msl_source, "cube_volume_ps");

    // Same shader as bytecode, plus texldp (cube) and texldb (volume).
    auto Ins = [](uint32_t op, uint32_t len, uint32_t control = 0) { return op | (control << 16) | (len << 24); };
    auto Bits = [](uint32_t type) { return ((type & 7u) << 28) | ((type & 0x18u) << 8); };
    auto Dst = [&](uint32_t type, uint32_t num) { return 0x80000000u | Bits(type) | (0xFu << 16) | num; };
    auto Src = [&](uint32_t type, uint32_t num) { return 0x80000000u | Bits(type) | (0xE4u << 16) | num; };
    auto Samp = [](uint32_t t) { return 0x80000000u | (t << 27); };
    constexpr uint32_t kTemp = 0, kTex = 3, kColorOut = 8, kSampler = 10;
    const std::vector<uint32_t> ps = {
        0xFFFF0200u,
        Ins(31, 2), 0x80000000u, Dst(kTex, 0),                          // dcl t0
        Ins(31, 2), Samp(2), Dst(kSampler, 0),                          // dcl_2d s0
        Ins(31, 2), Samp(3), Dst(kSampler, 1),                          // dcl_cube s1
        Ins(31, 2), Samp(4), Dst(kSampler, 2),                          // dcl_volume s2
        Ins(66, 3), Dst(kTemp, 0), Src(kTex, 0), Src(kSampler, 0),     // texld r0, t0, s0
        Ins(66, 3, 1), Dst(kTemp, 1), Src(kTex, 0), Src(kSampler, 1),  // texldp r1, t0, s1
        Ins(66, 3, 2), Dst(kTemp, 2), Src(kTex, 0), Src(kSampler, 2),  // texldb r2, t0, s2
        Ins(5, 3), Dst(kTemp, 0), Src(kTemp, 0), Src(kTemp, 1),        // mul r0, r0, r1
        Ins(5, 3), Dst(kTemp, 0), Src(kTemp, 0), Src(kTemp, 2),        // mul r0, r0, r2
        Ins(1, 2), Dst(kColorOut, 0), Src(kTemp, 0),                   // mov oC0, r0
        0x0000FFFFu};
    const macky::TranslatedShader tr = translator.TranslateBytecode(ps.data(), ps.size(), "macky_main");
    if (!tr.success) std::cerr << "[cube/volume] " << tr.error << "\n";
    assert(tr.success);
    assert(tr.sampler_mask == 7u && tr.sampler_cube_mask == 2u && tr.sampler_volume_mask == 4u);
    assert(tr.msl_source.find("texturecube<float> tex1") != std::string::npos);
    assert(tr.msl_source.find("texture3d<float> tex2") != std::string::npos);
    assert(tr.msl_source.find("tex1.sample(smp1, (_s0 / _s0.w).xyz)") != std::string::npos);
    assert(tr.msl_source.find("tex2.sample(smp2, (_s0).xyz, bias(_s0.w))") != std::string::npos);
    CompileMslWithMetalToolchain(tr.msl_source, "cube_volume_ps_bc");
}

// P1: a ps_2_0 writing oC0 and oC1 (MRT) emits one [[color(n)]] per output and compiles with the
// Metal toolchain, also as the floating-point-target variant (MACKY_RT1_FLOAT: oC1 unclamped).
// A vs_2_0 carries fog, fog_w and the 6 clip distances.
void TestMrtPixelShaderAndVsClip() {
    auto Ins = [](uint32_t op, uint32_t len) { return op | (len << 24); };
    auto Bits = [](uint32_t type) { return ((type & 7u) << 28) | ((type & 0x18u) << 8); };
    auto Dst = [&](uint32_t type, uint32_t num) { return 0x80000000u | Bits(type) | (0xFu << 16) | num; };
    auto Src = [&](uint32_t type, uint32_t num) { return 0x80000000u | Bits(type) | (0xE4u << 16) | num; };
    auto F = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
    constexpr uint32_t kConst = 2, kRastOut = 4, kAttrOut = 5, kColorOut = 8, kInput = 1;
    const std::vector<uint32_t> ps = {
        0xFFFF0200u,
        Ins(81, 5), Dst(kConst, 0), F(1.0f), F(0.0f), F(0.0f), F(1.0f),  // def c0, 1, 0, 0, 1
        Ins(81, 5), Dst(kConst, 1), F(2.5f), F(0.25f), F(0.0f), F(1.0f), // def c1, 2.5, 0.25, 0, 1
        Ins(1, 2), Dst(kColorOut, 0), Src(kConst, 0),                    // mov oC0, c0
        Ins(1, 2), Dst(kColorOut, 1), Src(kConst, 1),                    // mov oC1, c1
        0x0000FFFFu};
    macky::D3D9ShaderTranslator translator;
    const macky::TranslatedShader tr = translator.TranslateBytecode(ps.data(), ps.size(), "macky_main");
    if (!tr.success) std::cerr << "[mrt ps] " << tr.error << "\n";
    assert(tr.success);
    assert(tr.color_out_mask == 3u);
    assert(tr.msl_source.find("float4 c0 [[color(0)]];") != std::string::npos);
    assert(tr.msl_source.find("float4 c1 [[color(1)]];") != std::string::npos);
    assert(tr.msl_source.find("[[color(2)]]") == std::string::npos);
    assert(tr.msl_source.find("MACKY_RT1_FLOAT") != std::string::npos);
    assert(tr.msl_source.find("macky_fog_factor") != std::string::npos); // ps_2_0: fixed-function fog
    CompileMslWithMetalToolchain(tr.msl_source, "mrt_ps");
    CompileMslWithMetalToolchain("#define MACKY_RT0_FLOAT 1\n#define MACKY_RT1_FLOAT 1\n" + tr.msl_source, "mrt_ps_float");

    const std::vector<uint32_t> vs = {
        0xFFFE0200u,
        Ins(31, 2), 0x80000000u, Dst(kInput, 0),          // dcl_position v0
        Ins(1, 2), Dst(kRastOut, 0), Src(kInput, 0),      // mov oPos, v0
        Ins(1, 2), Dst(kRastOut, 1), Src(kConst, 0),      // mov oFog, c0
        Ins(1, 2), Dst(kAttrOut, 0), Src(kConst, 0),      // mov oD0, c0
        0x0000FFFFu};
    const macky::TranslatedShader tv = translator.TranslateBytecode(vs.data(), vs.size(), "macky_main");
    if (!tv.success) std::cerr << "[clip vs] " << tv.error << "\n";
    assert(tv.success);
    assert(tv.msl_source.find("float clip_distance [[clip_distance]] [6];") != std::string::npos);
    assert(tv.msl_source.find("out.fog = oFog.x;") != std::string::npos);
    CompileMslWithMetalToolchain(tv.msl_source, "clip_vs");

    // A vs_2_0 that never writes oFog: the register starts at 1 (D3D9 fog factor 1 = no fog), so
    // vertex fog does not turn the mesh into D3DRS_FOGCOLOR.
    const std::vector<uint32_t> vs_nofog = {
        0xFFFE0200u,
        Ins(31, 2), 0x80000000u, Dst(kInput, 0),          // dcl_position v0
        Ins(1, 2), Dst(kRastOut, 0), Src(kInput, 0),      // mov oPos, v0
        Ins(1, 2), Dst(kAttrOut, 0), Src(kConst, 0),      // mov oD0, c0
        0x0000FFFFu};
    const macky::TranslatedShader tn = translator.TranslateBytecode(vs_nofog.data(), vs_nofog.size(), "macky_main");
    assert(tn.success);
    assert(tn.msl_source.find("oFog = float4(1.0f)") != std::string::npos);
    assert(tn.msl_source.find("out.fog = oFog.x;") != std::string::npos);
    CompileMslWithMetalToolchain(tn.msl_source, "nofog_vs");
    std::cout << "[test_shader_translator] MRT ps_2_0 (oC0 + oC1, float variant) and vs_2_0 fog / clip distances compile.\n";
}

void TestVertexAndIndexBuffers() {
    macky::IDirect3DVertexBuffer9 vb(64);
    void* ptr = nullptr;
    assert(vb.Lock(0, 64, &ptr, 0) == macky::D3D_OK);
    assert(ptr != nullptr);
    assert(vb.Unlock() == macky::D3D_OK);

    macky::IDirect3DIndexBuffer9 ib(12, 101);
    void* iptr = nullptr;
    assert(ib.Lock(0, 12, &iptr, 0) == macky::D3D_OK);
    assert(iptr != nullptr);
    assert(ib.Unlock() == macky::D3D_OK);
}

// ---- Metal GPU path (D3D9 fixed function) vs the reference rasterizer ----------------------

using macky::GpuDrawDesc;
using macky::MetalBackend;

int ChannelDiff(uint32_t a, uint32_t b) {
    int m = 0;
    for (int s = 0; s < 32; s += 8) m = std::max(m, std::abs(static_cast<int>((a >> s) & 0xFFu) - static_cast<int>((b >> s) & 0xFFu)));
    return m;
}

// Pixels that differ by more than 2/255 in any channel (edge pixels may differ: Metal uses the
// top-left fill rule, the reference rasterizer a small epsilon on every edge).
size_t Mismatches(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
    size_t n = 0;
    for (size_t i = 0; i < a.size(); ++i) n += ChannelDiff(a[i], b[i]) > 2;
    return n;
}

std::vector<uint32_t> ReadColor(MetalBackend& gpu, uint64_t rt, uint32_t w, uint32_t h) {
    std::vector<uint32_t> px(static_cast<size_t>(w) * h);
    const bool ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    return px;
}

macky::softraster::Target SoftTarget(uint32_t w, uint32_t h, uint32_t argb, bool depth) {
    macky::softraster::Target t;
    t.width = w;
    t.height = h;
    t.color.assign(static_cast<size_t>(w) * h, argb);
    if (depth) t.depth.assign(t.color.size(), 1.0f);
    return t;
}

void DefaultStages(macky::softraster::DrawCall& c) {
    for (int st = 0; st < 8; ++st) {
        std::memset(c.tss[st], 0, sizeof(c.tss[st]));
        c.tss[st][1] = st == 0 ? 4u : 1u; c.tss[st][2] = 2u; c.tss[st][3] = 1u;
        c.tss[st][4] = st == 0 ? 2u : 1u; c.tss[st][5] = 2u; c.tss[st][6] = 1u;
        c.tss[st][11] = static_cast<uint32_t>(st);
        c.tss[st][26] = c.tss[st][27] = c.tss[st][28] = 1u;
    }
    for (auto& smp : c.sampler) { std::memset(smp, 0, sizeof(smp)); smp[1] = smp[2] = smp[3] = 1u; smp[5] = smp[6] = 1u; }
}

struct TVtx { float x, y, z, rhw; uint32_t color; }; // D3DFVF_XYZRHW | D3DFVF_DIFFUSE

void PretransformedLayout(GpuDrawDesc& g, const void* data, size_t size) {
    g.pretransformed = true;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
    g.attrs[macky::kGpuAttrColor0] = {macky::GpuVertexFormat::ColorBGRA8, 0, 16};
    g.streams[0].data = data;
    g.streams[0].size = size;
    g.streams[0].stride = sizeof(TVtx);
    g.stage_count = 1; // stage 0 MODULATE(texture = white, diffuse) / SELECTARG1(texture)
    g.stages[0].color_op = 4; g.stages[0].alpha_op = 2;
    g.stages[0].alpha_arg1 = 0; // D3DTA_DIFFUSE: keep the vertex alpha
}

// Cull mode: the clockwise (on screen) triangle stays under D3DCULL_CCW, the other is culled;
// both paths agree pixel for pixel.
void TestGpuCullMatchesReference(MetalBackend& gpu) {
    constexpr uint32_t W = 64, H = 64;
    const TVtx tris[6] = {
        {8, 8, 0.5f, 1, 0xFFFF0000u}, {56, 8, 0.5f, 1, 0xFFFF0000u}, {8, 56, 0.5f, 1, 0xFFFF0000u},   // clockwise
        {56, 20, 0.5f, 1, 0xFF00FF00u}, {20, 56, 0.5f, 1, 0xFF00FF00u}, {56, 56, 0.5f, 1, 0xFF00FF00u}, // counter-clockwise
    };
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    assert(rt);
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    GpuDrawDesc g;
    g.target = rt;
    PretransformedLayout(g, tris, sizeof(tris));
    g.count = 6;
    g.cull = 3; // D3DCULL_CCW (the D3D9 default)
    const bool drawn = gpu.Draw(g);
    assert(drawn);
    const std::vector<uint32_t> px = ReadColor(gpu, rt, W, H);

    macky::softraster::DrawCall c;
    c.prim_type = 4;
    c.prim_count = 2;
    c.fvf = 0x44;
    c.streams[0] = {reinterpret_cast<const uint8_t*>(tris), sizeof(tris), 0, sizeof(TVtx)};
    std::map<uint32_t, uint32_t> rs = {{22, 3u}, {168, 0xFu}, {25, 8u}, {60, 0xFFFFFFFFu}};
    c.render_state = [&rs](uint32_t st) { auto it = rs.find(st); return it == rs.end() ? 0u : it->second; };
    DefaultStages(c);
    c.tss[0][5] = 0; // ALPHAARG1 DIFFUSE
    macky::softraster::Target t = SoftTarget(W, H, 0xFF000000u, false);
    macky::softraster::Draw(c, t);

    assert(px[20 * W + 20] == 0xFFFF0000u); // inside the clockwise triangle
    assert(px[50 * W + 50] == 0xFF000000u); // inside the culled one
    const size_t diff = Mismatches(px, t.color);
    std::cout << "[gpu] cull: " << diff << " edge pixels differ from the reference rasterizer\n";
    assert(diff <= 2 * W);
    gpu.DestroyRenderTarget(rt);
}

// Transformed quad, point-sampled BGRA texture, alpha blend over a cleared target, alpha test.
void TestGpuTexturedBlendMatchesReference(MetalBackend& gpu) {
    constexpr uint32_t W = 64, H = 64;
    struct Vtx { float x, y, z, u, v; }; // D3DFVF_XYZ | D3DFVF_TEX1
    const Vtx quad[4] = {{-0.5f, 0.5f, 0.5f, 0, 0}, {0.5f, 0.5f, 0.5f, 1, 0}, {-0.5f, -0.5f, 0.5f, 0, 1}, {0.5f, -0.5f, 0.5f, 1, 1}};
    const uint32_t texels[4] = {0x80FF0000u, 0xFF00FF00u, 0x00FFFFFFu, 0xC0FFFF00u}; // last-but-one fails the alpha test
    const uint64_t tex = gpu.CreateTexture(2, 2, macky::GpuTextureFormat::BGRA8);
    assert(tex);
    gpu.UploadTexture(tex, texels, 8);
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    gpu.ClearRenderTarget(rt, 1, 0xFF0000FFu, 1.0f, nullptr, 0);
    GpuDrawDesc g;
    g.target = rt;
    g.primitive = macky::GpuPrimitive::TriangleStrip;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float3, 0, 0};
    g.attrs[macky::kGpuAttrTex0] = {macky::GpuVertexFormat::Float2, 0, 12};
    g.streams[0] = {0, quad, sizeof(quad), 0, sizeof(Vtx)};
    g.count = 4;
    for (int i = 0; i < 16; i += 5) g.wvp[i] = 1.0f;
    g.viewport[2] = W; g.viewport[3] = H; g.viewport[5] = 1.0f;
    g.cull = 1;
    g.blend = true; g.src_blend = 5; g.dst_blend = 6; // SRCALPHA / INVSRCALPHA
    g.alpha_test = true; g.alpha_func = 7; g.alpha_ref = 0x10; // GREATEREQUAL
    g.stage_count = 1;
    g.stages[0].color_op = 4; g.stages[0].alpha_op = 2; g.stages[0].texture = tex;
    const bool drawn = gpu.Draw(g);
    assert(drawn);
    const std::vector<uint32_t> px = ReadColor(gpu, rt, W, H);

    macky::softraster::DrawCall c;
    c.prim_type = 5;
    c.prim_count = 2;
    c.fvf = 0x102;
    c.streams[0] = {reinterpret_cast<const uint8_t*>(quad), sizeof(quad), 0, sizeof(Vtx)};
    for (int i = 0; i < 16; i += 5) c.world[i] = c.view[i] = c.proj[i] = 1.0f;
    c.viewport[2] = W; c.viewport[3] = H;
    const float one = 1.0f;
    std::memcpy(&c.viewport[5], &one, 4);
    std::map<uint32_t, uint32_t> rs = {{22, 1u}, {27, 1u}, {19, 5u}, {20, 6u}, {171, 1u}, {15, 1u}, {25, 7u}, {24, 0x10u},
                                       {168, 0xFu}, {60, 0xFFFFFFFFu}};
    c.render_state = [&rs](uint32_t st) { auto it = rs.find(st); return it == rs.end() ? 0u : it->second; };
    DefaultStages(c);
    c.textures[0] = {2, 2, 21, reinterpret_cast<const uint8_t*>(texels), sizeof(texels)};
    macky::softraster::Target t = SoftTarget(W, H, 0xFF0000FFu, false);
    macky::softraster::Draw(c, t);

    assert(px[40 * W + 24] == t.color[40 * W + 24]); // alpha-tested texel: background stays
    assert(ChannelDiff(px[24 * W + 24], t.color[24 * W + 24]) <= 2); // half-transparent red over blue
    const size_t diff = Mismatches(px, t.color);
    std::cout << "[gpu] textured blend: " << diff << " edge pixels differ from the reference rasterizer\n";
    assert(diff <= 4 * W);
    gpu.DestroyRenderTarget(rt);
    gpu.DestroyTexture2D(tex);
}

// Depth test/write, partial (rect) clears and depth readback.
void TestGpuDepthAndRectClear(MetalBackend& gpu) {
    constexpr uint32_t W = 32, H = 32;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    gpu.ClearRenderTarget(rt, 3, 0xFF000000u, 1.0f, nullptr, 0);
    auto quad = [](float l, float t, float r, float b, float z, uint32_t c) {
        return std::vector<TVtx>{{l, t, z, 1, c}, {r, t, z, 1, c}, {l, b, z, 1, c}, {r, t, z, 1, c}, {r, b, z, 1, c}, {l, b, z, 1, c}};
    };
    auto draw = [&](const std::vector<TVtx>& v) {
        GpuDrawDesc g;
        g.target = rt;
        PretransformedLayout(g, v.data(), v.size() * sizeof(TVtx));
        g.count = static_cast<uint32_t>(v.size());
        g.cull = 1;
        g.depth_test = g.depth_write = true;
        g.depth_func = 4; // LESSEQUAL
        const bool ok = gpu.Draw(g);
        assert(ok);
    };
    draw(quad(0, 0, 32, 32, 0.5f, 0xFFFF0000u));  // red at 0.5
    draw(quad(0, 0, 32, 32, 0.7f, 0xFF00FF00u));  // green behind: hidden
    draw(quad(8, 8, 24, 24, 0.3f, 0xFF0000FFu));  // blue in front
    const int32_t rect[4] = {0, 0, 4, 4};
    gpu.ClearRenderTarget(rt, 1, 0xFFFFFFFFu, 1.0f, rect, 1);
    std::vector<uint32_t> px(W * H);
    std::vector<float> depth(W * H);
    const bool ok = gpu.ReadRenderTarget(rt, px.data(), depth.data());
    assert(ok);
    assert(px[2 * W + 2] == 0xFFFFFFFFu);   // rect clear
    assert(px[6 * W + 6] == 0xFFFF0000u);   // red survived the farther green quad
    assert(px[16 * W + 16] == 0xFF0000FFu); // nearer blue
    assert(std::abs(depth[16 * W + 16] - 0.3f) < 1e-4f && std::abs(depth[6 * W + 6] - 0.5f) < 1e-4f);
    gpu.DestroyRenderTarget(rt);
}

// WriteRenderTarget / ReadRenderTarget round trip; a later draw loads (keeps) the written pixels.
void TestGpuTargetRoundTrip(MetalBackend& gpu) {
    constexpr uint32_t W = 16, H = 8;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    std::vector<uint32_t> in(W * H);
    for (uint32_t i = 0; i < in.size(); ++i) in[i] = 0xFF000000u | (i * 0x010203u);
    bool ok = gpu.WriteRenderTarget(rt, in.data(), nullptr);
    assert(ok);
    const TVtx v[3] = {{0, 0, 0, 1, 0xFFFFFFFFu}, {2, 0, 0, 1, 0xFFFFFFFFu}, {0, 2, 0, 1, 0xFFFFFFFFu}};
    GpuDrawDesc g;
    g.target = rt;
    PretransformedLayout(g, v, sizeof(v));
    g.count = 3;
    g.cull = 1;
    ok = gpu.Draw(g);
    assert(ok);
    const std::vector<uint32_t> out = ReadColor(gpu, rt, W, H);
    assert(out[0] == 0xFFFFFFFFu);
    for (uint32_t i = 3 * W; i < in.size(); ++i) assert(out[i] == in[i]);
    gpu.DestroyRenderTarget(rt);
}

// A persistent vertex buffer rewritten between two draws of the same command buffer: each
// draw keeps the contents it was recorded with (buffer renaming), and indexed draws read
// a persistent index buffer with a base vertex.
void TestGpuBufferUpdateHazard(MetalBackend& gpu) {
    constexpr uint32_t W = 32, H = 16;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    auto quad = [](float l, uint32_t c) {
        return std::vector<TVtx>{{l, 0, 0, 1, c}, {l + 16, 0, 0, 1, c}, {l, 16, 0, 1, c}, {l + 16, 16, 0, 1, c}};
    };
    const uint16_t idx[6] = {0, 1, 2, 1, 3, 2};
    const uint64_t vb = gpu.CreateBuffer(8 * sizeof(TVtx));
    const uint64_t ib = gpu.CreateBuffer(sizeof(idx));
    gpu.UpdateBuffer(ib, idx, sizeof(idx));
    std::vector<TVtx> first = quad(0, 0xFFFF0000u);
    first.resize(8);
    gpu.UpdateBuffer(vb, first.data(), first.size() * sizeof(TVtx));
    auto draw = [&](int32_t base) {
        GpuDrawDesc g;
        g.target = rt;
        PretransformedLayout(g, nullptr, 0);
        g.streams[0].buffer = vb;
        g.count = 6;
        g.cull = 1;
        g.indexed = true;
        g.index_buffer = ib;
        g.base_vertex = base;
        const bool ok = gpu.Draw(g);
        assert(ok);
    };
    draw(0);
    std::vector<TVtx> second = quad(0, 0xFF00FF00u);   // vertices 0..3 change colour (must not affect draw 1)
    const std::vector<TVtx> right = quad(16, 0xFF0000FFu);
    second.insert(second.end(), right.begin(), right.end());
    gpu.UpdateBuffer(vb, second.data(), second.size() * sizeof(TVtx));
    draw(4); // vertices 4..7: the right half
    const std::vector<uint32_t> px = ReadColor(gpu, rt, W, H);
    assert(px[8 * W + 8] == 0xFFFF0000u);
    assert(px[8 * W + 24] == 0xFF0000FFu);
    gpu.DestroyBuffer(vb);
    gpu.DestroyBuffer(ib);
    gpu.DestroyRenderTarget(rt);
}

// DXT1 (BC1) sampled straight from the game's blocks.
void TestGpuBc1Texture(MetalBackend& gpu) {
    if (!gpu.SupportsBCTextures()) {
        std::cout << "[gpu] BC textures unsupported on this GPU: skipped\n";
        return;
    }
    // One 4x4 block: color0 = pure red (R5G6B5 0xF800), color1 = 0, every index 0.
    const uint8_t block[8] = {0x00, 0xF8, 0x00, 0x00, 0, 0, 0, 0};
    const uint64_t tex = gpu.CreateTexture(4, 4, macky::GpuTextureFormat::BC1);
    assert(tex);
    gpu.UploadTexture(tex, block, 8);
    constexpr uint32_t W = 8, H = 8;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    struct Vtx { float x, y, z, rhw, u, v; };
    const Vtx v[4] = {{0, 0, 0, 1, 0, 0}, {8, 0, 0, 1, 1, 0}, {0, 8, 0, 1, 0, 1}, {8, 8, 0, 1, 1, 1}};
    GpuDrawDesc g;
    g.target = rt;
    g.pretransformed = true;
    g.primitive = macky::GpuPrimitive::TriangleStrip;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
    g.attrs[macky::kGpuAttrTex0] = {macky::GpuVertexFormat::Float2, 0, 16};
    g.streams[0] = {0, v, sizeof(v), 0, sizeof(Vtx)};
    g.count = 4;
    g.cull = 1;
    g.stage_count = 1;
    g.stages[0].color_op = 4; g.stages[0].alpha_op = 2; g.stages[0].texture = tex;
    const bool ok = gpu.Draw(g);
    assert(ok);
    const std::vector<uint32_t> px = ReadColor(gpu, rt, W, H);
    assert(px[4 * W + 4] == 0xFFFF0000u);
    gpu.DestroyRenderTarget(rt);
    gpu.DestroyTexture2D(tex);
}

// ---- Programmable shaders (D3D9 bytecode -> MSL -> Metal) vs the reference rasterizer -------

namespace bc { // D3D9 shader token encoders
enum : uint32_t { kTemp = 0, kInput = 1, kConst = 2, kTex = 3, kRastOut = 4, kAttrOut = 5, kOut = 6, kConstInt = 7, kColorOut = 8,
                  kSampler = 10, kConstBool = 14 };
constexpr uint32_t kEnd = 0x0000FFFFu;
uint32_t Ins(uint32_t op, uint32_t len) { return op | (len << 24); } // sm2+ (length field); sm1: Ins(op, 0)
uint32_t Bits(uint32_t type) { return ((type & 7u) << 28) | ((type & 0x18u) << 8); }
uint32_t Dst(uint32_t type, uint32_t num, uint32_t mask = 0xF, uint32_t shift = 0) { return 0x80000000u | Bits(type) | (mask << 16) | (shift << 24) | num; }
uint32_t Src(uint32_t type, uint32_t num, uint32_t swizzle = 0xE4, uint32_t mod = 0) { return 0x80000000u | Bits(type) | (swizzle << 16) | (mod << 24) | num; }
uint32_t Usage(uint32_t usage, uint32_t index = 0) { return 0x80000000u | usage | (index << 16); }
constexpr uint32_t kSampler2D = 0x80000000u | (2u << 27);
uint32_t F(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
} // namespace bc

// ---- Lote 11-A: predication, subroutines, ps_1_x bump, generic varyings, point size -----------

namespace l11 {
using namespace bc;
constexpr uint32_t kLabel = 18, kPred = 19, kAddr = 3;
constexpr uint32_t kPredicated = 0x10000000u;
uint32_t InsC(uint32_t op, uint32_t len, uint32_t control) { return op | (control << 16) | (len << 24); }
uint32_t P(uint32_t swizzle = 0xE4, bool negate = false) { return Src(kPred, 0, swizzle, negate ? 13u : 0u); }
bool Has(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }

macky::TranslatedShader Translate(const std::vector<uint32_t>& t, const char* what) {
    const macky::TranslatedShader tr = macky::D3D9ShaderTranslator().TranslateBytecode(t.data(), t.size(), "macky_main");
    if (!tr.success) std::cerr << "[" << what << "] " << tr.error << "\n";
    return tr;
}

// ps_3_0 main: predicated writes, if p0 / if !p0, rep + breakp, call / callnz (shared by the GPU test).
std::vector<uint32_t> PredicateAndCallPs() {
    return {
        0xFFFF0300u,
        Ins(1, 2), Dst(kTemp, 0), Src(kConst, 0),                                   // mov r0, c0
        Ins(25, 1), Src(kLabel, 0),                                                 // call l0
        Ins(26, 2), Src(kLabel, 1), Src(kConstBool, 0),                             // callnz l1, b0
        InsC(94, 3, 1), Dst(kPred, 0), Src(kConst, 3), Src(kConst, 4),              // setp_gt p0, c3, c4
        Ins(1, 3) | kPredicated, Dst(kTemp, 0), P(), Src(kConst, 5),                // (p0) mov r0, c5
        Ins(2, 4) | kPredicated, Dst(kTemp, 0), P(0xE4, true), Src(kTemp, 0), Src(kConst, 6), // (!p0) add r0, r0, c6
        Ins(40, 1), P(0x00),                                                        // if p0.x
        Ins(2, 3), Dst(kTemp, 0, 0x1), Src(kTemp, 0), Src(kConst, 7),               //   add r0.x, r0, c7
        Ins(43, 0),                                                                 // endif
        Ins(40, 1), P(0x55, true),                                                  // if !p0.y
        Ins(2, 3), Dst(kTemp, 0, 0x4), Src(kTemp, 0), Src(kConst, 7, 0x00),         //   add r0.z, r0, c7.x
        Ins(43, 0),                                                                 // endif
        Ins(38, 1), Src(kConstInt, 0),                                              // rep i0
        Ins(2, 3), Dst(kTemp, 0, 0x1), Src(kTemp, 0), Src(kConst, 8),               //   add r0.x, r0, c8
        InsC(94, 3, 3), Dst(kPred, 0, 0x8), Src(kTemp, 0, 0x00), Src(kConst, 8, 0x55), // setp_ge p0.w, r0.x, c8.y
        Ins(96, 1), P(0xFF),                                                        //   breakp p0.w
        Ins(39, 0),                                                                 // endrep
        Ins(1, 2), Dst(kColorOut, 0), Src(kTemp, 0),                                // mov oC0, r0
        Ins(28, 0),                                                                 // ret
        Ins(30, 1), Src(kLabel, 0),                                                 // label l0
        Ins(2, 3), Dst(kTemp, 0), Src(kTemp, 0), Src(kConst, 1),                    //   add r0, r0, c1
        Ins(28, 0),                                                                 // ret
        Ins(30, 1), Src(kLabel, 1),                                                 // label l1
        Ins(5, 3), Dst(kTemp, 0), Src(kTemp, 0), Src(kConst, 2),                    //   mul r0, r0, c2
        Ins(28, 0),                                                                 // ret
        kEnd};
}
} // namespace l11

// 1) Predication: setp, p0 as bool4, predicated (masked / negated) writes, if p0, breakp,
// predicated texkill and a predicated mova in a vs_2_x.
void TestPredication() {
    using namespace l11;
    const macky::TranslatedShader ps = Translate(PredicateAndCallPs(), "predication ps");
    assert(ps.success);
    assert(Has(ps.msl_source, "bool4 p0 = bool4(false);"));
    assert(Has(ps.msl_source, "const bool4 _r = _s0 > _s1;"));
    assert(Has(ps.msl_source, "r0.xyzw = select(r0.xyzw, _t.xyzw, _p.xyzw);"));
    assert(Has(ps.msl_source, "const bool4 _p = (!p0);"));
    assert(Has(ps.msl_source, "if ((p0.xxxx).x) {"));
    assert(Has(ps.msl_source, "if (((!p0.yyyy)).x) {"));
    assert(Has(ps.msl_source, "if ((p0.wwww).x) break;"));
    assert(Has(ps.msl_source, "p0.w = _r.w;"));
    CompileMslWithMetalToolchain(ps.msl_source, "l11_predication_ps");

    const std::vector<uint32_t> ps2x = {
        0xFFFF0201u,
        InsC(94, 3, 4), Dst(kPred, 0, 0x3), Src(kConst, 0), Src(kConst, 1),         // setp_lt p0.xy, c0, c1
        InsC(94, 3, 2) | kPredicated, Dst(kPred, 0, 0x4), P(0x00), Src(kConst, 0), Src(kConst, 1), // (p0.x) setp_eq p0.z, c0, c1
        Ins(1, 2), Dst(kTemp, 0), Src(kConst, 2),                                   // mov r0, c2
        Ins(65, 2) | kPredicated, Dst(kTemp, 0), P(),                               // (p0) texkill r0
        Ins(1, 3) | kPredicated, Dst(kColorOut, 0, 0x7), P(0xA4), Src(kConst, 2),   // (p0.xyzz) mov oC0.rgb, c2
        kEnd};
    const macky::TranslatedShader p2 = Translate(ps2x, "predication ps_2_x");
    assert(p2.success);
    assert(Has(p2.msl_source, "if (_p.z) p0.z = _r.z;"));
    assert(Has(p2.msl_source, "any(select(bool3(false), (r0).xyz < 0.0f, (p0).xyz))"));
    assert(Has(p2.msl_source, "oC0.xyz = select(oC0.xyz, _t.xyz, _p.xyz);"));
    CompileMslWithMetalToolchain(p2.msl_source, "l11_predication_ps2x");

    const std::vector<uint32_t> vs2x = {
        0xFFFE0201u,
        Ins(31, 2), Usage(0), Dst(kInput, 0),                                       // dcl_position v0
        InsC(94, 3, 4), Dst(kPred, 0), Src(kInput, 0), Src(kConst, 0),              // setp_lt p0, v0, c0
        Ins(46, 3) | kPredicated, Dst(kAddr, 0, 0x1), P(0x00), Src(kConst, 1),      // (p0.x) mova a0.x, c1
        Ins(1, 2), Dst(kRastOut, 0), Src(kInput, 0),                                // mov oPos, v0
        Ins(1, 3) | kPredicated, Dst(kAttrOut, 0), P(0xE4, true), Src(kInput, 0),   // (!p0) mov oD0, v0
        kEnd};
    const macky::TranslatedShader v2 = Translate(vs2x, "predication vs_2_x");
    assert(v2.success);
    assert(Has(v2.msl_source, "a0.x = select(a0, _a, _p).x;"));
    CompileMslWithMetalToolchain(v2.msl_source, "l11_predication_vs2x");

    // Not expressible: a predicated rep (D3D9 does not allow it either).
    const std::vector<uint32_t> bad = {
        0xFFFF0300u,
        Ins(38, 2) | kPredicated, P(), Src(kConstInt, 0), Ins(39, 0),
        Ins(1, 2), Dst(kColorOut, 0), Src(kConst, 0), kEnd};
    assert(!macky::D3D9ShaderTranslator().TranslateBytecode(bad.data(), bad.size(), "macky_main").success);
    std::cout << "[test_shader_translator] predication (setp / p0 / if p0 / breakp / texkill / mova) compiles.\n";
}

// 2) Subroutines: call / callnz (bool and predicate) / label / ret inlined, nesting limit 4.
void TestSubroutines() {
    using namespace l11;
    const macky::TranslatedShader ps = Translate(PredicateAndCallPs(), "subroutines ps");
    assert(ps.success);
    assert(Has(ps.msl_source, "{ // l0"));
    assert(Has(ps.msl_source, "if ((misc.b[0] != 0u)) {"));
    assert(Has(ps.msl_source, "{ // l1"));

    // vs_3_0: nested calls (l0 -> l1 -> l2) and a callnz on a predicate.
    const std::vector<uint32_t> vs = {
        0xFFFE0300u,
        Ins(31, 2), Usage(0), Dst(kInput, 0),
        Ins(31, 2), Usage(0), Dst(kOut, 0),
        Ins(1, 2), Dst(kTemp, 0), Src(kInput, 0),                                   // mov r0, v0
        Ins(25, 1), Src(kLabel, 0),                                                 // call l0
        InsC(94, 3, 1), Dst(kPred, 0), Src(kTemp, 0), Src(kConst, 0),               // setp_gt p0, r0, c0
        Ins(26, 2), Src(kLabel, 2), P(0x55, true),                                  // callnz l2, !p0.y
        Ins(1, 2), Dst(kOut, 0), Src(kTemp, 0),                                     // mov o0, r0
        Ins(28, 0),
        Ins(30, 1), Src(kLabel, 0), Ins(25, 1), Src(kLabel, 1), Ins(28, 0),         // l0: call l1
        Ins(30, 1), Src(kLabel, 1), Ins(25, 1), Src(kLabel, 2), Ins(28, 0),         // l1: call l2
        Ins(30, 1), Src(kLabel, 2), Ins(2, 3), Dst(kTemp, 0), Src(kTemp, 0), Src(kConst, 1), Ins(28, 0), // l2: add r0, r0, c1
        kEnd};
    const macky::TranslatedShader tv = Translate(vs, "subroutines vs");
    assert(tv.success);
    assert(Has(tv.msl_source, "{ // l2"));
    assert(Has(tv.msl_source, "if (((!p0.yyyy)).x) {"));
    CompileMslWithMetalToolchain(tv.msl_source, "l11_subroutines_vs");

    // Recursion runs into the depth-4 limit; an undefined label and a ret inside an if fail.
    const std::vector<uint32_t> rec = {
        0xFFFF0300u,
        Ins(25, 1), Src(kLabel, 0), Ins(1, 2), Dst(kColorOut, 0), Src(kConst, 0), Ins(28, 0),
        Ins(30, 1), Src(kLabel, 0), Ins(25, 1), Src(kLabel, 0), Ins(28, 0),
        kEnd};
    const macky::TranslatedShader tr = macky::D3D9ShaderTranslator().TranslateBytecode(rec.data(), rec.size(), "macky_main");
    assert(!tr.success && tr.error.find("deeper than 4") != std::string::npos);
    const std::vector<uint32_t> undef = {0xFFFF0300u, Ins(25, 1), Src(kLabel, 7), Ins(1, 2), Dst(kColorOut, 0), Src(kConst, 0), kEnd};
    assert(!macky::D3D9ShaderTranslator().TranslateBytecode(undef.data(), undef.size(), "macky_main").success);
    const std::vector<uint32_t> cond_ret = {
        0xFFFF0300u,
        Ins(25, 1), Src(kLabel, 0), Ins(1, 2), Dst(kColorOut, 0), Src(kConst, 0), Ins(28, 0),
        Ins(30, 1), Src(kLabel, 0), Ins(40, 1), Src(kConstBool, 0), Ins(28, 0), Ins(43, 0), Ins(28, 0),
        kEnd};
    assert(!macky::D3D9ShaderTranslator().TranslateBytecode(cond_ret.data(), cond_ret.size(), "macky_main").success);
    std::cout << "[test_shader_translator] subroutines (call / callnz / label, depth 4) compile.\n";
}

// Lote A / SH-02: vs_3_0 v[a0.x + n] translates (and compiles); a relative input before vs_3_0 and a
// relative destination still fail, and the error names the instruction that failed (SH-01 diagnostics).
void TestRelativeInputsAndFailureText() {
    using namespace l11;
    const std::vector<uint32_t> vs = {
        0xFFFE0300u,
        Ins(31, 2), Usage(0), Dst(kInput, 0),
        Ins(31, 2), Usage(5), Dst(kInput, 1),
        Ins(31, 2), Usage(5, 1), Dst(kInput, 2),
        Ins(31, 2), Usage(0), Dst(kOut, 0),
        Ins(46, 2), Dst(kAddr, 0, 0x1), Src(kConst, 0, 0x00),                       // mova a0.x, c0.x
        Ins(1, 3), Dst(kOut, 0), Src(kInput, 1) | 0x2000u, Src(kAddr, 0, 0x00),     // mov o0, v[a0.x + 1]
        kEnd};
    const macky::TranslatedShader tv = Translate(vs, "relative input vs_3_0");
    assert(tv.success);
    assert(Has(tv.msl_source, "macky_vin[clamp(int(1) + a0.x, 0, 15)]"));
    CompileMslWithMetalToolchain(tv.msl_source, "la_relative_input_vs30");

    // Before vs_3_0 there is no relative input: the message says which instruction and register.
    const std::vector<uint32_t> vs2 = {
        0xFFFE0200u,
        Ins(31, 2), Usage(0), Dst(kInput, 0),
        Ins(1, 2), Dst(kRastOut, 0), Src(kInput, 0) | 0x2000u,
        kEnd};
    const macky::TranslatedShader bad = macky::D3D9ShaderTranslator().TranslateBytecode(vs2.data(), vs2.size(), "macky_main");
    assert(!bad.success);
    assert(Has(bad.error, "relative addressing of register type 1 (v)"));
    assert(Has(bad.error, " @mov#"));
    // Relative destinations exist only in vs_3_0 (SH-02, tested below): in vs_2_0 the opcode is in the text.
    const std::vector<uint32_t> vd = {
        0xFFFE0200u,
        Ins(31, 2), Usage(0), Dst(kInput, 0),
        Ins(1, 3), Dst(kOut, 0) | 0x2000u, Src(kAddr, 0, 0x00), Src(kInput, 0),
        kEnd};
    const macky::TranslatedShader rd = macky::D3D9ShaderTranslator().TranslateBytecode(vd.data(), vd.size(), "macky_main");
    assert(!rd.success && Has(rd.error, "relative destination") && Has(rd.error, " @mov#"));
    std::cout << "[test_shader_translator] vs_3_0 relative inputs compile; failures name the instruction.\n";
}

// 3) ps_1_x bump environment and matrix texture ops (sm1 tokens: no length field).
void TestBumpMapping() {
    using namespace l11;
    const std::vector<uint32_t> bem11 = {
        0xFFFF0101u,
        66, Dst(kTex, 0),                                   // tex t0
        67, Dst(kTex, 1), Src(kTex, 0),                     // texbem t1, t0
        68, Dst(kTex, 2), Src(kTex, 0),                     // texbeml t2, t0
        5, Dst(kTemp, 0), Src(kTex, 1), Src(kTex, 2),       // mul r0, t1, t2
        kEnd};
    const macky::TranslatedShader t1 = Translate(bem11, "texbem");
    assert(t1.success && t1.sampler_mask == 7u && t1.texcoord_mask == 7u);
    assert(Has(t1.msl_source, "const float4 _be = misc.bump[2];"));
    assert(Has(t1.msl_source, "misc.bump[5].x + misc.bump[5].y"));
    assert(Has(t1.msl_source, "float4 bump[16];"));
    CompileMslWithMetalToolchain(t1.msl_source, "l11_texbem");

    const std::vector<uint32_t> bem14 = {
        0xFFFF0104u,
        66, Dst(kTemp, 0), Src(kTex, 0),                    // texld r0, t0
        64, Dst(kTemp, 1), Src(kTex, 1),                    // texcrd r1, t1
        89, Dst(kTemp, 1, 0x3), Src(kTemp, 1), Src(kTemp, 0), // bem r1.rg, r1, r0
        0xFFFDu,                                            // phase
        66, Dst(kTemp, 2), Src(kTemp, 1),                   // texld r2, r1
        1, Dst(kTemp, 0), Src(kTemp, 2),                    // mov r0, r2
        kEnd};
    const macky::TranslatedShader t2 = Translate(bem14, "bem");
    assert(t2.success);
    assert(Has(t2.msl_source, "const float4 _be = misc.bump[2];"));
    CompileMslWithMetalToolchain(t2.msl_source, "l11_bem");

    const std::vector<uint32_t> m3x2 = {
        0xFFFF0101u,
        66, Dst(kTex, 0),
        71, Dst(kTex, 1), Src(kTex, 0),                     // texm3x2pad t1, t0
        72, Dst(kTex, 2), Src(kTex, 0),                     // texm3x2tex t2, t0
        1, Dst(kTemp, 0), Src(kTex, 2),
        kEnd};
    const macky::TranslatedShader t3 = Translate(m3x2, "texm3x2tex");
    assert(t3.success && (t3.sampler_mask & 4u) && t3.sampler_cube_mask == 0u);
    CompileMslWithMetalToolchain(t3.msl_source, "l11_texm3x2tex");

    const std::vector<uint32_t> m3x2d = {
        0xFFFF0103u,
        66, Dst(kTex, 0),
        71, Dst(kTex, 1), Src(kTex, 0),                     // texm3x2pad t1, t0
        84, Dst(kTex, 2), Src(kTex, 0),                     // texm3x2depth t2, t0
        1, Dst(kTemp, 0), Src(kTex, 0),
        kEnd};
    const macky::TranslatedShader t4 = Translate(m3x2d, "texm3x2depth");
    assert(t4.success && t4.writes_depth);
    assert(Has(t4.msl_source, "oDepth = _d1 == 0.0f ? 1.0f : _mp0 / _d1;"));
    CompileMslWithMetalToolchain(t4.msl_source, "l11_texm3x2depth");

    for (uint32_t op : {74u, 76u, 77u}) { // texm3x3tex / texm3x3spec / texm3x3vspec
        std::vector<uint32_t> m3 = {
            0xFFFF0101u,
            66, Dst(kTex, 0),
            73, Dst(kTex, 1), Src(kTex, 0),                 // texm3x3pad t1, t0
            73, Dst(kTex, 2), Src(kTex, 0),                 // texm3x3pad t2, t0
            op, Dst(kTex, 3), Src(kTex, 0)};
        if (op == 76) m3.push_back(Src(kConst, 0));         // texm3x3spec t3, t0, c0
        const std::vector<uint32_t> tail = {1, Dst(kTemp, 0), Src(kTex, 3), kEnd};
        m3.insert(m3.end(), tail.begin(), tail.end());
        const macky::TranslatedShader t5 = Translate(m3, "texm3x3");
        assert(t5.success && t5.sampler_cube_mask == 8u);
        assert(Has(t5.msl_source, "texturecube<float> tex3"));
        if (op == 77) assert(Has(t5.msl_source, "const float3 _e = float3(in.tex1.w, in.tex2.w, in.tex3.w);"));
        if (op == 76) assert(Has(t5.msl_source, "const float3 _e = (c[0]).xyz;"));
        CompileMslWithMetalToolchain(t5.msl_source, "l11_texm3x3_" + std::to_string(op));
    }

    // texm3x2tex without its texm3x2pad is malformed.
    const std::vector<uint32_t> nopad = {0xFFFF0101u, 66, Dst(kTex, 0), 72, Dst(kTex, 2), Src(kTex, 0), 1, Dst(kTemp, 0), Src(kTex, 2), kEnd};
    assert(!macky::D3D9ShaderTranslator().TranslateBytecode(nopad.data(), nopad.size(), "macky_main").success);
    std::cout << "[test_shader_translator] ps_1_x texbem / texbeml / bem / texm3x2* / texm3x3* compile.\n";
}

// 4) Generic vs_3_0 outputs / ps_3_0 inputs (NORMAL, TANGENT, BINORMAL, BLENDWEIGHT,
// BLENDINDICES, PSIZE, TESSFACTOR) and 5) [[point_size]] (oPts and dcl_psize).
std::vector<uint32_t> GenericVaryingVs() {
    using namespace l11;
    return {
        0xFFFE0300u,
        Ins(31, 2), Usage(0), Dst(kInput, 0),
        Ins(31, 2), Usage(0), Dst(kOut, 0),                 // dcl_position o0
        Ins(31, 2), Usage(3), Dst(kOut, 1),                 // dcl_normal o1
        Ins(31, 2), Usage(6), Dst(kOut, 2),                 // dcl_tangent o2
        Ins(31, 2), Usage(7), Dst(kOut, 3),                 // dcl_binormal o3
        Ins(31, 2), Usage(1), Dst(kOut, 4),                 // dcl_blendweight o4
        Ins(31, 2), Usage(2), Dst(kOut, 5),                 // dcl_blendindices o5
        Ins(31, 2), Usage(4), Dst(kOut, 6),                 // dcl_psize o6
        Ins(31, 2), Usage(8), Dst(kOut, 7),                 // dcl_tessfactor o7
        Ins(31, 2), Usage(3, 1), Dst(kOut, 8),              // dcl_normal1 o8
        Ins(1, 2), Dst(kOut, 0), Src(kInput, 0),
        Ins(1, 2), Dst(kOut, 1), Src(kConst, 0),
        Ins(1, 2), Dst(kOut, 2), Src(kConst, 1),
        Ins(1, 2), Dst(kOut, 3), Src(kConst, 1),
        Ins(1, 2), Dst(kOut, 4), Src(kConst, 1),
        Ins(1, 2), Dst(kOut, 5), Src(kConst, 1),
        Ins(1, 2), Dst(kOut, 6), Src(kConst, 2),
        Ins(1, 2), Dst(kOut, 7), Src(kConst, 1),
        Ins(1, 2), Dst(kOut, 8), Src(kConst, 1),
        kEnd};
}

std::vector<uint32_t> GenericVaryingPs() {
    using namespace l11;
    return {
        0xFFFF0300u,
        Ins(31, 2), Usage(3), Dst(kInput, 0),               // dcl_normal v0
        Ins(31, 2), Usage(6), Dst(kInput, 1),               // dcl_tangent v1
        Ins(31, 2), Usage(3, 1), Dst(kInput, 2),            // dcl_normal1 v2
        Ins(5, 3), Dst(kTemp, 0), Src(kInput, 1), Src(kInput, 2), // mul r0, v1, v2 (tangent = normal1 = 0)
        Ins(2, 3), Dst(kColorOut, 0), Src(kInput, 0), Src(kTemp, 0), // add oC0, v0, r0
        kEnd};
}

void TestGenericVaryingsAndPointSize() {
    using namespace l11;
    const macky::TranslatedShader vs = Translate(GenericVaryingVs(), "generic vs");
    assert(vs.success);
    for (const char* m : {"float4 normal0;", "float4 tangent0;", "float4 binormal0;", "float4 blendweight0;", "float4 blendindices0;",
                          "float4 psize0;", "float4 tessfactor0;", "float4 normal1;", "float point_size [[point_size]];",
                          "out.normal0 = o1;", "out.point_size = clamp(o6.x, misc.point.y, misc.point.z);"}) {
        if (!Has(vs.msl_source, m)) std::cerr << "[generic vs] missing " << m << "\n";
        assert(Has(vs.msl_source, m));
    }
    CompileMslWithMetalToolchain(vs.msl_source, "l11_generic_vs");
    const macky::TranslatedShader ps = Translate(GenericVaryingPs(), "generic ps");
    assert(ps.success);
    assert(Has(ps.msl_source, "float4 normal0;") && Has(ps.msl_source, "float4 tangent0;") && Has(ps.msl_source, "float4 normal1;"));
    assert(Has(ps.msl_source, "const float4 v0 = in.normal0;"));
    assert(Has(ps.msl_source, "const float4 v2 = in.normal1;"));
    CompileMslWithMetalToolchain(ps.msl_source, "l11_generic_ps");

    // Still rejected: a usage with no varying (D3DDECLUSAGE_POSITIONT as a vs_3_0 output).
    const std::vector<uint32_t> bad = {0xFFFE0300u, Ins(31, 2), Usage(9), Dst(kOut, 1), Ins(1, 2), Dst(kOut, 1), Src(kConst, 0), kEnd};
    assert(!macky::D3D9ShaderTranslator().TranslateBytecode(bad.data(), bad.size(), "macky_main").success);

    // vs_1_1 oPts -> [[point_size]]; without oPts the member is absent.
    const std::vector<uint32_t> pts = {
        0xFFFE0101u,
        31, Usage(0), Dst(kInput, 0),
        1, Dst(kRastOut, 0), Src(kInput, 0),                // mov oPos, v0
        1, Dst(kRastOut, 2, 0x1), Src(kConst, 0),           // mov oPts.x, c0
        kEnd};
    const macky::TranslatedShader tp = Translate(pts, "oPts");
    assert(tp.success);
    assert(Has(tp.msl_source, "float point_size [[point_size]];"));
    assert(Has(tp.msl_source, "out.point_size = clamp(oPts.x, misc.point.y, misc.point.z);"));
    CompileMslWithMetalToolchain(tp.msl_source, "l11_opts_vs");
    const std::vector<uint32_t> nopts = {0xFFFE0101u, 31, Usage(0), Dst(kInput, 0), 1, Dst(kRastOut, 0), Src(kInput, 0), kEnd};
    const macky::TranslatedShader tn = Translate(nopts, "no oPts");
    assert(tn.success && Has(tn.msl_source, "out.point_size = clamp(misc.point.x, misc.point.y, misc.point.z);")); // D3DRS_POINTSIZE
    std::cout << "[test_shader_translator] vs_3_0 / ps_3_0 generic varyings and [[point_size]] compile.\n";
}

struct ShaderBanks {
    std::vector<float> vs = std::vector<float>(256 * 4, 0.0f);
    std::vector<float> ps = std::vector<float>(224 * 4, 0.0f);
    int32_t vs_i[16][4]{}, ps_i[16][4]{};
    uint32_t vs_b[16]{}, ps_b[16]{};
    void SetVs(uint32_t reg, float x, float y, float z, float w) { float* p = &vs[reg * 4]; p[0] = x; p[1] = y; p[2] = z; p[3] = w; }
    void SetPs(uint32_t reg, float x, float y, float z, float w) { float* p = &ps[reg * 4]; p[0] = x; p[1] = y; p[2] = z; p[3] = w; }
    // m4x4 oPos, v, c<base>: rows c<base>..c<base+3> = columns of the row-major D3DMATRIX
    // (what SetVertexShaderConstantF gets from a transposed world-view-projection).
    void SetMvp(uint32_t base, float scale, float tx, float ty) {
        SetVs(base, scale, 0, 0, tx);
        SetVs(base + 1, 0, scale, 0, ty);
        SetVs(base + 2, 0, 0, 1, 0);
        SetVs(base + 3, 0, 0, 0, 1);
    }
    void Bind(GpuDrawDesc& g) const {
        g.vs_float = vs.data(); g.vs_int = &vs_i[0][0]; g.vs_bool = vs_b;
        g.ps_float = ps.data(); g.ps_int = &ps_i[0][0]; g.ps_bool = ps_b;
    }
    void Bind(macky::softraster::DrawCall& c) const {
        c.vs_const = vs.data(); c.vs_int = &vs_i[0][0]; c.vs_bool = vs_b;
        c.ps_const = ps.data(); c.ps_int = &ps_i[0][0]; c.ps_bool = ps_b;
    }
};

using RenderStates = std::map<uint32_t, uint32_t>;

void SoftStates(macky::softraster::DrawCall& c, const RenderStates& rs, uint32_t w, uint32_t h) {
    c.render_state = [rs](uint32_t st) { auto it = rs.find(st); return it == rs.end() ? 0u : it->second; };
    DefaultStages(c);
    c.viewport[2] = w; c.viewport[3] = h;
    const float one = 1.0f;
    std::memcpy(&c.viewport[5], &one, 4);
}

void GpuViewport(GpuDrawDesc& g, uint32_t w, uint32_t h) {
    g.viewport[2] = static_cast<float>(w); g.viewport[3] = static_cast<float>(h); g.viewport[5] = 1.0f;
    g.cull = 1;
}

void ExpectMatch(const char* what, const std::vector<uint32_t>& gpu, const std::vector<uint32_t>& ref, uint32_t w) {
    const size_t diff = Mismatches(gpu, ref);
    std::cout << "[gpu] " << what << ": " << diff << " edge pixels differ from the reference rasterizer\n";
    assert(diff <= 4 * w);
}

// vs_2_0 (MVP from c0..c3, UV pass-through) + ps_2_0 (texld * c0 tint), alpha blended.
void TestGpuProgrammableVsPs(MetalBackend& gpu) {
    using namespace bc;
    constexpr uint32_t W = 64, H = 64;
    const std::vector<uint32_t> vs = {
        0xFFFE0200u,
        Ins(31, 2), Usage(0), Dst(kInput, 0),                  // dcl_position v0
        Ins(31, 2), Usage(5), Dst(kInput, 1),                  // dcl_texcoord v1
        Ins(20, 3), Dst(kRastOut, 0), Src(kInput, 0), Src(kConst, 0), // m4x4 oPos, v0, c0
        Ins(1, 2), Dst(kOut, 0), Src(kInput, 1),               // mov oT0, v1
        kEnd};
    const std::vector<uint32_t> ps = {
        0xFFFF0200u,
        Ins(31, 2), 0x80000000u, Dst(kTex, 0, 0x3),            // dcl t0.xy
        Ins(31, 2), kSampler2D, Dst(kSampler, 0),              // dcl_2d s0
        Ins(66, 3), Dst(kTemp, 0), Src(kTex, 0), Src(kSampler, 0), // texld r0, t0, s0
        Ins(5, 3), Dst(kTemp, 0), Src(kTemp, 0), Src(kConst, 0),   // mul r0, r0, c0
        Ins(1, 2), Dst(kColorOut, 0), Src(kTemp, 0),           // mov oC0, r0
        kEnd};
    macky::GpuShaderInfo vinfo, pinfo;
    const uint64_t vsh = gpu.CreateShader(vs.data(), vs.size(), &vinfo);
    const uint64_t psh = gpu.CreateShader(ps.data(), ps.size(), &pinfo);
    assert(vsh && psh && !vinfo.pixel && pinfo.pixel && pinfo.sampler_mask == 1u);
    assert(gpu.CreateShader(vs.data(), vs.size()) == vsh); // one compiled shader per bytecode

    struct Vtx { float x, y, z, u, v; }; // D3DFVF_XYZ | D3DFVF_TEX1
    const Vtx quad[4] = {{-1, 1, 0.5f, 0, 0}, {1, 1, 0.5f, 1, 0}, {-1, -1, 0.5f, 0, 1}, {1, -1, 0.5f, 1, 1}};
    const uint32_t texels[4] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0x80FFFFFFu};
    ShaderBanks k;
    k.SetMvp(0, 0.75f, 0.1f, -0.05f);
    k.SetPs(0, 1.0f, 0.5f, 0.25f, 0.75f);

    const uint64_t tex = gpu.CreateTexture(2, 2, macky::GpuTextureFormat::BGRA8);
    gpu.UploadTexture(tex, texels, 8);
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    gpu.ClearRenderTarget(rt, 1, 0xFF202080u, 1.0f, nullptr, 0);
    GpuDrawDesc g;
    g.target = rt;
    g.primitive = macky::GpuPrimitive::TriangleStrip;
    g.vertex_shader = vsh;
    g.pixel_shader = psh;
    g.elements[0] = {macky::GpuVertexFormat::Float3, 0, 0, 0, 0};
    g.elements[1] = {macky::GpuVertexFormat::Float2, 0, 12, 5, 0};
    g.element_count = 2;
    g.streams[0] = {0, quad, sizeof(quad), 0, sizeof(Vtx)};
    g.count = 4;
    GpuViewport(g, W, H);
    g.blend = true; g.src_blend = 5; g.dst_blend = 6;
    g.samplers[0].texture = tex;
    k.Bind(g);
    bool ok = gpu.Draw(g);
    assert(ok);
    const std::vector<uint32_t> px = ReadColor(gpu, rt, W, H);

    macky::softraster::DrawCall c;
    c.prim_type = 5;
    c.prim_count = 2;
    c.fvf = 0x102;
    c.streams[0] = {reinterpret_cast<const uint8_t*>(quad), sizeof(quad), 0, sizeof(Vtx)};
    c.vs_tokens = vs;
    c.ps_tokens = ps;
    k.Bind(c);
    SoftStates(c, {{22, 1u}, {27, 1u}, {19, 5u}, {20, 6u}, {171, 1u}, {168, 0xFu}}, W, H);
    c.textures[0] = {2, 2, 21, reinterpret_cast<const uint8_t*>(texels), sizeof(texels)};
    macky::softraster::Target t = SoftTarget(W, H, 0xFF202080u, false);
    macky::softraster::Draw(c, t);

    // Quad covers x 8..63-ish (scale 0.75, +0.1): texel (0,0) red * tint at 75 % over the clear.
    const uint32_t probe = 20 * W + 22;
    assert(ChannelDiff(px[probe], t.color[probe]) <= 1);
    assert(((px[probe] >> 16) & 0xFFu) > 0xB0u && (px[probe] & 0xFFu) < 0x30u);
    assert(px[2 * W + 2] == 0xFF202080u); // outside the transformed quad
    ExpectMatch("vs_2_0 + ps_2_0", px, t.color, W);
    gpu.DestroyRenderTarget(rt);
    gpu.DestroyTexture2D(tex);
}

// vs_1_1 + fixed-function texture stages, then fixed-function (XYZRHW) + ps_1_1.
void TestGpuHybridStages(MetalBackend& gpu) {
    using namespace bc;
    constexpr uint32_t W = 64, H = 64;
    const uint32_t texels[4] = {0xFFFFFFFFu, 0xFF808080u, 0xFF404040u, 0xFFFF8000u};
    const uint64_t tex = gpu.CreateTexture(2, 2, macky::GpuTextureFormat::BGRA8);
    gpu.UploadTexture(tex, texels, 8);
    const macky::softraster::Texture soft_tex{2, 2, 21, reinterpret_cast<const uint8_t*>(texels), sizeof(texels)};

    { // programmable vertex shader, fixed-function pixel stage MODULATE(texture, diffuse)
        const std::vector<uint32_t> vs = {
            0xFFFE0101u,
            31, Usage(0), Dst(kInput, 0),                                  // dcl_position v0
            31, Usage(10), Dst(kInput, 1),                                 // dcl_color v1
            31, Usage(5), Dst(kInput, 2),                                  // dcl_texcoord v2
            20, Dst(kRastOut, 0), Src(kInput, 0), Src(kConst, 0),          // m4x4 oPos, v0, c0
            1, Dst(kAttrOut, 0), Src(kInput, 1),                           // mov oD0, v1
            1, Dst(kOut, 0, 0x3), Src(kInput, 2),                          // mov oT0.xy, v2
            kEnd};
        const uint64_t vsh = gpu.CreateShader(vs.data(), vs.size());
        assert(vsh);
        struct Vtx { float x, y, z; uint32_t color; float u, v; }; // XYZ | DIFFUSE | TEX1
        const Vtx quad[4] = {{-1, 1, 0.5f, 0xFFFF0000u, 0, 0}, {1, 1, 0.5f, 0xFF00FF00u, 1, 0},
                             {-1, -1, 0.5f, 0xFF0000FFu, 0, 1}, {1, -1, 0.5f, 0xFFFFFFFFu, 1, 1}};
        ShaderBanks k;
        k.SetMvp(0, 0.8f, 0.0f, 0.0f);
        const uint64_t rt = gpu.CreateRenderTarget(W, H);
        gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
        GpuDrawDesc g;
        g.target = rt;
        g.primitive = macky::GpuPrimitive::TriangleStrip;
        g.vertex_shader = vsh;
        g.elements[0] = {macky::GpuVertexFormat::Float3, 0, 0, 0, 0};
        g.elements[1] = {macky::GpuVertexFormat::ColorBGRA8, 0, 12, 10, 0};
        g.elements[2] = {macky::GpuVertexFormat::Float2, 0, 16, 5, 0};
        g.element_count = 3;
        g.streams[0] = {0, quad, sizeof(quad), 0, sizeof(Vtx)};
        g.count = 4;
        GpuViewport(g, W, H);
        g.stage_count = 1;
        g.stages[0].color_op = 4; g.stages[0].alpha_op = 4; g.stages[0].texture = tex;
        k.Bind(g);
        const bool ok = gpu.Draw(g);
        assert(ok);
        const std::vector<uint32_t> px = ReadColor(gpu, rt, W, H);

        macky::softraster::DrawCall c;
        c.prim_type = 5;
        c.prim_count = 2;
        c.fvf = 0x142;
        c.streams[0] = {reinterpret_cast<const uint8_t*>(quad), sizeof(quad), 0, sizeof(Vtx)};
        c.vs_tokens = vs;
        k.Bind(c);
        SoftStates(c, {{22, 1u}, {168, 0xFu}, {60, 0xFFFFFFFFu}}, W, H);
        c.tss[0][4] = 4; // ALPHAOP MODULATE
        c.textures[0] = soft_tex;
        macky::softraster::Target t = SoftTarget(W, H, 0xFF000000u, false);
        macky::softraster::Draw(c, t);
        assert(ChannelDiff(px[16 * W + 16], t.color[16 * W + 16]) <= 2);
        ExpectMatch("vs_1_1 + fixed-function stages", px, t.color, W);
        gpu.DestroyRenderTarget(rt);
    }

    { // fixed-function (pretransformed) vertices, ps_1_1: tex t0; mul_x2 r0, t0, v0
        const std::vector<uint32_t> ps = {
            0xFFFF0101u,
            66, Dst(kTex, 0),                                              // tex t0
            5, Dst(kTemp, 0, 0xF, 1), Src(kTex, 0), Src(kInput, 0),        // mul_x2 r0, t0, v0
            kEnd};
        const uint64_t psh = gpu.CreateShader(ps.data(), ps.size());
        assert(psh);
        struct Vtx { float x, y, z, rhw; uint32_t color; float u, v; }; // XYZRHW | DIFFUSE | TEX1
        // 55 px wide: texel edges (u = 0.5) fall between pixel centres, not on them.
        const Vtx quad[4] = {{4, 4, 0.5f, 1, 0xFF404040u, 0, 0}, {59, 4, 0.5f, 1, 0xFF804020u, 1, 0},
                             {4, 59, 0.5f, 1, 0xFF206080u, 0, 1}, {59, 59, 0.5f, 1, 0xFF808080u, 1, 1}};
        const uint64_t rt = gpu.CreateRenderTarget(W, H);
        gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
        GpuDrawDesc g;
        g.target = rt;
        g.primitive = macky::GpuPrimitive::TriangleStrip;
        g.pretransformed = true;
        g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
        g.attrs[macky::kGpuAttrColor0] = {macky::GpuVertexFormat::ColorBGRA8, 0, 16};
        g.attrs[macky::kGpuAttrTex0] = {macky::GpuVertexFormat::Float2, 0, 20};
        g.streams[0] = {0, quad, sizeof(quad), 0, sizeof(Vtx)};
        g.count = 4;
        g.cull = 1;
        g.pixel_shader = psh;
        g.samplers[0].texture = tex;
        ShaderBanks k;
        k.Bind(g);
        const bool ok = gpu.Draw(g);
        assert(ok);
        const std::vector<uint32_t> px = ReadColor(gpu, rt, W, H);

        macky::softraster::DrawCall c;
        c.prim_type = 5;
        c.prim_count = 2;
        c.fvf = 0x144;
        c.streams[0] = {reinterpret_cast<const uint8_t*>(quad), sizeof(quad), 0, sizeof(Vtx)};
        c.ps_tokens = ps;
        k.Bind(c);
        SoftStates(c, {{22, 1u}, {168, 0xFu}}, W, H);
        c.textures[0] = soft_tex;
        macky::softraster::Target t = SoftTarget(W, H, 0xFF000000u, false);
        macky::softraster::Draw(c, t);
        assert(ChannelDiff(px[12 * W + 12], t.color[12 * W + 12]) <= 2);
        ExpectMatch("fixed-function + ps_1_1", px, t.color, W);
        gpu.DestroyRenderTarget(rt);
    }
    gpu.DestroyTexture2D(tex);
}

// D3DVERTEXELEMENT9 declaration over two streams, inputs declared out of register order,
// a UBYTE4 BLENDINDICES element driving relative constant addressing (c[a0.x + 4]).
void TestGpuVertexDeclaration(MetalBackend& gpu) {
    using namespace bc;
    constexpr uint32_t W = 32, H = 32;
    const std::vector<uint32_t> vs = {
        0xFFFE0101u,
        31, Usage(5), Dst(kInput, 0),                                      // dcl_texcoord v0
        31, Usage(0), Dst(kInput, 1),                                      // dcl_position v1
        31, Usage(10), Dst(kInput, 2),                                     // dcl_color v2
        31, Usage(2), Dst(kInput, 3),                                      // dcl_blendindices v3
        20, Dst(kRastOut, 0), Src(kInput, 1), Src(kConst, 0),              // m4x4 oPos, v1, c0
        1, Dst(kTex, 0, 0x1), Src(kInput, 3, 0x00),                        // mov a0.x, v3.x
        5, Dst(kAttrOut, 0), Src(kInput, 2), Src(kConst, 4) | 0x2000u,     // mul oD0, v2, c[a0.x + 4]
        1, Dst(kOut, 0), Src(kInput, 0),                                   // mov oT0, v0
        kEnd};
    const uint64_t vsh = gpu.CreateShader(vs.data(), vs.size());
    assert(vsh);
    struct PosUv { float x, y, z, u, v; };
    struct ColIdx { uint32_t color; uint8_t idx[4]; };
    const PosUv s0[4] = {{-1, 1, 0.5f, 0, 0}, {1, 1, 0.5f, 1, 0}, {-1, -1, 0.5f, 0, 1}, {1, -1, 0.5f, 1, 1}};
    const ColIdx s1[4] = {{0xFF808080u, {2, 0, 0, 0}}, {0xFF808080u, {2, 0, 0, 0}}, {0xFF808080u, {2, 0, 0, 0}}, {0xFF808080u, {2, 0, 0, 0}}};
    ShaderBanks k;
    k.SetMvp(0, 1.0f, 0.0f, 0.0f);
    k.SetVs(4, 0, 0, 1, 1);    // index 0
    k.SetVs(6, 1, 0.5f, 0, 1); // index 2: the one the vertices name

    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    GpuDrawDesc g;
    g.target = rt;
    g.primitive = macky::GpuPrimitive::TriangleStrip;
    g.vertex_shader = vsh;
    g.elements[0] = {macky::GpuVertexFormat::Float3, 0, 0, 0, 0};      // POSITION
    g.elements[1] = {macky::GpuVertexFormat::Float2, 0, 12, 5, 0};     // TEXCOORD0
    g.elements[2] = {macky::GpuVertexFormat::ColorBGRA8, 1, 0, 10, 0}; // COLOR0 (stream 1)
    g.elements[3] = {macky::GpuVertexFormat::UByte4, 1, 4, 2, 0};      // BLENDINDICES (stream 1)
    g.element_count = 4;
    g.streams[0] = {0, s0, sizeof(s0), 0, sizeof(PosUv)};
    g.streams[1] = {0, s1, sizeof(s1), 0, sizeof(ColIdx)};
    g.count = 4;
    GpuViewport(g, W, H);
    g.stage_count = 0; // fixed-function pixel stage: diffuse
    k.Bind(g);
    const bool ok = gpu.Draw(g);
    assert(ok);
    const std::vector<uint32_t> px = ReadColor(gpu, rt, W, H);

    // Reference: the same declaration bytes the game would pass to CreateVertexDeclaration.
    const uint8_t decl[] = {
        0, 0, 0, 0, 2, 0, 0, 0,     // stream 0, offset 0, FLOAT3, POSITION
        0, 0, 12, 0, 1, 0, 5, 0,    // stream 0, offset 12, FLOAT2, TEXCOORD0
        1, 0, 0, 0, 4, 0, 10, 0,    // stream 1, offset 0, D3DCOLOR, COLOR0
        1, 0, 4, 0, 5, 0, 2, 0,     // stream 1, offset 4, UBYTE4, BLENDINDICES
        0xFF, 0, 0, 0, 17, 0, 0, 0, // D3DDECL_END
    };
    macky::softraster::DrawCall c;
    c.prim_type = 5;
    c.prim_count = 2;
    c.decl.assign(decl, decl + sizeof(decl));
    c.streams[0] = {reinterpret_cast<const uint8_t*>(s0), sizeof(s0), 0, sizeof(PosUv)};
    c.streams[1] = {reinterpret_cast<const uint8_t*>(s1), sizeof(s1), 0, sizeof(ColIdx)};
    c.vs_tokens = vs;
    k.Bind(c);
    SoftStates(c, {{22, 1u}, {168, 0xFu}}, W, H);
    c.tss[0][1] = 1; // COLOROP DISABLE: output = diffuse
    macky::softraster::Target t = SoftTarget(W, H, 0xFF000000u, false);
    macky::softraster::Draw(c, t);

    // 0x80 grey * c6 = (1, 0.5, 0, 1): 0xFF804000.
    assert(ChannelDiff(px[16 * W + 16], 0xFF804000u) <= 1);
    ExpectMatch("vertex declaration (2 streams, UBYTE4 + a0)", px, t.color, W);
    gpu.DestroyRenderTarget(rt);
}

// vs_3_0 (declared outputs) + ps_3_0 with rep / if and integer / boolean constants.
void TestGpuShaderModel3(MetalBackend& gpu) {
    using namespace bc;
    constexpr uint32_t W = 32, H = 32;
    const std::vector<uint32_t> vs = {
        0xFFFE0300u,
        Ins(31, 2), Usage(0), Dst(kInput, 0),
        Ins(31, 2), Usage(5), Dst(kInput, 1),
        Ins(31, 2), Usage(0), Dst(kOut, 0),                         // dcl_position o0
        Ins(31, 2), Usage(5), Dst(kOut, 1),                         // dcl_texcoord o1
        Ins(20, 3), Dst(kOut, 0), Src(kInput, 0), Src(kConst, 0),
        Ins(1, 2), Dst(kOut, 1), Src(kInput, 1),
        kEnd};
    const std::vector<uint32_t> ps = {
        0xFFFF0300u,
        Ins(48, 5), Dst(kConstInt, 0), 3, 0, 0, 0,                   // defi i0, 3, 0, 0, 0
        Ins(31, 2), Usage(5), Dst(kInput, 0),                       // dcl_texcoord v0
        Ins(1, 2), Dst(kTemp, 0), Src(kConst, 0),                   // mov r0, c0
        Ins(38, 1), Src(kConstInt, 0),                              // rep i0
        Ins(2, 3), Dst(kTemp, 0, 0x7), Src(kTemp, 0), Src(kConst, 1), //   add r0.rgb, r0, c1
        Ins(39, 0),                                                 // endrep
        Ins(40, 1), Src(kConstBool, 0),                             // if b0
        Ins(5, 3), Dst(kTemp, 0, 0x3), Src(kTemp, 0), Src(kInput, 0), //   mul r0.xy, r0, v0
        Ins(43, 0),                                                 // endif
        Ins(1, 2), Dst(kColorOut, 0), Src(kTemp, 0),
        kEnd};
    const uint64_t vsh = gpu.CreateShader(vs.data(), vs.size());
    const uint64_t psh = gpu.CreateShader(ps.data(), ps.size());
    assert(vsh && psh);
    struct Vtx { float x, y, z, u, v; };
    const Vtx quad[4] = {{-1, 1, 0.5f, 0, 0}, {1, 1, 0.5f, 1, 0}, {-1, -1, 0.5f, 0, 1}, {1, -1, 0.5f, 1, 1}};
    ShaderBanks k;
    k.SetMvp(0, 1.0f, 0.0f, 0.0f);
    k.SetPs(0, 0.1f, 0.1f, 0.1f, 1.0f);
    k.SetPs(1, 0.2f, 0.1f, 0.05f, 0.0f);
    k.ps_b[0] = 1;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    GpuDrawDesc g;
    g.target = rt;
    g.primitive = macky::GpuPrimitive::TriangleStrip;
    g.vertex_shader = vsh;
    g.pixel_shader = psh;
    g.elements[0] = {macky::GpuVertexFormat::Float3, 0, 0, 0, 0};
    g.elements[1] = {macky::GpuVertexFormat::Float2, 0, 12, 5, 0};
    g.element_count = 2;
    g.streams[0] = {0, quad, sizeof(quad), 0, sizeof(Vtx)};
    g.count = 4;
    GpuViewport(g, W, H);
    k.Bind(g);
    const bool ok = gpu.Draw(g);
    assert(ok);
    const std::vector<uint32_t> px = ReadColor(gpu, rt, W, H);

    macky::softraster::DrawCall c;
    c.prim_type = 5;
    c.prim_count = 2;
    c.fvf = 0x102;
    c.streams[0] = {reinterpret_cast<const uint8_t*>(quad), sizeof(quad), 0, sizeof(Vtx)};
    c.vs_tokens = vs;
    c.ps_tokens = ps;
    k.Bind(c);
    SoftStates(c, {{22, 1u}, {168, 0xFu}}, W, H);
    macky::softraster::Target t = SoftTarget(W, H, 0xFF000000u, false);
    macky::softraster::Draw(c, t);
    // r0 = (0.7, 0.4, 0.25, 1) after 3 reps; b0 scales rg by uv: bottom-right keeps ~(0.7, 0.4).
    assert(ChannelDiff(px[31 * W + 31], 0xFFAD6140u) <= 3); // uv = 31/32
    ExpectMatch("vs_3_0 + ps_3_0 (rep / if)", px, t.color, W);
    gpu.DestroyRenderTarget(rt);
}

// What the GPU path cannot express is rejected once (same handle 0, the backend logs once).
void TestGpuUnsupportedShader(MetalBackend& gpu) {
    using namespace bc;
    const std::vector<uint32_t> ps = {
        0xFFFF0101u,
        66, Dst(kTex, 0),                     // tex t0
        69, Dst(kTex, 1), Src(kTex, 0),       // texreg2ar t1, t0 (not translated)
        1, Dst(kTemp, 0), Src(kTex, 1),
        kEnd};
    const macky::TranslatedShader tr = macky::D3D9ShaderTranslator().TranslateBytecode(ps.data(), ps.size(), "macky_main");
    assert(!tr.success && !tr.error.empty());
    assert(gpu.CreateShader(ps.data(), ps.size()) == 0);
    assert(gpu.CreateShader(ps.data(), ps.size()) == 0);
}

// ---- D3D9 math edge cases on the GPU (rcp / rsq / log / pow / nrm / cmp / lit) ----------
//
// The target is BGRA8, so every case is shaped to land on a known byte. Scaling Inf / FLT_MAX
// down does not work (fast math folds (x * a) * a into x * a^2, a denormal = 0), so a scalar
// result r is classified instead: R = (r >= FLT_MAX), G = (r <= -FLT_MAX), B = r * 0 + 0.5
// (0.5 only if r is finite: Inf * 0 = NaN), A = 1. R = 255 and B = 128 means r == +FLT_MAX.

// vs_3_0: o0 = v0 (clip-space position straight through).
const std::vector<uint32_t>& PassthroughVs() {
    using namespace bc;
    static const std::vector<uint32_t> vs = {
        0xFFFE0300u,
        Ins(31, 2), Usage(0), Dst(kInput, 0),
        Ins(31, 2), Usage(0), Dst(kOut, 0),
        Ins(1, 2), Dst(kOut, 0), Src(kInput, 0),
        kEnd};
    return vs;
}

// Full-target quad; every pixel must hold the same colour, which is returned.
uint32_t DrawUniform(MetalBackend& gpu, const std::vector<uint32_t>& vs, const std::vector<uint32_t>& ps, const ShaderBanks& k,
                     const char* what) {
    constexpr uint32_t W = 8, H = 8;
    const uint64_t vsh = gpu.CreateShader(vs.data(), vs.size());
    const uint64_t psh = gpu.CreateShader(ps.data(), ps.size());
    if (!vsh || !psh) std::cerr << "[gpu] " << what << ": shader rejected\n";
    assert(vsh && psh);
    struct Vtx { float x, y, z; };
    const Vtx quad[4] = {{-1, 1, 0.5f}, {1, 1, 0.5f}, {-1, -1, 0.5f}, {1, -1, 0.5f}};
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    gpu.ClearRenderTarget(rt, 1, 0xFF00FF00u, 1.0f, nullptr, 0);
    GpuDrawDesc g;
    g.target = rt;
    g.primitive = macky::GpuPrimitive::TriangleStrip;
    g.vertex_shader = vsh;
    g.pixel_shader = psh;
    g.elements[0] = {macky::GpuVertexFormat::Float3, 0, 0, 0, 0};
    g.element_count = 1;
    g.streams[0] = {0, quad, sizeof(quad), 0, sizeof(Vtx)};
    g.count = 4;
    GpuViewport(g, W, H);
    k.Bind(g);
    const bool ok = gpu.Draw(g);
    assert(ok);
    const std::vector<uint32_t> px = ReadColor(gpu, rt, W, H);
    gpu.DestroyRenderTarget(rt);
    for (uint32_t p : px) assert(p == px[0]);
    std::cout << "[gpu] " << what << ": 0x" << std::hex << px[0] << std::dec << "\n";
    return px[0];
}

void ExpectPixel(uint32_t got, uint32_t want, const char* what) {
    if (ChannelDiff(got, want) > 1) {
        std::cerr << "[gpu] " << what << ": got 0x" << std::hex << got << ", want 0x" << want << std::dec << "\n";
        assert(false);
    }
}

constexpr uint32_t kXXXX = 0x00, kYYYY = 0x55, kZZZZ = 0xAA, kWWWW = 0xFF;

// ps_3_0: r0 = <op> c0.x [, c0.y], classified into oC0 as above (c1 = FLT_MAX, -FLT_MAX, 0, 0.5).
std::vector<uint32_t> PsClassify(uint32_t op, bool two_src) {
    using namespace bc;
    std::vector<uint32_t> ps = {0xFFFF0300u, Ins(op, two_src ? 3 : 2), Dst(kTemp, 0), Src(kConst, 0, kXXXX)};
    if (two_src) ps.push_back(Src(kConst, 0, kYYYY));
    const std::vector<uint32_t> tail = {
        Ins(13, 3), Dst(kTemp, 4, 0x1), Src(kTemp, 0), Src(kConst, 1, kXXXX),                       // sge: r >= FLT_MAX
        Ins(12, 3), Dst(kTemp, 4, 0x2), Src(kConst, 1, kYYYY), Src(kTemp, 0, kXXXX),                 // slt: -FLT_MAX < r
        Ins(4, 4), Dst(kTemp, 4, 0x4), Src(kTemp, 0, kXXXX), Src(kConst, 1, kZZZZ), Src(kConst, 1, kWWWW), // r * 0 + 0.5
        Ins(1, 2), Dst(kTemp, 4, 0x8), Src(kConst, 2, kXXXX),
        Ins(1, 2), Dst(kColorOut, 0), Src(kTemp, 4),
        kEnd};
    ps.insert(ps.end(), tail.begin(), tail.end());
    return ps;
}

ShaderBanks ClassifyBanks(float x, float y = 0.0f) {
    ShaderBanks k;
    k.SetPs(0, x, y, 0.0f, 0.0f);
    k.SetPs(1, FLT_MAX, -FLT_MAX, 0.0f, 0.5f);
    k.SetPs(2, 1.0f, 0.0f, 0.0f, 0.0f);
    return k;
}

void TestGpuD3D9MathEdgeCases(MetalBackend& gpu) {
    using namespace bc;
    struct Case { const char* what; uint32_t op; bool two; float x, y; uint32_t want; };
    // G is "-FLT_MAX < r" (slt c1.y, r): 255 for every value above -FLT_MAX, 0 at -FLT_MAX.
    const Case cases[] = {
        {"rcp(+0) = +FLT_MAX", 6, false, 0.0f, 0.0f, 0xFFFFFF80u},
        {"rcp(-0) = +FLT_MAX", 6, false, -0.0f, 0.0f, 0xFFFFFF80u},
        {"rsq(+0) = +FLT_MAX", 7, false, 0.0f, 0.0f, 0xFFFFFF80u},
        {"rsq(-0) = +FLT_MAX", 7, false, -0.0f, 0.0f, 0xFFFFFF80u},
        {"log(0) = -FLT_MAX", 15, false, 0.0f, 0.0f, 0xFF000080u},
        {"logp(-0) = -FLT_MAX", 79, false, -0.0f, 0.0f, 0xFF000080u},
        {"pow(0, -1) = +FLT_MAX", 32, true, 0.0f, -1.0f, 0xFFFFFF80u},
        {"rcp(4) finite", 6, false, 4.0f, 0.0f, 0xFF00FF80u},
    };
    for (const Case& c : cases) {
        ExpectPixel(DrawUniform(gpu, PassthroughVs(), PsClassify(c.op, c.two), ClassifyBanks(c.x, c.y), c.what), c.want, c.what);
    }

    { // nrm(0,0,0,0) = 0 (no NaN), pow(0, 2) = 0, pow(0, 0) = 1
        const std::vector<uint32_t> ps = {
            0xFFFF0300u,
            Ins(36, 2), Dst(kTemp, 0), Src(kConst, 2),                                // nrm r0, c2 (zero vector)
            Ins(2, 3), Dst(kTemp, 0), Src(kTemp, 0), Src(kConst, 0, kWWWW),           // + 0.5
            Ins(32, 3), Dst(kTemp, 1), Src(kConst, 0, kXXXX), Src(kConst, 0, kYYYY),  // pow r1, 0, 2
            Ins(2, 3), Dst(kTemp, 1), Src(kTemp, 1), Src(kConst, 0, kZZZZ),           // + 0.25
            Ins(32, 3), Dst(kTemp, 2), Src(kConst, 0, kXXXX), Src(kConst, 0, kXXXX),  // pow r2, 0, 0
            Ins(5, 3), Dst(kTemp, 2), Src(kTemp, 2), Src(kConst, 0, kWWWW),           // * 0.5
            Ins(2, 3), Dst(kTemp, 3), Src(kTemp, 0, kWWWW), Src(kConst, 1, kXXXX),    // (nrm.w + 0.5) + 0.3 = 0.8 (w = 0 too)
            Ins(1, 2), Dst(kTemp, 4, 0x1), Src(kTemp, 0),
            Ins(1, 2), Dst(kTemp, 4, 0x2), Src(kTemp, 1),
            Ins(1, 2), Dst(kTemp, 4, 0x4), Src(kTemp, 2),
            Ins(1, 2), Dst(kTemp, 4, 0x8), Src(kTemp, 3),
            Ins(1, 2), Dst(kColorOut, 0), Src(kTemp, 4),
            kEnd};
        ShaderBanks k;
        k.SetPs(0, 0.0f, 2.0f, 0.25f, 0.5f);
        k.SetPs(1, 0.3f, 0.0f, 0.0f, 0.0f);
        k.SetPs(2, 0.0f, 0.0f, 0.0f, 0.0f);
        ExpectPixel(DrawUniform(gpu, PassthroughVs(), ps, k, "nrm(0) / pow(0,2) / pow(0,0)"), 0xCC804080u, "nrm / pow");
    }

    { // cmp per component: -0.0 >= 0 and 0.0 >= 0 take src1, -1.0 takes src2, 1.0 src1
        const std::vector<uint32_t> ps = {
            0xFFFF0300u,
            Ins(88, 4), Dst(kTemp, 0), Src(kConst, 0), Src(kConst, 1), Src(kConst, 2),
            Ins(1, 2), Dst(kColorOut, 0), Src(kTemp, 0),
            kEnd};
        ShaderBanks k;
        k.SetPs(0, -0.0f, 0.0f, -1.0f, 1.0f);
        k.SetPs(1, 0.2f, 0.4f, 0.6f, 0.8f);
        k.SetPs(2, 1.0f, 1.0f, 1.0f, 1.0f);
        ExpectPixel(DrawUniform(gpu, PassthroughVs(), ps, k, "cmp (-0, 0, -1, 1)"), 0xCC3366FFu, "cmp");
    }

    { // lit (vertex shader only in D3D9): (0.5, 0.5, -, 2) -> (1, 0.5, 0.25, 1); x <= 0 -> (1, 0, 0, 1);
      // y <= 0 -> no specular; |power| 1000 clamps to 127.9961 without Inf / NaN.
        const std::vector<uint32_t> vs = {
            0xFFFE0300u,
            Ins(31, 2), Usage(0), Dst(kInput, 0),
            Ins(31, 2), Usage(0), Dst(kOut, 0),
            Ins(31, 2), Usage(10), Dst(kOut, 1),                                      // dcl_color o1
            Ins(1, 2), Dst(kOut, 0), Src(kInput, 0),
            Ins(16, 2), Dst(kTemp, 0), Src(kConst, 0),                                // lit r0, c0
            Ins(16, 2), Dst(kTemp, 1), Src(kConst, 1),                                // lit r1, c1 (x < 0)
            Ins(16, 2), Dst(kTemp, 2), Src(kConst, 2),                                // lit r2, c2 (y < 0)
            Ins(16, 2), Dst(kTemp, 3), Src(kConst, 3),                                // lit r3, c3 (power -1000)
            Ins(1, 2), Dst(kTemp, 4, 0x1), Src(kTemp, 0, kYYYY),                      // 0.5
            Ins(1, 2), Dst(kTemp, 4, 0x2), Src(kTemp, 0, kZZZZ),                      // 0.25
            Ins(2, 3), Dst(kTemp, 5), Src(kTemp, 1, kYYYY), Src(kTemp, 1, kZZZZ),     // 0 + 0
            Ins(2, 3), Dst(kTemp, 5), Src(kTemp, 5), Src(kTemp, 2, kZZZZ),            // + 0
            Ins(4, 4), Dst(kTemp, 5), Src(kTemp, 3, kZZZZ), Src(kConst, 4, kXXXX), Src(kTemp, 5), // + 0.9^-128 * 0
            Ins(2, 3), Dst(kTemp, 4, 0x4), Src(kTemp, 5), Src(kConst, 4, kYYYY),      // + 0.2
            Ins(5, 3), Dst(kTemp, 4, 0x8), Src(kTemp, 0, kXXXX), Src(kTemp, 2, kWWWW),// 1 * 1
            Ins(1, 2), Dst(kOut, 1), Src(kTemp, 4),
            kEnd};
        const std::vector<uint32_t> ps = {
            0xFFFF0300u,
            Ins(31, 2), Usage(10), Dst(kInput, 0),                                    // dcl_color v0
            Ins(1, 2), Dst(kColorOut, 0), Src(kInput, 0),
            kEnd};
        ShaderBanks k;
        k.SetVs(0, 0.5f, 0.5f, 0.0f, 2.0f);
        k.SetVs(1, -1.0f, 0.5f, 0.0f, 2.0f);
        k.SetVs(2, 0.5f, -0.5f, 0.0f, 2.0f);
        k.SetVs(3, 0.5f, 0.9f, 0.0f, -1000.0f);
        k.SetVs(4, 0.0f, 0.2f, 0.0f, 0.0f);
        ExpectPixel(DrawUniform(gpu, vs, ps, k, "lit"), 0xFF804033u, "lit");
    }

    { // The MSL calls the D3D9 helpers, not the raw Metal ops.
        const std::vector<uint32_t> rcp = PsClassify(6, false), rsq = PsClassify(7, false);
        const macky::TranslatedShader tr = macky::D3D9ShaderTranslator().TranslateBytecode(rcp.data(), rcp.size(), "macky_main");
        const macky::TranslatedShader tq = macky::D3D9ShaderTranslator().TranslateBytecode(rsq.data(), rsq.size(), "macky_main");
        assert(tr.success && tq.success);
        assert(tr.msl_source.find("macky_rcp(_s0.x)") != std::string::npos && tr.msl_source.find("1.0f / _s0.x") == std::string::npos);
        assert(tq.msl_source.find("macky_rsq(_s0.x)") != std::string::npos);
        const macky::TranslatedShader as = macky::D3D9ShaderTranslator().TranslateAsm("vs_1_1\ndcl_position v0\nrcp r0, v0.x\nrsq r1, v0.y\nnrm r2.xyz, v0\nmov oPos, r0\n", "asm_math");
        assert(as.success);
        assert(as.msl_source.find("macky_rcp(") != std::string::npos && as.msl_source.find("macky_nrm3(") != std::string::npos);
    }
}

// ---- On-disk shader cache: miss -> files -> hit (new backend) -> damaged files -> disabled --

std::string CacheMslPath(const fs::path& root, const std::vector<uint32_t>& tokens) {
    char name[32];
    std::snprintf(name, sizeof(name), "%016llx.msl",
                  static_cast<unsigned long long>(macky::D3D9ShaderTranslator::HashBytecode(tokens.data(), tokens.size())));
    return (root / "bytecode_msl" / name).string();
}

// One draw whose pipeline key differs by write mask / blend: variant 0..74 are all distinct keys.
void DrawKeyVariant(MetalBackend& gpu, const std::vector<uint32_t>& ps, uint32_t variant) {
    constexpr uint32_t W = 8, H = 8;
    const uint64_t vsh = gpu.CreateShader(PassthroughVs().data(), PassthroughVs().size());
    const uint64_t psh = gpu.CreateShader(ps.data(), ps.size());
    assert(vsh && psh);
    struct Vtx { float x, y, z; };
    const Vtx quad[4] = {{-1, 1, 0.5f}, {1, 1, 0.5f}, {-1, -1, 0.5f}, {1, -1, 0.5f}};
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    GpuDrawDesc g;
    g.target = rt;
    g.primitive = macky::GpuPrimitive::TriangleStrip;
    g.vertex_shader = vsh;
    g.pixel_shader = psh;
    g.elements[0] = {macky::GpuVertexFormat::Float3, 0, 0, 0, 0};
    g.element_count = 1;
    g.streams[0] = {0, quad, sizeof(quad), 0, sizeof(Vtx)};
    g.count = 4;
    g.write_mask = 1u + variant % 15u;
    static const uint32_t blends[5][2] = {{2, 1}, {5, 6}, {3, 4}, {9, 10}, {7, 8}};
    if (variant / 15u) {
        g.blend = true;
        g.src_blend = blends[variant / 15u - 1][0];
        g.dst_blend = blends[variant / 15u - 1][1];
    }
    GpuViewport(g, W, H);
    ShaderBanks k = ClassifyBanks(0.0f);
    k.Bind(g);
    assert(gpu.Draw(g));
    gpu.DestroyRenderTarget(rt);
}

// Prepare step with many pipelines: 70 sessions (more than the old 64-segment cap) lose nothing,
// one prepare packs their 70 one-pipeline files into files of 8, the next start compiles nothing
// cold, and the list alone is enough to regenerate every archive file.
void TestPsoPrepare(const std::string& metallib) {
    const char* prev_env = std::getenv("MACKY_NO_SHADER_CACHE");
    const std::string saved = prev_env ? prev_env : "";
    unsetenv("MACKY_NO_SHADER_CACHE");
    unsetenv("MACKY_PSO_PREPARE");
    const fs::path root = fs::temp_directory_path() / ("macky_pso_prepare_test_" + std::to_string(getpid()));
    fs::remove_all(root);
    const std::vector<uint32_t> ps = PsClassify(6, false);
    constexpr uint32_t kN = 70;
    auto archives = [&]() {
        size_t n = 0;
        if (fs::exists(root / "pso_archive"))
            for (const auto& e : fs::directory_iterator(root / "pso_archive"))
                if (e.path().extension() == ".binarchive") ++n;
        return n;
    };
    auto list_lines = [&]() {
        size_t n = 0;
        std::ifstream f(root / "pso_user.tsv");
        for (std::string l; std::getline(f, l);) if (!l.empty() && l[0] != '#') ++n;
        return n;
    };
    setenv("MACKY_PSO_PREPARE", "0", 1); // sessions that only record: no compaction between them
    for (uint32_t i = 0; i < kN; ++i) {
        MetalBackend gpu;
        assert(gpu.InitializeHeadless(metallib));
        gpu.SetShaderCacheDir(root.string());
        DrawKeyVariant(gpu, ps, i);
        assert(gpu.ShaderCacheStats().list_added == 1 && gpu.ShaderCacheStats().pipeline_misses == 1);
        gpu.Shutdown();
    }
    unsetenv("MACKY_PSO_PREPARE");
    assert(archives() == kN && list_lines() == kN); // nothing expelled past 64
    const uint32_t packed = (kN + 7) / 8;           // files of 8, the last one partial
    for (int run = 0; run < 3; ++run) {
        if (run == 2) { // archives are a cache: lose them all, the list rebuilds them (cold, once)
            fs::remove_all(root / "pso_archive");
        }
        MetalBackend gpu;
        assert(gpu.InitializeHeadless(metallib));
        gpu.SetShaderCacheDir(root.string());
        macky::GpuShaderCacheStats st = gpu.ShaderCacheStats();
        std::cout << "[gpu] pso prepare run " << run << ": " << st.prepare_lines << " lines, hits " << st.prepare_archive_hits
                  << ", cold " << st.prepare_cold_compiles << ", files written " << st.prepare_files_written << ", compacted "
                  << st.prepare_files_compacted << ", " << st.prepare_seconds << " s on " << st.prepare_workers << " workers\n";
        assert(st.prepare_lines == kN && st.prepare_skipped == 0);
        if (run == 0) assert(st.prepare_archive_hits == kN && st.prepare_cold_compiles == 0 && st.prepare_files_written == packed && st.prepare_files_compacted == kN);
        if (run == 1) assert(st.prepare_archive_hits == kN && st.prepare_cold_compiles == 0 && st.prepare_files_written == 0);
        if (run == 2) assert(st.prepare_cold_compiles == kN && st.prepare_files_written == packed);
        assert(archives() == packed);
        for (uint32_t i = 0; i < kN; ++i) DrawKeyVariant(gpu, ps, i);
        st = gpu.ShaderCacheStats();
        assert(st.pso_misses == 0 && st.pipeline_misses == 0 && st.list_added == 0);
        gpu.Shutdown();
        assert(archives() == packed && list_lines() == kN);
    }
    if (prev_env) setenv("MACKY_NO_SHADER_CACHE", saved.c_str(), 1);
    fs::remove_all(root);
    std::cout << "[gpu] pso prepare: " << kN << " sessions, files of 8, 0 cold compiles on the second start passed\n";
}

// Crash memory, cached refusals, MACKY_PSO_ASYNC and archive pruning (macky/shader_prep.hpp in
// metal_backend.mm): a refused translation is not retried by the next start; a marker left by a
// "crashed" compile makes the next start refuse that pipeline (the draw falls back) instead of
// crashing again; an async compile puts draws off until it is ready and still lands in an
// archive; a file no listed pipeline reaches is pruned once old; the archive stamp carries the
// translator identity.
void TestPsoGuard(const std::string& metallib) {
    const char* prev_env = std::getenv("MACKY_NO_SHADER_CACHE");
    const std::string saved = prev_env ? prev_env : "";
    unsetenv("MACKY_NO_SHADER_CACHE");
    unsetenv("MACKY_PSO_PREPARE");
    unsetenv("MACKY_PSO_ASYNC");
    const fs::path root = fs::temp_directory_path() / ("macky_pso_guard_test_" + std::to_string(getpid()));
    fs::remove_all(root);
    const std::vector<uint32_t> ps = PsClassify(6, false);
    auto archives = [&]() {
        std::vector<fs::path> v;
        if (fs::exists(root / "pso_archive"))
            for (const auto& e : fs::directory_iterator(root / "pso_archive"))
                if (e.path().extension() == ".binarchive") v.push_back(e.path());
        std::sort(v.begin(), v.end());
        return v;
    };
    // One draw of the passthrough vs + `p` on an 8x8 target: Draw()'s answer, and the pixel.
    auto draw = [&](MetalBackend& gpu, const std::vector<uint32_t>& p, uint32_t* pixel) {
        const uint64_t vsh = gpu.CreateShader(PassthroughVs().data(), PassthroughVs().size());
        const uint64_t psh = gpu.CreateShader(p.data(), p.size());
        assert(vsh && psh);
        struct Vtx { float x, y, z; };
        const Vtx quad[4] = {{-1, 1, 0.5f}, {1, 1, 0.5f}, {-1, -1, 0.5f}, {1, -1, 0.5f}};
        const uint64_t rt = gpu.CreateRenderTarget(8, 8);
        gpu.ClearRenderTarget(rt, 1, 0xFF00FF00u, 1.0f, nullptr, 0);
        GpuDrawDesc g;
        g.target = rt;
        g.primitive = macky::GpuPrimitive::TriangleStrip;
        g.vertex_shader = vsh;
        g.pixel_shader = psh;
        g.elements[0] = {macky::GpuVertexFormat::Float3, 0, 0, 0, 0};
        g.element_count = 1;
        g.streams[0] = {0, quad, sizeof(quad), 0, sizeof(Vtx)};
        g.count = 4;
        GpuViewport(g, 8, 8);
        const ShaderBanks banks = ClassifyBanks(0.0f); // Bind keeps pointers into it
        banks.Bind(g);
        const bool ok = gpu.Draw(g);
        if (pixel) *pixel = ReadColor(gpu, rt, 8, 8)[0];
        gpu.DestroyRenderTarget(rt);
        return ok;
    };

    { // 1. Cold: one pipeline, one archive file whose stamp names this translator.
        MetalBackend gpu;
        assert(gpu.InitializeHeadless(metallib));
        gpu.SetShaderCacheDir(root.string());
        uint32_t px = 0;
        assert(draw(gpu, ps, &px));
        ExpectPixel(px, 0xFFFFFF80u, "guard cold");
        gpu.Shutdown();
        assert(archives().size() == 1);
        std::ifstream idx(archives()[0].string() + ".keys");
        std::string stamp;
        std::getline(idx, stamp);
        assert(stamp.find("| tr " + macky::prep::D3D9TranslatorIdentity()) != std::string::npos);
    }
    { // 2. A refused translation: the reason is cached, the next start does not translate again.
        using namespace bc;
        const std::vector<uint32_t> bad = {0xFFFF0101u, 66, Dst(kTex, 0), 69, Dst(kTex, 1), Src(kTex, 0), 1, Dst(kTemp, 0), Src(kTex, 1), kEnd};
        for (int run = 0; run < 2; ++run) {
            MetalBackend gpu;
            assert(gpu.InitializeHeadless(metallib));
            gpu.SetShaderCacheDir(root.string());
            assert(gpu.CreateShader(bad.data(), bad.size()) == 0);
            assert(gpu.ShaderCacheStats().msl_negative_hits == (run == 0 ? 0u : 1u));
        }
        assert(fs::exists(root / "negative_msl.tsv"));
    }
    { // 3. A marker left by a compile that took the process down: the next start turns it into a
      //    "crash" verdict for this macOS build; prepare and draw refuse that pipeline.
        std::ifstream idx(archives()[0].string() + ".keys");
        std::string stamp, id;
        std::getline(idx, stamp);
        std::getline(idx, id);
        assert(id.size() == 16);
        fs::create_directories(root / "pso_guard" / "inflight");
        std::ofstream(root / "pso_guard" / "inflight" / "dead-1-0.inflight") << id << '\t' << macky::prep::OsBuild() << "\tvs ps\n";
        MetalBackend gpu;
        assert(gpu.InitializeHeadless(metallib));
        gpu.SetShaderCacheDir(root.string());
        macky::GpuShaderCacheStats st = gpu.ShaderCacheStats();
        assert(st.crash_recovered == 1 && st.prepare_negative == 1 && st.prepare_archive_hits == 0);
        assert(!draw(gpu, ps, nullptr)); // the reference rasterizer's turn
        st = gpu.ShaderCacheStats();
        assert(st.pso_negative_skips == 1);
        assert(fs::is_empty(root / "pso_guard" / "inflight"));
        gpu.Shutdown();
        fs::remove_all(root / "pso_guard"); // a fixed Metal (here: the test) forgets the verdict
    }
    { // 4. MACKY_PSO_ASYNC=1 without waiting: a draw whose pipeline is still compiling is put off
      //    (true, nothing drawn) and a later draw finds it ready; it joins an archive on Shutdown.
        setenv("MACKY_PSO_ASYNC", "1", 1);
        setenv("MACKY_PSO_ASYNC_WAIT_MS", "0", 1);
        const std::vector<uint32_t> ps2 = PsClassify(7, false);
        MetalBackend gpu;
        assert(gpu.InitializeHeadless(metallib));
        gpu.SetShaderCacheDir(root.string());
        uint32_t px = 0;
        int tries = 0;
        for (;; ++tries) {
            assert(draw(gpu, ps2, &px));
            if (gpu.ShaderCacheStats().pipeline_misses == 1) break; // drawn this time
            assert(tries < 2000);
            usleep(5000);
        }
        const macky::GpuShaderCacheStats st = gpu.ShaderCacheStats();
        std::cout << "[gpu] pso async: " << st.pso_put_off << " draws put off before the pipeline was ready\n";
        assert(st.pso_async_compiles == 1 && st.pso_put_off == static_cast<uint32_t>(tries) && st.pso_timeouts == 0);
        assert(px != 0xFF00FF00u); // drawn: the clear colour is gone
        gpu.Shutdown();
        assert(gpu.ShaderCacheStats().archive_saves == 1 && archives().size() == 2);
        unsetenv("MACKY_PSO_ASYNC");
        unsetenv("MACKY_PSO_ASYNC_WAIT_MS");
    }
    { // 5. Pruning: the second file's pipeline leaves the list and the file is a month old: gone.
        const fs::path list = root / "pso_user.tsv";
        std::vector<std::string> lines;
        {
            std::ifstream f(list);
            for (std::string l; std::getline(f, l);) lines.push_back(l);
        }
        assert(!lines.empty() && lines.back()[0] != '#');
        lines.pop_back(); // the async pipeline (appended last)
        {
            std::ofstream f(list, std::ios::trunc);
            for (const std::string& l : lines) f << l << '\n';
        }
        const fs::path old = archives()[1];
        fs::last_write_time(old, fs::file_time_type::clock::now() - std::chrono::hours(24 * 30));
        MetalBackend gpu;
        assert(gpu.InitializeHeadless(metallib));
        gpu.SetShaderCacheDir(root.string());
        const macky::GpuShaderCacheStats st = gpu.ShaderCacheStats();
        assert(st.prepare_files_pruned == 1 && st.prepare_archive_hits == 1);
        assert(!fs::exists(old) && !fs::exists(old.string() + ".keys") && archives().size() == 1);
    }
    if (prev_env) setenv("MACKY_NO_SHADER_CACHE", saved.c_str(), 1);
    fs::remove_all(root);
    std::cout << "[gpu] pso guard: cached refusal, crash memory, async put-off, pruning passed\n";
}

void TestGpuShaderCache(const std::string& metallib) {
    const char* prev_env = std::getenv("MACKY_NO_SHADER_CACHE");
    const std::string saved = prev_env ? prev_env : "";
    unsetenv("MACKY_NO_SHADER_CACHE");
    const fs::path root = fs::temp_directory_path() / ("macky_shader_cache_test_" + std::to_string(getpid()));
    fs::remove_all(root);
    const std::string vs_file = CacheMslPath(root, PassthroughVs());
    const std::vector<uint32_t> ps = PsClassify(6, false);
    const std::string ps_file = CacheMslPath(root, ps);
    auto segments = [&]() { // every archive file in pso_archive/ (each has a .keys index)
        std::vector<fs::path> v;
        if (fs::exists(root / "pso_archive"))
            for (const auto& e : fs::directory_iterator(root / "pso_archive"))
                if (e.path().extension() == ".binarchive") { assert(fs::exists(e.path().string() + ".keys")); v.push_back(e.path()); }
        std::sort(v.begin(), v.end());
        return v;
    };

    const fs::path list_file = root / "pso_user.tsv";
    auto list_lines = [&]() { // pipeline keys in pso_user.tsv (comments skipped)
        size_t n = 0;
        std::ifstream f(list_file);
        for (std::string l; std::getline(f, l);) if (!l.empty() && l[0] != '#') ++n;
        return n;
    };

    { // Cold: both shaders translated and written, pipeline built; its key joins the list and the
      // pipeline goes to a session segment on Shutdown.
        MetalBackend gpu;
        assert(gpu.InitializeHeadless(metallib));
        gpu.SetShaderCacheDir(root.string());
        assert(gpu.ShaderCacheDir() == root.string());
        ExpectPixel(DrawUniform(gpu, PassthroughVs(), ps, ClassifyBanks(0.0f), "cache cold"), 0xFFFFFF80u, "cache cold");
        const macky::GpuShaderCacheStats st = gpu.ShaderCacheStats();
        assert(st.msl_hits == 0 && st.msl_misses == 2 && st.msl_writes == 2);
        assert(st.pipeline_misses == 1 && st.pipeline_hits == 0 && st.list_added == 1);
        assert(fs::exists(vs_file) && fs::exists(ps_file));
        gpu.Shutdown();
        assert(gpu.ShaderCacheStats().archive_saves == 1);
        assert(segments().size() == 1 && fs::file_size(segments()[0]) > 0);
        assert(list_lines() == 1);
        for (const auto& e : fs::directory_iterator(root / "bytecode_msl")) assert(e.path().extension() == ".msl"); // no .tmp left
    }
    { // Second start: the prepare step builds the listed pipeline from the one archive file that
      // holds it (a hit), compiles nothing cold, writes nothing; the draw finds it built.
        const auto before = fs::last_write_time(segments()[0]);
        MetalBackend gpu;
        assert(gpu.InitializeHeadless(metallib));
        gpu.SetShaderCacheDir(root.string());
        macky::GpuShaderCacheStats st = gpu.ShaderCacheStats();
        assert(st.prepare_lines == 1 && st.prepare_archive_hits == 1 && st.prepare_cold_compiles == 0 && st.prepare_skipped == 0);
        assert(st.prepare_files_written == 0 && segments().size() == 1 && fs::last_write_time(segments()[0]) == before);
        ExpectPixel(DrawUniform(gpu, PassthroughVs(), ps, ClassifyBanks(0.0f), "cache warm"), 0xFFFFFF80u, "cache warm");
        st = gpu.ShaderCacheStats();
        std::cout << "[gpu] shader cache warm: prepare " << st.prepare_seconds << " s, pso misses " << st.pso_misses << "\n";
        assert(st.msl_misses == 0 && st.msl_writes == 0 && st.msl_mem_hits == 2);
        assert(st.pso_misses == 0 && st.pipeline_hits == 0 && st.pipeline_misses == 0 && st.list_added == 0);
        const uint32_t saves = st.archive_saves;
        gpu.Shutdown();
        assert(gpu.ShaderCacheStats().archive_saves == saves); // nothing new: no session file
        assert(segments().size() == 1 && list_lines() == 1);
    }
    { // The translator changed (MSL cache gone): the saved bytecode is translated again, the
      // archive still hits (same MSL bytes), nothing cold.
        fs::remove_all(root / "bytecode_msl");
        assert(fs::exists(root / "bytecode"));
        MetalBackend gpu;
        assert(gpu.InitializeHeadless(metallib));
        gpu.SetShaderCacheDir(root.string());
        const macky::GpuShaderCacheStats st = gpu.ShaderCacheStats();
        assert(st.prepare_retranslated == 2 && st.prepare_archive_hits == 1 && st.prepare_cold_compiles == 0);
        assert(fs::exists(vs_file) && fs::exists(ps_file));
        ExpectPixel(DrawUniform(gpu, PassthroughVs(), ps, ClassifyBanks(0.0f), "cache retranslated"), 0xFFFFFF80u, "cache retranslated");
        assert(gpu.ShaderCacheStats().pso_misses == 0);
    }
    { // A bytecode the cache never saw is skipped without error.
        fs::remove_all(root / "bytecode_msl");
        fs::remove_all(root / "bytecode");
        MetalBackend gpu;
        assert(gpu.InitializeHeadless(metallib));
        gpu.SetShaderCacheDir(root.string());
        const macky::GpuShaderCacheStats st = gpu.ShaderCacheStats();
        assert(st.prepare_lines == 1 && st.prepare_skipped == 1 && st.prepare_archive_hits == 0 && st.prepare_cold_compiles == 0);
        // Drawing it later works: the archive file is still there and now holds a hit.
        ExpectPixel(DrawUniform(gpu, PassthroughVs(), ps, ClassifyBanks(0.0f), "cache skipped then drawn"), 0xFFFFFF80u, "cache skipped then drawn");
        assert(gpu.ShaderCacheStats().pipeline_hits == 1 && gpu.ShaderCacheStats().pipeline_misses == 0);
        assert(list_lines() == 1);
    }
    { // Incremental: a pipeline met while playing lands in its own archive file and in the list.
        const std::vector<uint32_t> ps2 = PsClassify(7, false);
        {
            MetalBackend gpu;
            assert(gpu.InitializeHeadless(metallib));
            gpu.SetShaderCacheDir(root.string());
            ExpectPixel(DrawUniform(gpu, PassthroughVs(), ps, ClassifyBanks(0.0f), "cache inc A"), 0xFFFFFF80u, "cache inc A");
            DrawUniform(gpu, PassthroughVs(), ps2, ClassifyBanks(0.0f), "cache inc B");
            assert(gpu.ShaderCacheStats().pso_misses == 1 && gpu.ShaderCacheStats().pipeline_misses == 1 && gpu.ShaderCacheStats().list_added == 1);
            gpu.Shutdown();
            assert(segments().size() == 2 && list_lines() == 2);
        }
        MetalBackend gpu;
        assert(gpu.InitializeHeadless(metallib));
        gpu.SetShaderCacheDir(root.string());
        assert(gpu.ShaderCacheStats().prepare_lines == 2 && gpu.ShaderCacheStats().prepare_cold_compiles == 0);
        assert(gpu.ShaderCacheStats().prepare_archive_hits == 2 && segments().size() == 2);
        DrawUniform(gpu, PassthroughVs(), ps, ClassifyBanks(0.0f), "cache inc A2");
        DrawUniform(gpu, PassthroughVs(), ps2, ClassifyBanks(0.0f), "cache inc B2");
        assert(gpu.ShaderCacheStats().pso_misses == 0 && gpu.ShaderCacheStats().pipeline_misses == 0);
        gpu.Shutdown();
        assert(segments().size() == 2 && list_lines() == 2);
    }
    { // Damaged: a truncated file is a miss (rewritten); an MSL that no longer compiles (same
      // length, so it passes the header check) is dropped and translated again.
        std::string data;
        {
            std::ifstream f(ps_file, std::ios::binary);
            data.assign(std::istreambuf_iterator<char>(f), {});
        }
        const size_t at = data.find("return out;");
        assert(at != std::string::npos);
        std::string broken = data;
        broken.replace(at, 11, "retxrn out;");
        { std::ofstream(ps_file, std::ios::binary | std::ios::trunc) << broken; }
        { std::ofstream(vs_file, std::ios::binary | std::ios::trunc) << "MACKYMSL 1 2\nhash"; }
        // An archive that is not a Mach-O never reaches Metal (it would crash inside it): removed
        // with its index, and its pipeline compiles cold and joins a new file.
        const std::vector<fs::path> files = segments();
        { std::ofstream(files[0], std::ios::binary | std::ios::trunc) << "not an archive at all, just text"; }
        MetalBackend gpu;
        assert(gpu.InitializeHeadless(metallib));
        gpu.SetShaderCacheDir(root.string());
        ExpectPixel(DrawUniform(gpu, PassthroughVs(), ps, ClassifyBanks(0.0f), "cache damaged"), 0xFFFFFF80u, "cache damaged");
        const macky::GpuShaderCacheStats st = gpu.ShaderCacheStats();
        assert(st.msl_writes == 1 && fs::file_size(vs_file) > 100); // the prepare step re-translated the damaged vs from its saved bytecode
        assert(!fs::exists(files[0]) && !fs::exists(files[0].string() + ".keys"));
        std::ifstream f(ps_file, std::ios::binary);
        const std::string fixed((std::istreambuf_iterator<char>(f)), {});
        assert(fixed == data);
    }
    { // MACKY_NO_SHADER_CACHE=1 wins over SetShaderCacheDir: nothing read or written.
        setenv("MACKY_NO_SHADER_CACHE", "1", 1);
        const fs::path off = root / "off";
        MetalBackend gpu;
        assert(gpu.InitializeHeadless(metallib));
        gpu.SetShaderCacheDir(off.string());
        assert(gpu.ShaderCacheDir().empty());
        ExpectPixel(DrawUniform(gpu, PassthroughVs(), ps, ClassifyBanks(0.0f), "cache off"), 0xFFFFFF80u, "cache off");
        const macky::GpuShaderCacheStats st = gpu.ShaderCacheStats();
        assert(st.msl_hits + st.msl_misses + st.msl_writes + st.pipeline_hits + st.pipeline_misses == 0);
        gpu.Shutdown();
        assert(!fs::exists(off));
    }
    if (prev_env) setenv("MACKY_NO_SHADER_CACHE", saved.c_str(), 1);
    else unsetenv("MACKY_NO_SHADER_CACHE");
    fs::remove_all(root);
    std::cout << "[gpu] shader cache: miss / hit / damaged / disabled passed\n";
}

// Lote 11-A on the GPU: predication + subroutines give the expected colour, and a vs_3_0 /
// ps_3_0 pair linked through generic varyings (normal0, normal1, tangent0, point_size) draws.
void TestGpuPredicationAndCalls(MetalBackend& gpu) {
    ShaderBanks k;
    k.SetPs(0, 0.1f, 0.2f, 0.3f, 1.0f);
    k.SetPs(1, 0.1f, 0.1f, 0.1f, 0.0f);
    k.SetPs(2, 2.0f, 2.0f, 2.0f, 1.0f);
    k.SetPs(3, 1.0f, 0.0f, 1.0f, 0.0f);
    k.SetPs(4, 0.5f, 0.5f, 0.5f, 0.5f);
    k.SetPs(5, 0.0f, 0.0f, 0.0f, 0.0f);
    k.SetPs(6, 0.5f, 0.1f, 0.5f, 0.0f);
    k.SetPs(7, 0.25f, 0.0f, 0.0f, 0.0f);
    k.SetPs(8, 0.1f, 0.4f, 0.0f, 0.0f);
    k.ps_b[0] = 1;
    k.ps_i[0][0] = 4;
    // r0 = c0 + c1 (l0) = (.2,.3,.4,1); * c2 (l1, b0) = (.4,.6,.8,1); p0 = c3 > c4 = (T,F,T,F);
    // (p0) r0 = c5 -> (0,.6,0,1); (!p0) += c6 -> (0,.7,0,1); if p0.x: x += .25; if !p0.y: z += .25;
    // rep: x += .1 until x >= .4 (breakp) -> (.45, .7, .25, 1).
    const uint32_t got = DrawUniform(gpu, PassthroughVs(), l11::PredicateAndCallPs(), k, "predication + call / callnz");
    ExpectPixel(got, 0xFF73B340u, "predication + call / callnz");
}

void TestGpuGenericVaryings(MetalBackend& gpu) {
    ShaderBanks k;
    k.SetVs(0, 0.25f, 0.5f, 0.75f, 1.0f); // normal0
    k.SetVs(1, 0.0f, 0.0f, 0.0f, 0.0f);   // tangent0, normal1, ...
    k.SetVs(2, 4.0f, 0.0f, 0.0f, 0.0f);   // psize
    const uint32_t got = DrawUniform(gpu, GenericVaryingVs(), GenericVaryingPs(), k, "vs_3_0 -> ps_3_0 generic varyings");
    ExpectPixel(got, 0xFF4080BFu, "vs_3_0 -> ps_3_0 generic varyings");
}

// ---- Lote D1: Sims 2 embedded shaders (SH-09), points with shaders (SH-05), UDEC3 / DEC3N (SH-08),
// relative destination (SH-02) -----------------------------------------------------------------

// SH-09. Sims2EP9.exe carries two shaders of its own, as D3DX assembly text: the code at VA 0x681844
// (vs_1_1) and 0xb31911 (ps_1_1 with tex t0..t3) starts with `push <address of the text>`. The text
// is read from the executable at run time (MACKY_SIMS2_EXE, else the exe= of the game's launch.cfg when
// it is the build those addresses belong to) and never copied into the repository; no exe, no test.
void TestSims2EmbeddedShaders() {
    std::string path;
    if (const char* e = std::getenv("MACKY_SIMS2_EXE")) path = e;
    else {
        const std::string home = macky::game::HomeDir();
        path = macky::game::ReadLaunchConfig(macky::game::StateDir(home, "TheSims2") + "/launch.cfg", home).exe;
        if (macky::prepare::Sha256FileHex(path) != "94ca5098cc5d715d883304e6850d4ab043c47cc4c142dbfa85f82edb37d44cb0") path.clear();
    }
    macky::PeImage pe;
    if (path.empty() || !fs::exists(path) || !pe.LoadFromFile(path)) {
        std::cout << "[sims2] Sims2EP9.exe not found (MACKY_SIMS2_EXE): embedded shader test skipped\n";
        return;
    }
    struct Embedded { uint32_t va; const char* prefix; macky::ShaderStage stage; const char* name; };
    const Embedded shaders[] = {{0x681844u, "vs_1_1", macky::ShaderStage::Vertex, "sims2_embedded_vs11"},
                                {0xb31911u, "ps_1_1", macky::ShaderStage::Pixel, "sims2_embedded_ps11"}};
    for (const Embedded& s : shaders) {
        const uint8_t* code = pe.DataAtVa(s.va, 5);
        assert(code && code[0] == 0x68); // push imm32
        uint32_t text_va = 0;
        std::memcpy(&text_va, code + 1, 4);
        const std::string text = pe.ReadCStringAtVa(text_va, 4096);
        assert(text.compare(0, 6, s.prefix) == 0);
        const macky::TranslatedShader tr = macky::D3D9ShaderTranslator().TranslateAsm(text, "macky_main");
        if (!tr.success) std::cerr << "[sims2] " << s.name << ": " << tr.error << "\n";
        assert(tr.success && tr.stage == s.stage && tr.profile == s.prefix);
        CompileMslWithMetalToolchain(tr.msl_source, s.name);
        std::cout << "[sims2] " << s.name << " (code VA 0x" << std::hex << s.va << ", text at 0x" << text_va << std::dec << ", " << text.size()
                  << " chars): translated, Metal compiled it\n";
    }
}

// Hand-assembled equivalents of the two Sims 2 shaders (same instructions, written token by token;
// they go through TranslateBytecode, the path D3DX-assembled game bytecode takes).
void TestSyntheticSims2Shaders() {
    using namespace bc;
    const std::vector<uint32_t> vs11 = {
        0xFFFE0101u,
        31, Usage(0), Dst(kInput, 0),                                   // dcl_position v0
        31, Usage(10), Dst(kInput, 1),                                  // dcl_color v1
        31, Usage(5), Dst(kInput, 2),                                   // dcl_texcoord v2
        5, Dst(kTemp, 0), Src(kInput, 0), Src(kConst, 0),               // mul r0, v0, c0
        2, Dst(kTemp, 0), Src(kTemp, 0), Src(kConst, 1),                // add r0, r0, c1
        1, Dst(kRastOut, 0), Src(kTemp, 0),                             // mov oPos, r0
        1, Dst(kAttrOut, 0), Src(kInput, 1),                            // mov oD0, v1
        1, Dst(kOut, 0, 0x3), Src(kInput, 2),                           // mov oT0.xy, v2
        kEnd};
    const macky::TranslatedShader v = macky::D3D9ShaderTranslator().TranslateBytecode(vs11.data(), vs11.size(), "macky_main");
    if (!v.success) std::cerr << v.error << "\n";
    assert(v.success && v.inputs.size() == 3);
    CompileMslWithMetalToolchain(v.msl_source, "synthetic_sims2_vs11");

    const std::vector<uint32_t> ps11 = {
        0xFFFF0101u,
        81, Dst(kConst, 2), F(1), F(0), F(0), F(1),                     // def c2, 1, 0, 0, 1
        81, Dst(kConst, 3), F(0), F(1), F(0), F(0),                     // def c3, 0, 1, 0, 0
        81, Dst(kConst, 4), F(0), F(0), F(1), F(0),                     // def c4, 0, 0, 1, 0
        66, Dst(kTex, 0),                                               // tex t0
        66, Dst(kTex, 1),                                               // tex t1
        66, Dst(kTex, 2),                                               // tex t2
        66, Dst(kTex, 3),                                               // tex t3
        8, Dst(kTemp, 0), Src(kTex, 0), Src(kConst, 0),                 // dp3 r0, t0, c0
        8, Dst(kTemp, 0, 0x7), Src(kTex, 1), Src(kConst, 0),            // dp3 r0.rgb, t1, c0
        4, Dst(kTemp, 0), Src(kTemp, 0), Src(kConst, 2), Src(kConst, 1), // mad r0, r0, c2, c1
        8, Dst(kTemp, 1), Src(kTex, 2), Src(kConst, 0),                 // dp3 r1, t2, c0
        4, Dst(kTemp, 0, 0x7), Src(kTemp, 1, 0xFF), Src(kConst, 3), Src(kTemp, 0), // mad r0.rgb, r1.a, c3, r0
        8, Dst(kTemp, 1), Src(kTex, 3), Src(kConst, 0),                 // dp3 r1, t3, c0
        4, Dst(kTemp, 0, 0x7), Src(kTemp, 1, 0xFF), Src(kConst, 4), Src(kTemp, 0), // mad r0.rgb, r1.a, c4, r0
        kEnd};
    const macky::TranslatedShader p = macky::D3D9ShaderTranslator().TranslateBytecode(ps11.data(), ps11.size(), "macky_main");
    if (!p.success) std::cerr << p.error << "\n";
    assert(p.success && p.sampler_mask == 0xFu && p.texcoord_mask == 0xFu);
    CompileMslWithMetalToolchain(p.msl_source, "synthetic_sims2_ps11");
}

// SH-02: relative destination. vs_3_0 `mov o[a0.x + 0], c2` with a0.x = 1 lands on o1 (the colour).
void TestRelativeDestinationTranslation() {
    using namespace bc;
    const std::vector<uint32_t> vs = {
        0xFFFE0300u,
        Ins(31, 2), Usage(0), Dst(kInput, 0),
        Ins(31, 2), Usage(0), Dst(kOut, 0),                             // dcl_position o0
        Ins(31, 2), Usage(10), Dst(kOut, 1),                            // dcl_color o1
        Ins(1, 2), Dst(kOut, 0), Src(kInput, 0),                        // mov o0, v0
        Ins(46, 2), Dst(3, 0, 0x1), Src(kConst, 1, 0x00),               // mova a0.x, c1.x
        Ins(1, 3), Dst(kOut, 0) | 0x2000u, Src(3, 0, 0x00), Src(kConst, 2), // mov o[a0.x + 0], c2
        kEnd};
    const macky::TranslatedShader tr = macky::D3D9ShaderTranslator().TranslateBytecode(vs.data(), vs.size(), "macky_main");
    if (!tr.success) std::cerr << tr.error << "\n";
    assert(tr.success);
    assert(tr.msl_source.find("if (_i == 1) o1.xyzw = _t.xyzw;") != std::string::npos);
    CompileMslWithMetalToolchain(tr.msl_source, "relative_destination_vs30");
    // Not in vs_2_0 / ps: still a clean failure.
    const std::vector<uint32_t> vs2 = {0xFFFE0200u,
           Ins(31, 2), Usage(0), Dst(kInput, 0),
           Ins(1, 2), Dst(kRastOut, 0), Src(kInput, 0),
           Ins(1, 3), Dst(kOut, 0) | 0x2000u, Src(3, 0, 0x00), Src(kConst, 2),
           kEnd};
    const macky::TranslatedShader t2 = macky::D3D9ShaderTranslator().TranslateBytecode(vs2.data(), vs2.size(), "macky_main");
    assert(!t2.success && t2.error.find("relative destination") != std::string::npos);
}

void TestGpuRelativeDestination(MetalBackend& gpu) {
    using namespace bc;
    constexpr uint32_t W = 16, H = 16;
    const std::vector<uint32_t> vs = {
        0xFFFE0300u,
        Ins(31, 2), Usage(0), Dst(kInput, 0),
        Ins(31, 2), Usage(0), Dst(kOut, 0),
        Ins(31, 2), Usage(10), Dst(kOut, 1),
        Ins(1, 2), Dst(kOut, 0), Src(kInput, 0),
        Ins(46, 2), Dst(3, 0, 0x1), Src(kConst, 1, 0x00),
        Ins(1, 3), Dst(kOut, 0) | 0x2000u, Src(3, 0, 0x00), Src(kConst, 2),
        kEnd};
    const uint64_t vsh = gpu.CreateShader(vs.data(), vs.size());
    assert(vsh);
    struct Vtx { float x, y, z; };
    const Vtx quad[4] = {{-1, 1, 0.5f}, {1, 1, 0.5f}, {-1, -1, 0.5f}, {1, -1, 0.5f}};
    ShaderBanks k;
    k.SetVs(1, 1.0f, 0, 0, 0);          // a0.x = 1
    k.SetVs(2, 0.25f, 0.5f, 0.75f, 1.0f); // colour written through o[a0.x]
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
    GpuDrawDesc g;
    g.target = rt;
    g.primitive = macky::GpuPrimitive::TriangleStrip;
    g.vertex_shader = vsh;
    g.elements[0] = {macky::GpuVertexFormat::Float3, 0, 0, 0, 0};
    g.element_count = 1;
    g.streams[0] = {0, quad, sizeof(quad), 0, sizeof(Vtx)};
    g.count = 4;
    GpuViewport(g, W, H);
    g.stage_count = 0;
    k.Bind(g);
    const bool ok = gpu.Draw(g);
    assert(ok);
    const std::vector<uint32_t> px = ReadColor(gpu, rt, W, H);
    ExpectPixel(px[8 * W + 8], 0xFF4080BFu, "vs_3_0 relative destination o[a0.x]");
    gpu.DestroyRenderTarget(rt);
}

// One point at the centre of a 32x32 target (vs_1_1: mov oPos, v0; oD0 = c4 [; oPts = c5.x]).
struct PointResult {
    std::vector<uint32_t> px;
    uint32_t lit = 0;                          // pixels that are not the clear colour
    uint32_t x0 = 99, y0 = 99, x1 = 0, y1 = 0; // bounding box of those
};

PointResult DrawPoint(MetalBackend& gpu, bool vs_writes_size, float size, float smin, float smax, bool sprite, const char* what) {
    using namespace bc;
    constexpr uint32_t W = 32, H = 32;
    std::vector<uint32_t> vs = {0xFFFE0101u, 31, Usage(0), Dst(kInput, 0), 1, Dst(kRastOut, 0), Src(kInput, 0), 1, Dst(kAttrOut, 0), Src(kConst, 4)};
    if (vs_writes_size) { vs.push_back(1); vs.push_back(Dst(kRastOut, 2, 0x1)); vs.push_back(Src(kConst, 5, 0x00)); }
    vs.push_back(kEnd);
    // ps_2_0 `mov oC0, t0`: with D3DRS_POINTSPRITEENABLE t0 is the sprite coordinate (s, t, 0, 1).
    const std::vector<uint32_t> ps = {0xFFFF0200u, Ins(31, 2), Usage(0), Dst(kTex, 0), Ins(1, 2), Dst(kColorOut, 0), Src(kTex, 0, 0xE4)};
    std::vector<uint32_t> psv = ps;
    psv.push_back(kEnd);
    const uint64_t vsh = gpu.CreateShader(vs.data(), vs.size());
    const uint64_t psh = sprite ? gpu.CreateShader(psv.data(), psv.size()) : 0;
    assert(vsh && (psh || !sprite));
    struct Vtx { float x, y, z; };
    const Vtx pt[1] = {{0.0f, 0.0f, 0.5f}};
    ShaderBanks k;
    k.SetVs(4, 1.0f, 1.0f, 1.0f, 1.0f);
    k.SetVs(5, size, 0, 0, 0);
    const uint32_t clear = 0xFF0000FFu;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    gpu.ClearRenderTarget(rt, 1, clear, 1.0f, nullptr, 0);
    GpuDrawDesc g;
    g.target = rt;
    g.primitive = macky::GpuPrimitive::Points;
    g.vertex_shader = vsh;
    g.pixel_shader = psh;
    g.elements[0] = {macky::GpuVertexFormat::Float3, 0, 0, 0, 0};
    g.element_count = 1;
    g.streams[0] = {0, pt, sizeof(pt), 0, sizeof(Vtx)};
    g.count = 1;
    g.point_size = vs_writes_size ? 1.0f : size;
    g.point_size_min = smin;
    g.point_size_max = smax;
    g.point_sprite_enable = sprite;
    GpuViewport(g, W, H);
    g.stage_count = 0;
    k.Bind(g);
    const bool ok = gpu.Draw(g);
    assert(ok);
    PointResult r;
    r.px = ReadColor(gpu, rt, W, H);
    gpu.DestroyRenderTarget(rt);
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            if (r.px[y * W + x] == clear) continue;
            ++r.lit;
            r.x0 = std::min(r.x0, x); r.y0 = std::min(r.y0, y); r.x1 = std::max(r.x1, x); r.y1 = std::max(r.y1, y);
        }
    std::cout << "[gpu] " << what << ": " << r.lit << " px, box " << r.x0 << "," << r.y0 << " - " << r.x1 << "," << r.y1 << "\n";
    return r;
}

// SH-05: a vertex shader that does not write oPts takes D3DRS_POINTSIZE; one that does is clamped to
// D3DRS_POINTSIZE_MIN / _MAX; a pixel shader reads the sprite coordinate under POINTSPRITEENABLE.
void TestGpuPointsWithShaders(MetalBackend& gpu) {
    auto near_area = [](uint32_t lit, uint32_t n) { return lit >= (n - 1) * (n - 1) && lit <= (n + 1) * (n + 1); };
    PointResult a = DrawPoint(gpu, false, 8.0f, 1.0f, 64.0f, false, "vs without oPts, POINTSIZE 8");
    assert(near_area(a.lit, 8));
    PointResult b = DrawPoint(gpu, true, 16.0f, 1.0f, 6.0f, false, "vs oPts 16, POINTSIZE_MAX 6");
    assert(near_area(b.lit, 6));
    PointResult c = DrawPoint(gpu, true, 1.0f, 4.0f, 64.0f, false, "vs oPts 1, POINTSIZE_MIN 4");
    assert(near_area(c.lit, 4));
    PointResult d = DrawPoint(gpu, false, 12.0f, 1.0f, 64.0f, false, "vs without oPts, POINTSIZE 12 (default max)");
    assert(near_area(d.lit, 12));

    // Sprite: colour = (s, t, 0, 1) over the sprite, from top-left to bottom-right.
    PointResult s = DrawPoint(gpu, false, 16.0f, 1.0f, 64.0f, true, "ps point sprite, POINTSIZE 16");
    assert(near_area(s.lit, 16));
    constexpr uint32_t W = 32;
    const uint32_t tl = s.px[s.y0 * W + s.x0], br = s.px[s.y1 * W + s.x1];
    assert(((tl >> 16) & 0xFFu) < 40 && ((tl >> 8) & 0xFFu) < 40 && (tl & 0xFFu) == 0);
    assert(((br >> 16) & 0xFFu) > 215 && ((br >> 8) & 0xFFu) > 215 && (br & 0xFFu) == 0);
    const uint32_t tr = s.px[s.y0 * W + s.x1]; // s high, t low
    assert(((tr >> 16) & 0xFFu) > 215 && ((tr >> 8) & 0xFFu) < 40);
}

// SH-08: UDEC3 / DEC3N vertex shader inputs read as (x, y, z, 1); UDEC3 as 0..1023.
void TestGpuPackedVertexFormats(MetalBackend& gpu) {
    using namespace bc;
    constexpr uint32_t W = 16, H = 16;
    // vs_1_1: oD0 = v1 * c6 + c7  (c6 scales, c7 offsets).
    const std::vector<uint32_t> vs = {
        0xFFFE0101u,
        31, Usage(0), Dst(kInput, 0),
        31, Usage(10), Dst(kInput, 1),
        1, Dst(kRastOut, 0), Src(kInput, 0),
        4, Dst(kAttrOut, 0), Src(kInput, 1), Src(kConst, 6), Src(kConst, 7),
        kEnd};
    const uint64_t vsh = gpu.CreateShader(vs.data(), vs.size());
    assert(vsh);
    struct Vtx { float x, y, z; uint32_t packed; };
    const auto pack = [](int32_t x, int32_t y, int32_t z, uint32_t w) {
        return (static_cast<uint32_t>(x) & 0x3FFu) | ((static_cast<uint32_t>(y) & 0x3FFu) << 10) | ((static_cast<uint32_t>(z) & 0x3FFu) << 20) | (w << 30);
    };
    struct Case { macky::GpuVertexFormat fmt; uint32_t packed; float scale[3]; float offset; uint32_t want; const char* what; };
    const Case cases[] = {
        // x = 1023, y = 512, z = 0: * 1/1023 -> (1, 0.5, 0), w forced to 1 whatever the 2 spare bits hold.
        {macky::GpuVertexFormat::UDec3, pack(1023, 512, 0, 0), {1.0f / 1023.0f, 1.0f / 1023.0f, 1.0f / 1023.0f}, 0.0f, 0xFFFF8000u, "UDEC3"},
        // x = 511 (1.0), y = -256 (-0.5), z = 0: * 0.5 + 0.5 -> (1, 0.25, 0.5); w forced to 1 (w bits 0).
        {macky::GpuVertexFormat::Dec3N, pack(511, -256, 0, 0), {0.5f, 0.5f, 0.5f}, 0.5f, 0xFFFF4080u, "DEC3N"},
    };
    for (const Case& cs : cases) {
        const Vtx quad[4] = {{-1, 1, 0.5f, cs.packed}, {1, 1, 0.5f, cs.packed}, {-1, -1, 0.5f, cs.packed}, {1, -1, 0.5f, cs.packed}};
        ShaderBanks k;
        k.SetVs(6, cs.scale[0], cs.scale[1], cs.scale[2], 1.0f);
        k.SetVs(7, cs.offset, cs.offset, cs.offset, 0.0f);
        const uint64_t rt = gpu.CreateRenderTarget(W, H);
        gpu.ClearRenderTarget(rt, 1, 0xFF000000u, 1.0f, nullptr, 0);
        GpuDrawDesc g;
        g.target = rt;
        g.primitive = macky::GpuPrimitive::TriangleStrip;
        g.vertex_shader = vsh;
        g.elements[0] = {macky::GpuVertexFormat::Float3, 0, 0, 0, 0};
        g.elements[1] = {cs.fmt, 0, 12, 10, 0};
        g.element_count = 2;
        g.streams[0] = {0, quad, sizeof(quad), 0, sizeof(Vtx)};
        g.count = 4;
        GpuViewport(g, W, H);
        g.stage_count = 0;
        k.Bind(g);
        const bool ok = gpu.Draw(g);
        assert(ok);
        const std::vector<uint32_t> px = ReadColor(gpu, rt, W, H);
        ExpectPixel(px[8 * W + 8], cs.want, cs.what);
        gpu.DestroyRenderTarget(rt);
    }
}

void TestGpuFixedFunction(const char* argv0) {
    const std::string metallib = (fs::absolute(argv0).parent_path() / "macky_basic.metallib").string();
    MetalBackend gpu;
    if (!gpu.InitializeHeadless(metallib)) {
        std::cout << "[gpu] no Metal device or metallib (" << metallib << "): GPU tests skipped\n";
        return;
    }
    std::cout << "[gpu] " << gpu.DeviceName() << "\n";
    TestGpuCullMatchesReference(gpu);
    TestGpuTexturedBlendMatchesReference(gpu);
    TestGpuDepthAndRectClear(gpu);
    TestGpuTargetRoundTrip(gpu);
    TestGpuBufferUpdateHazard(gpu);
    TestGpuBc1Texture(gpu);
    TestGpuProgrammableVsPs(gpu);
    TestGpuHybridStages(gpu);
    TestGpuVertexDeclaration(gpu);
    TestGpuShaderModel3(gpu);
    TestGpuUnsupportedShader(gpu);
    TestGpuD3D9MathEdgeCases(gpu);
    TestGpuPredicationAndCalls(gpu);
    TestGpuGenericVaryings(gpu);
    TestGpuRelativeDestination(gpu);
    TestGpuPointsWithShaders(gpu);
    TestGpuPackedVertexFormats(gpu);
    gpu.Flush();
    TestGpuShaderCache(metallib);
    TestPsoPrepare(metallib);
    TestPsoGuard(metallib);
}

} // namespace

int main(int argc, char** argv) {
    TestSims2RoofVertexShader();
    TestSims2PixelShader();
    TestSims2Ps11AndModifiers();
    TestCubeAndVolumeSamplers();
    TestVertexAndIndexBuffers();
    TestMrtPixelShaderAndVsClip();
    TestPredication();
    TestSubroutines();
    TestRelativeInputsAndFailureText();
    TestBumpMapping();
    TestGenericVaryingsAndPointSize();
    TestSyntheticSims2Shaders();
    TestRelativeDestinationTranslation();
    TestSims2EmbeddedShaders();
    TestGpuFixedFunction(argc > 0 ? argv[0] : "test_shader_translator");
    std::cout << "[test_shader_translator] D3D9 ASM -> Metal (.air), buffers, GPU fixed function & programmable shaders passed.\n";
    return 0;
}
