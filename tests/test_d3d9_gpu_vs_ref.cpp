// Differential test: MetalBackend::Draw (real Metal GPU, headless) against the reference
// rasterizer d3d9_softraster, pixel by pixel, with a tolerance of +-1 per channel (R, G, B, A).
//
// Both paths get the same D3D9 draw: pretransformed vertices (FVF XYZRHW | DIFFUSE | TEX1),
// the same texture stage states, render states and textures. Quads have their edges on
// k - 0.5 (D3D9 pixel centres are integers), so no pixel centre lies on an edge and the
// top-left rule never decides coverage: every pixel is compared. The free-form triangle
// (scenario 1) skips only a 0.01 px band around its edges.
//
// Without a Metal device or the metallib the test is skipped (exit 0), like the other GPU tests.
#undef NDEBUG
#include "macky/d3d9_softraster.hpp"
#include "macky/render_core.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace {

namespace sr = macky::softraster;

// D3D9 render state / texture stage state / sampler state numbers used below.
enum : uint32_t {
    RS_ZENABLE = 7, RS_ZWRITEENABLE = 14, RS_ALPHATESTENABLE = 15, RS_SRCBLEND = 19, RS_DESTBLEND = 20,
    RS_CULLMODE = 22, RS_ZFUNC = 23, RS_ALPHAREF = 24, RS_ALPHAFUNC = 25, RS_ALPHABLENDENABLE = 27,
    RS_TEXTUREFACTOR = 60, RS_COLORWRITEENABLE = 168, RS_BLENDOP = 171, RS_SCISSORTESTENABLE = 174,
    RS_BLENDFACTOR = 193,
};
enum : uint32_t {
    TSS_COLOROP = 1, TSS_COLORARG1 = 2, TSS_COLORARG2 = 3, TSS_ALPHAOP = 4, TSS_ALPHAARG1 = 5, TSS_ALPHAARG2 = 6,
    TSS_TEXCOORDINDEX = 11, TSS_COLORARG0 = 26, TSS_ALPHAARG0 = 27, TSS_RESULTARG = 28,
};
enum : uint32_t { SAMP_ADDRESSU = 1, SAMP_ADDRESSV = 2, SAMP_MAGFILTER = 5, SAMP_MINFILTER = 6, SAMP_MIPFILTER = 7 };
enum : uint32_t {
    TOP_DISABLE = 1, TOP_SELECTARG1 = 2, TOP_SELECTARG2 = 3, TOP_MODULATE = 4, TOP_ADD = 7,
    TA_DIFFUSE = 0, TA_CURRENT = 1, TA_TEXTURE = 2,
    CMP_LESSEQUAL = 4, CMP_GREATER = 5, CMP_ALWAYS = 8,
    BLEND_SRCALPHA = 5, BLEND_INVSRCALPHA = 6,
    TADDRESS_CLAMP = 3, TEXF_POINT = 1,
};
constexpr uint32_t kFvf = 0x004u | 0x040u | 0x100u; // D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1
constexpr uint32_t kFmtA8R8G8B8 = 21;

struct Vtx { float x, y, z, rhw; uint32_t color; float u, v; };
static_assert(sizeof(Vtx) == 28, "FVF XYZRHW|DIFFUSE|TEX1 is 28 bytes");

struct Tex {
    uint32_t w = 0, h = 0;
    std::vector<uint32_t> px; // 0xAARRGGBB (= D3DFMT_A8R8G8B8 bytes on little-endian)
};

struct Stage {
    uint32_t color_op = TOP_DISABLE, color_arg1 = TA_TEXTURE, color_arg2 = TA_CURRENT;
    uint32_t alpha_op = TOP_DISABLE, alpha_arg1 = TA_TEXTURE, alpha_arg2 = TA_CURRENT;
    const Tex* tex = nullptr;
};

// One Draw*PrimitiveUP(D3DPT_TRIANGLELIST) with its state.
struct DrawCfg {
    std::vector<Vtx> verts;
    Stage stages[2];
    uint32_t stage_count = 1;
    bool z_enable = false, z_write = false;
    uint32_t z_func = CMP_LESSEQUAL;
    bool blend = false;
    uint32_t src_blend = 2, dst_blend = 1; // ONE / ZERO
    bool alpha_test = false;
    uint32_t alpha_func = CMP_ALWAYS, alpha_ref = 0;
    bool scissor = false;
    int32_t scissor_rect[4]{}; // left, top, right, bottom
};

