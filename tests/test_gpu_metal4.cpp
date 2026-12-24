// render_core/gpu/ on a real Metal 4 GPU (headless): device, MTL4Compiler, argument tables,
// clear via loadAction, ring buffer, sampler lodBias, readback, deferred Destroy and ring reuse;
// border colors, sRGB views, GenerateMipmaps, cube textures, dynamic raster state, occlusion
// queries, MTL4Archive round trip and GpuPresenter on a CAMetalLayer.

#undef NDEBUG
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include <objc/message.h>
#include <objc/runtime.h>
#include <sys/stat.h>
#include <unistd.h>

#include "macky/dxgi/dxgi_device.hpp"
#include "macky/gpu/gpu_device.hpp"
#include "macky/gpu/gpu_presenter.hpp"

#include <chrono>

using namespace macky::gpu;

namespace {

const char* kMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VIn  { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };
struct VOut { float4 pos [[position]]; float2 uv; };
struct CB   { float4 color; float4 offset; };

vertex VOut vs_main(VIn in [[stage_in]], constant CB& cb [[buffer(0)]]) {
    VOut o;
    o.pos = float4(in.pos + cb.offset.xy, 0.0, 1.0);
    o.uv = in.uv;
    return o;
}

// Red from the ring constant buffer, green/blue from the texture.
fragment float4 ps_main(VOut in [[stage_in]], constant CB& cb [[buffer(0)]],
                        texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float4 c = t.sample(s, in.uv);
    return float4(cb.color.r, c.g, c.b, 1.0);
}
)MSL";

struct CB {
    float color[4];
    float offset[4];
};

struct Vertex {
    float pos[2];
    float uv[2];
};

constexpr uint32_t kRt = 64;

uint32_t Pixel(const std::vector<uint32_t>& img, uint32_t x, uint32_t y) { return img[y * kRt + x]; }

// Fullscreen triangle from vertex_id (no vertex buffer). cb.a.x = depth, cb.a.y > 0.5 mirrors X
// (reverses the winding); cb.b = sample coordinate (2D uv or cube direction).
const char* kMsl2 = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct FOut { float4 pos [[position]]; };
struct FCB  { float4 a; float4 b; };

vertex FOut vs_full(uint vid [[vertex_id]], constant FCB& cb [[buffer(0)]]) {
    float2 p = float2(float((vid << 1) & 2u), float(vid & 2u)) * float2(2.0, -2.0) + float2(-1.0, 1.0);
    if (cb.a.y > 0.5) p.x = -p.x;
    FOut o;
    o.pos = float4(p, cb.a.x, 1.0);
    return o;
}
fragment float4 ps_flat(FOut in [[stage_in]]) { return float4(1.0); }
fragment float4 ps_tex2d(FOut in [[stage_in]], constant FCB& cb [[buffer(0)]],
                         texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, cb.b.xy);
}
fragment float4 ps_cube(FOut in [[stage_in]], constant FCB& cb [[buffer(0)]],
                        texturecube<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, cb.b.xyz);
}
)MSL";

struct FCB {
    float a[4];
    float b[4];
};

uint64_t BindFcb(GpuCommandList* cl, float z, bool mirror, float b0, float b1, float b2) {
    GpuAllocation a = cl->Ring().Allocate(sizeof(FCB));
    const FCB v = {{z, mirror ? 1.0f : 0.0f, 0.0f, 0.0f}, {b0, b1, b2, 0.0f}};
    std::memcpy(a.cpu, &v, sizeof(v));
    cl->SetBuffer(kStageVertex | kStageFragment, 0, a.gpu_address);
    return a.gpu_address;
}

void BeginPass(GpuCommandList* cl, GpuTexture* rt, GpuTexture* depth = nullptr, bool clear = true) {
    GpuRenderPassDesc rp;
    rp.color_count = 1;
    rp.color[0].tex = rt;
    rp.color[0].clear = clear;
    rp.depth_stencil = depth;
    rp.clear_depth = clear;
    rp.depth = 1.0f;
    cl->BeginRenderPass(rp);
    const float vp[6] = {0.0f, 0.0f, float(rt->desc.width), float(rt->desc.height), 0.0f, 1.0f};
    cl->SetViewport(vp);
    cl->SetScissor(0, 0, rt->desc.width, rt->desc.height);
}

GpuPipelineDesc FullPd(uint64_t ps, GpuFormat color, GpuFormat depth = GpuFormat::Invalid) {
    GpuPipelineDesc pd;
    pd.vertex_shader = HashBytesFnv1a("vs_full", 7);
    pd.fragment_shader = ps;
    pd.color_count = 1;
    pd.color[0].format = color;
    pd.depth_stencil_format = depth;
    return pd;
}

bool Near(float v, float want, float tol) { return std::fabs(v - want) <= tol; }

struct Rgba { float r, g, b, a; };

// Renders one frame: clear blue, triangle with `sampler`, readback into `out`.
// Returns the first ring allocation of the frame.
GpuAllocation RenderFrame(GpuDevice& dev, GpuPipeline* pso, GpuTexture* rt, GpuTexture* tex,
                          const GpuSampler* sampler, GpuBuffer* vb, std::vector<uint32_t>& out,
                          GpuTimeline* timeline) {
    dev.BeginFrame();
    GpuCommandList* cl = dev.BeginCommandList();
    assert(cl);

    GpuAllocation cb = cl->Ring().Allocate(sizeof(CB));
    assert(cb.cpu && cb.gpu_address && (cb.gpu_address % 256) == 0);
    const CB cbv = {{1.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f, 0.0f}};
    std::memcpy(cb.cpu, &cbv, sizeof(cbv));

    GpuRenderPassDesc rp;
    rp.color_count = 1;
    rp.color[0].tex = rt;
    rp.color[0].clear = true;
    rp.color[0].rgba[0] = 0.0f;
    rp.color[0].rgba[1] = 0.0f;
    rp.color[0].rgba[2] = 1.0f;
    rp.color[0].rgba[3] = 1.0f;
    cl->BeginRenderPass(rp);
    cl->SetPipeline(pso);
    const float vp[6] = {0.0f, 0.0f, float(kRt), float(kRt), 0.0f, 1.0f};
    cl->SetViewport(vp);
    cl->SetScissor(0, 0, kRt, kRt);
    cl->SetVertexBuffer(0, vb->gpu_address, sizeof(Vertex));
    cl->SetBuffer(kStageVertex | kStageFragment, 0, cb.gpu_address);
    cl->SetTexture(kStageFragment, 0, tex);
    cl->SetSampler(kStageFragment, 0, sampler);
    cl->Draw(0, 3);
    cl->EndRenderPass();
    cl->ReadbackTexture(rt, out.data(), kRt * sizeof(uint32_t));

    *timeline = dev.Submit(cl);
    assert(*timeline > 0);
    return cb;
}

} // namespace

