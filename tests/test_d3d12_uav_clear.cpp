// ID3D12GraphicsCommandList::ClearUnorderedAccessViewUint / Float on a real Metal 4 GPU (headless):
// the bytes left in textures (R32_FLOAT, R8G8B8A8_UNORM, R32_UINT, a TYPELESS resource seen as
// R32_UINT, a mip / array slice of a 2D array, depth slices of a 3D texture) and in raw and typed buffers,
// partial rects, recording order against copies, and the descriptor bookkeeping
// (CopyDescriptorsSimple carries the view; another view in the slot drops it). The value
// conversion (D3D12UavClearValue) is checked without a GPU first.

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

uint32_t Bits(float f) {
    uint32_t b;
    std::memcpy(&b, &f, 4);
    return b;
}
float Float(uint32_t b) {
    float f;
    std::memcpy(&f, &b, 4);
    return f;
}

void TestValues() {
    uint32_t out[4];
    const char* why = nullptr;
    auto fl = [](float a, float b, float c, float d) {
        static uint32_t r[4];
        r[0] = Bits(a), r[1] = Bits(b), r[2] = Bits(c), r[3] = Bits(d);
        return r;
    };
    // UNORM8: clamped, round to nearest even; the storage gets the float that encodes those bits.
    assert(D3D12UavClearValue(DXGI_FORMAT_R8G8B8A8_UNORM, gpu::GpuFormat::RGBA8, fl(1.0f, 0.5f, -3.0f, 2.0f), true,
                              out, &why));
    assert(Float(out[0]) == 1.0f && Float(out[1]) == 128.0f / 255.0f && Float(out[2]) == 0.0f && Float(out[3]) == 1.0f);
    // Uint clear of a UNORM view: the low 8 bits of each value, no conversion.
    const uint32_t u[4] = {1, 2, 300, 255};
    assert(D3D12UavClearValue(DXGI_FORMAT_R8G8B8A8_UNORM, gpu::GpuFormat::RGBA8, u, false, out, &why));
    assert(Float(out[0]) == 1.0f / 255.0f && Float(out[2]) == 44.0f / 255.0f && Float(out[3]) == 1.0f);
    // R32_UINT view over R32Float storage (R32_TYPELESS): the bits go through untouched.
    const uint32_t one[4] = {0x3F800000u, 0, 0, 0};
    assert(D3D12UavClearValue(static_cast<DXGI_FORMAT>(42), gpu::GpuFormat::R32Float, one, false, out, &why));
    assert(out[0] == 0x3F800000u && out[1] == 0);
    // Integer storage keeps raw bits; R16 masks.
    const uint32_t big[4] = {0x12345678u, 0, 0, 0};
    assert(D3D12UavClearValue(DXGI_FORMAT_R16_UINT, gpu::GpuFormat::R16Uint, big, false, out, &why));
    assert(out[0] == 0x5678u);
    // float16: finite values clamp to 65504; the storage float is the half's value.
    assert(D3D12UavClearValue(DXGI_FORMAT_R16_FLOAT, gpu::GpuFormat::R16Float, fl(1e9f, 0, 0, 0), true, out, &why));
    assert(Float(out[0]) == 65504.0f);
    assert(D3D12UavClearValue(DXGI_FORMAT_R16_FLOAT, gpu::GpuFormat::R16Float, fl(0.1f, 0, 0, 0), true, out, &why));
    assert(Float(out[0]) == 0.0999755859375f);   // 0x2E66
    // float11 / float10 (R11G11B10): no sign, truncated mantissa.
    assert(D3D12UavClearValue(DXGI_FORMAT_R11G11B10_FLOAT, gpu::GpuFormat::RG11B10Float, fl(1.0f, -2.0f, 0.5f, 9.0f),
                              true, out, &why));
    assert(Float(out[0]) == 1.0f && Float(out[1]) == 0.0f && Float(out[2]) == 0.5f && out[3] == 0);
    // R8G8B8A8_SNORM view over UNORM storage (an R8G8B8A8_TYPELESS resource): same channel sizes, so
    // the SNORM codes (-1 -> 0x81, 0.5 -> 64) land as bits and the storage reads them as UNORM.
    assert(D3D12UavClearValue(static_cast<DXGI_FORMAT>(31), gpu::GpuFormat::RGBA8, fl(-1.0f, 0.5f, 0, 0), true, out,
                              &why));
    assert(Float(out[0]) == 129.0f / 255.0f && Float(out[1]) == 64.0f / 255.0f);
    // Float clear of an integer view is invalid (D3D11.3) and refused.
    assert(!D3D12UavClearValue(DXGI_FORMAT_R32_UINT, gpu::GpuFormat::R32Uint, fl(1, 0, 0, 0), true, out, &why));
    // A view whose channel sizes differ from the storage is refused.
    assert(!D3D12UavClearValue(DXGI_FORMAT_R32_FLOAT, gpu::GpuFormat::R16Float, fl(1, 0, 0, 0), true, out, &why));
    std::printf("[test_d3d12_uav_clear] value conversion OK\n");
}

