// render_core/gpu/ on a real Metal 4 GPU (headless): device, MTL4Compiler, argument tables,
// clear via loadAction, ring buffer, sampler lodBias, readback, deferred Destroy and ring reuse.

#undef NDEBUG
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "macky/gpu/gpu_device.hpp"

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

    std::printf("[test_gpu_metal4] OK (timeline %llu)\n", static_cast<unsigned long long>(dev->CompletedValue()));
    return 0;
}
