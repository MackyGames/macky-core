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
        67, Dst(kTex, 1), Src(kTex, 0),       // texbem t1, t0 (bump environment map: not translated)
        1, Dst(kTemp, 0), Src(kTex, 1),
        kEnd};
    const macky::TranslatedShader tr = macky::D3D9ShaderTranslator().TranslateBytecode(ps.data(), ps.size(), "macky_main");
    assert(!tr.success && !tr.error.empty());
    assert(gpu.CreateShader(ps.data(), ps.size()) == 0);
    assert(gpu.CreateShader(ps.data(), ps.size()) == 0);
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
    gpu.Flush();
}

} // namespace

int main(int argc, char** argv) {
    TestSims2RoofVertexShader();
    TestSims2PixelShader();
    TestSims2Ps11AndModifiers();
    TestVertexAndIndexBuffers();
    TestGpuFixedFunction(argc > 0 ? argv[0] : "test_shader_translator");
    std::cout << "[test_shader_translator] D3D9 ASM -> Metal (.air), buffers, GPU fixed function & programmable shaders passed.\n";
    return 0;
}
