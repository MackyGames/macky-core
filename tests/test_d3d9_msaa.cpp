// FMT-01: D3D9 multisampling on MetalBackend (real Metal GPU, headless), against an analytic
// reference. A 4x render target is drawn with hard-edged triangles and resolved (StretchRect into
// a one-sample target, as D3D9 does); every resolved pixel must be the average of its 4 samples,
// each sample inside or outside the triangle at Metal's standard 4x positions (the same as D3D's
// standard pattern): (0.375, 0.125), (0.875, 0.375), (0.125, 0.625), (0.625, 0.875) from the
// pixel's top-left corner. D3D9 pixel centres are integers, so sample k of pixel (x, y) sits at
// (x - 0.5 + sx_k, y - 0.5 + sy_k) in POSITIONT space.
//
// Also: per-sample depth, rect clears and CPU writes on a multisampled target (the samples are
// refreshed from the resolved image), D3DRS_MULTISAMPLEMASK 0, StretchRect into a multisampled
// target, mismatched depth-stencil / MRT sample counts.
//
// Without a Metal device, the metallib or 4x support the test is skipped (exit 0).
#undef NDEBUG
#include "macky/render_core.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

using macky::GpuTextureFormat;
using macky::MetalBackend;

constexpr uint32_t W = 16, H = 16;
constexpr float kSamples4[4][2] = {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}};

struct Vtx { float x, y, z, rhw; uint32_t color; };

// Fixed-function draw of pretransformed vertices with their diffuse colour.
bool DrawTris(MetalBackend& gpu, uint64_t rt, const std::vector<Vtx>& v, bool depth = false, uint32_t depth_func = 2,
              uint64_t ds = 0, uint32_t sample_mask = 0xFFFFFFFFu, uint64_t extra_rt = 0) {
    macky::GpuDrawDesc g;
    g.target = rt;
    g.extra_targets[0] = extra_rt;
    g.depth_stencil = ds;
    g.primitive = macky::GpuPrimitive::Triangles;
    g.pretransformed = true;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
    g.attrs[macky::kGpuAttrColor0] = {macky::GpuVertexFormat::ColorBGRA8, 0, 16};
    g.streams[0].data = v.data();
    g.streams[0].size = v.size() * sizeof(Vtx);
    g.streams[0].stride = sizeof(Vtx);
    g.count = static_cast<uint32_t>(v.size());
    g.viewport[2] = static_cast<float>(W);
    g.viewport[3] = static_cast<float>(H);
    g.viewport[5] = 1.0f;
    g.cull = 1;
    g.depth_test = depth;
    g.depth_write = depth;
    g.depth_func = depth_func; // D3DCMP_LESS 2
    g.stage_count = 1;
    g.stages[0].color_op = 2; g.stages[0].color_arg1 = 0; // SELECTARG1 DIFFUSE
    g.stages[0].alpha_op = 2; g.stages[0].alpha_arg1 = 0;
    g.sample_mask = sample_mask;
    return gpu.Draw(g);
}

std::vector<Vtx> FullQuad(float z, uint32_t c) {
    const Vtx tl{-0.5f, -0.5f, z, 1, c}, tr{W - 0.5f, -0.5f, z, 1, c}, bl{-0.5f, H - 0.5f, z, 1, c}, br{W - 0.5f, H - 0.5f, z, 1, c};
    return {tl, tr, bl, tr, br, bl};
}

// Signed distance-ish edge test: samples inside the triangle (either winding); `near` = within
// 1e-3 px of an edge (left out of the comparison: the fill rule decides it).
int Coverage(const Vtx (&t)[3], int x, int y, bool* near) {
    int n = 0;
    for (const auto& s : kSamples4) {
        const float px = x - 0.5f + s[0], py = y - 0.5f + s[1];
        float e[3];
        for (int i = 0; i < 3; ++i) {
            const Vtx& a = t[i];
            const Vtx& b = t[(i + 1) % 3];
            const float ex = b.x - a.x, ey = b.y - a.y;
            e[i] = ((px - a.x) * ey - (py - a.y) * ex) / std::sqrt(ex * ex + ey * ey);
            if (std::fabs(e[i]) < 1e-3f) *near = true;
        }
        if ((e[0] > 0 && e[1] > 0 && e[2] > 0) || (e[0] < 0 && e[1] < 0 && e[2] < 0)) ++n;
    }
    return n;
}