// Two triangles covering [l, r) x [t, b) in D3D9 pixel space (pass l - 0.5 etc. for exact pixels).
// Colours per corner (top-left, top-right, bottom-left, bottom-right); uv 0..1 across the quad.
std::vector<Vtx> Quad(float l, float t, float r, float b, float z, uint32_t ctl, uint32_t ctr, uint32_t cbl, uint32_t cbr) {
    const Vtx tl{l, t, z, 1, ctl, 0, 0}, tr{r, t, z, 1, ctr, 1, 0}, bl{l, b, z, 1, cbl, 0, 1}, br{r, b, z, 1, cbr, 1, 1};
    return {tl, tr, bl, tr, br, bl};
}

// Runs the same draws through both paths into a W x H target and compares the results.
class Diff {
public:
    Diff(macky::MetalBackend& gpu, const char* name, uint32_t w, uint32_t h, uint32_t clear_argb)
        : gpu_(gpu), name_(name), w_(w), h_(h) {
        rt_ = gpu_.CreateRenderTarget(w, h);
        assert(rt_);
        gpu_.ClearRenderTarget(rt_, 1u | 2u, clear_argb, 1.0f, nullptr, 0);
        ref_.width = w;
        ref_.height = h;
        ref_.color.assign(static_cast<size_t>(w) * h, 0);
        ref_.depth.assign(static_cast<size_t>(w) * h, 0.0f);
        sr::Clear(ref_, 1u | 2u, clear_argb, 1.0f, {});
    }
    ~Diff() {
        for (const auto& entry : gpu_tex_) gpu_.DestroyTexture2D(entry.second);
        gpu_.DestroyRenderTarget(rt_);
    }

    void Draw(const DrawCfg& d) {
        DrawGpu(d);
        DrawRef(d);
    }

    // skip(x, y) = true leaves that pixel out of the comparison (edge band of a free triangle).
    void Compare(const std::function<bool(int, int)>& skip = {}, bool check_depth = false) {
        std::vector<uint32_t> px(static_cast<size_t>(w_) * h_);
        std::vector<float> depth(px.size());
        const bool read = gpu_.ReadRenderTarget(rt_, px.data(), check_depth ? depth.data() : nullptr);
        assert(read);
        uint32_t compared = 0;
        for (uint32_t y = 0; y < h_; ++y) {
            for (uint32_t x = 0; x < w_; ++x) {
                if (skip && skip(static_cast<int>(x), static_cast<int>(y))) continue;
                const size_t i = static_cast<size_t>(y) * w_ + x;
                const uint32_t g = px[i], r = ref_.color[i];
                int worst = 0;
                for (int sh = 0; sh < 32; sh += 8)
                    worst = std::max(worst, std::abs(static_cast<int>((g >> sh) & 0xFFu) - static_cast<int>((r >> sh) & 0xFFu)));
                if (worst > 1) {
                    std::fprintf(stderr,
                                 "[test_d3d9_gpu_vs_ref] %s: first pixel off by %d at (%u, %u): gpu 0x%08X vs ref 0x%08X (ARGB)\n",
                                 name_, worst, x, y, g, r);
                    Dump(px);
                    assert(worst <= 1 && "GPU differs from the reference rasterizer");
                }
                if (check_depth && std::fabs(depth[i] - ref_.depth[i]) > 1e-5f) {
                    std::fprintf(stderr, "[test_d3d9_gpu_vs_ref] %s: depth at (%u, %u): gpu %.6f vs ref %.6f\n", name_, x, y,
                                 static_cast<double>(depth[i]), static_cast<double>(ref_.depth[i]));
                    assert(false && "GPU depth differs from the reference rasterizer");
                }
                ++compared;
            }
        }
        assert(compared > 0);
        std::cout << "[test_d3d9_gpu_vs_ref] " << name_ << ": " << compared << "/" << (w_ * h_) << " pixels within +-1 OK.\n";
    }

    const std::vector<uint32_t>& Ref() const { return ref_.color; }

private:
    uint64_t GpuTexture(const Tex* t) {
        if (!t) return 0;
        auto it = gpu_tex_.find(t);
        if (it != gpu_tex_.end()) return it->second;
        const uint64_t h = gpu_.CreateTexture(t->w, t->h, macky::GpuTextureFormat::BGRA8);
        assert(h);
        gpu_.UploadTexture(h, t->px.data(), t->w * 4u);
        gpu_tex_[t] = h;
        return h;
    }

