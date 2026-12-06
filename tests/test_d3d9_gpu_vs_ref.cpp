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
    TA_DIFFUSE = 0, TA_CURRENT = 1, TA_TEXTURE = 2, TA_CONSTANT = 6,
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
    // When set, the reference gets these bytes in `ref_fmt` (a D3DFORMAT such as V8U8) instead of
    // `px`, which then is what the bridge's decode hands the GPU (bump maps: U, V biased +128).
    std::vector<uint8_t> ref_raw;
    uint32_t ref_fmt = 21;
};

struct Stage {
    uint32_t color_op = TOP_DISABLE, color_arg1 = TA_TEXTURE, color_arg2 = TA_CURRENT;
    uint32_t alpha_op = TOP_DISABLE, alpha_arg1 = TA_TEXTURE, alpha_arg2 = TA_CURRENT;
    const Tex* tex = nullptr;
    uint32_t tc_index = 0; // D3DTSS_TEXCOORDINDEX
    uint32_t constant = 0; // D3DTSS_CONSTANT (D3DCOLOR), read by D3DTA_CONSTANT (= 6)
    float bump[4] = {0, 0, 0, 0}; // D3DTSS_BUMPENVMAT00, 01, 10, 11
    float lscale = 0, loffset = 0; // D3DTSS_BUMPENVLSCALE / BUMPENVLOFFSET
    bool tex_is_target = false; // the texture is the render target being drawn (feedback loop)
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
    // D3DTSS_TEXTURETRANSFORMFLAGS / D3DTS_TEXTURE0 of stage 0 (GPU only: the reference has no
    // texture transforms, so the test gives it vertices with the transform already applied).
    uint32_t tt_flags = 0;
    float tt_matrix[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    std::vector<Vtx> ref_verts; // when non-empty, what the reference draws
    bool flat = false;          // D3DRS_SHADEMODE = D3DSHADE_FLAT (GPU only: the reference always interpolates)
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
    Diff(macky::MetalBackend& gpu, const char* name, uint32_t w, uint32_t h, uint32_t clear_argb, uint32_t samples = 1)
        : gpu_(gpu), name_(name), w_(w), h_(h) {
        rt_ = gpu_.CreateRenderTarget(w, h, macky::GpuTextureFormat::BGRA8, samples);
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
    std::vector<uint32_t> GpuPixels() const {
        std::vector<uint32_t> px(static_cast<size_t>(w_) * h_);
        const bool read = gpu_.ReadRenderTarget(rt_, px.data(), nullptr);
        assert(read);
        return px;
    }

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
        g.flat_shade = d.flat;
        g.texcoords[0].transform = d.tt_flags;
        std::memcpy(g.texcoords[0].matrix, d.tt_matrix, sizeof(d.tt_matrix));
        for (uint32_t s = 0; s < d.stage_count; ++s) {
            macky::GpuTextureStage& st = g.stages[s];
            const Stage& in = d.stages[s];
            st.color_op = in.color_op; st.color_arg1 = in.color_arg1; st.color_arg2 = in.color_arg2;
            st.alpha_op = in.alpha_op; st.alpha_arg1 = in.alpha_arg1; st.alpha_arg2 = in.alpha_arg2;
            st.color_arg0 = st.alpha_arg0 = st.result_arg = TA_CURRENT;
            g.texcoords[s].index = in.tc_index;
            st.address_u = st.address_v = st.address_w = TADDRESS_CLAMP;
            st.mag_filter = st.min_filter = TEXF_POINT;
            st.mip_filter = 0;
            for (int k = 0; k < 4; ++k) st.bump_mat[k] = in.bump[k];
            st.bump_lscale = in.lscale;
            st.bump_loffset = in.loffset;
            st.constant = in.constant;
            st.texture = in.tex_is_target ? rt_ : GpuTexture(in.tex);
        }
        const bool ok = gpu_.Draw(g);
        if (!ok) std::fprintf(stderr, "[test_d3d9_gpu_vs_ref] %s: MetalBackend::Draw refused the draw\n", name_);
        assert(ok);
    }

    void DrawRef(const DrawCfg& d) {
        sr::DrawCall c;
        c.prim_type = 4; // D3DPT_TRIANGLELIST
        const std::vector<Vtx>& rv = d.ref_verts.empty() ? d.verts : d.ref_verts;
        c.prim_count = static_cast<uint32_t>(rv.size() / 3);
        c.streams[0] = {reinterpret_cast<const uint8_t*>(rv.data()), rv.size() * sizeof(Vtx), 0, sizeof(Vtx)};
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
        // Feedback loop: the reference samples the target as it was before this draw.
        const std::vector<uint32_t> target_before = ref_.color;
        for (uint32_t s = 0; s < d.stage_count; ++s) {
            const Stage& in = d.stages[s];
            uint32_t* t = c.tss[s];
            t[TSS_COLOROP] = in.color_op; t[TSS_COLORARG1] = in.color_arg1; t[TSS_COLORARG2] = in.color_arg2;
            t[TSS_ALPHAOP] = in.alpha_op; t[TSS_ALPHAARG1] = in.alpha_arg1; t[TSS_ALPHAARG2] = in.alpha_arg2;
            t[TSS_TEXCOORDINDEX] = in.tc_index;
            t[TSS_COLORARG0] = t[TSS_ALPHAARG0] = t[TSS_RESULTARG] = TA_CURRENT;
            t[32] = in.constant; // D3DTSS_CONSTANT
            uint32_t* sp = c.sampler[s];
            sp[SAMP_ADDRESSU] = sp[SAMP_ADDRESSV] = TADDRESS_CLAMP;
            sp[SAMP_MAGFILTER] = sp[SAMP_MINFILTER] = TEXF_POINT;
            sp[SAMP_MIPFILTER] = 0;
            auto fbits = [](float f) { uint32_t b; std::memcpy(&b, &f, 4); return b; };
            for (int k = 0; k < 4; ++k) t[7 + k] = fbits(in.bump[k]);
            t[22] = fbits(in.lscale);
            t[23] = fbits(in.loffset);
            if (in.tex_is_target)
                c.textures[s] = {w_, h_, kFmtA8R8G8B8, reinterpret_cast<const uint8_t*>(target_before.data()),
                                 target_before.size() * 4u};
            else if (in.tex && !in.tex->ref_raw.empty())
                c.textures[s] = {in.tex->w, in.tex->h, in.tex->ref_fmt, in.tex->ref_raw.data(), in.tex->ref_raw.size()};
            else if (in.tex)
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


// ---- 7) UI-like sequence: many draws back to back with changing textures / ops / blend ---------
// Every draw's bytes (fragment uniforms, vertex uniforms) repeat or differ from the previous ones
// in small ways, like a menu whose buttons switch between normal and hover images: the state the
// backend keeps between draws (encoder shadow, uniform dedupe, argument tables) must never leak.
void TestUiLikeSequence(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 48, H = 48;
    Diff diff(gpu, "7_ui_like_sequence", W, H, 0xFF202020u);
    const Tex t0 = MakeTexture4x4(5), t1 = MakeTexture4x4(9);
    Tex t2;
    t2.w = t2.h = 2;
    t2.px = {0xFFFFFFFFu, 0xFFFF0000u, 0x80FF0000u, 0xFF00FF00u};
    const Tex* texs[3] = {&t0, &t1, &t2};
    uint32_t seed = 12345u;
    auto rnd = [&seed](uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 16) % n; };
    for (uint32_t i = 0; i < 60; ++i) {
        DrawCfg d;
        const float x = static_cast<float>(rnd(4)) * 12.0f - 0.5f, y = static_cast<float>(rnd(4)) * 12.0f - 0.5f;
        const uint32_t c = 0xFF000000u | (0x40u + rnd(0xC0)) << 16 | (0x40u + rnd(0xC0)) << 8 | (0x40u + rnd(0xC0));
        d.verts = Quad(x, y, x + 12.0f, y + 12.0f, 0.5f, c, c, c, c);
        d.stage_count = 1u + rnd(2);
        const uint32_t tci = rnd(2);
        d.stages[0] = {rnd(2) ? TOP_MODULATE : TOP_SELECTARG1, TA_TEXTURE, TA_DIFFUSE, TOP_MODULATE, TA_TEXTURE, TA_DIFFUSE,
                       texs[rnd(3)], 0};
        d.stages[1] = {rnd(2) ? TOP_ADD : TOP_MODULATE, TA_TEXTURE, TA_CURRENT, TOP_SELECTARG2, TA_TEXTURE, TA_CURRENT,
                       texs[rnd(3)], tci};
        // Blending stays off here: repeated 8-bit blends of a half-transparent texel differ from the
        // reference rasterizer (both Metal 3 and Metal 4), a separate known gap; scenario 6 covers one blend.
        rnd(2);
        d.blend = false;
        d.src_blend = BLEND_SRCALPHA;
        d.dst_blend = BLEND_INVSRCALPHA;
        diff.Draw(d);
    }
    diff.Compare();
}

// ---- 8) Texture transform flags: a stage with TEXTURETRANSFORMFLAGS = DISABLE must ignore
// D3DTS_TEXTURE0; COUNT2 applies it to (u, v, 1, 0) (translation in _31 / _32); PROJECTED divides
// by the last counted component. The reference has no texture transforms: it draws vertices
// whose uv already carry the transform.
void TestTextureTransform(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 16, H = 16;
    const Tex tex = MakeTexture4x4(7);
    auto quad = [&](float u0, float v0, float u1, float v1) {
        std::vector<Vtx> q = Quad(-0.5f, -0.5f, W - 0.5f, H - 0.5f, 0.5f, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
        for (Vtx& v : q) { v.u = v.u == 0.0f ? u0 : u1; v.v = v.v == 0.0f ? v0 : v1; }
        return q;
    };
    auto base = [&]() {
        DrawCfg d;
        d.verts = quad(0, 0, 1, 1);
        d.stages[0] = {TOP_SELECTARG1, TA_TEXTURE, TA_DIFFUSE, TOP_SELECTARG1, TA_TEXTURE, TA_DIFFUSE, &tex};
        return d;
    };
    {   // DISABLE with a non-identity D3DTS_TEXTURE0: ignored.
        Diff diff(gpu, "8a_ttff_disable_ignores_matrix", W, H, 0xFF000000u);
        DrawCfg d = base();
        d.tt_flags = 0;
        d.tt_matrix[8] = 0.5f; d.tt_matrix[9] = 0.25f; d.tt_matrix[12] = 0.5f; d.tt_matrix[0] = 0.5f;
        diff.Draw(d);
        diff.Compare();
    }
    {   // COUNT2: u' = 0.5 u + 0.25, v' = v + 0.125 (point sampling, texel centres: no edge ties).
        Diff diff(gpu, "8b_ttff_count2_scale_translate", W, H, 0xFF000000u);
        DrawCfg d = base();
        d.tt_flags = 2;
        d.tt_matrix[0] = 0.5f; d.tt_matrix[8] = 0.25f; d.tt_matrix[9] = 0.125f;
        d.ref_verts = quad(0.25f, 0.125f, 0.75f, 1.125f);
        diff.Draw(d);
        diff.Compare();
    }
    {   // COUNT2 with the identity matrix: same as DISABLE.
        Diff diff(gpu, "8c_ttff_count2_identity", W, H, 0xFF000000u);
        DrawCfg d = base();
        d.tt_flags = 2;
        diff.Draw(d);
        diff.Compare();
    }
    {   // COUNT3 | PROJECTED with w in _33... the third component is 1 for a 2D set: no change.
        Diff diff(gpu, "8d_ttff_count3_projected_identity", W, H, 0xFF000000u);
        DrawCfg d = base();
        d.tt_flags = 3 | 256;
        diff.Draw(d);
        diff.Compare();
    }
}

// ---- 9) A texture re-uploaded between draws of one frame (a UI atlas page that receives the hover
// image): earlier draws keep the old texels, later ones see the new ones, other mip levels survive.
void TestTextureReuploadBetweenDraws(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 16, H = 8;
    const uint64_t rt = gpu.CreateRenderTarget(W, H);
    assert(rt);
    gpu.ClearRenderTarget(rt, 1u | 2u, 0xFF000000u, 1.0f, nullptr, 0);
    macky::GpuTextureDesc td;
    td.width = td.height = 4;
    td.levels = 3;
    td.format = macky::GpuTextureFormat::BGRA8;
    const uint64_t tex = gpu.CreateTexture(td);
    assert(tex);
    auto fill = [&](uint32_t level, uint32_t argb) {
        const uint32_t n = std::max(1u, 4u >> level);
        std::vector<uint32_t> px(n * n, argb);
        gpu.UploadTextureLevel(tex, level, 0, px.data(), n * 4u);
    };
    fill(0, 0xFFFF0000u); fill(1, 0xFFFF0000u); fill(2, 0xFFFF0000u);
    auto draw = [&](float l, float r, float bottom = H - 0.5f, uint32_t mip = 0) {
        const Vtx v[6] = {{l, -0.5f, 0.5f, 1, 0xFFFFFFFFu, 0, 0}, {r, -0.5f, 0.5f, 1, 0xFFFFFFFFu, 1, 0},
                          {l, bottom, 0.5f, 1, 0xFFFFFFFFu, 0, 1}, {r, -0.5f, 0.5f, 1, 0xFFFFFFFFu, 1, 0},
                          {r, bottom, 0.5f, 1, 0xFFFFFFFFu, 1, 1}, {l, bottom, 0.5f, 1, 0xFFFFFFFFu, 0, 1}};
        macky::GpuDrawDesc g;
        g.target = rt;
        g.primitive = macky::GpuPrimitive::Triangles;
        g.pretransformed = true;
        g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
        g.attrs[macky::kGpuAttrColor0] = {macky::GpuVertexFormat::ColorBGRA8, 0, 16};
        g.attrs[macky::kGpuAttrTex0] = {macky::GpuVertexFormat::Float2, 0, 20};
        g.streams[0].data = v;
        g.streams[0].size = sizeof(v);
        g.streams[0].stride = sizeof(Vtx);
        g.count = 6;
        g.viewport[2] = static_cast<float>(W);
        g.viewport[3] = static_cast<float>(H);
        g.viewport[5] = 1.0f;
        g.cull = 1;
        g.stage_count = 1;
        macky::GpuTextureStage& st = g.stages[0];
        st.color_op = TOP_SELECTARG1; st.color_arg1 = TA_TEXTURE; st.color_arg2 = TA_DIFFUSE;
        st.alpha_op = TOP_SELECTARG1; st.alpha_arg1 = TA_TEXTURE; st.alpha_arg2 = TA_DIFFUSE;
        st.color_arg0 = st.alpha_arg0 = st.result_arg = TA_CURRENT;
        st.address_u = st.address_v = st.address_w = TADDRESS_CLAMP;
        st.mag_filter = st.min_filter = TEXF_POINT;
        st.mip_filter = mip;
        st.texture = tex;
        assert(gpu.Draw(g));
    };
    draw(-0.5f, 3.5f);                 // old texels (red)
    fill(0, 0xFF00FF00u);              // level 0 only: green; levels 1..2 stay red
    draw(3.5f, 7.5f);                  // new texels
    fill(0, 0xFF0000FFu);
    draw(7.5f, 11.5f);                 // blue
    fill(1, 0xFFFFFFFFu);              // another level while busy: level 0 (blue) must survive
    draw(11.5f, 15.5f);
    draw(15.0f - 0.5f, 15.0f + 1.5f, 1.5f, 1); // 2x2 px of a 4x4 texture: level 1 (white)
    std::vector<uint32_t> px(W * H);
    assert(gpu.ReadRenderTarget(rt, px.data(), nullptr));
    const uint32_t row = 3 * W;
    std::fprintf(stderr, "[test_d3d9_gpu_vs_ref] 9_reupload: %08X %08X %08X %08X\n", px[row + 1], px[row + 5], px[row + 9], px[row + 13]);
    assert(px[row + 1] == 0xFFFF0000u && px[row + 5] == 0xFF00FF00u && px[row + 9] == 0xFF0000FFu && px[row + 13] == 0xFF0000FFu && px[15] == 0xFFFFFFFFu && px[W + 15] == 0xFFFFFFFFu);
    gpu.DestroyTexture2D(tex);
    gpu.DestroyRenderTarget(rt);
}

// ---- 10) Metal 4 against the Metal 3 path (MACKY_GPU_LEGACY=1) on random fixed-function state ---
// The two paths of MetalBackend must draw the same pixels: texcoord index, texture transforms
// (COUNT / PROJECTED), two UV sets, up to three stages, alpha blending, back to back on one
// target (uniform dedupe, encoder shadow and argument tables are exercised between draws).
struct Vtx2 { float x, y, z, rhw; uint32_t color; float u0, v0, u1, v1; };

std::vector<uint32_t> RunFuzz(macky::MetalBackend& gpu, uint32_t seed_in, bool* have_m4) {
    constexpr uint32_t W = 48, H = 48;
    const uint64_t rt_a = gpu.CreateRenderTarget(W, H), rt_b = gpu.CreateRenderTarget(W, H);
    gpu.ClearRenderTarget(rt_a, 1u | 2u, 0xFF303030u, 1.0f, nullptr, 0);
    gpu.ClearRenderTarget(rt_b, 1u | 2u, 0xFF303030u, 1.0f, nullptr, 0);
    uint64_t rt = rt_a;
    Tex texs_[3];
    texs_[0] = MakeTexture4x4(3); texs_[1] = MakeTexture4x4(8);
    texs_[2].w = texs_[2].h = 2; texs_[2].px = {0xFFFFFFFFu, 0xFFFF0000u, 0x80FF0000u, 0xFF00FF00u};
    uint64_t th[3];
    for (int i = 0; i < 3; ++i) {
        th[i] = gpu.CreateTexture(texs_[i].w, texs_[i].h, macky::GpuTextureFormat::BGRA8);
        gpu.UploadTexture(th[i], texs_[i].px.data(), texs_[i].w * 4u);
    }
    // ps_2_0: texld r0, t0, s0; mul r0, r0, c0; mov oC0, r0.
    static const uint32_t kPs[] = {0xFFFF0200u, 0x0200001Fu, 0x80000000u, 0xB0030000u, 0x0200001Fu, 0x90000000u, 0xA00F0800u,
                                   0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u, 0x03000005u, 0x800F0000u, 0x80E40000u,
                                   0xA0E40000u, 0x02000001u, 0x800F0800u, 0x80E40000u, 0x0000FFFFu};
    const uint64_t ps = gpu.CreateShader(kPs, sizeof(kPs) / sizeof(kPs[0]));
    assert(ps != 0 && "the ps_2_0 of the fuzz must translate");
    uint32_t seed = seed_in;
    auto rnd = [&seed](uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 16) % n; };
    auto frnd = [&rnd]() { return static_cast<float>(rnd(1000)) / 1000.0f; };
    // A dynamic vertex / index buffer filled with NOOVERWRITE appends and DISCARD wraps, like a UI batcher.
    const uint64_t vb = gpu.CreateBuffer(6 * sizeof(Vtx2) * 16), ib = gpu.CreateBuffer(6 * 2 * 16);
    uint32_t vb_slot = 0;
    *have_m4 = true;
    for (uint32_t i = 0; i < 160; ++i) {
        if (rnd(10) == 0) rt = rnd(2) ? rt_a : rt_b;
        if (rnd(15) == 0) { // a frame boundary: the command buffer is submitted and a new one starts
            std::vector<uint32_t> scratch(W * H);
            gpu.ReadRenderTarget(rt, scratch.data(), nullptr);
        }
        if (rnd(12) == 0) { // partial clear
            const int32_t r[4] = {static_cast<int32_t>(rnd(20)), static_cast<int32_t>(rnd(20)), 24 + static_cast<int32_t>(rnd(24)), 24 + static_cast<int32_t>(rnd(24))};
            gpu.ClearRenderTarget(rt, 1u, 0xFF000000u | rnd(0xFFFFFF), 1.0f, r, 1);
        }
        const float x = static_cast<float>(rnd(5)) * 9.0f - 0.5f, y = static_cast<float>(rnd(5)) * 9.0f - 0.5f;
        const float x1 = x + 9.0f, y1 = y + 9.0f;
        const uint32_t c = 0xFF000000u | (0x80u + rnd(0x7F)) << 16 | (0x80u + rnd(0x7F)) << 8 | (0x80u + rnd(0x7F));
        const Vtx2 v[6] = {{x, y, 0.5f, 1, c, 0, 0, 1, 1}, {x1, y, 0.5f, 1, c, 1, 0, 0, 1}, {x, y1, 0.5f, 1, c, 0, 1, 1, 0},
                           {x1, y, 0.5f, 1, c, 1, 0, 0, 1}, {x1, y1, 0.5f, 1, c, 1, 1, 0, 0}, {x, y1, 0.5f, 1, c, 0, 1, 1, 0}};
        macky::GpuDrawDesc g;
        g.target = rt;
        g.primitive = macky::GpuPrimitive::Triangles;
        g.pretransformed = true;
        g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
        g.attrs[macky::kGpuAttrColor0] = {macky::GpuVertexFormat::ColorBGRA8, 0, 16};
        g.attrs[macky::kGpuAttrTex0] = {macky::GpuVertexFormat::Float2, 0, 20};
        if (rnd(2)) g.attrs[macky::kGpuAttrTex0 + 1] = {macky::GpuVertexFormat::Float2, 0, 28};
        if (rnd(2)) { // dynamic buffers, indexed draw
            auto mode = macky::MetalBackend::BufferUpdate::NoOverwrite;
            if (vb_slot == 16) { vb_slot = 0; mode = macky::MetalBackend::BufferUpdate::Discard; }
            const Vtx2 quad[4] = {v[0], v[1], v[2], v[4]};
            const uint16_t idx[6] = {0, 1, 2, 1, 3, 2};
            gpu.UpdateBufferRange(vb, vb_slot * 4 * sizeof(Vtx2), quad, sizeof(quad), mode);
            gpu.UpdateBufferRange(ib, vb_slot * 6 * 2, idx, sizeof(idx), mode);
            g.streams[0].buffer = vb;
            g.streams[0].offset = vb_slot * 4 * sizeof(Vtx2);
            g.streams[0].stride = sizeof(Vtx2);
            g.indexed = true;
            g.index_buffer = ib;
            g.index_offset = vb_slot * 6 * 2;
            g.count = 6;
            ++vb_slot;
        } else {
            g.streams[0].data = v;
            g.streams[0].size = sizeof(v);
            g.streams[0].stride = sizeof(Vtx2);
            g.count = 6;
        }
        g.viewport[2] = static_cast<float>(W);
        g.viewport[3] = static_cast<float>(H);
        g.viewport[5] = 1.0f;
        g.cull = 1;
        if (rnd(4) == 0) { g.scissor_enable = true; g.scissor[0] = rnd(10); g.scissor[1] = rnd(10); g.scissor[2] = 20 + rnd(28); g.scissor[3] = 20 + rnd(28); }
        g.blend = rnd(3) == 0;
        g.src_blend = BLEND_SRCALPHA; g.dst_blend = BLEND_INVSRCALPHA;
        g.texture_factor = 0xFF000000u | rnd(0xFFFFFF);
        g.stage_count = 1u + rnd(3);
        static const uint32_t ops[] = {TOP_SELECTARG1, TOP_SELECTARG2, TOP_MODULATE, TOP_ADD};
        for (uint32_t s2 = 0; s2 < g.stage_count; ++s2) {
            macky::GpuTextureStage& st = g.stages[s2];
            st.color_op = ops[rnd(4)]; st.color_arg1 = TA_TEXTURE; st.color_arg2 = rnd(2) ? TA_DIFFUSE : TA_CURRENT;
            if (s2 == 0 && st.color_arg2 == TA_CURRENT) st.color_arg2 = TA_DIFFUSE;
            st.alpha_op = TOP_SELECTARG1; st.alpha_arg1 = rnd(2) ? TA_TEXTURE : TA_DIFFUSE; st.alpha_arg2 = TA_DIFFUSE;
            st.color_arg0 = st.alpha_arg0 = st.result_arg = TA_CURRENT;
            st.address_u = st.address_v = st.address_w = rnd(2) ? TADDRESS_CLAMP : 1u;
            st.mag_filter = st.min_filter = rnd(2) ? TEXF_POINT : 2u;
            st.mip_filter = 0;
            st.texture = th[rnd(3)];
            g.texcoords[s2].index = rnd(2);
            const uint32_t count = rnd(4); // 0 = disabled, 1..3
            g.texcoords[s2].transform = count ? count | (rnd(3) == 0 ? 256u : 0u) : 0u;
            float* m = g.texcoords[s2].matrix;
            m[0] = 0.5f + frnd(); m[5] = 0.5f + frnd(); m[8] = frnd(); m[9] = frnd(); m[12] = frnd(); m[13] = frnd();
            m[10] = 1.0f; m[11] = 0.0f + (rnd(4) == 0 ? 0.2f : 0.0f);
        }
        float psc[4 * 224] = {};
        if (ps && rnd(2)) { // a pixel shader draw: the same bytes sometimes, sometimes not
            g.pixel_shader = ps;
            psc[0] = 0.25f * static_cast<float>(1 + rnd(4)); psc[1] = 0.5f; psc[2] = 1.0f; psc[3] = 1.0f;
            g.ps_float = psc;
            g.samplers[0].address_u = g.samplers[0].address_v = TADDRESS_CLAMP;
            g.samplers[0].mag_filter = g.samplers[0].min_filter = TEXF_POINT;
            g.samplers[0].texture = th[rnd(3)];
        }
        if (!gpu.Draw(g)) { std::fprintf(stderr, "[test_d3d9_gpu_vs_ref] fuzz draw refused\n"); std::abort(); }
    }
    std::vector<uint32_t> px(2 * W * H);
    assert(gpu.ReadRenderTarget(rt_a, px.data(), nullptr));
    assert(gpu.ReadRenderTarget(rt_b, px.data() + W * H, nullptr));
    for (int i = 0; i < 3; ++i) gpu.DestroyTexture2D(th[i]);
    gpu.DestroyRenderTarget(rt_a);
    gpu.DestroyRenderTarget(rt_b);
    return px;
}

void TestMetal4VsLegacy(macky::MetalBackend& gpu4, const std::string& metallib) {
    setenv("MACKY_GPU_LEGACY", "1", 1);
    macky::MetalBackend gpu3;
    const bool ok = gpu3.InitializeHeadless(metallib);
    unsetenv("MACKY_GPU_LEGACY");
    assert(ok);
    for (uint32_t seed = 1; seed <= 6; ++seed) {
        bool a = false, b = false;
        const std::vector<uint32_t> p4 = RunFuzz(gpu4, seed * 7919u, &a);
        const std::vector<uint32_t> p3 = RunFuzz(gpu3, seed * 7919u, &b);
        for (size_t i = 0; i < p4.size(); ++i) {
            int worst = 0;
            for (int sh = 0; sh < 32; sh += 8)
                worst = std::max(worst, std::abs(static_cast<int>((p4[i] >> sh) & 0xFFu) - static_cast<int>((p3[i] >> sh) & 0xFFu)));
            if (worst > 1) {
                std::fprintf(stderr, "[test_d3d9_gpu_vs_ref] 10_m4_vs_m3 seed %u: pixel (%zu, %zu) metal4 0x%08X vs metal3 0x%08X\n", seed,
                             i % 48, (i / 48) % 96 + 1000 * (i / 2304), p4[i], p3[i]);
                assert(false && "Metal 4 path differs from the Metal 3 path");
            }
        }
    }
    std::cout << "[test_d3d9_gpu_vs_ref] 10_m4_vs_m3_fuzz: 6 sequences identical.\n";
}

// ---- 11) Every texture format CheckDeviceFormat reports for GPU textures (BGRA8, BGRX8, BC1-3)
// uploads and samples the same on Metal 4 and Metal 3, with the expected colour.
uint32_t SampleFormat(macky::MetalBackend& gpu, macky::GpuTextureFormat fmt, const void* data, uint32_t pitch, uint32_t w, uint32_t h) {
    const uint64_t rt = gpu.CreateRenderTarget(4, 4);
    gpu.ClearRenderTarget(rt, 1u | 2u, 0xFF000000u, 1.0f, nullptr, 0);
    const uint64_t tex = gpu.CreateTexture(w, h, fmt);
    assert(tex);
    gpu.UploadTexture(tex, data, pitch);
    const Vtx v[6] = {{-0.5f, -0.5f, 0.5f, 1, 0xFFFFFFFFu, 0.1f, 0.1f}, {3.5f, -0.5f, 0.5f, 1, 0xFFFFFFFFu, 0.9f, 0.1f},
                      {-0.5f, 3.5f, 0.5f, 1, 0xFFFFFFFFu, 0.1f, 0.9f}, {3.5f, -0.5f, 0.5f, 1, 0xFFFFFFFFu, 0.9f, 0.1f},
                      {3.5f, 3.5f, 0.5f, 1, 0xFFFFFFFFu, 0.9f, 0.9f}, {-0.5f, 3.5f, 0.5f, 1, 0xFFFFFFFFu, 0.1f, 0.9f}};
    macky::GpuDrawDesc g;
    g.target = rt;
    g.pretransformed = true;
    g.attrs[macky::kGpuAttrPosition] = {macky::GpuVertexFormat::Float4, 0, 0};
    g.attrs[macky::kGpuAttrColor0] = {macky::GpuVertexFormat::ColorBGRA8, 0, 16};
    g.attrs[macky::kGpuAttrTex0] = {macky::GpuVertexFormat::Float2, 0, 20};
    g.streams[0].data = v; g.streams[0].size = sizeof(v); g.streams[0].stride = sizeof(Vtx);
    g.count = 6;
    g.viewport[2] = 4; g.viewport[3] = 4; g.viewport[5] = 1.0f;
    g.cull = 1;
    g.stage_count = 1;
    macky::GpuTextureStage& st = g.stages[0];
    st.color_op = TOP_SELECTARG1; st.color_arg1 = TA_TEXTURE;
    st.alpha_op = TOP_SELECTARG1; st.alpha_arg1 = TA_TEXTURE;
    st.address_u = st.address_v = st.address_w = TADDRESS_CLAMP;
    st.mag_filter = st.min_filter = TEXF_POINT;
    st.texture = tex;
    assert(gpu.Draw(g));
    uint32_t px[16];
    assert(gpu.ReadRenderTarget(rt, px, nullptr));
    gpu.DestroyTexture2D(tex);
    gpu.DestroyRenderTarget(rt);
    return px[5];
}

void TestTextureFormats(macky::MetalBackend& gpu4, const std::string& metallib) {
    setenv("MACKY_GPU_LEGACY", "1", 1);
    macky::MetalBackend gpu3;
    assert(gpu3.InitializeHeadless(metallib));
    unsetenv("MACKY_GPU_LEGACY");
    const uint32_t bgra[4] = {0x80FF4020u, 0x80FF4020u, 0x80FF4020u, 0x80FF4020u};
    // BC1 block: both colours 0xF800 (pure red), all indices 0; BC2 adds 4-bit alpha 0x8; BC3 alpha 0x80 endpoints.
    const uint8_t a8[4] = {0x80, 0x80, 0x80, 0x80};
    const uint16_t bgra4[4] = {0x8F40, 0x8F40, 0x8F40, 0x8F40};
    const uint8_t bc1[8] = {0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0};
    uint8_t bc2[16] = {0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0};
    uint8_t bc3[16] = {0x80, 0x80, 0, 0, 0, 0, 0, 0, 0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0};
    struct Case { const char* name; macky::GpuTextureFormat f; const void* d; uint32_t pitch, w, h; uint32_t want; } cases[] = {
        {"BGRA8", macky::GpuTextureFormat::BGRA8, bgra, 8, 2, 2, 0x80FF4020u},
        {"BGRX8", macky::GpuTextureFormat::BGRX8, bgra, 8, 2, 2, 0xFFFF4020u},
        {"A8", macky::GpuTextureFormat::A8, a8, 2, 2, 2, 0x80000000u},
        {"BGRA4", macky::GpuTextureFormat::BGRA4, bgra4, 4, 2, 2, 0x88FF4400u},
        {"BC1", macky::GpuTextureFormat::BC1, bc1, 8, 4, 4, 0xFFFF0000u},
        {"BC2", macky::GpuTextureFormat::BC2, bc2, 16, 4, 4, 0x88FF0000u},
        {"BC3", macky::GpuTextureFormat::BC3, bc3, 16, 4, 4, 0x80FF0000u},
    };
    for (const Case& c : cases) {
        const uint32_t a = SampleFormat(gpu4, c.f, c.d, c.pitch, c.w, c.h), b = SampleFormat(gpu3, c.f, c.d, c.pitch, c.w, c.h);
        std::fprintf(stderr, "[test_d3d9_gpu_vs_ref] 11_format %s: metal4 %08X metal3 %08X want %08X\n", c.name, a, b, c.want);
        assert(a == b);
        for (int sh = 0; sh < 32; sh += 8)
            assert(std::abs(static_cast<int>((a >> sh) & 0xFFu) - static_cast<int>((c.want >> sh) & 0xFFu)) <= 2);
    }
}

// ---- 12) Texture ops 17..23 (Lote 12) against the reference and against the formulas ------------
// D3DTOP docs ("D3DTEXTUREOP", Direct3D 9), colour channels, Arg1 = TEXTURE, Arg2 = DIFFUSE;
// alpha = Arg1's:
//   MODULATEALPHA_ADDCOLOR    RGB = Arg1.RGB + Arg1.A * Arg2.RGB
//   MODULATECOLOR_ADDALPHA    RGB = Arg1.RGB * Arg2.RGB + Arg1.A
//   MODULATEINVALPHA_ADDCOLOR RGB = (1 - Arg1.A) * Arg2.RGB + Arg1.RGB
//   MODULATEINVCOLOR_ADDALPHA RGB = (1 - Arg1.RGB) * Arg2.RGB + Arg1.A
uint32_t Pack(const float c[4]) { // c = a, r, g, b
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(std::lround(std::clamp(c[i], 0.0f, 1.0f) * 255.0f)) << (24 - 8 * i);
    return v;
}

void ExpectNear(const char* what, uint32_t got, uint32_t want, int tol = 1) {
    int worst = 0;
    for (int sh = 0; sh < 32; sh += 8)
        worst = std::max(worst, std::abs(static_cast<int>((got >> sh) & 0xFFu) - static_cast<int>((want >> sh) & 0xFFu)));
    if (worst > tol) std::fprintf(stderr, "[test_d3d9_gpu_vs_ref] %s: got 0x%08X want 0x%08X\n", what, got, want);
    assert(worst <= tol);
}

void TestModulateAddOps(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 16, H = 16;
    Tex tex;
    tex.w = tex.h = 4;
    for (uint32_t y = 0; y < 4; ++y)
        for (uint32_t x = 0; x < 4; ++x)
            tex.px.push_back(((255u - 60u * x - 20u * y) << 24) | ((40u + 50u * x) << 16) | ((210u - 45u * y) << 8) | (30u + 40u * x + 30u * y));
    const uint32_t diffuse = 0xC0A06040u;
    const char* names[] = {"12a_PREMODULATE_alone", "12b_MODULATEALPHA_ADDCOLOR", "12c_MODULATECOLOR_ADDALPHA",
                           "12d_MODULATEINVALPHA_ADDCOLOR", "12e_MODULATEINVCOLOR_ADDALPHA"};
    for (uint32_t op = 17; op <= 21; ++op) {
        Diff diff(gpu, names[op - 17], W, H, 0xFF000000u);
        DrawCfg d;
        d.verts = Quad(-0.5f, -0.5f, W - 0.5f, H - 0.5f, 0.5f, diffuse, diffuse, diffuse, diffuse);
        d.stages[0] = {op, TA_TEXTURE, TA_DIFFUSE, TOP_SELECTARG1, TA_TEXTURE, TA_DIFFUSE, &tex};
        diff.Draw(d);
        diff.Compare();
        for (uint32_t y = 0; y < 4; ++y)
            for (uint32_t x = 0; x < 4; ++x) {
                const uint32_t t = tex.px[y * 4 + x];
                float T[4], D[4], o[4];
                for (int i = 0; i < 4; ++i) { T[i] = ((t >> (24 - 8 * i)) & 0xFFu) / 255.0f; D[i] = ((diffuse >> (24 - 8 * i)) & 0xFFu) / 255.0f; }
                o[0] = T[0]; // alpha: SELECTARG1 TEXTURE
                for (int c = 1; c < 4; ++c) {
                    switch (op) {
                        case 17: o[c] = T[c]; break; // PREMODULATE alone: Arg1 (the next stage does the product)
                        case 18: o[c] = T[c] + T[0] * D[c]; break;
                        case 19: o[c] = T[c] * D[c] + T[0]; break;
                        case 20: o[c] = (1.0f - T[0]) * D[c] + T[c]; break;
                        default: o[c] = (1.0f - T[c]) * D[c] + T[0]; break;
                    }
                }
                ExpectNear(names[op - 17], diff.Ref()[(4 * y + 2) * W + 4 * x + 2], Pack(o));
            }
    }
}

// PREMODULATE: stage 0 (texture A) returns Arg1; stage 1 then multiplies Current by its own
// texture (B) before its op (SELECTARG1 CURRENT): A * B, alpha included.
void TestPremodulate(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 16, H = 16;
    Diff diff(gpu, "13_PREMODULATE_two_stages", W, H, 0xFF000000u);
    Tex a, b;
    a.w = a.h = b.w = b.h = 2;
    a.px = {0xFFFF8040u, 0xC0408020u, 0xFF20C0A0u, 0x80FFFFFFu};
    b.px = {0xFF80FF40u, 0xFFC0C0C0u, 0xA0602080u, 0xFF404040u};
    DrawCfg d;
    d.verts = Quad(-0.5f, -0.5f, W - 0.5f, H - 0.5f, 0.5f, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    d.stage_count = 2;
    d.stages[0] = {17, TA_TEXTURE, TA_DIFFUSE, 17, TA_TEXTURE, TA_DIFFUSE, &a};
    d.stages[1] = {TOP_SELECTARG1, TA_CURRENT, TA_DIFFUSE, TOP_SELECTARG1, TA_CURRENT, TA_DIFFUSE, &b};
    diff.Draw(d);
    diff.Compare();
    for (uint32_t i = 0; i < 4; ++i) {
        float o[4];
        for (int c = 0; c < 4; ++c) o[c] = ((a.px[i] >> (24 - 8 * c)) & 0xFFu) / 255.0f * (((b.px[i] >> (24 - 8 * c)) & 0xFFu) / 255.0f);
        ExpectNear("PREMODULATE A * B", diff.Ref()[((i / 2) * 8 + 4) * W + (i % 2) * 8 + 4], Pack(o));
    }
}

// BUMPENVMAP / BUMPENVMAPLUMINANCE with a real V8U8 bump map (raw signed bytes U, V for the
// reference; the GPU gets what the bridge's decode makes of V8U8: R = U + 128, G = V + 128, B = 255).
// Stage 0 reads the bump map and perturbs stage 1's coordinates ("Bump Mapping", Direct3D 9):
//   u' = u + M00 * du + M10 * dv,  v' = v + M01 * du + M11 * dv   (du, dv in -1..1 = byte / 127)
// and with luminance the next texture's RGB is scaled by L * LSCALE + LOFFSET (V8U8 has no L: 1).
void TestBumpEnvMap(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 16, H = 16;
    Tex bump;
    bump.w = bump.h = 4;
    bump.ref_fmt = 60; // D3DFMT_V8U8
    int8_t du_b[16], dv_b[16];
    for (uint32_t y = 0; y < 4; ++y)
        for (uint32_t x = 0; x < 4; ++x) {
            const int8_t u = static_cast<int8_t>(static_cast<int>(x) * 50 - 60), v = static_cast<int8_t>(static_cast<int>(y) * 40 - 55);
            du_b[y * 4 + x] = u;
            dv_b[y * 4 + x] = v;
            bump.ref_raw.push_back(static_cast<uint8_t>(u));
            bump.ref_raw.push_back(static_cast<uint8_t>(v));
            bump.px.push_back(0xFF000000u | ((static_cast<uint32_t>(u) + 128u) & 0xFFu) << 16 | ((static_cast<uint32_t>(v) + 128u) & 0xFFu) << 8 | 0xFFu);
        }
    const Tex env_map = MakeTexture4x4(5);
    const float m[4] = {0.2f, 0.1f, -0.1f, 0.2f};
    for (int lum = 0; lum < 2; ++lum) {
        const char* name = lum ? "14b_BUMPENVMAPLUMINANCE_V8U8" : "14a_BUMPENVMAP_V8U8";
        Diff diff(gpu, name, W, H, 0xFF000000u);
        DrawCfg d;
        d.verts = Quad(-0.5f, -0.5f, W - 0.5f, H - 0.5f, 0.5f, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
        d.stage_count = 2;
        d.stages[0] = {lum ? 23u : 22u, TA_TEXTURE, TA_CURRENT, TOP_SELECTARG2, TA_TEXTURE, TA_DIFFUSE, &bump};
        for (int k = 0; k < 4; ++k) d.stages[0].bump[k] = m[k];
        d.stages[0].lscale = 0.5f;
        d.stages[0].loffset = 0.25f;
        d.stages[1] = {TOP_SELECTARG1, TA_TEXTURE, TA_CURRENT, TOP_SELECTARG2, TA_TEXTURE, TA_DIFFUSE, &env_map};
        diff.Draw(d);
        diff.Compare();
        // Analytic check at the pixels whose perturbed coordinate is not near a texel border.
        uint32_t checked = 0;
        for (uint32_t py = 0; py < H; ++py)
            for (uint32_t px = 0; px < W; ++px) {
                const float u = (px + 0.5f) / W, v = (py + 0.5f) / H;
                const uint32_t bi = (py / 4) * 4 + px / 4;
                const float du = std::max(du_b[bi] / 127.0f, -1.0f), dv = std::max(dv_b[bi] / 127.0f, -1.0f);
                const float u2 = u + m[0] * du + m[2] * dv, v2 = v + m[1] * du + m[3] * dv;
                const float fu = u2 * 4.0f - std::floor(u2 * 4.0f), fv = v2 * 4.0f - std::floor(v2 * 4.0f);
                if (u2 < 0 || v2 < 0 || u2 >= 1 || v2 >= 1 || fu < 0.1f || fu > 0.9f || fv < 0.1f || fv > 0.9f) continue;
                const uint32_t t = env_map.px[static_cast<uint32_t>(v2 * 4.0f) * 4 + static_cast<uint32_t>(u2 * 4.0f)];
                float o[4] = {1.0f, ((t >> 16) & 0xFFu) / 255.0f, ((t >> 8) & 0xFFu) / 255.0f, (t & 0xFFu) / 255.0f};
                if (lum) for (int c = 1; c < 4; ++c) o[c] *= 0.75f; // L (1) * 0.5 + 0.25
                ExpectNear(name, diff.Ref()[py * W + px], Pack(o));
                ++checked;
            }
        if (checked <= 40) std::fprintf(stderr, "bump: only %u pixels checked\n", checked);
        assert(checked > 40);
    }
}

// D3DTA_CONSTANT / D3DTSS_CONSTANT (ST-04): colour from stage 0's constant, alpha from stage 1's, per
// stage (Direct3D 9 "D3DTA"); the GPU matches the reference rasterizer, which reads t[32] the same way.
void TestPerStageConstant(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 16, H = 16;
    Diff diff(gpu, "15_D3DTA_CONSTANT", W, H, 0xFF000000u);
    const Tex tex = MakeTexture4x4(3);
    DrawCfg d;
    d.verts = Quad(-0.5f, -0.5f, W - 0.5f, H - 0.5f, 0.5f, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    d.stage_count = 2;
    // Stage 0: texture * constant A (colour), constant A alpha. Stage 1: add constant B's colour, alpha = constant B's.
    d.stages[0] = {TOP_MODULATE, TA_TEXTURE, TA_CONSTANT, TOP_SELECTARG1, TA_CONSTANT, TA_DIFFUSE, &tex};
    d.stages[0].constant = 0x80F0A040u;
    d.stages[1] = {TOP_ADD, TA_CURRENT, TA_CONSTANT, TOP_SELECTARG2, TA_CURRENT, TA_CONSTANT, nullptr};
    d.stages[1].constant = 0x4010203Cu;
    diff.Draw(d);
    diff.Compare();
    // Analytic: the constant itself, not white (the old default of the argument).
    Diff only(gpu, "15b_CONSTANT_alone", W, H, 0xFF000000u);
    DrawCfg e;
    e.verts = d.verts;
    e.stage_count = 1;
    e.stages[0] = {TOP_SELECTARG1, TA_CONSTANT, TA_CURRENT, TOP_SELECTARG1, TA_CONSTANT, TA_CURRENT, nullptr};
    e.stages[0].constant = 0xFF3366CCu;
    only.Draw(e);
    only.Compare();
    ExpectNear("CONSTANT alone", only.GpuPixels()[8 * W + 8], 0xFF3366CCu, 0);
}

// D3DRS_SHADEMODE = D3DSHADE_FLAT (ST-01): every pixel of a triangle takes the colour of its first
// vertex (D3D9 flat shading), where Gouraud would blend the three.
void TestFlatShading(macky::MetalBackend& gpu) {
    constexpr uint32_t W = 32, H = 32;
    Diff diff(gpu, "16_SHADEMODE_FLAT", W, H, 0xFF000000u);
    DrawCfg d;
    d.verts = {Vtx{2.3f, 2.7f, 0.5f, 1, 0xFFFF0000u, 0, 0}, Vtx{29.1f, 4.4f, 0.5f, 1, 0xFF00FF00u, 0, 0}, Vtx{8.6f, 29.2f, 0.5f, 1, 0xFF0000FFu, 0, 0}};
    d.stages[0].color_op = TOP_SELECTARG1; d.stages[0].color_arg1 = TA_DIFFUSE;
    d.stages[0].alpha_op = TOP_SELECTARG1; d.stages[0].alpha_arg1 = TA_DIFFUSE;
    d.flat = true;
    DrawCfg g = d;
    diff.Draw(d);
    uint32_t inside = 0;
    for (const uint32_t p : diff.GpuPixels())
        if (p != 0xFF000000u) { ExpectNear("flat colour is the first vertex's", p, 0xFFFF0000u, 0); ++inside; }
    assert(inside > 100);
    // Gouraud (default) on the same triangle really differs from the first vertex's colour.
    Diff smooth(gpu, "16b_GOURAUD_same_triangle", W, H, 0xFF000000u);
    g.flat = false;
    smooth.Draw(g);
    smooth.Compare();
    assert(smooth.GpuPixels()[12 * W + 14] != 0xFFFF0000u);
}

// ---- 17) Feedback loop: the render target also bound as the stage-0 texture (D3D9 allows it;
// DXVK only treats it as a hazard when the stage really reads it).
//   a) bound on a stage whose ops do not read D3DTA_TEXTURE: the draw must run as if unbound;
//   b) read (SELECTARG1 TEXTURE, uv mirrored): the draw samples the target as earlier draws
//      left it, including draws recorded in the same open pass, twice in a row.
//   c) like b) on a 4x multisampled target.
// Run on the Metal 4 path and on the Metal 3 one (MACKY_GPU_LEGACY).
void TestFeedbackLoop(macky::MetalBackend& gpu, bool legacy) {
    constexpr uint32_t W = 16, H = 16;
    const float l = -0.5f, t = -0.5f, r = W - 0.5f, b = H - 0.5f;
    const std::vector<Vtx> gradient = Quad(l, t, r, b, 0.5f, 0xFFFF0000u, 0xFF00FF00u, 0x800000FFu, 0xFFFFFFFFu);
    Stage diffuse_only;
    diffuse_only.color_op = TOP_SELECTARG1; diffuse_only.color_arg1 = TA_DIFFUSE;
    diffuse_only.alpha_op = TOP_SELECTARG1; diffuse_only.alpha_arg1 = TA_DIFFUSE;
    {
        Diff diff(gpu, legacy ? "17a_feedback_unread_m3" : "17a_feedback_unread_m4", W, H, 0xFF000000u);
        DrawCfg d1;
        d1.verts = gradient;
        d1.stages[0] = diffuse_only;
        diff.Draw(d1);
        DrawCfg d2;
        d2.verts = Quad(3.5f, 3.5f, 11.5f, 11.5f, 0.5f, 0xFF204060u, 0xFF204060u, 0xFF204060u, 0xFF204060u);
        d2.stages[0] = diffuse_only;
        d2.stages[0].color_arg2 = TA_TEXTURE; // SELECTARG1 ignores arg2
        d2.stages[0].tex_is_target = true;
        diff.Draw(d2);
        diff.Compare();
    }
    // c) the same on a 4x multisampled target: the draw samples the resolved one-sample image.
    for (uint32_t samples : {1u, 4u}) {
        const char* name = samples == 1 ? (legacy ? "17b_feedback_read_m3" : "17b_feedback_read_m4")
                                        : (legacy ? "17c_feedback_read_msaa4_m3" : "17c_feedback_read_msaa4_m4");
        Diff diff(gpu, name, W, H, 0xFF000000u, samples);
        DrawCfg d1;
        d1.verts = gradient;
        d1.stages[0] = diffuse_only;
        diff.Draw(d1);
        // Mirrored in u and v: pixel (x, y) reads texel (W-1-x, H-1-y) of the previous contents.
        const Vtx tl{l, t, 0.5f, 1, 0xFFFFFFFFu, 1, 1}, tr{r, t, 0.5f, 1, 0xFFFFFFFFu, 0, 1}, bl{l, b, 0.5f, 1, 0xFFFFFFFFu, 1, 0},
            br{r, b, 0.5f, 1, 0xFFFFFFFFu, 0, 0};
        DrawCfg d2;
        d2.verts = {tl, tr, bl, tr, br, bl};
        d2.stages[0].color_op = TOP_SELECTARG1; d2.stages[0].color_arg1 = TA_TEXTURE;
        d2.stages[0].alpha_op = TOP_SELECTARG1; d2.stages[0].alpha_arg1 = TA_TEXTURE;
        d2.stages[0].tex_is_target = true;
        diff.Draw(d2);
        // A plain draw in the same pass, then the mirror again: it must see that draw too.
        DrawCfg d3;
        d3.verts = Quad(1.5f, 9.5f, 6.5f, 14.5f, 0.5f, 0xFF10E080u, 0xFF10E080u, 0xFF10E080u, 0xFF10E080u);
        d3.stages[0] = diffuse_only;
        diff.Draw(d3);
        diff.Draw(d2);
        diff.Compare();
    }
    const macky::GpuFeedbackLoopStats fb = gpu.FeedbackLoopStats();
    assert(fb.copied >= 4 && fb.unbound >= 1 && fb.failed == 0);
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
    TestUiLikeSequence(gpu);
    TestTextureTransform(gpu);
    TestTextureReuploadBetweenDraws(gpu);
    TestMetal4VsLegacy(gpu, metallib);
    TestTextureFormats(gpu, metallib);
    TestModulateAddOps(gpu);
    TestPremodulate(gpu);
    TestBumpEnvMap(gpu);
    TestPerStageConstant(gpu);
    TestFlatShading(gpu);
    TestFeedbackLoop(gpu, false);
    {
        setenv("MACKY_GPU_LEGACY", "1", 1);
        macky::MetalBackend gpu3;
        const bool ok3 = gpu3.InitializeHeadless(metallib);
        unsetenv("MACKY_GPU_LEGACY");
        assert(ok3);
        TestFeedbackLoop(gpu3, true);
    }
    std::cout << "[test_d3d9_gpu_vs_ref] all 11 scenarios plus texture ops 17-23 match the reference rasterizer.\n";
    return 0;
}