int Chan(uint32_t c, int shift) { return static_cast<int>((c >> shift) & 0xFFu); }

std::vector<uint32_t> Read(MetalBackend& gpu, uint64_t rt) {
    std::vector<uint32_t> px(W * H);
    const bool ok = gpu.ReadRenderTarget(rt, px.data(), nullptr);
    assert(ok);
    return px;
}

uint64_t Resolve(MetalBackend& gpu, uint64_t msaa) {
    const uint64_t dst = gpu.CreateRenderTarget(W, H);
    assert(dst);
    const int32_t r[4] = {0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)};
    const bool ok = gpu.StretchRenderTarget(msaa, r, dst, r, 0); // D3DTEXF_NONE: the D3D9 resolve
    assert(ok);
    return dst;
}

// ---- 1) Capabilities and creation ---------------------------------------------------------------
void TestCaps(MetalBackend& gpu) {
    assert(MetalBackend::SupportsSampleCount(GpuTextureFormat::BGRA8, 1));
    assert(!MetalBackend::SupportsSampleCount(GpuTextureFormat::BGRA8, 3));
    assert(!MetalBackend::SupportsSampleCount(GpuTextureFormat::R32F, 4)); // resolve not promised
    assert(!MetalBackend::SupportsSampleCount(GpuTextureFormat::BC1, 4));  // not a render target
    assert(MetalBackend::SupportsDepthSampleCount(4));
    assert(gpu.CreateRenderTarget(W, H, GpuTextureFormat::BGRA8, 3) == 0);
    assert(gpu.CreateRenderTarget(W, H, GpuTextureFormat::R32F, 4) == 0);
    const uint64_t rt = gpu.CreateRenderTarget(W, H, GpuTextureFormat::RGBA16F, 4);
    assert(rt && gpu.RenderTargetSamples(rt) == 4);
    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_msaa] caps: BGRA8 2x=" << MetalBackend::SupportsSampleCount(GpuTextureFormat::BGRA8, 2)
              << " 4x=1 8x=" << MetalBackend::SupportsSampleCount(GpuTextureFormat::BGRA8, 8) << " OK\n";
}

// ---- 2) 4x triangle, resolved by StretchRect: each pixel = covered samples / 4 ------------------
void TestResolveCoverage(MetalBackend& gpu) {
    const uint64_t rt = gpu.CreateRenderTarget(W, H, GpuTextureFormat::BGRA8, 4);
    assert(rt);
    gpu.ClearRenderTarget(rt, 1u | 2u, 0xFF000000u, 1.0f, nullptr, 0);
    const Vtx tri[3] = {{1.13f, 0.71f, 0.5f, 1, 0xFFFFFFFFu}, {14.37f, 3.29f, 0.5f, 1, 0xFFFFFFFFu}, {4.61f, 15.17f, 0.5f, 1, 0xFFFFFFFFu}};
    assert(DrawTris(gpu, rt, {tri[0], tri[1], tri[2]}));
    const uint64_t dst = Resolve(gpu, rt);
    const std::vector<uint32_t> res = Read(gpu, dst), direct = Read(gpu, rt);
    uint32_t partial = 0, compared = 0;
    for (int y = 0; y < static_cast<int>(H); ++y)
        for (int x = 0; x < static_cast<int>(W); ++x) {
            const uint32_t c = res[y * W + x];
            assert(c == direct[y * W + x]); // reading the 4x target reads its resolved image
            bool near = false;
            const int n = Coverage(tri, x, y, &near);
            if (near) continue;
            const int want = (255 * n + 2) / 4;
            for (int sh : {0, 8, 16}) {
                if (std::abs(Chan(c, sh) - want) > 2) {
                    std::fprintf(stderr, "[test_d3d9_msaa] resolve (%d, %d): 0x%08X, %d of 4 samples covered (want %d)\n", x, y, c, n, want);
                    assert(false && "resolved pixel is not the sample average");
                }
            }
            assert(Chan(c, 24) == 255);
            if (n > 0 && n < 4) ++partial;
            ++compared;
        }
    assert(partial >= 10); // the edges really are antialiased
    gpu.DestroyRenderTarget(dst);
    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_msaa] 4x resolve: " << compared << " pixels match the sample average (" << partial << " edge pixels) OK\n";
}