D3D12_RESOURCE_DESC Tex(D3D12_RESOURCE_DIMENSION dim, uint64_t w, uint32_t h, uint16_t depth_or_array, uint16_t mips,
                        DXGI_FORMAT f) {
    D3D12_RESOURCE_DESC d;
    d.Dimension = dim;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = depth_or_array;
    d.MipLevels = mips;
    d.Format = f;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return d;
}

D3D12_RESOURCE_DESC BufferDesc(uint64_t bytes) {
    D3D12_RESOURCE_DESC d;
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return d;
}

D3D12_UNORDERED_ACCESS_VIEW_DESC TexView(D3D12_UAV_DIMENSION dim, DXGI_FORMAT f, uint32_t mip, uint32_t first = 0,
                                         uint32_t count = 0) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC u;
    u.Format = f;
    u.ViewDimension = dim;
    u.u[0] = mip;
    u.u[1] = first;
    u.u[2] = count;
    return u;
}

struct Ctx {
    D3D12Device* dev;
    D3D12CommandQueue* queue;
    D3D12CommandAllocator* alloc;
    D3D12GraphicsCommandList* list;
    D3D12Fence* fence;
    D3D12DescriptorHeap* cpu_heap;   // not shader visible: where ClearUAV reads the view
    uint64_t fence_value = 0;
    uint32_t next_slot = 0;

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
    D3D12_CPU_DESCRIPTOR_HANDLE Slot() {
        D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += size_t(next_slot++) * cpu_heap->GetDescriptorHandleIncrementSize();
        return h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE Uav(D3D12Resource* r, const D3D12_UNORDERED_ACCESS_VIEW_DESC* d) {
        const D3D12_CPU_DESCRIPTOR_HANDLE h = Slot();
        dev->CreateUnorderedAccessView(r, d, h);
        return h;
    }
    void ClearF(D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12Resource* r, float a, float b, float c, float d,
                uint32_t n = 0, const D3D12_RECT* rects = nullptr) {
        const float v[4] = {a, b, c, d};
        list->ClearUnorderedAccessViewFloat({}, h, r, v, n, rects);
    }
    void ClearU(D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12Resource* r, uint32_t a, uint32_t b = 0, uint32_t c = 0,
                uint32_t d = 0, uint32_t n = 0, const D3D12_RECT* rects = nullptr) {
        const uint32_t v[4] = {a, b, c, d};
        list->ClearUnorderedAccessViewUint({}, h, r, v, n, rects);
    }
};

std::unique_ptr<D3D12Resource> Committed(Ctx& c, D3D12_HEAP_TYPE type, const D3D12_RESOURCE_DESC& d, uint32_t state) {
    D3D12_HEAP_PROPERTIES hp;
    hp.Type = type;
    auto r = c.dev->CreateCommittedResource(hp, 0, d, state, nullptr);
    assert(r);
    return r;
}

// Every subresource of `tex` into one READBACK buffer (GetCopyableFootprints layout).
struct Readback {
    std::unique_ptr<D3D12Resource> buffer;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp;
    const uint8_t* Row(uint32_t sub, uint32_t z, uint32_t y) const {
        const auto* base = static_cast<const uint8_t*>(buffer->Buffer()->cpu);
        return base + fp[sub].Offset + (uint64_t(z) * fp[sub].Footprint.Height + y) * fp[sub].Footprint.RowPitch;
    }
};

Readback CopyOut(Ctx& c, D3D12Resource* tex) {
    Readback rb;
    const uint32_t n = D3D12SubresourceCount(tex->GetDesc());
    rb.fp.resize(n);
    uint64_t total = 0;
    assert(D3D12GetCopyableFootprints(tex->GetDesc(), 0, n, 0, rb.fp.data(), nullptr, nullptr, &total));
    rb.buffer = Committed(c, D3D12_HEAP_TYPE_READBACK, BufferDesc(total), D3D12_RESOURCE_STATE_COPY_DEST);
    for (uint32_t s = 0; s < n; ++s) {
        D3D12_TEXTURE_COPY_LOCATION dst, src;
        dst.pResource = rb.buffer.get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = rb.fp[s];
        src.pResource = tex;
        src.SubresourceIndex = s;
        c.list->CopyTextureRegion(dst, 0, 0, 0, src, nullptr);
    }
    return rb;
}

void TestTextures(Ctx& c) {
    const uint32_t uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    // R32_FLOAT, whole view.
    auto r32f = Committed(c, D3D12_HEAP_TYPE_DEFAULT, Tex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 16, 8, 1, 1, DXGI_FORMAT_R32_FLOAT), uav);
    const auto r32f_view = TexView(D3D12_UAV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R32_FLOAT, 0);
    const auto h_r32f = c.Uav(r32f.get(), &r32f_view);
    // R8G8B8A8_UNORM: whole view, then a partial rect (and one fully outside, which does nothing).
    auto rgba = Committed(c, D3D12_HEAP_TYPE_DEFAULT, Tex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM), uav);
    const auto h_rgba = c.Uav(rgba.get(), nullptr);   // pDesc null: the resource's format, mip 0
    // R32_UINT, Uint clear.
    auto r32u = Committed(c, D3D12_HEAP_TYPE_DEFAULT, Tex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 8, 8, 1, 1, DXGI_FORMAT_R32_UINT), uav);
    const auto r32u_view = TexView(D3D12_UAV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R32_UINT, 0);
    const auto h_r32u = c.Uav(r32u.get(), &r32u_view);
    // R32_TYPELESS seen as R32_UINT: the view is created in one heap slot and copied to another.
    auto typeless = Committed(c, D3D12_HEAP_TYPE_DEFAULT, Tex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 8, 4, 1, 1, DXGI_FORMAT_R32_TYPELESS), uav);
    const auto tl_view = TexView(D3D12_UAV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R32_UINT, 0);
    const auto h_tl_src = c.Uav(typeless.get(), &tl_view);
    const auto h_tl = c.Slot();
    c.dev->CopyDescriptorsSimple(1, h_tl, h_tl_src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    c.Begin();
    c.ClearF(h_r32f, r32f.get(), 1.5f, 9.0f, 9.0f, 9.0f);
    c.ClearF(h_rgba, rgba.get(), 0.0f, 0.0f, 0.0f, 1.0f);
    const D3D12_RECT rects[2] = {{4, 2, 10, 7}, {40, 40, 50, 50}};
    c.ClearF(h_rgba, rgba.get(), 1.0f, 0.5f, 0.25f, 0.0f, 2, rects);
    c.ClearU(h_r32u, r32u.get(), 0xDEADBEEFu);
    c.ClearU(h_tl, typeless.get(), 0x3F800000u);
    Readback o_r32f = CopyOut(c, r32f.get()), o_rgba = CopyOut(c, rgba.get()), o_r32u = CopyOut(c, r32u.get()),
             o_tl = CopyOut(c, typeless.get());
    c.Submit();
    for (uint32_t y = 0; y < 8; ++y)
        for (uint32_t x = 0; x < 16; ++x) {
            float f;
            std::memcpy(&f, o_r32f.Row(0, 0, y) + 4 * x, 4);
            assert(f == 1.5f);
        }
    for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 16; ++x) {
            const uint8_t* p = o_rgba.Row(0, 0, y) + 4 * x;
            const bool in = x >= 4 && x < 10 && y >= 2 && y < 7;
            const uint8_t want[4] = {uint8_t(in ? 255 : 0), uint8_t(in ? 128 : 0), uint8_t(in ? 64 : 0),
                                     uint8_t(in ? 0 : 255)};
            if (std::memcmp(p, want, 4) != 0) {
                std::fprintf(stderr, "rgba (%u,%u) = %u %u %u %u\n", x, y, p[0], p[1], p[2], p[3]);
                assert(false);
            }
        }
    for (uint32_t y = 0; y < 8; ++y)
        for (uint32_t x = 0; x < 8; ++x) {
            uint32_t v;
            std::memcpy(&v, o_r32u.Row(0, 0, y) + 4 * x, 4);
            assert(v == 0xDEADBEEFu);
        }
    for (uint32_t y = 0; y < 4; ++y)
        for (uint32_t x = 0; x < 8; ++x) {
            uint32_t v;
            std::memcpy(&v, o_tl.Row(0, 0, y) + 4 * x, 4);
            assert(v == 0x3F800000u);
        }
    std::printf("[test_d3d12_uav_clear] R32_FLOAT, R8G8B8A8_UNORM (+ rect), R32_UINT, R32_TYPELESS as UINT OK\n");

    // Uint clear of a UNORM view: raw low bits.
    c.Begin();
    c.ClearU(h_rgba, rgba.get(), 1, 2, 300, 255);
    Readback o2 = CopyOut(c, rgba.get());
    c.Submit();
    const uint8_t want_bits[4] = {1, 2, 44, 255};
    assert(std::memcmp(o2.Row(0, 0, 5) + 4 * 3, want_bits, 4) == 0);

    // 2D array with mips: only (mip 1, slice 1) gets 7.
    auto arr = Committed(c, D3D12_HEAP_TYPE_DEFAULT, Tex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 8, 8, 3, 2, DXGI_FORMAT_R32_FLOAT), uav);
    const auto all0 = TexView(D3D12_UAV_DIMENSION_TEXTURE2DARRAY, DXGI_FORMAT_R32_FLOAT, 0, 0, 3);
    const auto all1 = TexView(D3D12_UAV_DIMENSION_TEXTURE2DARRAY, DXGI_FORMAT_R32_FLOAT, 1, 0, 3);
    const auto one = TexView(D3D12_UAV_DIMENSION_TEXTURE2DARRAY, DXGI_FORMAT_R32_FLOAT, 1, 1, 1);
    const auto h0 = c.Uav(arr.get(), &all0), h1 = c.Uav(arr.get(), &all1), h11 = c.Uav(arr.get(), &one);
    // 3D: depth slices 1..2 of 4 get 9 (FirstWSlice 1, WSize 2), the rest 0 (WSize -1: all).
    auto vol = Committed(c, D3D12_HEAP_TYPE_DEFAULT, Tex(D3D12_RESOURCE_DIMENSION_TEXTURE3D, 4, 4, 4, 1, DXGI_FORMAT_R32_UINT), uav);
    const auto vall = TexView(D3D12_UAV_DIMENSION_TEXTURE3D, DXGI_FORMAT_R32_UINT, 0, 0, 0xFFFFFFFFu);
    const auto vmid = TexView(D3D12_UAV_DIMENSION_TEXTURE3D, DXGI_FORMAT_R32_UINT, 0, 1, 2);
    const auto hv = c.Uav(vol.get(), &vall), hvm = c.Uav(vol.get(), &vmid);
    c.Begin();
    c.ClearF(h0, arr.get(), 0, 0, 0, 0);
    c.ClearF(h1, arr.get(), 0, 0, 0, 0);
    c.ClearF(h11, arr.get(), 7, 0, 0, 0);
    c.ClearU(hv, vol.get(), 0);
    c.ClearU(hvm, vol.get(), 9);
    Readback oa = CopyOut(c, arr.get()), ov = CopyOut(c, vol.get());
    c.Submit();
    for (uint32_t slice = 0; slice < 3; ++slice)
        for (uint32_t mip = 0; mip < 2; ++mip) {
            const uint32_t sub = mip + slice * 2, size = 8u >> mip;
            const float want = mip == 1 && slice == 1 ? 7.0f : 0.0f;
            for (uint32_t y = 0; y < size; ++y)
                for (uint32_t x = 0; x < size; ++x) {
                    float f;
                    std::memcpy(&f, oa.Row(sub, 0, y) + 4 * x, 4);
                    assert(f == want);
                }
        }
    for (uint32_t z = 0; z < 4; ++z)
        for (uint32_t y = 0; y < 4; ++y)
            for (uint32_t x = 0; x < 4; ++x) {
                uint32_t v;
                std::memcpy(&v, ov.Row(0, z, y) + 4 * x, 4);
                assert(v == (z == 1 || z == 2 ? 9u : 0u));
            }
    std::printf("[test_d3d12_uav_clear] Uint on UNORM, 2D array mip/slice, 3D depth slices OK\n");
}