int main() {
    std::unique_ptr<GpuDevice> dev = GpuDevice::Create();
    if (!dev) {
        std::printf("[test_gpu_metal4] no Metal 4 device: skipped\n");
        return 0;
    }

    // 1) Real Apple Silicon device.
    const std::string name = dev->Name();
    std::printf("[test_gpu_metal4] device: %s, working set %.1f GB, BC %s\n", name.c_str(),
                double(dev->RecommendedWorkingSet()) / (1024.0 * 1024.0 * 1024.0), dev->SupportsBC() ? "yes" : "no");
    assert(name.find("Apple") != std::string::npos);
    assert(dev->RecommendedWorkingSet() > 0);
    assert(dev->CompletedValue() == 0);

    // 2) MTL4Compiler: VS + PS and a pipeline.
    GpuCompiler& comp = dev->Compiler();
    const uint64_t vs_hash = HashBytesFnv1a("vs_main", 7);
    const uint64_t ps_hash = HashBytesFnv1a("ps_main", 7);
    GpuShader* vs = comp.CompileMsl(kMsl, "vs_main", vs_hash);
    GpuShader* ps = comp.CompileMsl(kMsl, "ps_main", ps_hash);
    assert(vs && ps && vs != ps);
    assert(comp.CompileMsl(kMsl, "vs_main", vs_hash) == vs);   // cached by hash
    assert(comp.CompileMsl("not msl", "nope", 0x1234) == nullptr);

    GpuPipelineDesc pd;
    pd.vertex_shader = vs_hash;
    pd.fragment_shader = ps_hash;
    pd.color_count = 1;
    pd.color[0].format = GpuFormat::BGRA8;
    pd.layout.attr_count = 2;
    pd.layout.attrs[0] = {0, 0, GpuVertexFormat::Float2, 0, 0, 0};
    pd.layout.attrs[1] = {1, 0, GpuVertexFormat::Float2, 0, 8, 0};
    pd.layout.strides[0] = sizeof(Vertex);
    pd.layout.stream_mask = 1;
    GpuPipeline* pso = comp.GetPipeline(pd);
    assert(pso);
    assert(comp.GetPipeline(pd) == pso);
    assert(comp.PrecompiledCount() == 1);

    // 3) Resources: RT BGRA8 64x64, 4x4 texture with 2 mips, vertex buffer.
    GpuTextureDesc rtd;
    rtd.format = GpuFormat::BGRA8;
    rtd.width = rtd.height = kRt;
    rtd.usage = kUsageRenderTarget | kUsageSampled;
    GpuTexture* rt = dev->CreateTexture(rtd);
    assert(rt && rt->resource_id);

    GpuTextureDesc td;
    td.format = GpuFormat::BGRA8;
    td.width = td.height = 4;
    td.mip_levels = 2;
    GpuTexture* tex = dev->CreateTexture(td);
    assert(tex && tex->resource_id);

    GpuBuffer* vb = dev->CreateBuffer(3 * sizeof(Vertex), true);
    assert(vb && vb->cpu && vb->gpu_address);
    const Vertex tri[3] = {{{-0.5f, -0.5f}, {0.0f, 1.0f}}, {{0.5f, -0.5f}, {1.0f, 1.0f}}, {{0.0f, 0.5f}, {0.5f, 0.0f}}};
    std::memcpy(vb->cpu, tri, sizeof(tri));

    // lod_bias = +8 forces mip 1 (green) on a magnified 4x4 texture; without bias, mip 0 (blue).
    GpuSamplerDesc sd;
    sd.u = sd.v = GpuAddress::ClampToEdge;
    sd.mag = sd.min = GpuFilter::Nearest;
    sd.mip = GpuMipFilter::Nearest;
    sd.lod_bias = 8.0f;
    GpuSampler* biased = dev->GetSampler(sd);
    assert(biased && biased->resource_id);
    assert(dev->GetSampler(sd) == biased);
    GpuSamplerDesc sd0 = sd;
    sd0.lod_bias = 0.0f;
    GpuSampler* unbiased = dev->GetSampler(sd0);
    assert(unbiased && unbiased != biased);

    GpuDepthStencilDesc dsd;
    assert(dev->GetDepthStencil(dsd) && dev->GetDepthStencil(dsd) == dev->GetDepthStencil(dsd));

    // Upload both mips through the ring (BGRA bytes in memory: B, G, R, A).
    uint64_t first_block = 0;
    GpuRingBuffer* ring = nullptr;
    {
        dev->BeginFrame();
        GpuCommandList* cl = dev->BeginCommandList();
        const uint32_t kBlue = 0xFF0000FFu;    // A=FF R=00 G=00 B=FF
        const uint32_t kGreen = 0xFF00FF00u;   // A=FF R=00 G=FF B=00
        GpuAllocation m0 = cl->Ring().Allocate(4 * 4 * 4);
        GpuAllocation m1 = cl->Ring().Allocate(2 * 2 * 4);
        assert(m1.gpu_address == m0.gpu_address + 256);   // 256 B alignment inside the block
        first_block = m0.gpu_address;
        ring = &cl->Ring();
        assert(ring->BlockCount() == 1 && ring->FreeBlockCount() == 0);
        for (int i = 0; i < 16; ++i) static_cast<uint32_t*>(m0.cpu)[i] = kBlue;
        for (int i = 0; i < 4; ++i) static_cast<uint32_t*>(m1.cpu)[i] = kGreen;
        cl->UploadTexture(tex, 0, 0, m0, 4 * 4, 0);
        cl->UploadTexture(tex, 1, 0, m1, 2 * 4, 0);
        const GpuTimeline t = dev->Submit(cl);
        dev->Wait(t);
        assert(dev->CompletedValue() >= t);
        assert(ring->FreeBlockCount() == 1);   // recycled by timeline after Wait()
    }
    assert(dev->Compiler().PrecompiledCount() == 1);

    // 4) Frame 1: clear blue, triangle, readback. Also destroy a buffer while recording.
    GpuBuffer* doomed = dev->CreateBuffer(1024, false);
    assert(doomed && doomed->gpu_address && !doomed->cpu);
    dev->Destroy(doomed);
    assert(dev->PendingDestroyCount() == 1);

    std::vector<uint32_t> img(kRt * kRt, 0);
    GpuTimeline t1 = 0;
    GpuAllocation a1 = RenderFrame(*dev, pso, rt, tex, biased, vb, img, &t1);
    assert(dev->PendingDestroyCount() == 1);   // still deferred until the GPU passes t1
    assert(a1.gpu_address == first_block);     // ring block reused after the upload Wait()
    assert(ring->BlockCount() == 1);
    dev->Wait(t1);
    assert(dev->CompletedValue() >= t1);
    assert(dev->PendingDestroyCount() == 0);

    // Background: clear via loadAction (BGRA8 little-endian word = 0xAARRGGBB).
    const uint32_t kClearBlue = 0xFF0000FFu;
    assert(Pixel(img, 0, 0) == kClearBlue);
    assert(Pixel(img, kRt - 1, 0) == kClearBlue);
    assert(Pixel(img, 0, kRt - 1) == kClearBlue);
    assert(Pixel(img, kRt - 1, kRt - 1) == kClearBlue);
    // Triangle center: R from the ring CB, G from mip 1 (lod_bias) -> exact yellow.
    const uint32_t center = Pixel(img, kRt / 2, kRt / 2);
    std::printf("[test_gpu_metal4] frame 1: corner %08X center %08X\n", Pixel(img, 0, 0), center);
    assert(center == 0xFFFFFF00u);

    // 5) Frame 2 without lod_bias: mip 0 (blue) proves the bias lives in the sampler.
    //    The ring block is recycled again after Wait() and no new block is created.
    assert(ring->FreeBlockCount() == 1);
    std::vector<uint32_t> img2(kRt * kRt, 0);
    GpuTimeline t2 = 0;
    GpuAllocation a2 = RenderFrame(*dev, pso, rt, tex, unbiased, vb, img2, &t2);
    assert(t2 > t1);
    assert(a2.gpu_address == first_block);
    dev->Wait(t2);
    const uint32_t center2 = Pixel(img2, kRt / 2, kRt / 2);
    std::printf("[test_gpu_metal4] frame 2: corner %08X center %08X\n", Pixel(img2, 0, 0), center2);
    assert(Pixel(img2, 0, 0) == kClearBlue);
    assert(center2 == 0xFFFF00FFu);   // R from CB, B from mip 0
    assert(ring->BlockCount() == 1 && ring->FreeBlockCount() == 1);

    // 6) Oversized ring allocation gets a dedicated block that is released, not recycled.
    {
        dev->BeginFrame();
        GpuCommandList* cl = dev->BeginCommandList();
        GpuAllocation big = cl->Ring().Allocate(GpuRingBuffer::kBlockSize + 1);
        assert(big.cpu && big.gpu_address);
        assert(ring->BlockCount() == 2);
        GpuTexture* tmp = dev->CreateTexture(td);
        dev->Destroy(tmp);
        const GpuTimeline t = dev->Submit(cl);
        dev->Wait(t);
        assert(ring->BlockCount() == 1);
        assert(dev->PendingDestroyCount() == 0);
    }

    // ---- 7) Second shader set: fullscreen triangle helpers -------------------------------------
    const uint64_t h_vs_full = HashBytesFnv1a("vs_full", 7);
    const uint64_t h_flat = HashBytesFnv1a("ps_flat", 7);
    const uint64_t h_tex2d = HashBytesFnv1a("ps_tex2d", 8);
    const uint64_t h_cube = HashBytesFnv1a("ps_cube", 7);
    assert(comp.CompileMsl(kMsl2, "vs_full", h_vs_full));
    assert(comp.CompileMsl(kMsl2, "ps_flat", h_flat));
    assert(comp.CompileMsl(kMsl2, "ps_tex2d", h_tex2d));
    assert(comp.CompileMsl(kMsl2, "ps_cube", h_cube));

    GpuTextureDesc fd;   // float target: exact linear values
    fd.format = GpuFormat::RGBA32Float;
    fd.width = fd.height = 4;
    fd.usage = kUsageRenderTarget;
    GpuTexture* frt = dev->CreateTexture(fd);
    assert(frt);
    GpuPipeline* pso_tex_f = comp.GetPipeline(FullPd(h_tex2d, GpuFormat::RGBA32Float));
    GpuPipeline* pso_cube_f = comp.GetPipeline(FullPd(h_cube, GpuFormat::RGBA32Float));
    assert(pso_tex_f && pso_cube_f);

    // Samples `tex` at (b0, b1, b2) with `smp` and returns texel (0,0) of the float target.
    auto sample = [&](GpuPipeline* pso, const GpuTexture* tex, const GpuSampler* smp, bool srgb, float b0,
                      float b1, float b2) {
        std::vector<Rgba> out(fd.width * fd.height);
        dev->BeginFrame();
        GpuCommandList* cl = dev->BeginCommandList();
        BeginPass(cl, frt);
        cl->SetPipeline(pso);
        BindFcb(cl, 0.0f, false, b0, b1, b2);
        cl->SetTexture(kStageFragment, 0, tex, srgb);
        cl->SetSampler(kStageFragment, 0, smp);
        cl->Draw(0, 3);
        cl->EndRenderPass();
        cl->ReadbackTexture(frt, out.data(), fd.width * sizeof(Rgba));
        dev->Wait(dev->Submit(cl));
        return out[0];
    };

    // ---- 8) border_rgba is RGBA with R in the low byte ------------------------------------------
    {
        GpuSamplerDesc bd;
        bd.u = bd.v = GpuAddress::ClampToBorder;
        bd.mag = bd.min = GpuFilter::Nearest;
        struct Case { uint32_t rgba; Rgba want; } cases[] = {
            {0xFFFFFFFFu, {1, 1, 1, 1}},   // opaque white
            {0xFF000000u, {0, 0, 0, 1}},   // opaque black (A = byte 3)
            {0x00000000u, {0, 0, 0, 0}},   // transparent black
            {0x000000FFu, {0, 0, 0, 0}},   // R = FF but A = 0: transparent, not opaque blue/red
        };
        for (const Case& c : cases) {
            bd.border_rgba = c.rgba;
            const Rgba v = sample(pso_tex_f, tex, dev->GetSampler(bd), false, -0.5f, 0.5f, 0.0f);
            std::printf("[test_gpu_metal4] border %08X -> %.2f %.2f %.2f %.2f\n", c.rgba, v.r, v.g, v.b, v.a);
            assert(v.r == c.want.r && v.g == c.want.g && v.b == c.want.b && v.a == c.want.a);
        }
    }

    GpuSamplerDesc pt;   // point sampler, clamp
    pt.u = pt.v = pt.w = GpuAddress::ClampToEdge;
    pt.mag = pt.min = GpuFilter::Nearest;
    const GpuSampler* point = dev->GetSampler(pt);

    // ---- 9) srgb_view: 0x80 sampled through the sRGB view decodes to ~0.216 ------------------
    {
        GpuTextureDesc sd;
        sd.format = GpuFormat::BGRA8;
        sd.width = sd.height = 4;
        sd.srgb_view = true;
        GpuTexture* st = dev->CreateTexture(sd);
        assert(st && st->srgb_resource_id && st->srgb_resource_id != st->resource_id);
        GpuTextureDesc bad = sd;
        bad.format = GpuFormat::RGBA16Float;
        assert(dev->CreateTexture(bad) == nullptr);   // no sRGB variant
        GpuTextureDesc plain = sd;
        plain.srgb_view = false;
        GpuTexture* pl = dev->CreateTexture(plain);
        assert(pl && pl->srgb_resource_id == 0);

        dev->BeginFrame();
        GpuCommandList* cl = dev->BeginCommandList();
        GpuAllocation px = cl->Ring().Allocate(16 * 4);
        for (int i = 0; i < 16; ++i) static_cast<uint32_t*>(px.cpu)[i] = 0xFF808080u;
        cl->UploadTexture(st, 0, 0, px, 4 * 4, 0);
        dev->Wait(dev->Submit(cl));

        const Rgba lin = sample(pso_tex_f, st, point, true, 0.5f, 0.5f, 0.0f);
        const Rgba raw = sample(pso_tex_f, st, point, false, 0.5f, 0.5f, 0.0f);
        std::printf("[test_gpu_metal4] srgb view %.4f, unorm %.4f\n", lin.r, raw.r);
        assert(Near(lin.r, 0.2158f, 0.002f) && Near(lin.g, 0.2158f, 0.002f) && Near(lin.b, 0.2158f, 0.002f));
        assert(lin.a == 1.0f);
        assert(Near(raw.r, 128.0f / 255.0f, 0.001f));
        dev->Destroy(st);
        dev->Destroy(pl);
    }

    // ---- 10) GenerateMipmaps: 4x4 checker rows -> grey mips -----------------------------------
    {
        GpuTextureDesc md;
        md.format = GpuFormat::BGRA8;
        md.width = md.height = 4;
        md.mip_levels = 3;
        GpuTexture* mt = dev->CreateTexture(md);
        assert(mt);
        uint32_t mip1[4] = {}, mip2[1] = {};
        dev->BeginFrame();
        GpuCommandList* cl = dev->BeginCommandList();
        GpuAllocation px = cl->Ring().Allocate(16 * 4);
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 4; ++x) static_cast<uint32_t*>(px.cpu)[y * 4 + x] = (y & 1) ? 0xFF000000u : 0xFFFFFFFFu;
        cl->UploadTexture(mt, 0, 0, px, 4 * 4, 0);
        cl->GenerateMipmaps(mt);
        cl->ReadbackTexture(mt, mip1, 2 * 4, 1);
        cl->ReadbackTexture(mt, mip2, 4, 2);
        dev->Wait(dev->Submit(cl));
        std::printf("[test_gpu_metal4] mips: mip1 %08X mip2 %08X\n", mip1[0], mip2[0]);
        auto grey = [](uint32_t c) {
            const uint32_t r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
            return (c >> 24) == 0xFF && r >= 0x7E && r <= 0x81 && g == r && b == r;
        };
        for (uint32_t c : mip1) assert(grey(c));
        assert(grey(mip2[0]));
        dev->Destroy(mt);
    }

    // ---- 11) Cube: 6 faces uploaded, read back and sampled by direction -------------------------
    {
        GpuTextureDesc cd;
        cd.type = GpuTextureType::Cube;
        cd.format = GpuFormat::BGRA8;
        cd.width = cd.height = 4;
        GpuTexture* cube = dev->CreateTexture(cd);
        assert(cube);
        GpuTextureDesc nonsq = cd;
        nonsq.height = 2;
        assert(dev->CreateTexture(nonsq) == nullptr);
        // Face i gets blue = 40 * (i + 1) so every face is distinct.
        uint32_t back[6][16] = {};
        dev->BeginFrame();
        GpuCommandList* cl = dev->BeginCommandList();
        for (uint32_t f = 0; f < 6; ++f) {
            GpuAllocation px = cl->Ring().Allocate(16 * 4);
            for (int i = 0; i < 16; ++i) static_cast<uint32_t*>(px.cpu)[i] = 0xFF000000u | (40u * (f + 1));
            cl->UploadTexture(cube, 0, f, px, 4 * 4, 0);
        }
        for (uint32_t f = 0; f < 6; ++f) cl->ReadbackTexture(cube, back[f], 4 * 4, 0, f);
        dev->Wait(dev->Submit(cl));
        for (uint32_t f = 0; f < 6; ++f)
            for (uint32_t c : back[f]) assert(c == (0xFF000000u | (40u * (f + 1))));
        const float dirs[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
        for (uint32_t f = 0; f < 6; ++f) {
            const Rgba v = sample(pso_cube_f, cube, point, false, dirs[f][0], dirs[f][1], dirs[f][2]);
            assert(Near(v.b, 40.0f * (f + 1) / 255.0f, 0.001f) && v.r == 0.0f && v.a == 1.0f);
        }
        std::printf("[test_gpu_metal4] cube: 6 faces OK\n");
        dev->Destroy(cube);
    }

    // ---- 12) SetRasterState: cull Back drops the reversed triangle; blend color -----------------
    {
        GpuPipeline* flat = comp.GetPipeline(FullPd(h_flat, GpuFormat::BGRA8));
        assert(flat);
        auto draw = [&](GpuCull cull, GpuWinding front, bool mirror) {
            std::vector<uint32_t> out(kRt * kRt, 0);
            dev->BeginFrame();
            GpuCommandList* cl = dev->BeginCommandList();
            BeginPass(cl, rt);
            cl->SetPipeline(flat);
            cl->SetRasterState(cull, front, 0.0f, 0.0f, false);
            BindFcb(cl, 0.0f, mirror, 0, 0, 0);
            cl->Draw(0, 3);
            cl->EndRenderPass();
            cl->ReadbackTexture(rt, out.data(), kRt * 4);
            dev->Wait(dev->Submit(cl));
            return Pixel(out, kRt / 2, kRt / 2);
        };
        // The unmirrored triangle (-1,1) (3,1) (-1,-3) is clockwise on screen.
        assert(draw(GpuCull::None, GpuWinding::Clockwise, true) == 0xFFFFFFFFu);
        assert(draw(GpuCull::Back, GpuWinding::Clockwise, false) == 0xFFFFFFFFu);   // front face kept
        assert(draw(GpuCull::Back, GpuWinding::Clockwise, true) == 0x00000000u);    // reversed: culled
        assert(draw(GpuCull::Back, GpuWinding::CounterClockwise, true) == 0xFFFFFFFFu);
        assert(draw(GpuCull::Front, GpuWinding::Clockwise, false) == 0x00000000u);

        // Blend color: out = src * constant (BlendColor) -> 0.25 / 0.5 / 0.75.
        GpuPipelineDesc bpd = FullPd(h_flat, GpuFormat::BGRA8);
        bpd.color[0].blend_enable = 1;
        bpd.color[0].src_rgb = GpuBlendFactor::BlendColor;
        bpd.color[0].dst_rgb = GpuBlendFactor::Zero;
        bpd.color[0].src_alpha = GpuBlendFactor::BlendAlpha;
        bpd.color[0].dst_alpha = GpuBlendFactor::Zero;
        GpuPipeline* bl = comp.GetPipeline(bpd);
        assert(bl);
        std::vector<uint32_t> out(kRt * kRt, 0);
        dev->BeginFrame();
        GpuCommandList* cl = dev->BeginCommandList();
        BeginPass(cl, rt);
        cl->SetPipeline(bl);
        const float bc[4] = {0.25f, 0.5f, 0.75f, 1.0f};
        cl->SetBlendColor(bc);
        BindFcb(cl, 0.0f, false, 0, 0, 0);
        cl->Draw(0, 3);
        cl->EndRenderPass();
        cl->ReadbackTexture(rt, out.data(), kRt * 4);
        dev->Wait(dev->Submit(cl));
        const uint32_t c = Pixel(out, 3, 3);
        std::printf("[test_gpu_metal4] raster: cull OK, blend color %08X\n", c);
        assert(c == 0xFF4080BFu);   // A=FF R=0x40 G=0x80 B=0xBF
    }

    // ---- 13) Occlusion queries: visible quad counts every pixel, hidden quad counts zero --------
    {
        GpuTextureDesc dd;
        dd.format = GpuFormat::D32Float;
        dd.width = dd.height = kRt;
        dd.usage = kUsageRenderTarget;
        GpuTexture* depth = dev->CreateTexture(dd);
        assert(depth);
        GpuPipeline* flat_d = comp.GetPipeline(FullPd(h_flat, GpuFormat::BGRA8, GpuFormat::D32Float));
        assert(flat_d);
        GpuDepthStencilDesc wr;
        wr.depth_test = wr.depth_write = true;
        wr.depth_compare = GpuCompare::Less;
        GpuDepthStencilDesc ro = wr;
        ro.depth_write = false;
        GpuDepthStencilState* ds_wr = dev->GetDepthStencil(wr);
        GpuDepthStencilState* ds_ro = dev->GetDepthStencil(ro);

        dev->BeginFrame();
        GpuCommandList* cl = dev->BeginCommandList();
        BeginPass(cl, rt, depth);
        cl->SetPipeline(flat_d);
        cl->SetDepthStencil(ds_wr, 0, 0);
        BindFcb(cl, 0.5f, false, 0, 0, 0);   // occluder at z = 0.5
        cl->Draw(0, 3);
        cl->SetDepthStencil(ds_ro, 0, 0);
        cl->BeginOcclusionQuery(7);
        BindFcb(cl, 0.2f, false, 0, 0, 0);   // in front
        cl->Draw(0, 3);
        cl->EndOcclusionQuery();
        cl->BeginOcclusionQuery(8);
        BindFcb(cl, 0.8f, false, 0, 0, 0);   // behind
        cl->Draw(0, 3);
        cl->EndOcclusionQuery();
        cl->BeginOcclusionQuery(9);          // spans two render passes
        BindFcb(cl, 0.2f, false, 0, 0, 0);
        cl->Draw(0, 3);
        cl->EndRenderPass();
        BeginPass(cl, rt, depth, false);
        cl->SetPipeline(flat_d);
        cl->SetDepthStencil(ds_ro, 0, 0);
        BindFcb(cl, 0.2f, false, 0, 0, 0);
        cl->Draw(0, 3);
        cl->EndOcclusionQuery();
        cl->EndRenderPass();
        uint64_t n = 0;
        assert(!dev->ReadOcclusionResult(7, &n));   // not submitted yet
        dev->Wait(dev->Submit(cl));
        uint64_t vis = 0, hid = 1, span = 0;
        assert(dev->ReadOcclusionResult(7, &vis));
        assert(dev->ReadOcclusionResult(8, &hid));
        assert(dev->ReadOcclusionResult(9, &span));
        assert(!dev->ReadOcclusionResult(10, &n));   // never issued
        std::printf("[test_gpu_metal4] occlusion: visible %llu hidden %llu two passes %llu\n",
                    static_cast<unsigned long long>(vis), static_cast<unsigned long long>(hid),
                    static_cast<unsigned long long>(span));
        assert(vis == uint64_t(kRt) * kRt);
        assert(hid == 0);
        assert(span == 2ull * kRt * kRt);
        dev->Destroy(depth);
    }

    // ---- 13b) Pipeline without a fragment shader (depth prepass, shadow map): the depth is written ----
    {
        GpuTextureDesc dd;
        dd.format = GpuFormat::D32Float;
        dd.width = dd.height = kRt;
        dd.usage = kUsageRenderTarget;
        GpuTexture* depth = dev->CreateTexture(dd);
        assert(depth);
        GpuPipelineDesc only;
        only.vertex_shader = h_vs_full;
        only.depth_stencil_format = GpuFormat::D32Float;
        GpuPipeline* depth_only = comp.GetPipeline(only);
        assert(depth_only);
        GpuDepthStencilDesc wr;
        wr.depth_test = wr.depth_write = true;
        wr.depth_compare = GpuCompare::Less;
        dev->BeginFrame();
        GpuCommandList* cl = dev->BeginCommandList();
        GpuRenderPassDesc rp;
        rp.depth_stencil = depth;
        rp.clear_depth = true;
        rp.depth = 1.0f;
        cl->BeginRenderPass(rp);
        const float vp[6] = {0.0f, 0.0f, float(kRt), float(kRt), 0.0f, 1.0f};
        cl->SetViewport(vp);
        cl->SetScissor(0, 0, kRt, kRt);
        cl->SetPipeline(depth_only);
        cl->SetDepthStencil(dev->GetDepthStencil(wr), 0, 0);
        BindFcb(cl, 0.25f, false, 0, 0, 0);
        cl->Draw(0, 3);
        cl->EndRenderPass();
        // Read back through the depth test: a colour draw behind the prepass is hidden, one in front is not.
        BeginPass(cl, rt, depth, false);
        cl->SetPipeline(comp.GetPipeline(FullPd(h_flat, GpuFormat::BGRA8, GpuFormat::D32Float)));
        wr.depth_write = false;
        cl->SetDepthStencil(dev->GetDepthStencil(wr), 0, 0);
        cl->BeginOcclusionQuery(11);
        BindFcb(cl, 0.3f, false, 0, 0, 0);
        cl->Draw(0, 3);
        cl->EndOcclusionQuery();
        cl->BeginOcclusionQuery(12);
        BindFcb(cl, 0.2f, false, 0, 0, 0);
        cl->Draw(0, 3);
        cl->EndOcclusionQuery();
        cl->EndRenderPass();
        dev->Wait(dev->Submit(cl));
        uint64_t behind = 1, front = 0;
        assert(dev->ReadOcclusionResult(11, &behind) && dev->ReadOcclusionResult(12, &front));
        std::printf("[test_gpu_metal4] depth-only pipeline: behind %llu, in front %llu\n",
                    static_cast<unsigned long long>(behind), static_cast<unsigned long long>(front));
        assert(behind == 0 && front == uint64_t(kRt) * kRt);
        dev->Destroy(depth);
    }

    // ---- 14) MTL4Archive: SerializeArchive -> OpenArchive on a second device --------------------
    {
        char dir[] = "/tmp/macky_gpu_archive_XXXXXX";
        assert(mkdtemp(dir));
        const std::string path = std::string(dir) + "/pipelines.mtl4archive";
        assert(comp.SerializeArchive(path));
        struct stat st {};
        assert(stat(path.c_str(), &st) == 0 && st.st_size > 0);
        assert(stat((path + ".tmp").c_str(), &st) != 0);   // atomic: no leftover .tmp
        assert(!comp.OpenArchive(std::string(dir) + "/missing.mtl4archive"));

        std::unique_ptr<GpuDevice> dev2 = GpuDevice::Create();
        assert(dev2);
        GpuCompiler& c2 = dev2->Compiler();
        assert(c2.OpenArchive(path) && c2.ArchiveCount() == 1);
        assert(c2.CompileMsl(kMsl, "vs_main", vs_hash) && c2.CompileMsl(kMsl, "ps_main", ps_hash));
        assert(c2.GetPipeline(pd));
        std::printf("[test_gpu_metal4] archive: %lld bytes, hits on reopen %zu\n", static_cast<long long>(st.st_size),
                    c2.ArchiveHitCount());
        assert(c2.ArchiveHitCount() == 1);
        dev2.reset();
        unlink(path.c_str());
        rmdir(dir);
    }

    // ---- 15) GpuPresenter: FitRect and a real CAMetalLayer drawable ----------------------------
    {
        float r[4];
        GpuPresenter::FitRect(64, 64, 320, 240, GpuScale::Integer, r);
        assert(r[0] == 64 && r[1] == 24 && r[2] == 192 && r[3] == 192);
        GpuPresenter::FitRect(64, 64, 320, 240, GpuScale::Nearest, r);
        assert(r[0] == 40 && r[1] == 0 && r[2] == 240 && r[3] == 240);
        GpuPresenter::FitRect(640, 480, 320, 200, GpuScale::Integer, r);   // < 1x: aspect fit
        assert(r[2] == 267 && r[3] == 200 && r[1] == 0);

        GpuPresenter presenter(*dev);
        assert(!presenter.Attach(nullptr));
        assert(!presenter.Present(nullptr, rt, GpuScale::Nearest));

        using MsgId = id (*)(id, SEL);
        struct Size { double w, h; };
        id layer = reinterpret_cast<MsgId>(objc_msgSend)(reinterpret_cast<id>(objc_getClass("CAMetalLayer")),
                                                         sel_registerName("new"));
        assert(layer);
        reinterpret_cast<void (*)(id, SEL, Size)>(objc_msgSend)(layer, sel_registerName("setDrawableSize:"),
                                                                 Size{320.0, 240.0});
        assert(presenter.Attach(layer));
        for (GpuScale sc : {GpuScale::Nearest, GpuScale::Integer, GpuScale::Bilinear}) {
            dev->BeginFrame();
            GpuCommandList* cl = dev->BeginCommandList();
            assert(presenter.Present(cl, rt, sc));
            dev->Wait(dev->Submit(cl));
        }
        std::printf("[test_gpu_metal4] presenter: 3 frames presented\n");

        // SyncInterval reaches displaySyncEnabled; a hidden window skips without a drawable.
        auto vsync = [&] { return reinterpret_cast<bool (*)(id, SEL)>(objc_msgSend)(layer, sel_registerName("displaySyncEnabled")); };
        auto present = [&](uint32_t interval) {
            presenter.SetInterval(interval);
            dev->BeginFrame();
            GpuCommandList* cl = dev->BeginCommandList();
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = presenter.Present(cl, rt, GpuScale::Nearest);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            dev->Wait(dev->Submit(cl));
            return std::make_pair(ok, ms);
        };
        const GpuPresenter::Stats p0 = presenter.GetStats();
        assert(present(0).first && !vsync());   // immediate
        assert(present(1).first && vsync());    // every refresh
        assert(present(3).first && vsync());    // presentAfterMinimumDuration(3 / 60 s)
        presenter.SetWindowHidden(1);
        const auto hidden = present(1);
        assert(!hidden.first && hidden.second < 50.0);
        const GpuPresenter::Stats p1 = presenter.GetStats();
        assert(p1.presented == p0.presented + 3 && p1.skipped_hidden == p0.skipped_hidden + 1);
        presenter.SetWindowHidden(-1);
        assert(present(1).first);
        std::printf("[test_gpu_metal4] presenter: SyncInterval 0 / 1 / 3 and hidden window OK\n");
        reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(layer, sel_registerName("release"));
    }

    // ---- 16) Hidden window detected from AppKit: a layer-backed view (as SDL's Metal view) in a
    // window never ordered front. Main thread: DrawableSource reads the window directly.
    {
        using MsgId = id (*)(id, SEL);
        struct Rect { double x, y, w, h; };
        struct Size { double w, h; };
        id app = reinterpret_cast<MsgId>(objc_msgSend)(reinterpret_cast<id>(objc_getClass("NSApplication")), sel_registerName("sharedApplication"));
        static id g_layer = nil;
        g_layer = reinterpret_cast<MsgId>(objc_msgSend)(reinterpret_cast<id>(objc_getClass("CAMetalLayer")), sel_registerName("new"));
        reinterpret_cast<void (*)(id, SEL, Size)>(objc_msgSend)(g_layer, sel_registerName("setDrawableSize:"), Size{64.0, 64.0});
        Class view_class = objc_allocateClassPair(objc_getClass("NSView"), "MackyTestMetalView", 0);
        class_addMethod(view_class, sel_registerName("makeBackingLayer"),
                        reinterpret_cast<IMP>(+[](id, SEL) -> id { return g_layer; }), "@@:");
        objc_registerClassPair(view_class);
        id win = reinterpret_cast<MsgId>(objc_msgSend)(reinterpret_cast<id>(objc_getClass("NSWindow")), sel_registerName("alloc"));
        win = reinterpret_cast<id (*)(id, SEL, Rect, unsigned long, unsigned long, bool)>(objc_msgSend)(
            win, sel_registerName("initWithContentRect:styleMask:backing:defer:"), Rect{0, 0, 64, 64}, 1ul, 2ul, false);
        if (app && win) {
            reinterpret_cast<void (*)(id, SEL, bool)>(objc_msgSend)(win, sel_registerName("setReleasedWhenClosed:"), false);
            id view = reinterpret_cast<MsgId>(objc_msgSend)(reinterpret_cast<id>(view_class), sel_registerName("alloc"));
            view = reinterpret_cast<id (*)(id, SEL, Rect)>(objc_msgSend)(view, sel_registerName("initWithFrame:"), Rect{0, 0, 64, 64});
            reinterpret_cast<void (*)(id, SEL, bool)>(objc_msgSend)(view, sel_registerName("setWantsLayer:"), true);
            reinterpret_cast<void (*)(id, SEL, id)>(objc_msgSend)(win, sel_registerName("setContentView:"), view);
            GpuPresenter presenter(*dev);
            assert(presenter.Attach(g_layer));
            dev->BeginFrame();
            GpuCommandList* cl = dev->BeginCommandList();
            const bool shown = presenter.Present(cl, rt, GpuScale::Nearest);
            dev->Wait(dev->Submit(cl));
            assert(!shown && presenter.GetStats().skipped_hidden == 1 && presenter.GetStats().presented == 0);
            std::printf("[test_gpu_metal4] presenter: window never shown -> frame skipped without a drawable\n");
        } else {
            std::printf("[test_gpu_metal4] presenter: no window server, hidden-window check skipped\n");
        }
    }

    // ---- 17) DXGI adapter memory, PROVISIONAL (aomretold-mac/docs/vram-analisis.md §6):
    // dedicated = clamp(RAM - 8 GiB, 2 GiB, min(16 GiB, WS - 2 GiB)), shared = WS - dedicated,
    // never the RAM twice, no exact multiple of 4 GiB. LOCAL budget = clamp(RAM - 3 GiB - cpu,
    // max(dedicated, usage + 256 MiB), WS), NON_LOCAL empty.
    {
        using macky::dxgi::AdapterMemory;
        using macky::dxgi::LocalVideoMemoryBudget;
        using macky::dxgi::SplitAdapterMemory;
        constexpr uint64_t GiB = 1ull << 30, MiB = 1ull << 20;
        struct Case { uint64_t ram, ws, dedicated_gib; };
        // recommendedMaxWorkingSetSize of real Macs: 24 GB measured on the M4 Pro (19.07 GiB,
        // vram-analisis.md §6), 16 GB measured 10.7-11.8; the rest ~2/3 of the RAM up to 32 GB, 3/4 above.
        for (const Case c : {Case{8 * GiB, 5461 * MiB, 2}, Case{16 * GiB, 10923 * MiB, 8}, Case{24 * GiB, 19528 * MiB, 16},
                             Case{32 * GiB, 21845 * MiB, 16}, Case{64 * GiB, 48 * GiB, 16}, Case{128 * GiB, 96 * GiB, 16}}) {
            const AdapterMemory m = SplitAdapterMemory(c.ws, c.ram);
            assert(m.dedicated_system == 0);
            assert(m.dedicated_video <= c.dedicated_gib * GiB && m.dedicated_video + 32 * MiB >= c.dedicated_gib * GiB);
            assert(m.shared_system > 0 && m.dedicated_video + m.shared_system <= c.ws);
            assert(m.dedicated_video + m.shared_system + 64 * MiB >= c.ws);
            assert((m.dedicated_video & 0xFFFFFFFFull) != 0 && (m.shared_system & 0xFFFFFFFFull) != 0);
            // Budget with ~5 GiB of CPU side (§6 table) and nothing allocated yet: at least the
            // dedicated part, at most the working set.
            const uint64_t budget = LocalVideoMemoryBudget(c.ram, c.ws, m.dedicated_video, 0, 5 * GiB);
            assert(budget >= m.dedicated_video && budget >= 256 * MiB && budget <= c.ws);
            std::printf("[test_gpu_metal4] dxgi memory: RAM %3llu GiB, WS %6.2f GiB -> dedicated %6.2f GiB, shared %6.2f GiB, "
                        "budget %6.2f GiB\n",
                        static_cast<unsigned long long>(c.ram / GiB), double(c.ws) / GiB, double(m.dedicated_video) / GiB,
                        double(m.shared_system) / GiB, double(budget) / GiB);
        }
        const AdapterMemory m8 = SplitAdapterMemory(5461 * MiB, 8 * GiB);
        assert(m8.dedicated_video == 2 * GiB && m8.shared_system == 5461 * MiB - 2 * GiB);
        const AdapterMemory m16 = SplitAdapterMemory(10923 * MiB, 16 * GiB);
        assert(m16.dedicated_video == 8 * GiB - 32 * MiB && m16.shared_system == 10923 * MiB - 8 * GiB);
        const AdapterMemory m24ws16 = SplitAdapterMemory(16 * GiB, 24 * GiB);   // WS - 2 GiB caps it
        assert(m24ws16.dedicated_video == 14 * GiB && m24ws16.shared_system == 2 * GiB);
        const AdapterMemory tiny = SplitAdapterMemory(2 * GiB, 4 * GiB);   // no shipping Mac: halves
        assert(tiny.dedicated_video == 1 * GiB && tiny.shared_system == 1 * GiB);
        const AdapterMemory none = SplitAdapterMemory(0, 16 * GiB);
        assert(none.dedicated_video == 0 && none.shared_system == 0);
        // Budget: RAM - 3 GiB - cpu inside [max(dedicated, usage + 256 MiB), WS]; the floor wins.
        assert(LocalVideoMemoryBudget(24 * GiB, 19528 * MiB, 16 * GiB, 2 * GiB, 7 * GiB) == 16 * GiB);      // 24-3-5 = 16
        assert(LocalVideoMemoryBudget(64 * GiB, 48 * GiB, 16 * GiB, 1 * GiB, 6 * GiB) == 48 * GiB);         // WS cap
        assert(LocalVideoMemoryBudget(16 * GiB, 10923 * MiB, 8 * GiB, 10 * GiB, 14 * GiB) == 10 * GiB + 256 * MiB);
        assert(LocalVideoMemoryBudget(16 * GiB, 10923 * MiB, 8 * GiB, 11 * GiB, 11 * GiB) == 11 * GiB + 256 * MiB);  // above WS
        // The adapter of this Mac follows the same formulas.
        macky::dxgi::DxgiAdapter adapter(*dev);
        macky::dxgi::DXGI_ADAPTER_DESC1 ad{};
        assert(adapter.GetDesc1(&ad) == macky::dxgi::S_OK);
        const uint64_t ws = dev->RecommendedWorkingSet();
        const AdapterMemory here = SplitAdapterMemory(ws, macky::dxgi::PhysicalMemory());
        assert(ad.DedicatedSystemMemory == 0 && ad.DedicatedVideoMemory == here.dedicated_video &&
               ad.SharedSystemMemory == here.shared_system);
        assert(ad.DedicatedVideoMemory + ad.SharedSystemMemory <= ws);
        macky::dxgi::DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonlocal{};
        assert(adapter.QueryVideoMemoryInfo(0, macky::dxgi::DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local) == macky::dxgi::S_OK);
        assert(local.CurrentUsage > 0);
        assert(local.Budget >= local.CurrentUsage + 256 * MiB && local.Budget >= ad.DedicatedVideoMemory);
        assert(local.Budget <= ws || local.Budget == local.CurrentUsage + 256 * MiB);
        assert(local.AvailableForReservation == local.Budget);
        nonlocal.Budget = 1;
        assert(adapter.QueryVideoMemoryInfo(0, macky::dxgi::DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonlocal) == macky::dxgi::S_OK);
        assert(nonlocal.Budget == 0 && nonlocal.CurrentUsage == 0 && nonlocal.AvailableForReservation == 0 &&
               nonlocal.CurrentReservation == 0);
        std::printf("[test_gpu_metal4] dxgi memory here: RAM %.2f GiB, WS %.2f GiB -> dedicated %.2f GiB, shared %.2f GiB, "
                    "LOCAL budget %.2f GiB, usage %.0f MiB, phys_footprint %.0f MiB\n",
                    double(macky::dxgi::PhysicalMemory()) / GiB, double(ws) / GiB, double(ad.DedicatedVideoMemory) / GiB,
                    double(ad.SharedSystemMemory) / GiB, double(local.Budget) / GiB, double(local.CurrentUsage) / MiB,
                    double(macky::dxgi::ProcessPhysFootprint()) / MiB);
    }

    {
        // Every commit reports: with one set of options for all of them only the first did, and GPU errors were invisible.
        dev->Wait(dev->SubmittedValue());
        usleep(50000);   // the reports of earlier commits
        const uint64_t before = dev->GetFeedback().completed;
        GpuBuffer* a = dev->CreateBuffer(64, true);
        GpuBuffer* b = dev->CreateBuffer(64, true);
        for (int i = 0; i < 8; ++i) {
            GpuCommandList* l = dev->BeginCommandList();
            l->CopyBuffer(b->gpu_address, a->gpu_address, 64);
            dev->Submit(l);
        }
        dev->Wait(dev->SubmittedValue());
        for (int i = 0; i < 400 && dev->GetFeedback().completed < before + 8; ++i) usleep(5000);
        assert(dev->GetFeedback().completed == before + 8 && dev->GetFeedback().errors == 0);

        // A list without commands is not sent to the GPU, and still completes after the work before it.
        const GpuTimeline from = dev->SubmittedValue();
        std::memset(a->cpu, 0x5A, 64);
        GpuCommandList* l = dev->BeginCommandList();
        l->CopyBuffer(b->gpu_address, a->gpu_address, 64);
        dev->Submit(l, true);
        for (int i = 0; i < 5; ++i) dev->Submit(dev->BeginCommandList(), true);
        dev->Wait(from + 6);
        assert(dev->CompletedValue() == from + 6 && static_cast<const uint8_t*>(b->cpu)[63] == 0x5A);
        for (int i = 0; i < 3; ++i) dev->Submit(dev->BeginCommandList());
        assert(dev->WaitReached(from + 9, 5000));
        usleep(50000);
        assert(dev->GetFeedback().completed == before + 9);
        dev->Destroy(a);
        dev->Destroy(b);
        std::printf("[test_gpu_metal4] GPU feedback of every submission, lists without commands OK\n");
    }

    {
        // Held lists go to the GPU together, in order, and only when somebody needs them.
        GpuDevice& d = *dev;
        auto hold = [&](int n) { for (int i = 0; i < n; ++i) d.Submit(d.BeginCommandList(), true); };
        d.Wait(d.SubmittedValue());
        const GpuTimeline from = d.SubmittedValue();
        hold(3);
        assert(d.SubmittedValue() == from + 3 && !d.WaitReached(from + 1, 50) && d.CompletedValue() == from);
        d.Flush();
        assert(d.WaitReached(from + 3, 5000));
        hold(2);
        d.Wait(from + 4); // a wait sends them
        assert(d.WaitReached(from + 5, 5000));
        hold(1);
        d.Flush(true); // nothing else is running
        assert(d.WaitReached(from + 6, 5000));
        hold(1);
        d.Submit(d.BeginCommandList());
        assert(d.WaitReached(from + 8, 5000));
        hold(100); // never piles up without end
        assert(d.WaitReached(from + 80, 5000));
        d.Wait(d.SubmittedValue());
        assert(d.GetFeedback().errors == 0);
        std::printf("[test_gpu_metal4] held submissions OK\n");
    }

    std::printf("[test_gpu_metal4] OK (timeline %llu)\n", static_cast<unsigned long long>(dev->CompletedValue()));
    return 0;
}