// ---- 3) Per-sample depth: a near green triangle survives a farther blue quad sample by sample ----
void TestSampleDepth(MetalBackend& gpu) {
    const uint64_t rt = gpu.CreateRenderTarget(W, H, GpuTextureFormat::BGRA8, 4);
    assert(rt);
    gpu.ClearRenderTarget(rt, 1u | 2u, 0xFF000000u, 1.0f, nullptr, 0);
    const Vtx tri[3] = {{2.21f, 1.37f, 0.3f, 1, 0xFF00FF00u}, {13.83f, 6.11f, 0.3f, 1, 0xFF00FF00u}, {3.47f, 14.53f, 0.3f, 1, 0xFF00FF00u}};
    assert(DrawTris(gpu, rt, FullQuad(0.7f, 0xFFFF0000u), true));
    assert(DrawTris(gpu, rt, {tri[0], tri[1], tri[2]}, true));
    assert(DrawTris(gpu, rt, FullQuad(0.5f, 0xFF0000FFu), true)); // over red, under green
    const std::vector<uint32_t> px = Read(gpu, rt);
    for (int y = 0; y < static_cast<int>(H); ++y)
        for (int x = 0; x < static_cast<int>(W); ++x) {
            bool near = false;
            const int n = Coverage(tri, x, y, &near);
            if (near) continue;
            const uint32_t c = px[y * W + x];
            const bool ok = Chan(c, 16) == 0 && std::abs(Chan(c, 8) - (255 * n + 2) / 4) <= 2 &&
                            std::abs(Chan(c, 0) - (255 * (4 - n) + 2) / 4) <= 2;
            if (!ok) std::fprintf(stderr, "[test_d3d9_msaa] depth (%d, %d): 0x%08X, %d of 4 samples green\n", x, y, c, n);
            assert(ok);
        }
    // A one-sample depth-stencil cannot share a pass with a 4x target: the target's own is used.
    const uint64_t ds1 = gpu.CreateDepthStencil(W, H);
    assert(ds1);
    assert(DrawTris(gpu, rt, FullQuad(0.9f, 0xFFFFFFFFu), true, 2, ds1));
    assert(Read(gpu, rt)[0] == 0xFF0000FFu); // blue (z 0.5, own depth) still wins over z 0.9
    gpu.DestroyDepthStencil(ds1);
    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_msaa] per-sample depth OK\n";
}

