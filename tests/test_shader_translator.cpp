#include "macky/d3d9.hpp"
#include "macky/d3d9_shader_translator.hpp"
#include "macky/d3d9_softraster.hpp"
#include "macky/render_core.hpp"

#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <vector>

namespace fs = std::filesystem;

namespace {

void CompileMslWithMetalToolchain(const std::string& msl_source, const std::string& name) {
    const fs::path tmp = fs::temp_directory_path() / "macky_shader_test";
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
    gpu.Flush();
}

} // namespace

int main(int argc, char** argv) {
    TestSims2RoofVertexShader();
    TestSims2PixelShader();
    TestSims2Ps11AndModifiers();
    TestVertexAndIndexBuffers();
    TestGpuFixedFunction(argc > 0 ? argv[0] : "test_shader_translator");
    std::cout << "[test_shader_translator] D3D9 ASM -> Metal (.air), buffers & GPU fixed function passed.\n";
    return 0;
}