    void DrawGpu(const DrawCfg& d) {
        macky::GpuDrawDesc g;
        g.target = rt_;
        g.primitive = macky::GpuPrimitive::Triangles;
        g.pretransformed = true;
        g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
        g.attrs[macky::kGpuAttrColor0] = {macky::GpuVertexFormat::ColorBGRA8, 0, 16};
        g.attrs[macky::kGpuAttrTex0] = {macky::GpuVertexFormat::Float2, 0, 20};
        g.streams[0].data = d.verts.data();
        g.streams[0].size = d.verts.size() * sizeof(Vtx);
        g.streams[0].stride = sizeof(Vtx);
        g.vertex_start = 0;
        g.count = static_cast<uint32_t>(d.verts.size());
        g.viewport[2] = static_cast<float>(w_);
        g.viewport[3] = static_cast<float>(h_);
        g.viewport[4] = 0.0f;
        g.viewport[5] = 1.0f;
        g.scissor_enable = d.scissor;
        std::memcpy(g.scissor, d.scissor_rect, sizeof(g.scissor));
        g.cull = 1; // D3DCULL_NONE
        g.depth_test = d.z_enable;
        g.depth_write = d.z_enable && d.z_write; // ZWRITEENABLE has no effect with ZENABLE off
        g.depth_func = d.z_func;
        g.blend = d.blend;
        g.src_blend = d.src_blend;
        g.dst_blend = d.dst_blend;
        g.blend_op = 1;
        g.alpha_test = d.alpha_test;
        g.alpha_func = d.alpha_func;
        g.alpha_ref = d.alpha_ref;
        g.stage_count = d.stage_count;
        for (uint32_t s = 0; s < d.stage_count; ++s) {
            macky::GpuTextureStage& st = g.stages[s];
            const Stage& in = d.stages[s];
            st.color_op = in.color_op; st.color_arg1 = in.color_arg1; st.color_arg2 = in.color_arg2;
            st.alpha_op = in.alpha_op; st.alpha_arg1 = in.alpha_arg1; st.alpha_arg2 = in.alpha_arg2;
            st.color_arg0 = st.alpha_arg0 = st.result_arg = TA_CURRENT;
            g.texcoords[s].index = 0;
            st.address_u = st.address_v = st.address_w = TADDRESS_CLAMP;
            st.mag_filter = st.min_filter = TEXF_POINT;
            st.mip_filter = 0;
            st.texture = GpuTexture(in.tex);
        }
        const bool ok = gpu_.Draw(g);
        if (!ok) std::fprintf(stderr, "[test_d3d9_gpu_vs_ref] %s: MetalBackend::Draw refused the draw\n", name_);
        assert(ok);
    }

    void DrawRef(const DrawCfg& d) {
        sr::DrawCall c;
        c.prim_type = 4; // D3DPT_TRIANGLELIST
        c.prim_count = static_cast<uint32_t>(d.verts.size() / 3);
        c.streams[0] = {reinterpret_cast<const uint8_t*>(d.verts.data()), d.verts.size() * sizeof(Vtx), 0, sizeof(Vtx)};
        c.fvf = kFvf;
        const float zero = 0.0f, one = 1.0f;
        c.viewport[2] = w_;
        c.viewport[3] = h_;
        std::memcpy(&c.viewport[4], &zero, 4);
        std::memcpy(&c.viewport[5], &one, 4);
        for (int i = 0; i < 4; ++i) c.scissor[i] = static_cast<uint32_t>(d.scissor_rect[i]);

        // D3D9 defaults, overridden by this draw.
        std::map<uint32_t, uint32_t> rs = {
            {RS_ZENABLE, d.z_enable}, {RS_ZWRITEENABLE, d.z_write}, {RS_ZFUNC, d.z_func},
            {RS_ALPHABLENDENABLE, d.blend}, {RS_SRCBLEND, d.src_blend}, {RS_DESTBLEND, d.dst_blend}, {RS_BLENDOP, 1},
            {RS_ALPHATESTENABLE, d.alpha_test}, {RS_ALPHAFUNC, d.alpha_func}, {RS_ALPHAREF, d.alpha_ref},
            {RS_CULLMODE, 1}, {RS_COLORWRITEENABLE, 0xFu}, {RS_TEXTUREFACTOR, 0xFFFFFFFFu}, {RS_BLENDFACTOR, 0xFFFFFFFFu},
            {RS_SCISSORTESTENABLE, d.scissor},
        };
        c.render_state = [rs](uint32_t st) -> uint32_t {
            auto it = rs.find(st);
            return it != rs.end() ? it->second : 0u;
        };
        for (uint32_t s = 0; s < d.stage_count; ++s) {
            const Stage& in = d.stages[s];
            uint32_t* t = c.tss[s];
            t[TSS_COLOROP] = in.color_op; t[TSS_COLORARG1] = in.color_arg1; t[TSS_COLORARG2] = in.color_arg2;
            t[TSS_ALPHAOP] = in.alpha_op; t[TSS_ALPHAARG1] = in.alpha_arg1; t[TSS_ALPHAARG2] = in.alpha_arg2;
            t[TSS_TEXCOORDINDEX] = 0;
            t[TSS_COLORARG0] = t[TSS_ALPHAARG0] = t[TSS_RESULTARG] = TA_CURRENT;
            uint32_t* sp = c.sampler[s];
            sp[SAMP_ADDRESSU] = sp[SAMP_ADDRESSV] = TADDRESS_CLAMP;
            sp[SAMP_MAGFILTER] = sp[SAMP_MINFILTER] = TEXF_POINT;
            sp[SAMP_MIPFILTER] = 0;
            if (in.tex)
                c.textures[s] = {in.tex->w, in.tex->h, kFmtA8R8G8B8, reinterpret_cast<const uint8_t*>(in.tex->px.data()),
                                 in.tex->px.size() * 4u};
        }
        c.tss[d.stage_count][TSS_COLOROP] = TOP_DISABLE;
        c.tss[d.stage_count][TSS_ALPHAOP] = TOP_DISABLE;
        sr::Draw(c, ref_);
    }