// ---- 4) CPU write, rect clear, sample mask, StretchRect into 4x, MRT mismatch -------------------
void TestWritesAndCopies(MetalBackend& gpu) {
    const uint64_t rt = gpu.CreateRenderTarget(W, H, GpuTextureFormat::BGRA8, 4);
    assert(rt);
    std::vector<uint32_t> pattern(W * H);
    for (uint32_t i = 0; i < W * H; ++i) pattern[i] = 0xFF000000u | ((i * 37u) & 0xFFu) << 16 | ((i * 11u) & 0xFFu) << 8 | (i & 0xFFu);
    assert(gpu.WriteRenderTarget(rt, pattern.data(), nullptr));
    // The rect clear opens a pass that loads the samples: they must hold the CPU pattern.
    const int32_t rect[4] = {4, 4, 8, 8};
    gpu.ClearRenderTarget(rt, 1u, 0xFFFF0000u, 1.0f, rect, 1);
    std::vector<uint32_t> px = Read(gpu, rt);
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            const bool in = x >= 4 && x < 8 && y >= 4 && y < 8;
            if (px[y * W + x] != (in ? 0xFFFF0000u : pattern[y * W + x]))
                std::fprintf(stderr, "[test_d3d9_msaa] write+clear (%u, %u): 0x%08X\n", x, y, px[y * W + x]);
            assert(px[y * W + x] == (in ? 0xFFFF0000u : pattern[y * W + x]));
        }
    // D3DRS_MULTISAMPLEMASK enabling no sample of the 4: nothing drawn; one sample: drawn.
    assert(DrawTris(gpu, rt, FullQuad(0.5f, 0xFF00FF00u), false, 2, 0, 0xFFFFFFF0u));
    assert(Read(gpu, rt)[0] == pattern[0]);
    assert(DrawTris(gpu, rt, FullQuad(0.5f, 0xFF00FF00u), false, 2, 0, 0x1u));
    assert(Read(gpu, rt)[0] == 0xFF00FF00u);
    // StretchRect from a one-sample texture into the 4x target (every sample gets the texel).
    const uint64_t tex = gpu.CreateTexture(W, H, GpuTextureFormat::BGRA8);
    assert(tex);
    gpu.UploadTexture(tex, pattern.data(), W * 4u);
    const int32_t whole[4] = {0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)};
    assert(gpu.StretchRenderTarget(tex, whole, rt, whole, 0));
    px = Read(gpu, rt);
    assert(px == pattern);
    // ... and survives the next pass on the target (it went into the samples, not only `color`).
    assert(DrawTris(gpu, rt, {{-0.5f, -0.5f, 0.5f, 1, 0xFFFFFFFFu}, {0.5f, -0.5f, 0.5f, 1, 0xFFFFFFFFu}, {-0.5f, 0.5f, 0.5f, 1, 0xFFFFFFFFu}}));
    px = Read(gpu, rt);
    for (uint32_t i = W + 1; i < W * H; ++i) assert(px[i] == pattern[i]);
    // MRT with another sample count: D3D9 requires one multisample type, the draw is refused.
    const uint64_t rt1 = gpu.CreateRenderTarget(W, H);
    assert(rt1);
    assert(!DrawTris(gpu, rt, FullQuad(0.5f, 0xFF00FF00u), false, 2, 0, 0xFFFFFFFFu, rt1));
    gpu.DestroyRenderTarget(rt1);
    gpu.DestroyTexture2D(tex);
    gpu.DestroyRenderTarget(rt);
    std::cout << "[test_d3d9_msaa] CPU write, rect clear, sample mask, StretchRect into 4x, MRT mismatch OK\n";
}

} // namespace

int main(int argc, char** argv) {
    setenv("MACKY_NO_VSYNC", "1", 1);
    const std::string metallib =
        (std::filesystem::absolute(argc > 0 ? argv[0] : ".").parent_path() / "macky_basic.metallib").string();
    MetalBackend gpu;
    if (!gpu.InitializeHeadless(metallib)) {
        std::cout << "[test_d3d9_msaa] no Metal device or metallib (" << metallib << "): skipped\n";
        return 0;
    }
    if (!MetalBackend::SupportsSampleCount(GpuTextureFormat::BGRA8, 4)) {
        std::cout << "[test_d3d9_msaa] GPU without 4x MSAA: skipped\n";
        return 0;
    }
    std::cout << "[test_d3d9_msaa] GPU: " << gpu.DeviceName() << "\n";
    TestCaps(gpu);
    TestResolveCoverage(gpu);
    TestSampleDepth(gpu);
    TestWritesAndCopies(gpu);
    std::cout << "[test_d3d9_msaa] all MSAA scenarios OK.\n";
    return 0;
}