void TestRawBuffer(Ctx& c) {
    constexpr uint32_t kWords = 64;
    auto buf = Committed(c, D3D12_HEAP_TYPE_DEFAULT, BufferDesc(kWords * 4), D3D12_RESOURCE_STATE_COPY_DEST);
    auto upload = Committed(c, D3D12_HEAP_TYPE_UPLOAD, BufferDesc(kWords * 4), D3D12_RESOURCE_STATE_GENERIC_READ);
    auto readback = Committed(c, D3D12_HEAP_TYPE_READBACK, BufferDesc(kWords * 4), D3D12_RESOURCE_STATE_COPY_DEST);
    auto* up = static_cast<uint32_t*>(upload->Buffer()->cpu);
    for (uint32_t i = 0; i < kWords; ++i) up[i] = 0x11111111u * (i % 8);
    // Raw view of words [8, 40): R32_TYPELESS + RAW.
    D3D12_UNORDERED_ACCESS_VIEW_DESC raw;
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    raw.u[0] = 8;    // FirstElement
    raw.u[2] = 32;   // NumElements
    raw.u[6] = D3D12_BUFFER_UAV_FLAG_RAW;
    const auto h = c.Uav(buf.get(), &raw);
    c.Begin();
    c.list->CopyBufferRegion(buf.get(), 0, upload.get(), 0, kWords * 4);   // before the clears
    c.ClearU(h, buf.get(), 0x12345678u);                                     // kernel path, whole view
    const D3D12_RECT r{2, 0, 6, 1};                                          // view elements [2, 6)
    c.ClearU(h, buf.get(), 0xA5A5A5A5u, 0, 0, 0, 1, &r);                     // fillBuffer path
    c.ClearF(h, buf.get(), 1.0f, 1.0f, 1.0f, 1.0f);                          // invalid: no format, skipped
    c.list->CopyBufferRegion(readback.get(), 0, buf.get(), 0, kWords * 4);  // after them
    c.Submit();
    const auto* out = static_cast<const uint32_t*>(readback->Buffer()->cpu);
    for (uint32_t i = 0; i < kWords; ++i) {
        uint32_t want = up[i];
        if (i >= 8 && i < 40) want = 0x12345678u;
        if (i >= 10 && i < 14) want = 0xA5A5A5A5u;
        if (out[i] != want) {
            std::fprintf(stderr, "word %u = %08x, want %08x\n", i, out[i], want);
            assert(false);
        }
    }
    std::printf("[test_d3d12_uav_clear] raw buffer (whole view, rect, float skipped, copy order) OK\n");
}

