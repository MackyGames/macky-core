// D3D12 frontend resources on a real Metal 4 GPU (headless), docs/d3d12-aom-primera-imagen.md
// batch 3: GetCopyableFootprints and GetResourceAllocationInfo tables, heaps and placed resources
// (aliasing through an ALIASING barrier), CopyTextureRegion in the three directions with mips and
// BC1 blocks, CopyResource, TYPELESS resources with UNORM / SRGB views, 1D and MSAA textures.

#undef NDEBUG
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "macky/d3d12/d3d12_device.hpp"

using namespace macky;
using namespace macky::d3d12;
using namespace macky::dxgi;

namespace {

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

D3D12_RESOURCE_DESC Buffer(uint64_t bytes) {
    D3D12_RESOURCE_DESC d;
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return d;
}

void TestFootprints() {
    // Cube (6 slices) of 64x64 RGBA8 with the full mip chain (MipLevels 0 = 7 levels).
    const D3D12_RESOURCE_DESC cube = Tex2D(64, 64, 6, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    assert(D3D12SubresourceCount(cube) == 42);
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> l(42);
    std::vector<uint32_t> rows(42);
    std::vector<uint64_t> sizes(42);
    uint64_t total = 0;
    assert(D3D12GetCopyableFootprints(cube, 0, 42, 1024, l.data(), rows.data(), sizes.data(), &total));
    uint64_t expect = 0;
    for (uint32_t i = 0; i < 42; ++i) {
        const uint32_t mip = i % 7, w = std::max(1u, 64u >> mip);
        expect = (expect + 511) / 512 * 512;
        assert(l[i].Offset == 1024 + expect);
        assert(l[i].Footprint.Format == DXGI_FORMAT_R8G8B8A8_UNORM && l[i].Footprint.Width == w &&
               l[i].Footprint.Height == w && l[i].Footprint.Depth == 1);
        assert(l[i].Footprint.RowPitch == std::max(256u, w * 4) && rows[i] == w && sizes[i] == w * 4u);
        expect += uint64_t(w - 1) * l[i].Footprint.RowPitch + w * 4u;
    }
    assert(total == expect);
    // A subrange: slice 1 mip 0 is subresource 7, offsets restart at the base offset.
    uint64_t sub_total = 0;
    assert(D3D12GetCopyableFootprints(cube, 7, 2, 0, l.data(), nullptr, nullptr, &sub_total));
    assert(l[0].Offset == 0 && l[0].Footprint.Width == 64 && l[1].Offset == 64 * 256 && l[1].Footprint.Width == 32);
    // Out of range: UINT64_MAX and ~0 layouts.
    assert(!D3D12GetCopyableFootprints(cube, 40, 3, 0, l.data(), nullptr, nullptr, &sub_total) && sub_total == ~0ull);

    // BC1 10x10, 4 levels: footprints in whole 4x4 blocks down to 1x1 (one block).
    const D3D12_RESOURCE_DESC bc1 = Tex2D(10, 10, 1, 4, DXGI_FORMAT_BC1_UNORM);
    assert(D3D12GetCopyableFootprints(bc1, 0, 4, 0, l.data(), rows.data(), sizes.data(), &total));
    assert(l[0].Footprint.Width == 12 && l[0].Footprint.Height == 12 && rows[0] == 3 && sizes[0] == 24);
    assert(l[1].Footprint.Width == 8 && rows[1] == 2 && sizes[1] == 16 && l[1].Offset == 1024);
    assert(l[3].Footprint.Width == 4 && l[3].Footprint.Height == 4 && rows[3] == 1 && sizes[3] == 8);

    // Depth-stencil: two planes, R32_TYPELESS (4 B) and R8_TYPELESS (1 B), 512-byte pitch.
    const D3D12_RESOURCE_DESC d24 = Tex2D(64, 8, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    assert(D3D12SubresourceCount(d24) == 2);
    assert(D3D12GetCopyableFootprints(d24, 0, 2, 0, l.data(), rows.data(), sizes.data(), &total));
    assert(l[0].Footprint.Format == DXGI_FORMAT_R32_TYPELESS && l[0].Footprint.RowPitch == 512 && sizes[0] == 256);
    assert(l[1].Footprint.Format == DXGI_FORMAT_R8_TYPELESS && l[1].Footprint.RowPitch == 512 && sizes[1] == 64);
    assert(l[1].Offset == 7 * 512 + 256 + 256 /* 512-aligned */);

    // 3D: depth slices of RowPitch * rows; 1D: height 1. Buffers: one footprint of Width bytes.
    D3D12_RESOURCE_DESC vol = Tex2D(8, 8, 4, 2, DXGI_FORMAT_R16G16B16A16_FLOAT);
    vol.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    assert(D3D12SubresourceCount(vol) == 2);
    assert(D3D12GetCopyableFootprints(vol, 0, 2, 0, l.data(), nullptr, nullptr, &total));
    assert(l[0].Footprint.Depth == 4 && l[1].Footprint.Depth == 2 && l[1].Offset == 8192);
    D3D12_RESOURCE_DESC line = Tex2D(100, 7, 3, 1, DXGI_FORMAT_R8_UNORM);
    line.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    assert(D3D12SubresourceCount(line) == 3);
    assert(D3D12GetCopyableFootprints(line, 2, 1, 0, l.data(), rows.data(), nullptr, &total));
    assert(l[0].Footprint.Height == 1 && rows[0] == 1 && total == 100);
    assert(D3D12GetCopyableFootprints(Buffer(1000), 0, 1, 64, l.data(), rows.data(), sizes.data(), &total));
    assert(l[0].Offset == 64 && l[0].Footprint.Width == 1000 && l[0].Footprint.RowPitch == 1024 && total == 1000);
    std::printf("[test_d3d12_resources] footprints: cube 42 subresources (%llu bytes), BC1, D24 planes, 3D, 1D OK\n",
                static_cast<unsigned long long>(expect));
}

// Writes the pattern of subresource `sub` into the footprint of an upload buffer.
uint8_t PatternByte(uint32_t sub, uint32_t row, uint32_t col) { return static_cast<uint8_t>(sub * 37 + row * 11 + col * 3 + 1); }

struct Ctx {
    D3D12Device* dev;
    D3D12CommandQueue* queue;
    D3D12CommandAllocator* alloc;
    D3D12GraphicsCommandList* list;
    D3D12Fence* fence;
    uint64_t fence_value = 0;

    void Begin() {
        assert(alloc->Reset() == S_OK);
        assert(list->Reset(alloc, nullptr) == S_OK);
    }
    void Submit() {
        assert(list->Close() == S_OK);
        D3D12GraphicsCommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        assert(queue->Signal(fence, ++fence_value) == S_OK);
        assert(fence->WaitForValue(fence_value) == S_OK);
    }
    void Barrier(D3D12Resource* r, uint32_t before, uint32_t after) {
        const D3D12_RESOURCE_BARRIER b = D3D12_RESOURCE_BARRIER::MakeTransition(r, before, after);
        list->ResourceBarrier(1, &b);
    }
};

D3D12_TEXTURE_COPY_LOCATION Sub(D3D12Resource* r, uint32_t i) {
    D3D12_TEXTURE_COPY_LOCATION l;
    l.pResource = r;
    l.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    l.SubresourceIndex = i;
    return l;
}

D3D12_TEXTURE_COPY_LOCATION Placed(D3D12Resource* r, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp) {
    D3D12_TEXTURE_COPY_LOCATION l;
    l.pResource = r;
    l.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    l.PlacedFootprint = fp;
    return l;
}

// Uploads every subresource of `tex` from an UPLOAD buffer, copies them back into a READBACK
// buffer with the same footprints and compares the data rows.
void RoundTrip(Ctx& c, D3D12Resource* tex, const char* tag) {
    const D3D12_RESOURCE_DESC& desc = tex->GetDesc();
    const uint32_t n = D3D12SubresourceCount(desc);
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> l(n);
    std::vector<uint32_t> rows(n);
    std::vector<uint64_t> sizes(n);
    uint64_t total = 0;
    assert(D3D12GetCopyableFootprints(desc, 0, n, 0, l.data(), rows.data(), sizes.data(), &total));
    D3D12_HEAP_PROPERTIES up, rb;
    up.Type = D3D12_HEAP_TYPE_UPLOAD;
    rb.Type = D3D12_HEAP_TYPE_READBACK;
    auto upload = c.dev->CreateCommittedResource(up, 0, Buffer(total), D3D12_RESOURCE_STATE_GENERIC_READ, nullptr);
    auto readback = c.dev->CreateCommittedResource(rb, 0, Buffer(total), D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    assert(upload && readback);
    auto* src = static_cast<uint8_t*>(upload->Buffer()->cpu);
    for (uint32_t s = 0; s < n; ++s)
        for (uint32_t z = 0; z < l[s].Footprint.Depth; ++z)
            for (uint32_t r = 0; r < rows[s]; ++r)
                for (uint64_t b = 0; b < sizes[s]; ++b)
                    src[l[s].Offset + (z * rows[s] + r) * l[s].Footprint.RowPitch + b] =
                        PatternByte(s, z * rows[s] + r, static_cast<uint32_t>(b));
    c.Begin();
    for (uint32_t s = 0; s < n; ++s) c.list->CopyTextureRegion(Sub(tex, s), 0, 0, 0, Placed(upload.get(), l[s]), nullptr);
    c.Barrier(tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (uint32_t s = 0; s < n; ++s) c.list->CopyTextureRegion(Placed(readback.get(), l[s]), 0, 0, 0, Sub(tex, s), nullptr);
    c.Barrier(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    c.Submit();
    const auto* dst = static_cast<const uint8_t*>(readback->Buffer()->cpu);
    for (uint32_t s = 0; s < n; ++s)
        for (uint32_t z = 0; z < l[s].Footprint.Depth; ++z)
            for (uint32_t r = 0; r < rows[s]; ++r) {
                const uint64_t o = l[s].Offset + (z * rows[s] + r) * l[s].Footprint.RowPitch;
                assert(std::memcmp(dst + o, src + o, sizes[s]) == 0);
            }
    std::printf("[test_d3d12_resources] %s: %u subresources up and back (%llu bytes)\n", tag, n,
                static_cast<unsigned long long>(total));
}

void TestCopies(Ctx& c) {
    D3D12_HEAP_PROPERTIES def;
    def.Type = D3D12_HEAP_TYPE_DEFAULT;
    // RGBA8 with mips and two slices.
    auto rgba = c.dev->CreateCommittedResource(def, 0, Tex2D(40, 24, 2, 0, DXGI_FORMAT_R8G8B8A8_UNORM),
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    assert(rgba && rgba->GetDesc().MipLevels == 6);   // GetDesc reports the full chain
    RoundTrip(c, rgba.get(), "RGBA8 40x24x2 with mips");
    // BC1 with mips (non-multiple-of-4 size: the last levels are partial blocks).
    if (c.dev->Gpu().SupportsBC()) {
        auto bc1 = c.dev->CreateCommittedResource(def, 0, Tex2D(20, 12, 1, 0, DXGI_FORMAT_BC1_UNORM),
                                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
        assert(bc1);
        RoundTrip(c, bc1.get(), "BC1 20x12 with mips");
    }
    // 3D and 1D (2D of height 1 in the gpu core).
    D3D12_RESOURCE_DESC vol = Tex2D(8, 8, 4, 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
    vol.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    auto v = c.dev->CreateCommittedResource(def, 0, vol, D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    assert(v);
    RoundTrip(c, v.get(), "RGBA16F 8x8x4 volume");
    D3D12_RESOURCE_DESC one_d = Tex2D(100, 1, 1, 3, DXGI_FORMAT_R8_UNORM);
    one_d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
    auto line = c.dev->CreateCommittedResource(def, 0, one_d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    assert(line && line->Texture()->desc.height == 1);
    RoundTrip(c, line.get(), "R8 1D 100 with mips");
    // Depth plane of a D32 texture (R32_TYPELESS + ALLOW_DEPTH_STENCIL = Depth32Float).
    auto depth = c.dev->CreateCommittedResource(def, 0, Tex2D(16, 16, 1, 1, DXGI_FORMAT_R32_TYPELESS,
                                                                 D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL),
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    assert(depth && depth->Texture()->desc.format == gpu::GpuFormat::D32Float);
    {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
        uint64_t total = 0;
        assert(D3D12GetCopyableFootprints(depth->GetDesc(), 0, 1, 0, &fp, nullptr, nullptr, &total));
        D3D12_HEAP_PROPERTIES up, rb;
        up.Type = D3D12_HEAP_TYPE_UPLOAD;
        rb.Type = D3D12_HEAP_TYPE_READBACK;
        auto upload = c.dev->CreateCommittedResource(up, 0, Buffer(total), D3D12_RESOURCE_STATE_GENERIC_READ, nullptr);
        auto readback = c.dev->CreateCommittedResource(rb, 0, Buffer(total), D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
        auto* f = static_cast<float*>(upload->Buffer()->cpu);
        for (uint32_t y = 0; y < 16; ++y)
            for (uint32_t x = 0; x < 16; ++x) f[y * fp.Footprint.RowPitch / 4 + x] = float(y * 16 + x) / 256.0f;
        c.Begin();
        c.list->CopyTextureRegion(Sub(depth.get(), 0), 0, 0, 0, Placed(upload.get(), fp), nullptr);
        c.Barrier(depth.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        c.list->CopyTextureRegion(Placed(readback.get(), fp), 0, 0, 0, Sub(depth.get(), 0), nullptr);
        c.Submit();
        const auto* g = static_cast<const float*>(readback->Buffer()->cpu);
        for (uint32_t y = 0; y < 16; ++y)
            for (uint32_t x = 0; x < 16; ++x) assert(g[y * fp.Footprint.RowPitch / 4 + x] == float(y * 16 + x) / 256.0f);
    }

    // Texture -> texture with a box, and CopyResource of the whole chain.
    auto other = c.dev->CreateCommittedResource(def, 0, Tex2D(40, 24, 2, 0, DXGI_FORMAT_R8G8B8A8_UNORM),
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    auto small = c.dev->CreateCommittedResource(def, 0, Tex2D(8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM),
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    assert(other && small);
    std::vector<uint32_t> full(40 * 24), part(8 * 8);
    c.Begin();
    c.Barrier(rgba.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    c.list->CopyResource(other.get(), rgba.get());
    const D3D12_BOX box{4, 2, 0, 12, 10, 1};
    c.list->CopyTextureRegion(Sub(small.get(), 0), 0, 0, 0, Sub(rgba.get(), 0), &box);
    c.Barrier(other.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    c.Barrier(small.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    c.list->ReadbackTextureForTest(other.get(), full.data(), 40 * 4);
    c.list->ReadbackTextureForTest(small.get(), part.data(), 8 * 4);
    c.Submit();
    // The pattern of subresource 0 (RoundTrip): byte b of row r = PatternByte(0, r, b).
    auto texel = [](uint32_t x, uint32_t y) {
        uint32_t v = 0;
        for (uint32_t k = 0; k < 4; ++k) v |= uint32_t(PatternByte(0, y, x * 4 + k)) << (8 * k);
        return v;
    };
    for (uint32_t y = 0; y < 24; ++y)
        for (uint32_t x = 0; x < 40; ++x) assert(full[y * 40 + x] == texel(x, y));
    for (uint32_t y = 0; y < 8; ++y)
        for (uint32_t x = 0; x < 8; ++x) assert(part[y * 8 + x] == texel(x + 4, y + 2));
    std::printf("[test_d3d12_resources] depth plane, CopyResource and a boxed texture copy OK\n");
}

// Texture -> texture between the formats of a copy group with different Metal pixel formats: the depth and stencil
// planes of a D32_S8 into R32_FLOAT and R8_UINT (Age of Mythology: Retold copies its depth buffer this way for the fog
// passes; dropping the copy left every pixel at the far plane and the scene black).
void TestCrossFormatCopies(Ctx& c) {
    constexpr uint32_t kW = 100, kH = 60;   // rows not 256-aligned
    D3D12_HEAP_PROPERTIES def, up;
    def.Type = D3D12_HEAP_TYPE_DEFAULT;
    up.Type = D3D12_HEAP_TYPE_UPLOAD;
    auto ds = c.dev->CreateCommittedResource(def, 0, Tex2D(kW, kH, 1, 1, DXGI_FORMAT_R32G8X24_TYPELESS,
                                                              D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL),
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    auto make = [&](uint32_t w, uint32_t h, DXGI_FORMAT f) {
        return c.dev->CreateCommittedResource(def, 0, Tex2D(w, h, 1, 1, f), D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    };
    auto depth = make(kW, kH, DXGI_FORMAT_R32_FLOAT);
    auto part = make(16, 8, DXGI_FORMAT_R32_FLOAT);
    auto stencil = make(kW, kH, DXGI_FORMAT_R8_UINT);
    assert(ds && ds->Texture()->desc.format == gpu::GpuFormat::D32Float_S8 && depth && part && stencil);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[2];
    uint64_t total = 0;
    assert(D3D12GetCopyableFootprints(ds->GetDesc(), 0, 2, 0, fp, nullptr, nullptr, &total));
    auto upload = c.dev->CreateCommittedResource(up, 0, Buffer(total), D3D12_RESOURCE_STATE_GENERIC_READ, nullptr);
    assert(upload);
    auto* bytes = static_cast<uint8_t*>(upload->Buffer()->cpu);
    auto z = [](uint32_t x, uint32_t y) { return float(y * kW + x + 1) / float(kW * kH + 1); };
    auto st = [](uint32_t x, uint32_t y) { return static_cast<uint8_t>(x * 3 + y * 7 + 1); };
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            const float v = z(x, y);
            std::memcpy(bytes + fp[0].Offset + y * fp[0].Footprint.RowPitch + x * 4, &v, 4);
            bytes[fp[1].Offset + y * fp[1].Footprint.RowPitch + x] = st(x, y);
        }
    std::vector<float> got(kW * kH), got_part(16 * 8);
    std::vector<uint8_t> got_st(kW * kH);
    c.Begin();
    c.list->CopyTextureRegion(Sub(ds.get(), 0), 0, 0, 0, Placed(upload.get(), fp[0]), nullptr);
    c.list->CopyTextureRegion(Sub(ds.get(), 1), 0, 0, 0, Placed(upload.get(), fp[1]), nullptr);
    c.Barrier(ds.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    c.list->CopyTextureRegion(Sub(depth.get(), 0), 0, 0, 0, Sub(ds.get(), 0), nullptr);
    const D3D12_BOX box{40, 20, 0, 52, 26, 1};
    c.list->CopyTextureRegion(Sub(part.get(), 0), 2, 1, 0, Sub(ds.get(), 0), &box);
    c.list->CopyTextureRegion(Sub(stencil.get(), 0), 0, 0, 0, Sub(ds.get(), 1), nullptr);
    for (D3D12Resource* r : {depth.get(), part.get(), stencil.get()})
        c.Barrier(r, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    c.list->ReadbackTextureForTest(depth.get(), got.data(), kW * 4);
    c.list->ReadbackTextureForTest(part.get(), got_part.data(), 16 * 4);
    c.list->ReadbackTextureForTest(stencil.get(), got_st.data(), kW);
    c.Submit();
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            assert(got[y * kW + x] == z(x, y));
            assert(got_st[y * kW + x] == st(x, y));
        }
    for (uint32_t y = 0; y < 6; ++y)
        for (uint32_t x = 0; x < 12; ++x) assert(got_part[(y + 1) * 16 + x + 2] == z(40 + x, 20 + y));
    std::printf("[test_d3d12_resources] D32_S8 planes copied into R32_FLOAT and R8_UINT textures OK\n");
}

void TestHeaps(Ctx& c) {
    D3D12Device& dev = *c.dev;
    // GetResourceAllocationInfo: buffers 64 KiB, textures never below Metal's size and alignment.
    const D3D12_RESOURCE_DESC b100 = Buffer(100);
    D3D12_RESOURCE_ALLOCATION_INFO ai = dev.GetResourceAllocationInfo(1, &b100, nullptr);
    assert(ai.SizeInBytes == 65536 && ai.Alignment == 65536);
    const D3D12_RESOURCE_DESC two[2] = {Tex2D(256, 256, 1, 0, DXGI_FORMAT_R8G8B8A8_UNORM), Buffer(70000)};
    D3D12_RESOURCE_ALLOCATION_INFO1 infos[2];
    ai = dev.GetResourceAllocationInfo(2, two, infos);
    const gpu::GpuSizeAndAlign metal = [&] {
        gpu::GpuTextureDesc td;
        td.format = gpu::GpuFormat::RGBA8;
        td.width = td.height = 256;
        td.mip_levels = 9;
        return dev.Gpu().TextureSizeAndAlign(td);
    }();
    assert(infos[0].Offset == 0 && infos[0].Alignment >= 65536 && infos[0].SizeInBytes >= metal.size &&
           infos[0].SizeInBytes >= 256 * 256 * 4);
    assert(infos[1].Offset == infos[0].SizeInBytes && infos[1].SizeInBytes == 131072);
    assert(ai.SizeInBytes >= infos[1].Offset + 131072 && ai.SizeInBytes % ai.Alignment == 0 &&
           ai.Alignment == infos[0].Alignment);
    D3D12_RESOURCE_DESC small = Tex2D(16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
    small.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
    const D3D12_RESOURCE_ALLOCATION_INFO small_ai = dev.GetResourceAllocationInfo(1, &small, nullptr);
    assert(small_ai.Alignment == 4096 || small_ai.Alignment == 65536);   // 4 KiB only if Metal's alignment allows it
    D3D12_RESOURCE_ALLOCATION_INFO msaa_ai{};
    if (dev.Gpu().SupportsSampleCount(4)) {
        D3D12_RESOURCE_DESC ms = Tex2D(64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        ms.SampleDesc.Count = 4;
        msaa_ai = dev.GetResourceAllocationInfo(1, &ms, nullptr);
        assert(msaa_ai.Alignment >= D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT);
        D3D12_HEAP_PROPERTIES def;
        def.Type = D3D12_HEAP_TYPE_DEFAULT;
        auto rt = dev.CreateCommittedResource(def, 0, ms, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr);
        assert(rt && rt->Texture()->desc.sample_count == 4);
    }
    D3D12_RESOURCE_DESC bad = Tex2D(16, 16, 1, 1, DXGI_FORMAT_UNKNOWN);
    assert(dev.GetResourceAllocationInfo(1, &bad, nullptr).SizeInBytes == ~0ull);

    // Heaps: tier 1 (buffers and textures apart).
    D3D12_HEAP_DESC hd;
    hd.SizeInBytes = 1 << 20;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Flags = 0;
    assert(!dev.CreateHeap(hd));   // buffers + textures in one heap
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    auto buffers = dev.CreateHeap(hd);
    hd.Flags = D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES;
    auto textures = dev.CreateHeap(hd);
    hd.Properties.Type = D3D12_HEAP_TYPE_UPLOAD;
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    auto uploads = dev.CreateHeap(hd);
    assert(buffers && textures && uploads && buffers->HoldsBuffers() && !textures->HoldsBuffers());

    // Placed buffers: two aliases of the same bytes in the UPLOAD heap share CPU and GPU address.
    auto up_a = dev.CreatePlacedResource(uploads.get(), 65536, Buffer(4096), D3D12_RESOURCE_STATE_GENERIC_READ, nullptr);
    auto up_b = dev.CreatePlacedResource(uploads.get(), 65536, Buffer(4096), D3D12_RESOURCE_STATE_GENERIC_READ, nullptr);
    assert(up_a && up_b && up_a->Heap() == uploads.get() && up_a->HeapOffset() == 65536);
    assert(up_a->Buffer()->cpu == up_b->Buffer()->cpu && up_a->GetGPUVirtualAddress() == up_b->GetGPUVirtualAddress());
    assert(up_a->GetGPUVirtualAddress() == uploads->Gpu()->gpu_address + 65536);
    assert(!dev.CreatePlacedResource(uploads.get(), 100, Buffer(16), D3D12_RESOURCE_STATE_GENERIC_READ, nullptr));   // unaligned
    assert(!dev.CreatePlacedResource(uploads.get(), 1 << 20, Buffer(16), D3D12_RESOURCE_STATE_GENERIC_READ, nullptr));   // past the end
    assert(!dev.CreatePlacedResource(textures.get(), 0, Buffer(16), D3D12_RESOURCE_STATE_COMMON, nullptr));   // texture heap
    assert(!dev.CreatePlacedResource(buffers.get(), 0, Tex2D(16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM),
                                     D3D12_RESOURCE_STATE_COMMON, nullptr));   // buffer heap
    assert(!dev.CreatePlacedResource(textures.get(), 0, Tex2D(16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
                                                              D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET),
                                     D3D12_RESOURCE_STATE_COMMON, nullptr));   // DENY_RT_DS_TEXTURES

    // DEFAULT buffer aliases: write through A, ALIASING barrier, read through B.
    auto def_a = dev.CreatePlacedResource(buffers.get(), 0, Buffer(4096), D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    auto def_b = dev.CreatePlacedResource(buffers.get(), 0, Buffer(256), D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr);
    assert(def_a && def_b && !def_a->Buffer()->cpu);
    D3D12_HEAP_PROPERTIES rb;
    rb.Type = D3D12_HEAP_TYPE_READBACK;
    auto readback = dev.CreateCommittedResource(rb, 0, Buffer(256), D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    auto* p = static_cast<uint8_t*>(up_a->Buffer()->cpu);
    for (uint32_t i = 0; i < 4096; ++i) p[i] = static_cast<uint8_t>(i * 13 + 5);
    c.Begin();
    c.list->CopyBufferRegion(def_a.get(), 0, up_b.get(), 0, 4096);
    D3D12_RESOURCE_BARRIER alias{};
    alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    alias.Aliasing = {def_a.get(), def_b.get()};
    c.list->ResourceBarrier(1, &alias);
    c.list->CopyBufferRegion(readback.get(), 0, def_b.get(), 0, 256);
    c.Submit();
    assert(std::memcmp(readback->Buffer()->cpu, p, 256) == 0);

    // Texture aliases in a placement MTLHeap: same description, same offset, same bytes.
    const D3D12_RESOURCE_DESC td = Tex2D(32, 32, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
    const D3D12_RESOURCE_ALLOCATION_INFO tai = dev.GetResourceAllocationInfo(1, &td, nullptr);
    assert(tai.SizeInBytes != ~0ull && tai.Alignment % 65536 == 0);
    auto tex_a = dev.CreatePlacedResource(textures.get(), tai.Alignment, td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    auto tex_b = dev.CreatePlacedResource(textures.get(), tai.Alignment, td, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr);
    assert(tex_a && tex_b && tex_a->Texture() != tex_b->Texture());
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    uint64_t total = 0;
    assert(D3D12GetCopyableFootprints(td, 0, 1, 0, &fp, nullptr, nullptr, &total));
    auto up_t = dev.CreatePlacedResource(uploads.get(), 131072, Buffer(total), D3D12_RESOURCE_STATE_GENERIC_READ, nullptr);
    assert(up_t);
    auto* t = reinterpret_cast<uint32_t*>(up_t->Buffer()->cpu);
    for (uint32_t y = 0; y < 32; ++y)
        for (uint32_t x = 0; x < 32; ++x) t[y * fp.Footprint.RowPitch / 4 + x] = 0xFF000000u | (y << 8) | x;
    std::vector<uint32_t> img(32 * 32);
    c.Begin();
    c.list->CopyTextureRegion(Sub(tex_a.get(), 0), 0, 0, 0, Placed(up_t.get(), fp), nullptr);
    alias.Aliasing = {tex_a.get(), tex_b.get()};
    c.list->ResourceBarrier(1, &alias);
    c.list->ReadbackTextureForTest(tex_b.get(), img.data(), 32 * 4);
    c.Submit();
    for (uint32_t y = 0; y < 32; ++y)
        for (uint32_t x = 0; x < 32; ++x) assert(img[y * 32 + x] == (0xFF000000u | (y << 8) | x));
    std::printf("[test_d3d12_resources] heaps: buffer + texture aliases through ALIASING barriers OK "
                "(tex align %llu, msaa align %llu, small align %llu)\n",
                static_cast<unsigned long long>(tai.Alignment), static_cast<unsigned long long>(msaa_ai.Alignment),
                static_cast<unsigned long long>(small_ai.Alignment));
}

void TestTypeless(Ctx& c) {
    D3D12Device& dev = *c.dev;
    D3D12_HEAP_PROPERTIES def;
    def.Type = D3D12_HEAP_TYPE_DEFAULT;
    // R8G8B8A8_TYPELESS: RGBA8 storage with an sRGB view; UNORM and SRGB SRVs pick one each.
    auto t = dev.CreateCommittedResource(def, 0, Tex2D(4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS),
                                         D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    assert(t && t->Texture()->desc.format == gpu::GpuFormat::RGBA8 && t->Texture()->srgb_resource_id != 0 &&
           t->Texture()->srgb_resource_id != t->Texture()->resource_id);
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 2;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    auto heap = dev.CreateDescriptorHeap(hd);
    assert(heap);
    const uint32_t inc = dev.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.u[1] = 1;   // MipLevels
    const D3D12_CPU_DESCRIPTOR_HANDLE h0 = heap->GetCPUDescriptorHandleForHeapStart();
    const D3D12_CPU_DESCRIPTOR_HANDLE h1 = h0.Offset(1, inc);
    dev.CreateShaderResourceView(t.get(), &srv, h0);
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    dev.CreateShaderResourceView(t.get(), &srv, h1);
    assert(heap->ResolveView(h0)->texture_view_id == t->Texture()->resource_id);
    assert(heap->ResolveView(h1)->texture_view_id == t->Texture()->srgb_resource_id);
    RoundTrip(c, t.get(), "R8G8B8A8_TYPELESS");
    // BC1_TYPELESS and B8G8R8A8_TYPELESS get the same treatment; R16_TYPELESS stays 16-bit colour.
    if (dev.Gpu().SupportsBC()) {
        auto bc = dev.CreateCommittedResource(def, 0, Tex2D(8, 8, 1, 1, DXGI_FORMAT_BC1_TYPELESS),
                                              D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
        assert(bc && bc->Texture()->desc.format == gpu::GpuFormat::BC1 && bc->Texture()->srgb_resource_id);
    }
    auto bgra = dev.CreateCommittedResource(def, 0, Tex2D(8, 8, 1, 1, DXGI_FORMAT_B8G8R8A8_TYPELESS),
                                            D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    assert(bgra && bgra->Texture()->desc.format == gpu::GpuFormat::BGRA8 && bgra->Texture()->srgb_resource_id);
    auto r16 = dev.CreateCommittedResource(def, 0, Tex2D(8, 8, 1, 1, DXGI_FORMAT_R16_TYPELESS),
                                           D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    assert(r16 && r16->Texture()->desc.format == gpu::GpuFormat::R16Float);
    // Depth families: R24G8_TYPELESS with ALLOW_DEPTH_STENCIL is Depth32Float_Stencil8 (no D24 on
    // Apple GPUs) and takes a D24 DSV; the optimized clear value is kept.
    D3D12_CLEAR_VALUE cv;
    cv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    cv.Depth = 1.0f;
    cv.Stencil = 7;
    auto ds = dev.CreateCommittedResource(def, 0, Tex2D(16, 16, 1, 1, DXGI_FORMAT_R24G8_TYPELESS,
                                                        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL),
                                          D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv);
    assert(ds && ds->Texture()->desc.format == gpu::GpuFormat::D32Float_S8);
    assert(ds->OptimizedClearValue() && ds->OptimizedClearValue()->Stencil == 7);
    D3D12_DESCRIPTOR_HEAP_DESC dsv_desc;
    dsv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsv_desc.NumDescriptors = 1;
    auto dsv_heap = dev.CreateDescriptorHeap(dsv_desc);
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    dev.CreateDepthStencilView(ds.get(), &dsv, dsv_heap->GetCPUDescriptorHandleForHeapStart());
    assert(dsv_heap->Resolve(dsv_heap->GetCPUDescriptorHandleForHeapStart())->kind == D3D12Descriptor::kDsv);
    // D24 depth upload: unorm24 converted to float on the way in (stencil plane copied as is).
    {
        uint64_t total = 0;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[2];
        uint32_t rows[2];
        assert(D3D12GetCopyableFootprints(ds->GetDesc(), 0, 2, 0, fp, rows, nullptr, &total));
        D3D12_HEAP_PROPERTIES up;
        up.Type = D3D12_HEAP_TYPE_UPLOAD;
        auto upload = dev.CreateCommittedResource(up, 0, Buffer(total), D3D12_RESOURCE_STATE_GENERIC_READ, nullptr);
        auto* u = static_cast<uint8_t*>(upload->Buffer()->cpu);
        for (uint32_t y = 0; y < 16; ++y)
            for (uint32_t x = 0; x < 16; ++x) {
                const uint32_t d24 = 0xFFFFFFu / 2;   // 0.5
                std::memcpy(u + fp[0].Offset + y * fp[0].Footprint.RowPitch + x * 4, &d24, 4);
                u[fp[1].Offset + y * fp[1].Footprint.RowPitch + x] = 7;
            }
        c.Begin();
        c.Barrier(ds.get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_DEST);
        c.list->CopyTextureRegion(Sub(ds.get(), 0), 0, 0, 0, Placed(upload.get(), fp[0]), nullptr);
        c.list->CopyTextureRegion(Sub(ds.get(), 1), 0, 0, 0, Placed(upload.get(), fp[1]), nullptr);
        c.Submit();
    }
    std::printf("[test_d3d12_resources] TYPELESS: UNORM / SRGB views, BC1/BGRA8/R16 families, D24 as D32S8 OK\n");
}

// Shadow cascades: one depth array, a DSV per slice, a clear per slice and a transition to read it. Each clear must land
// in its own slice, and before the read although nothing was drawn.
void TestDepthArraySlices(Ctx& c) {
    D3D12_HEAP_PROPERTIES def, rb;
    def.Type = D3D12_HEAP_TYPE_DEFAULT;
    rb.Type = D3D12_HEAP_TYPE_READBACK;
    auto tex = c.dev->CreateCommittedResource(def, 0, Tex2D(16, 16, 4, 1, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL),
                                              D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr);
    assert(tex && tex->Texture()->desc.format == gpu::GpuFormat::D32Float);
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    hd.NumDescriptors = 4;
    auto heap = c.dev->CreateDescriptorHeap(hd);
    const size_t inc = c.dev->GetDescriptorHandleIncrementSize(hd.Type);
    auto handle = [&](uint32_t s) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + s * inc}; };
    for (uint32_t s = 0; s < 4; ++s) {
        D3D12_DEPTH_STENCIL_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_D32_FLOAT;
        d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        d.FirstArraySlice = s;
        c.dev->CreateDepthStencilView(tex.get(), &d, handle(s));
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[4];
    uint64_t total = 0;
    assert(D3D12GetCopyableFootprints(tex->GetDesc(), 0, 4, 0, fp, nullptr, nullptr, &total));
    auto readback = c.dev->CreateCommittedResource(rb, 0, Buffer(total), D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    c.Begin();
    for (uint32_t s = 0; s < 4; ++s)
        c.list->ClearDepthStencilView(handle(s), D3D12_CLEAR_FLAG_DEPTH, 0.125f * static_cast<float>(s + 1), 0, 0, nullptr);
    c.Barrier(tex.get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (uint32_t s = 0; s < 4; ++s) c.list->CopyTextureRegion(Placed(readback.get(), fp[s]), 0, 0, 0, Sub(tex.get(), s), nullptr);
    c.Submit();
    const auto* p = static_cast<const uint8_t*>(readback->Buffer()->cpu);
    for (uint32_t s = 0; s < 4; ++s)
        for (uint32_t y = 0; y < 16; ++y)
            for (uint32_t x = 0; x < 16; ++x) {
                float v = 0;
                std::memcpy(&v, p + fp[s].Offset + y * fp[s].Footprint.RowPitch + x * 4, 4);
                assert(v == 0.125f * static_cast<float>(s + 1));
            }
    std::printf("[test_d3d12_resources] depth array: a DSV and a clear per slice OK\n");
}

} // namespace

int main() {
    TestFootprints();
    std::unique_ptr<D3D12Device> device = D3D12Device::Create();
    if (!device) {
        std::printf("[test_d3d12_resources] no Metal 4 device: GPU parts skipped\n");
        return 0;
    }
    auto queue = device->CreateCommandQueue(D3D12_COMMAND_QUEUE_DESC{});
    auto alloc = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT);
    auto list = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), nullptr);
    auto fence = device->CreateFence(0, 0);
    assert(queue && alloc && list && fence);
    assert(list->Close() == S_OK);
    Ctx c{device.get(), queue.get(), alloc.get(), list.get(), fence.get()};
    TestCopies(c);
    TestCrossFormatCopies(c);
    TestHeaps(c);
    TestTypeless(c);
    TestDepthArraySlices(c);
    std::printf("[test_d3d12_resources] OK (timeline %llu)\n",
                static_cast<unsigned long long>(device->Gpu().CompletedValue()));
    return 0;
}