    // MACKY_DIFF_DUMP=1: both framebuffers as PNG next to the working directory, for a look.
    void Dump(const std::vector<uint32_t>& gpu_px) const {
        if (!std::getenv("MACKY_DIFF_DUMP")) return;
        const std::string base = std::string("gpu_vs_ref_") + name_;
        sr::WritePng(base + "_gpu.png", w_, h_, gpu_px.data());
        sr::WritePng(base + "_ref.png", w_, h_, ref_.color.data());
        std::fprintf(stderr, "[test_d3d9_gpu_vs_ref] wrote %s_gpu.png / %s_ref.png\n", base.c_str(), base.c_str());
    }

    macky::MetalBackend& gpu_;
    const char* name_;
    uint32_t w_, h_;
    uint64_t rt_ = 0;
    sr::Target ref_;
    std::map<const Tex*, uint64_t> gpu_tex_;
};

// 4x4 checker-ish texture with distinct texels (point sampling must pick exactly one).
Tex MakeTexture4x4(uint32_t seed) {
    Tex t;
    t.w = t.h = 4;
    for (uint32_t y = 0; y < 4; ++y)
        for (uint32_t x = 0; x < 4; ++x) {
            const uint32_t r = (x * 80u + seed * 17u) & 0xFFu, g = (y * 72u + seed * 29u) & 0xFFu, b = ((x ^ y) * 60u + 30u) & 0xFFu;
            t.px.push_back(0xFF000000u | (r << 16) | (g << 8) | b);
        }
    return t;
}

// ---- 1) Flat triangle, interpolated vertex diffuse --------------------------------------------
void TestInterpolatedTriangle(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 32, H = 32;
    Diff diff(gpu, "1_triangle_diffuse", W, H, 0xFF000000u);
    const Vtx a{3.3f, 2.7f, 0.5f, 1, 0xFFFF0000u, 0, 0}, b{29.1f, 9.4f, 0.5f, 1, 0xFF00FF00u, 0, 0},
        c{11.6f, 28.2f, 0.5f, 1, 0x800000FFu, 0, 0};
    DrawCfg d;
    d.verts = {a, b, c};
    d.stages[0].color_op = TOP_SELECTARG1; d.stages[0].color_arg1 = TA_DIFFUSE;
    d.stages[0].alpha_op = TOP_SELECTARG1; d.stages[0].alpha_arg1 = TA_DIFFUSE;
    diff.Draw(d);
    // Skip only pixel centres within 0.01 px of an edge (top-left rule territory).
    auto edge_dist = [](const Vtx& p, const Vtx& q, float x, float y) {
        const float ex = q.x - p.x, ey = q.y - p.y;
        return std::fabs((x - p.x) * ey - (y - p.y) * ex) / std::sqrt(ex * ex + ey * ey);
    };
    diff.Compare([&](int x, int y) {
        const float fx = static_cast<float>(x), fy = static_cast<float>(y);
        return edge_dist(a, b, fx, fy) < 0.01f || edge_dist(b, c, fx, fy) < 0.01f || edge_dist(c, a, fx, fy) < 0.01f;
    });
}