// Typed buffer views (RWBuffer<T>): the element range of the view gets the value in the view's
// format; the bytes around it stay. Every element size, a start that is not word aligned, rects.
void TestTypedBuffer(Ctx& c) {
    constexpr uint32_t kBytes = 1024;
    auto upload = Committed(c, D3D12_HEAP_TYPE_UPLOAD, BufferDesc(kBytes), D3D12_RESOURCE_STATE_GENERIC_READ);
    auto* up = static_cast<uint8_t*>(upload->Buffer()->cpu);
    for (uint32_t i = 0; i < kBytes; ++i) up[i] = uint8_t(i * 7 + 3);
    struct Case {
        uint32_t format, element, first, count;
        bool is_float;
        uint32_t raw[4];
        uint8_t want[16];   // one element
        bool cleared;
    };
    const Case cases[] = {
        {42, 4, 5, 40, false, {0x12345678u, 9, 9, 9}, {0x78, 0x56, 0x34, 0x12}, true},              // R32_UINT
        {42, 4, 0, 64, false, {0, 0, 0, 0}, {0, 0, 0, 0}, true},                                     // zero (blit)
        {41, 4, 7, 11, true, {Bits(1.5f), 0, 0, 0}, {0, 0, 0xC0, 0x3F}, true},                       // R32_FLOAT
        {57, 2, 3, 21, false, {0xABCD1234u, 0, 0, 0}, {0x34, 0x12}, true},                           // R16_UINT, odd start
        {54, 2, 1, 5, true, {Bits(1.0f), 0, 0, 0}, {0x00, 0x3C}, true},                              // R16_FLOAT
        {62, 1, 5, 13, false, {0x1FFu, 0, 0, 0}, {0xFF}, true},                                      // R8_UINT
        {61, 1, 8, 16, true, {Bits(0.5f), 0, 0, 0}, {128}, true},                                    // R8_UNORM, word path
        {28, 4, 2, 6, true, {Bits(1.0f), Bits(0.5f), Bits(-1.0f), Bits(0.25f)}, {255, 128, 0, 64}, true},
        {87, 4, 2, 6, true, {Bits(1.0f), Bits(0.5f), Bits(0.0f), Bits(0.25f)}, {0, 128, 255, 64}, true},   // BGRA order
        {24, 4, 1, 3, false, {1, 2, 3, 1}, {0x01, 0x08, 0x30, 0x40}, true},                          // R10G10B10A2
        {26, 4, 1, 3, true, {Bits(1.0f), Bits(2.0f), Bits(0.5f), 0}, {0xC0, 0x03, 0x20, 0x70}, true},   // R11G11B10
        {17, 8, 2, 7, false, {1, 2, 0, 0}, {1, 0, 0, 0, 2, 0, 0, 0}, true},                          // R32G32_UINT
        {10, 8, 1, 4, true, {Bits(1.0f), Bits(-2.0f), 0, Bits(0.5f)}, {0, 0x3C, 0, 0xC0, 0, 0, 0, 0x38}, true},
        {2, 16, 1, 3, true, {Bits(1.0f), Bits(2.0f), 0, Bits(-1.0f)},
         {0, 0, 0x80, 0x3F, 0, 0, 0, 0x40, 0, 0, 0, 0, 0, 0, 0x80, 0xBF}, true},                     // RGBA32_FLOAT
        {42, 4, 0, 8, true, {Bits(1.0f), 0, 0, 0}, {}, false},                                       // Float on UINT: dropped
    };
    for (const Case& k : cases) {
        auto buf = Committed(c, D3D12_HEAP_TYPE_DEFAULT, BufferDesc(kBytes), D3D12_RESOURCE_STATE_COPY_DEST);
        auto readback = Committed(c, D3D12_HEAP_TYPE_READBACK, BufferDesc(kBytes), D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_UNORDERED_ACCESS_VIEW_DESC d;
        d.Format = static_cast<DXGI_FORMAT>(k.format);
        d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        d.u[0] = k.first;
        d.u[2] = k.count;
        const auto h = c.cpu_heap->GetCPUDescriptorHandleForHeapStart();
        for (const bool rect : {false, true}) {
            c.dev->CreateUnorderedAccessView(buf.get(), &d, h);
            const D3D12_RECT r{1, 0, 3, 1};
            c.Begin();
            c.list->CopyBufferRegion(buf.get(), 0, upload.get(), 0, kBytes);
            const auto to_uav = D3D12_RESOURCE_BARRIER::MakeTransition(buf.get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            c.list->ResourceBarrier(1, &to_uav);
            if (k.is_float) {
                float v[4];
                std::memcpy(v, k.raw, sizeof(v));
                c.list->ClearUnorderedAccessViewFloat({}, h, buf.get(), v, rect, rect ? &r : nullptr);
            } else {
                c.list->ClearUnorderedAccessViewUint({}, h, buf.get(), k.raw, rect, rect ? &r : nullptr);
            }
            const auto to_copy = D3D12_RESOURCE_BARRIER::MakeTransition(buf.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                                         D3D12_RESOURCE_STATE_COPY_SOURCE);
            c.list->ResourceBarrier(1, &to_copy);
            c.list->CopyBufferRegion(readback.get(), 0, buf.get(), 0, kBytes);
            const auto back = D3D12_RESOURCE_BARRIER::MakeTransition(buf.get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                                      D3D12_RESOURCE_STATE_COPY_DEST);
            c.list->ResourceBarrier(1, &back);
            c.Submit();
            const auto* out = static_cast<const uint8_t*>(readback->Buffer()->cpu);
            const uint32_t from = (k.first + (rect ? 1 : 0)) * k.element;
            const uint32_t to = (k.first + (rect ? 3 : k.count)) * k.element;
            for (uint32_t i = 0; i < kBytes; ++i) {
                const uint8_t want = k.cleared && i >= from && i < to ? k.want[(i - from) % k.element] : up[i];
                if (out[i] != want) {
                    std::fprintf(stderr, "format %u rect %d byte %u = %02x, want %02x\n", k.format, rect, i, out[i], want);
                    assert(false);
                }
            }
        }
    }
    std::printf("[test_d3d12_uav_clear] typed buffers (1 to 16 byte elements, Uint / Float, rects) OK\n");
}

void TestBookkeeping(Ctx& c) {
    // A slot that gets another view no longer clears as the old UAV.
    auto tex = Committed(c, D3D12_HEAP_TYPE_DEFAULT,
                         Tex(D3D12_RESOURCE_DIMENSION_TEXTURE2D, 4, 4, 1, 1, DXGI_FORMAT_R32_FLOAT),
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const auto v = TexView(D3D12_UAV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R32_FLOAT, 0);
    const auto h = c.Uav(tex.get(), &v);
    c.Begin();
    c.ClearF(h, tex.get(), 3.0f, 0, 0, 0);
    c.dev->CreateShaderResourceView(nullptr, nullptr, h);   // null SRV in the same slot
    c.ClearF(h, tex.get(), 5.0f, 0, 0, 0);                  // empty entry: skipped (logged once)
    Readback o = CopyOut(c, tex.get());
    c.Submit();
    float f;
    std::memcpy(&f, o.Row(0, 0, 3) + 12, 4);
    assert(f == 3.0f);
    std::printf("[test_d3d12_uav_clear] descriptor bookkeeping OK\n");
}

} // namespace

int main() {
    TestValues();
    std::unique_ptr<D3D12Device> device = D3D12Device::Create();
    if (!device) {
        std::printf("[test_d3d12_uav_clear] no Metal 4 device: GPU parts skipped\n");
        return 0;
    }
    auto queue = device->CreateCommandQueue(D3D12_COMMAND_QUEUE_DESC{});
    auto alloc = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT);
    auto list = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), nullptr);
    auto fence = device->CreateFence(0, 0);
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 64;
    auto heap = device->CreateDescriptorHeap(hd);
    assert(queue && alloc && list && fence && heap);
    assert(list->Close() == S_OK);
    Ctx c{device.get(), queue.get(), alloc.get(), list.get(), fence.get(), heap.get()};
    TestTextures(c);
    TestRawBuffer(c);
    TestTypedBuffer(c);
    TestBookkeeping(c);
    std::printf("[test_d3d12_uav_clear] OK\n");
    return 0;
}
