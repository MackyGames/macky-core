// Texture views and typed buffer views on a real Metal 4 GPU (headless): gpu::GpuDevice::
// GetTextureView (mip / slice ranges, format views of TYPELESS resources, render targets), the
// texture buffers behind HLSL Buffer<T> (GetTextureBufferView, read by a compute kernel), and the
// D3D12 views built on them (SRV mip subset and min LOD clamp, UAV / RTV / DSV mip slice != 0,
// TYPELESS reinterpretation, typed buffer SRV / UAV entries as Metal Shader Converter reads them).

#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "macky/d3d12/d3d12_device.hpp"
#include "macky/gpu/gpu_device.hpp"

using namespace macky;
using namespace macky::gpu;
using namespace macky::d3d12;
using namespace macky::dxgi;

namespace {

uint32_t Fill(uint32_t level, uint32_t slice) { return 0xFF000000u | (level * 0x40u) | (slice * 0x4000u) | 0x200000u; }

void Upload(GpuCommandList* cl, GpuTexture* tex, uint32_t level, uint32_t slice, uint32_t value) {
    const uint32_t w = std::max(1u, tex->desc.width >> level), h = std::max(1u, tex->desc.height >> level);
    GpuAllocation a = cl->Ring().Allocate(size_t(w) * h * 4);
    auto* p = static_cast<uint32_t*>(a.cpu);
    for (uint32_t i = 0; i < w * h; ++i) p[i] = value;
    cl->UploadTexture(tex, level, slice, a, w * 4, w * h * 4);
}

std::vector<uint32_t> Read(GpuDevice& dev, GpuTexture* tex, uint32_t level, uint32_t slice = 0) {
    const uint32_t w = std::max(1u, tex->desc.width >> level), h = std::max(1u, tex->desc.height >> level);
    std::vector<uint32_t> out(size_t(w) * h, 0xDEADBEEFu);
    GpuCommandList* cl = dev.BeginCommandList();
    cl->ReadbackTexture(tex, out.data(), w * 4, level, slice);
    dev.Wait(dev.Submit(cl));
    return out;
}

bool All(const std::vector<uint32_t>& v, uint32_t want) {
    for (uint32_t x : v)
        if (x != want) return false;
    return true;
}

void TestCoreViews(GpuDevice& dev) {
    // RGBA8 8x8 with 4 levels: each level filled with its own value.
    GpuTextureDesc td;
    td.format = GpuFormat::RGBA8;
    td.width = td.height = 8;
    td.mip_levels = 4;
    td.usage = kUsageSampled | kUsageRenderTarget | kUsageStorage;
    GpuTexture* tex = dev.CreateTexture(td);
    assert(tex);
    GpuCommandList* cl = dev.BeginCommandList();
    for (uint32_t l = 0; l < 4; ++l) Upload(cl, tex, l, 0, Fill(l, 0));
    dev.Wait(dev.Submit(cl));

    // The whole texture as it is: the texture itself.
    assert(dev.GetTextureView(tex, GpuTextureViewDesc{}) == tex);
    // Level 1 alone: 4x4, one level, its own resource ID, cached.
    GpuTextureViewDesc v;
    v.base_level = 1;
    v.level_count = 1;
    GpuTexture* m1 = dev.GetTextureView(tex, v);
    assert(m1 && m1 != tex && m1->resource_id && m1->resource_id != tex->resource_id);
    assert(m1->desc.width == 4 && m1->desc.height == 4 && m1->desc.mip_levels == 1);
    assert(dev.GetTextureView(tex, v) == m1);
    assert(All(Read(dev, m1, 0), Fill(1, 0)));
    // Levels 2.. ("the rest"): 2 levels, level 0 of the view is level 2.
    v.base_level = 2;
    v.level_count = 0;
    GpuTexture* m2 = dev.GetTextureView(tex, v);
    assert(m2 && m2->desc.mip_levels == 2 && m2->desc.width == 2);
    assert(All(Read(dev, m2, 1), Fill(3, 0)));
    v.base_level = 4;
    assert(!dev.GetTextureView(tex, v));   // out of range

    // Render target on level 2 through its view: only that level changes.
    v.base_level = 2;
    v.level_count = 1;
    GpuTexture* rt2 = dev.GetTextureView(tex, v);
    cl = dev.BeginCommandList();
    GpuRenderPassDesc rp;
    rp.color_count = 1;
    rp.color[0].tex = rt2;
    rp.color[0].clear = true;
    rp.color[0].rgba[0] = 1.0f;   // red
    rp.color[0].rgba[3] = 1.0f;
    cl->BeginRenderPass(rp);
    cl->EndRenderPass();
    dev.Wait(dev.Submit(cl));
    assert(All(Read(dev, tex, 2), 0xFF0000FFu));
    assert(All(Read(dev, tex, 1), Fill(1, 0)) && All(Read(dev, tex, 3), Fill(3, 0)));

    // Storage write on level 1 through its view (FillTexture on the view's level 0).
    cl = dev.BeginCommandList();
    const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    uint32_t bits[4];
    std::memcpy(bits, green, sizeof(bits));
    assert(cl->FillTexture(m1, 0, 0, 1, 0, 0, 4, 4, bits));
    dev.Wait(dev.Submit(cl));
    assert(All(Read(dev, tex, 1), 0xFF00FF00u) && All(Read(dev, tex, 0), Fill(0, 0)));

    // 2D array of 3 slices: slice 1 as a 2D texture, slices 1..2 as an array.
    GpuTextureDesc ad = td;
    ad.type = GpuTextureType::Tex2DArray;
    ad.depth = 3;
    ad.mip_levels = 1;
    GpuTexture* arr = dev.CreateTexture(ad);
    assert(arr);
    cl = dev.BeginCommandList();
    for (uint32_t s = 0; s < 3; ++s) Upload(cl, arr, 0, s, Fill(0, s));
    dev.Wait(dev.Submit(cl));
    GpuTextureViewDesc sv;
    sv.type = GpuTextureType::Tex2D;
    sv.base_slice = 1;
    sv.slice_count = 1;
    GpuTexture* s1 = dev.GetTextureView(arr, sv);
    assert(s1 && s1->desc.type == GpuTextureType::Tex2D && All(Read(dev, s1, 0), Fill(0, 1)));
    sv.type = GpuTextureType::Tex2DArray;
    sv.slice_count = 0;
    GpuTexture* s12 = dev.GetTextureView(arr, sv);
    assert(s12 && s12->desc.depth == 2 && All(Read(dev, s12, 0, 1), Fill(0, 2)));

    // Format views: only for textures made with format_views, within a size class.
    GpuTextureDesc fd;
    fd.format = GpuFormat::R32Float;
    fd.width = fd.height = 4;
    fd.usage = kUsageSampled | kUsageStorage;
    GpuTexture* plain = dev.CreateTexture(fd);
    GpuTextureViewDesc uv;
    uv.format = GpuFormat::R32Uint;
    assert(plain && !dev.GetTextureView(plain, uv));
    fd.format_views = true;
    GpuTexture* typeless = dev.CreateTexture(fd);
    GpuTexture* as_uint = dev.GetTextureView(typeless, uv);
    assert(as_uint && as_uint->desc.format == GpuFormat::R32Uint);
    cl = dev.BeginCommandList();
    const uint32_t raw[4] = {0x12345678u, 0, 0, 0};
    assert(cl->FillTexture(as_uint, 0, 0, 1, 0, 0, 4, 4, raw));   // integer write through the view
    dev.Wait(dev.Submit(cl));
    assert(All(Read(dev, typeless, 0), 0x12345678u));
    uv.format = GpuFormat::RGBA16Float;   // 8 bytes: another size class
    assert(!dev.GetTextureView(typeless, uv));
    GpuTextureDesc hd = fd;
    hd.format = GpuFormat::RG16Float;
    GpuTexture* rg16 = dev.CreateTexture(hd);
    uv.format = GpuFormat::RG16Unorm;
    GpuTexture* rg16u = dev.GetTextureView(rg16, uv);
    assert(rg16u && rg16u->desc.format == GpuFormat::RG16Unorm);
    cl = dev.BeginCommandList();
    const float one[4] = {1.0f, 0.5f, 0.0f, 0.0f};   // unorm 1.0 / 0.5 -> 0xFFFF / 0x8000
    std::memcpy(bits, one, sizeof(bits));
    assert(cl->FillTexture(rg16u, 0, 0, 1, 0, 0, 4, 4, bits));
    dev.Wait(dev.Submit(cl));
    assert(All(Read(dev, rg16, 0), 0x8000FFFFu));
    std::printf("[test_d3d12_views] core: mip / slice / format views, render target and storage writes OK\n");
}

void TestTextureBuffer(GpuDevice& dev) {
    GpuBuffer* buf = dev.CreateBuffer(256, true);
    GpuBuffer* out = dev.CreateBuffer(64, true);
    assert(buf && out);
    auto* u = static_cast<uint32_t*>(buf->cpu);
    for (uint32_t i = 0; i < 64; ++i) u[i] = 1000 + i;
    uint32_t skip = 99;
    // Element 3 (byte 12): the texture starts at byte 0 and the view skips 3 elements.
    const uint64_t id = dev.GetTextureBufferView(buf, 12, GpuFormat::R32Uint, 8, &skip);
    assert(id && skip == 3);
    uint32_t skip2 = 0;
    assert(dev.GetTextureBufferView(buf, 12, GpuFormat::R32Uint, 8, &skip2) == id && skip2 == 3);
    assert(dev.GetTextureBufferView(buf, 32, GpuFormat::R32Uint, 4, &skip2) && skip2 == 0);
    assert(!dev.GetTextureBufferView(buf, 252, GpuFormat::R32Uint, 4, &skip2));   // past the end

    // A kernel reads it the way converted shaders do: texture_buffer + element offset.
    static const char kMsl[] = R"(
#include <metal_stdlib>
using namespace metal;
struct Args { texture_buffer<uint, access::read> tb; device uint* out; uint skip; };
kernel void read_tb(constant Args& a [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    a.out[i] = a.tb.read(i + a.skip).x;
}
)";
    const uint64_t hash = 0x7b5e1e57d3d12001ull;
    assert(dev.Compiler().CompileMsl(kMsl, "read_tb", hash));
    const uint32_t tpg[3] = {8, 1, 1};
    GpuComputePipeline* p = dev.Compiler().GetComputePipeline(hash, tpg);
    assert(p);
    GpuCommandList* cl = dev.BeginCommandList();
    GpuAllocation args = cl->Ring().Allocate(32, 16);
    auto* a = static_cast<uint64_t*>(args.cpu);
    a[0] = id;
    a[1] = out->gpu_address;
    a[2] = skip;
    cl->SetComputePipeline(p);
    cl->SetBuffer(kStageCompute, 0, args.gpu_address);
    cl->Dispatch(1, 1, 1);
    dev.Wait(dev.Submit(cl));
    const auto* o = static_cast<const uint32_t*>(out->cpu);
    for (uint32_t i = 0; i < 8; ++i) assert(o[i] == 1003 + i);

    // Interlocked* on an RWBuffer<uint>: atomics on the texture buffer (needs the ShaderAtomic usage).
    static const char kAtomicMsl[] = R"(
#include <metal_stdlib>
using namespace metal;
struct Args { texture_buffer<uint, access::read_write> tb; device uint* out; uint skip; };
kernel void add_tb(constant Args& a [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    a.tb.atomic_fetch_add(a.skip + (i & 1), 1u);
}
)";
    const uint64_t ahash = 0x7b5e1e57d3d12002ull;
    assert(dev.Compiler().CompileMsl(kAtomicMsl, "add_tb", ahash));
    GpuComputePipeline* ap = dev.Compiler().GetComputePipeline(ahash, tpg);
    assert(ap);
    cl = dev.BeginCommandList();
    GpuAllocation aargs = cl->Ring().Allocate(32, 16);
    auto* aa = static_cast<uint64_t*>(aargs.cpu);
    aa[0] = id;
    aa[1] = out->gpu_address;
    aa[2] = skip;
    cl->SetComputePipeline(ap);
    cl->SetBuffer(kStageCompute, 0, aargs.gpu_address);
    cl->Dispatch(4, 1, 1);
    dev.Wait(dev.Submit(cl));
    assert(u[2] == 1002 && u[3] == 1003 + 16 && u[4] == 1004 + 16 && u[5] == 1005);
    std::printf("[test_d3d12_views] texture buffer: aligned start, element skip, kernel read, atomics OK\n");
}

D3D12_RESOURCE_DESC Tex2D(uint64_t w, uint32_t h, uint16_t array, uint16_t mips, DXGI_FORMAT f, uint32_t flags = 0) {
    D3D12_RESOURCE_DESC d;
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = array;
    d.MipLevels = mips;
    d.Format = f;
    d.Flags = flags;
    return d;
}

D3D12_RESOURCE_DESC Buffer(uint64_t bytes, uint32_t flags = 0) {
    D3D12_RESOURCE_DESC d;
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    return d;
}

float AsFloat(uint64_t bits) {
    float f;
    const uint32_t b = static_cast<uint32_t>(bits);
    std::memcpy(&f, &b, 4);
    return f;
}

void TestD3D12Views(D3D12Device& dev) {
    D3D12_HEAP_PROPERTIES def;
    def.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 8;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    auto heap = dev.CreateDescriptorHeap(hd);
    assert(heap);
    const uint32_t inc = dev.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE h0 = heap->GetCPUDescriptorHandleForHeapStart();
    auto slot = [&](uint32_t i) { return h0.Offset(i, inc); };

    // Bloom-style chain: R11G11B10 756x491 with 8 levels, rendered and read one level at a time.
    auto bloom = dev.CreateCommittedResource(def, 0,
                                             Tex2D(756, 491, 1, 8, DXGI_FORMAT_R11G11B10_FLOAT,
                                                   D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                                             D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr);
    assert(bloom);
    GpuTexture* bt = bloom->Texture();
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    srv.u[0] = 3;   // MostDetailedMip
    srv.u[1] = 1;   // MipLevels
    const float clamp = 3.5f;
    std::memcpy(&srv.u[3], &clamp, 4);   // ResourceMinLODClamp (absolute)
    dev.CreateShaderResourceView(bloom.get(), &srv, slot(0));
    GpuTextureViewDesc m3;
    m3.base_level = 3;
    m3.level_count = 1;
    GpuTexture* v3 = dev.Gpu().GetTextureView(bt, m3);
    assert(v3 && v3->desc.width == 94 && v3->desc.height == 61);
    assert(heap->ResolveView(slot(0))->texture_view_id == v3->resource_id);
    assert(AsFloat(heap->ResolveView(slot(0))->metadata) == 0.5f);   // view-relative clamp
    srv.u[0] = 0;
    srv.u[1] = 0xFFFFFFFFu;   // whole chain
    srv.u[3] = 0;
    dev.CreateShaderResourceView(bloom.get(), &srv, slot(1));
    assert(heap->ResolveView(slot(1))->texture_view_id == bt->resource_id);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.u[0] = 3;   // MipSlice
    dev.CreateUnorderedAccessView(bloom.get(), &uav, slot(2));
    assert(heap->ResolveView(slot(2))->texture_view_id == v3->resource_id);

    D3D12_DESCRIPTOR_HEAP_DESC rd;
    rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rd.NumDescriptors = 2;
    auto rtv_heap = dev.CreateDescriptorHeap(rd);
    D3D12_RENDER_TARGET_VIEW_DESC rtv;
    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    rtv.MipSlice = 3;
    const D3D12_CPU_DESCRIPTOR_HANDLE r0 = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    dev.CreateRenderTargetView(bloom.get(), &rtv, r0);
    const D3D12Descriptor* rdesc = rtv_heap->Resolve(r0);
    assert(rdesc->kind == D3D12Descriptor::kRtv && rdesc->texture == v3);

    // TYPELESS families: views in the family's formats (MTLTextureUsagePixelFormatView).
    auto rg = dev.CreateCommittedResource(def, 0,
                                          Tex2D(128, 128, 1, 1, DXGI_FORMAT_R16G16_TYPELESS,
                                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                                          D3D12_RESOURCE_STATE_COMMON, nullptr);
    assert(rg && rg->Texture()->desc.format_views);
    srv = {};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Format = DXGI_FORMAT_R16G16_UNORM;
    srv.u[1] = 1;
    dev.CreateShaderResourceView(rg.get(), &srv, slot(3));
    GpuTextureViewDesc unorm;
    unorm.format = GpuFormat::RG16Unorm;
    GpuTexture* rgu = dev.Gpu().GetTextureView(rg->Texture(), unorm);
    assert(rgu && heap->ResolveView(slot(3))->texture_view_id == rgu->resource_id);

    // A TYPELESS render target keeps lossless compression (no format views) through its UNORM and SRGB views. The first
    // view in another format turns them on: contents kept, and the views already written follow the new texture.
    {
        auto rt = dev.CreateCommittedResource(def, 0,
                                              Tex2D(64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS,
                                                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                                              D3D12_RESOURCE_STATE_COMMON, nullptr);
        assert(rt && !rt->Texture()->desc.format_views);
        D3D12_DESCRIPTOR_HEAP_DESC own;
        own.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        own.NumDescriptors = 4;
        auto other = dev.CreateDescriptorHeap(own);
        auto at = [&](uint32_t i) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = other->GetCPUDescriptorHandleForHeapStart();
            h.ptr += size_t(i) * other->GetDescriptorHandleIncrementSize();
            return h;
        };
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.u[1] = 1;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dev.CreateShaderResourceView(rt.get(), &sd, at(0));
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        dev.CreateShaderResourceView(rt.get(), &sd, at(1));
        assert(!rt->Texture()->desc.format_views);
        const uint64_t unorm_id = other->ResolveView(at(0))->texture_view_id, srgb_id = other->ResolveView(at(1))->texture_view_id;
        assert(unorm_id && srgb_id && unorm_id != srgb_id);

        GpuDevice& g = dev.Gpu();
        GpuCommandList* fill = g.BeginCommandList();
        const float grey[4] = {0.5f, 0.5f, 0.5f, 1.0f};
        uint32_t raw[4];
        std::memcpy(raw, grey, sizeof(raw));
        assert(fill->FillTexture(rt->Texture(), 0, 0, 1, 0, 0, 64, 64, raw));
        g.Wait(g.Submit(fill));

        sd.Format = DXGI_FORMAT_R8G8B8A8_SNORM;
        dev.CreateShaderResourceView(rt.get(), &sd, at(2));
        assert(rt->Texture()->desc.format_views);
        GpuTextureViewDesc vd;
        vd.format = GpuFormat::RGBA8Snorm;
        assert(other->ResolveView(at(2))->texture_view_id == g.GetTextureView(rt->Texture(), vd)->resource_id);
        vd.format = GpuFormat::RGBA8_sRGB;
        assert(other->ResolveView(at(0))->texture_view_id == rt->Texture()->resource_id && rt->Texture()->resource_id != unorm_id);
        assert(other->ResolveView(at(1))->texture_view_id == g.GetTextureView(rt->Texture(), vd)->resource_id);
        std::vector<uint32_t> px(64 * 64, 0);
        GpuCommandList* back = g.BeginCommandList();
        back->ReadbackTexture(rt->Texture(), px.data(), 64 * 4);
        g.Wait(g.Submit(back));
        for (uint32_t c : px) assert(c == 0xFF808080u);
        std::printf("[test_d3d12_views] lean render target: format views on demand OK\n");
    }
    auto hiz = dev.CreateCommittedResource(def, 0,
                                           Tex2D(64, 32, 1, 4, DXGI_FORMAT_R32_TYPELESS,
                                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                                           D3D12_RESOURCE_STATE_COMMON, nullptr);
    uav = {};
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.u[0] = 2;
    dev.CreateUnorderedAccessView(hiz.get(), &uav, slot(4));
    GpuTextureViewDesc u2;
    u2.format = GpuFormat::R32Uint;
    u2.base_level = 2;
    u2.level_count = 1;
    GpuTexture* hu = dev.Gpu().GetTextureView(hiz->Texture(), u2);
    assert(hu && hu->desc.width == 16 && heap->ResolveView(slot(4))->texture_view_id == hu->resource_id);

    // sRGB render target view of an R8G8B8A8_TYPELESS texture.
    auto ui = dev.CreateCommittedResource(def, 0,
                                          Tex2D(16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS,
                                                D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET),
                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr);
    rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    rtv.MipSlice = 0;
    const D3D12_CPU_DESCRIPTOR_HANDLE r1 = r0.Offset(1, dev.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV));
    dev.CreateRenderTargetView(ui.get(), &rtv, r1);
    const D3D12Descriptor* sr = rtv_heap->Resolve(r1);
    assert(sr->kind == D3D12Descriptor::kRtv && sr->texture->desc.format == GpuFormat::RGBA8_sRGB &&
           sr->texture->resource_id == ui->Texture()->srgb_resource_id);

    // Typed buffers: Buffer<uint> over elements 3..7 of a 64-byte buffer.
    auto tb = dev.CreateCommittedResource(def, 0, Buffer(64, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                                          D3D12_RESOURCE_STATE_COMMON, nullptr);
    srv = {};
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Format = DXGI_FORMAT_R32_UINT;
    srv.u[0] = 3;   // FirstElement
    srv.u[2] = 5;   // NumElements
    dev.CreateShaderResourceView(tb.get(), &srv, slot(5));
    const D3D12GpuDescriptor* te = heap->ResolveView(slot(5));
    assert(te->gpu_va == tb->Buffer()->gpu_address + 12 && te->texture_view_id != 0);
    assert((te->metadata & 0xFFFFFFFFu) == 20 && ((te->metadata >> 32) & 0xFF) == 3 && (te->metadata >> 63) == 1);
    uav = {};
    uav.Format = DXGI_FORMAT_R32_UINT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.u[2] = 16;   // NumElements
    dev.CreateUnorderedAccessView(tb.get(), &uav, slot(6));
    const D3D12GpuDescriptor* ue = heap->ResolveView(slot(6));
    assert(ue->gpu_va == tb->Buffer()->gpu_address && ue->texture_view_id && (ue->metadata & 0xFFFFFFFFu) == 64 &&
           ((ue->metadata >> 32) & 0xFF) == 0 && (ue->metadata >> 63) == 1);
    // Buffer<uint4> (R32G32B32A32_UINT, 16-byte elements): element 1 starts aligned, no skip.
    srv.Format = DXGI_FORMAT_R32G32B32A32_UINT;
    srv.u[0] = 1;
    srv.u[2] = 2;
    dev.CreateShaderResourceView(tb.get(), &srv, slot(7));
    const D3D12GpuDescriptor* q = heap->ResolveView(slot(7));
    assert(q->gpu_va == tb->Buffer()->gpu_address + 16 && q->texture_view_id && (q->metadata & 0xFFFFFFFFu) == 32 &&
           ((q->metadata >> 32) & 0xFF) == 0);
    // R8G8B8A8_TYPELESS written through an SNORM UAV.
    auto sn = dev.CreateCommittedResource(def, 0,
                                          Tex2D(8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS,
                                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                                          D3D12_RESOURCE_STATE_COMMON, nullptr);
    uav = {};
    uav.Format = DXGI_FORMAT_R8G8B8A8_SNORM;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    dev.CreateUnorderedAccessView(sn.get(), &uav, slot(0));
    GpuTextureViewDesc snd;
    snd.format = GpuFormat::RGBA8Snorm;
    GpuTexture* snv = dev.Gpu().GetTextureView(sn->Texture(), snd);
    assert(snv && heap->ResolveView(slot(0))->texture_view_id == snv->resource_id);
    std::printf("[test_d3d12_views] d3d12: SRV mip subset + clamp, UAV/RTV mip slice, TYPELESS views, "
                "typed buffers OK\n");
}

} // namespace

int main() {
    std::unique_ptr<D3D12Device> device = D3D12Device::Create();
    if (!device) {
        std::printf("[test_d3d12_views] no Metal 4 device: skipped\n");
        return 0;
    }
    TestCoreViews(device->Gpu());
    TestTextureBuffer(device->Gpu());
    TestD3D12Views(*device);
    std::printf("[test_d3d12_views] OK\n");
    return 0;
}