// ---- 2) 2D textured quad, POINT, MODULATE with vertex colour -----------------------------------
void TestTexturedQuadModulate(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 16, H = 16;
    Diff diff(gpu, "2_textured_point_modulate", W, H, 0xFF101010u);
    const Tex tex = MakeTexture4x4(1);
    DrawCfg d;
    // Exactly the 16x16 target: each texel covers 4x4 pixels, texel borders never on a pixel centre.
    d.verts = Quad(-0.5f, -0.5f, W - 0.5f, H - 0.5f, 0.5f, 0xFFFFFFFFu, 0xFFFF8040u, 0xFF40C0FFu, 0xC0808080u);
    d.stages[0] = {TOP_MODULATE, TA_TEXTURE, TA_DIFFUSE, TOP_MODULATE, TA_TEXTURE, TA_DIFFUSE, &tex};
    diff.Draw(d);
    diff.Compare();
}

// ---- 3) Texture stage cascade: stage 0 MODULATE, stage 1 ADD ----------------------------------
void TestStageCascadeModulateAdd(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 16, H = 16;
    Diff diff(gpu, "3_tss_modulate_add", W, H, 0xFF000000u);
    const Tex base = MakeTexture4x4(2);
    Tex add;
    add.w = add.h = 2;
    add.px = {0xFF200000u, 0xFF002000u, 0xFF000020u, 0xFF909090u}; // last one saturates the ADD
    DrawCfg d;
    d.verts = Quad(-0.5f, -0.5f, W - 0.5f, H - 0.5f, 0.5f, 0xFFC0C0C0u, 0xFF8080FFu, 0xFFFF8080u, 0xFF80FF80u);
    d.stage_count = 2;
    d.stages[0] = {TOP_MODULATE, TA_TEXTURE, TA_DIFFUSE, TOP_MODULATE, TA_TEXTURE, TA_DIFFUSE, &base};
    d.stages[1] = {TOP_ADD, TA_TEXTURE, TA_CURRENT, TOP_SELECTARG2, TA_TEXTURE, TA_CURRENT, &add};
    diff.Draw(d);
    diff.Compare();
}

// ---- 4) Alpha test GREATER 128 discards half the texture ---------------------------------------
void TestAlphaTestGreater128(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 16, H = 16;
    Diff diff(gpu, "4_alphatest_greater_128", W, H, 0xFF303030u);
    // Columns: alpha 0x00, 0x80 (== ref: discarded), 0x81 (passes), 0xFF. Left half discarded.
    Tex tex;
    tex.w = 4; tex.h = 4;
    const uint32_t alpha[4] = {0x00u, 0x80u, 0x81u, 0xFFu};
    for (uint32_t y = 0; y < 4; ++y)
        for (uint32_t x = 0; x < 4; ++x) tex.px.push_back((alpha[x] << 24) | (0x40u * y << 16) | 0x00C000u | (0x30u * x));
    DrawCfg d;
    d.verts = Quad(-0.5f, -0.5f, W - 0.5f, H - 0.5f, 0.5f, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    d.stages[0] = {TOP_SELECTARG1, TA_TEXTURE, TA_DIFFUSE, TOP_SELECTARG1, TA_TEXTURE, TA_DIFFUSE, &tex};
    d.alpha_test = true;
    d.alpha_func = CMP_GREATER;
    d.alpha_ref = 128;
    diff.Draw(d);
    diff.Compare();
    // The reference itself must show the discard (otherwise the comparison proves nothing).
    assert(diff.Ref()[4 * W + 1] == 0xFF303030u && diff.Ref()[4 * W + 5] == 0xFF303030u);
    assert(diff.Ref()[4 * W + 9] != 0xFF303030u && diff.Ref()[4 * W + 13] != 0xFF303030u);
}

// ---- 5) Depth test LESSEQUAL with depth writes: the near quad hides the far ones --------------
void TestDepthLessEqual(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 24, H = 24;
    Diff diff(gpu, "5_depth_lessequal", W, H, 0xFF000000u);
    auto solid = [](std::vector<Vtx> v) {
        DrawCfg d;
        d.verts = std::move(v);
        d.stages[0].color_op = TOP_SELECTARG1; d.stages[0].color_arg1 = TA_DIFFUSE;
        d.stages[0].alpha_op = TOP_SELECTARG1; d.stages[0].alpha_arg1 = TA_DIFFUSE;
        d.z_enable = d.z_write = true;
        d.z_func = CMP_LESSEQUAL;
        return d;
    };
    // Far red quad (z 0.7) over pixels 2..15, then near green quad (z 0.3) over 8..21: green wins
    // where they overlap. A blue quad at z 0.9 drawn last over everything shows only on the
    // background (depth 1). A yellow quad at exactly z 0.3 over the overlap passes LESSEQUAL.
    diff.Draw(solid(Quad(1.5f, 1.5f, 15.5f, 15.5f, 0.7f, 0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u)));
    diff.Draw(solid(Quad(7.5f, 7.5f, 21.5f, 21.5f, 0.3f, 0xFF00FF00u, 0xFF00FF00u, 0xFF00FF00u, 0xFF00FF00u)));
    diff.Draw(solid(Quad(-0.5f, -0.5f, W - 0.5f, H - 0.5f, 0.9f, 0xFF0000FFu, 0xFF0000FFu, 0xFF0000FFu, 0xFF0000FFu)));
    diff.Draw(solid(Quad(9.5f, 9.5f, 13.5f, 13.5f, 0.3f, 0xFFFFFF00u, 0xFFFFFF00u, 0xFFFFFF00u, 0xFFFFFF00u)));
    diff.Compare({}, /*check_depth=*/true);
    assert(diff.Ref()[4 * W + 4] == 0xFFFF0000u);   // far quad alone
    assert(diff.Ref()[18 * W + 18] == 0xFF00FF00u); // near quad
    assert(diff.Ref()[11 * W + 11] == 0xFFFFFF00u); // equal depth passes LESSEQUAL
    assert(diff.Ref()[0] == 0xFF0000FFu);           // background behind z 0.9
}

// ---- 6) Alpha blending SRCALPHA / INVSRCALPHA over a known colour, clipped by ScissorRect -------
void TestAlphaBlendScissor(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 20, H = 16;
    const uint32_t bg = 0xFF204080u;
    Diff diff(gpu, "6_blend_srcalpha_scissor", W, H, bg);
    const Tex tex = MakeTexture4x4(3);
    DrawCfg d;
    // Alpha gradient from the vertices, colour from texture * diffuse.
    d.verts = Quad(-0.5f, -0.5f, W - 0.5f, H - 0.5f, 0.5f, 0x20FFFFFFu, 0x80FFC080u, 0xC080FFFFu, 0xFFFFFFFFu);
    d.stages[0] = {TOP_MODULATE, TA_TEXTURE, TA_DIFFUSE, TOP_SELECTARG2, TA_TEXTURE, TA_DIFFUSE, &tex};
    d.blend = true;
    d.src_blend = BLEND_SRCALPHA;
    d.dst_blend = BLEND_INVSRCALPHA;
    d.scissor = true;
    d.scissor_rect[0] = 3; d.scissor_rect[1] = 2; d.scissor_rect[2] = 15; d.scissor_rect[3] = 11;
    diff.Draw(d);
    diff.Compare();
    assert(diff.Ref()[0] == bg && diff.Ref()[11 * W + 8] == bg && diff.Ref()[5 * W + 15] == bg); // outside the rect
    assert(diff.Ref()[5 * W + 8] != bg);                                                          // blended inside
}

} // namespace

int main(int argc, char** argv) {
    setenv("MACKY_NO_VSYNC", "1", 1);
    const std::string metallib =
        (std::filesystem::absolute(argc > 0 ? argv[0] : ".").parent_path() / "macky_basic.metallib").string();
    macky::MetalBackend gpu;
    if (!gpu.InitializeHeadless(metallib)) {
        std::cout << "[test_d3d9_gpu_vs_ref] no Metal device or metallib (" << metallib << "): skipped\n";
        return 0;
    }
    std::cout << "[test_d3d9_gpu_vs_ref] GPU: " << gpu.DeviceName() << "\n";
    TestInterpolatedTriangle(gpu);
    TestTexturedQuadModulate(gpu);
    TestStageCascadeModulateAdd(gpu);
    TestAlphaTestGreater128(gpu);
    TestDepthLessEqual(gpu);
    TestAlphaBlendScissor(gpu);
    std::cout << "[test_d3d9_gpu_vs_ref] all 6 scenarios match the reference rasterizer.\n";
    return 0;
}
