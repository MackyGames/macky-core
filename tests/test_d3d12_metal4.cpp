// DXGI + Direct3D 12 frontend on a real Metal 4 GPU (headless): format conversions, adapter,
// flip swap chain, RTV heap, upload vertex/index buffers, MSL pipeline state, root constants,
// barrier folding, clears folded into the render pass loadAction, fences and Present rotation.

#undef NDEBUG
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "macky/d3d12/d3d12_device.hpp"
#include "macky/dxgi/dxgi_device.hpp"

using namespace macky;
using namespace macky::d3d12;
using namespace macky::dxgi;

namespace {

const char* kMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VIn  { float2 pos [[attribute(0)]]; float4 color [[attribute(1)]]; };
struct VOut { float4 pos [[position]]; float4 color; };
struct Root { float4 tint; };

vertex VOut vs_main(VIn in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0, 1.0);
    o.color = in.color;
    return o;
}

// Root parameter 0 (32-bit constants) lands in [[buffer(0)]].
fragment float4 ps_main(VOut in [[stage_in]], constant Root& root [[buffer(0)]]) {
    return in.color * root.tint;
}
)MSL";

struct Vertex {
    float pos[2];
    float color[4];
};

constexpr uint32_t kSize = 64;
constexpr uint32_t kBlue = 0xFF0000FFu;    // BGRA8 word: A=FF R=00 G=00 B=FF
constexpr uint32_t kRed = 0xFFFF0000u;
constexpr uint32_t kGreen = 0xFF00FF00u;

uint32_t Pixel(const std::vector<uint32_t>& img, uint32_t x, uint32_t y) { return img[y * kSize + x]; }

void CheckFrame(const std::vector<uint32_t>& img, const char* tag) {
    std::printf("[test_d3d12_metal4] %s: corner %08X center %08X\n", tag, Pixel(img, 0, 0),
                Pixel(img, kSize / 2, kSize / 2));
    assert(Pixel(img, 0, 0) == kBlue);
    assert(Pixel(img, kSize - 1, 0) == kBlue);
    assert(Pixel(img, 0, kSize - 1) == kBlue);
    assert(Pixel(img, kSize - 1, kSize - 1) == kBlue);
    assert(Pixel(img, kSize / 2, kSize / 2) == kRed);
}

void TestFormats() {
    const DXGI_FORMAT canonical[] = {
        DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM,
        DXGI_FORMAT_R8G8B8A8_UNORM,     DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R16G16_FLOAT,
        DXGI_FORMAT_R32_FLOAT,          DXGI_FORMAT_D32_FLOAT,           DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
        DXGI_FORMAT_R16_FLOAT,          DXGI_FORMAT_R16_UINT,            DXGI_FORMAT_R8_UINT,
        DXGI_FORMAT_B8G8R8A8_UNORM,     DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_BC1_UNORM,
        DXGI_FORMAT_BC1_UNORM_SRGB,     DXGI_FORMAT_BC2_UNORM,           DXGI_FORMAT_BC2_UNORM_SRGB,
        DXGI_FORMAT_BC3_UNORM,          DXGI_FORMAT_BC3_UNORM_SRGB,
    };
    for (DXGI_FORMAT f : canonical) {
        const gpu::GpuFormat g = ToGpuFormat(f);
        assert(g != gpu::GpuFormat::Invalid);
        assert(FromGpuFormat(g) == f);
    }
    // Every core format except BGR10A2Unorm (no DXGI equivalent) round-trips the other way.
    for (uint16_t i = 1; i <= static_cast<uint16_t>(gpu::GpuFormat::D32Float_S8); ++i) {
        const auto g = static_cast<gpu::GpuFormat>(i);
        if (g == gpu::GpuFormat::BGR10A2Unorm) {
            assert(FromGpuFormat(g) == DXGI_FORMAT_UNKNOWN);
            continue;
        }
        assert(ToGpuFormat(FromGpuFormat(g)) == g);
    }
    assert(ToGpuFormat(DXGI_FORMAT_D24_UNORM_S8_UINT) == gpu::GpuFormat::D32Float_S8);   // no D24 on Apple GPUs
    assert(ToGpuFormat(DXGI_FORMAT_UNKNOWN) == gpu::GpuFormat::Invalid);
    assert(FromGpuFormat(gpu::GpuFormat::Invalid) == DXGI_FORMAT_UNKNOWN);
    assert(ToGpuVertexFormat(DXGI_FORMAT_R32G32_FLOAT) == gpu::GpuVertexFormat::Float2);
    assert(ToGpuVertexFormat(DXGI_FORMAT_B8G8R8A8_UNORM) == gpu::GpuVertexFormat::UChar4N_BGRA);
    assert(VertexFormatSize(DXGI_FORMAT_R32G32B32A32_FLOAT) == 16);
    std::printf("[test_d3d12_metal4] formats: %zu DXGI <-> GpuFormat round trips OK\n",
                sizeof(canonical) / sizeof(canonical[0]));
}

} // namespace

int main() {
    TestFormats();

    std::unique_ptr<D3D12Device> device = D3D12Device::Create();
    if (!device) {
        std::printf("[test_d3d12_metal4] no Metal 4 device: skipped\n");
        return 0;
    }
    gpu::GpuDevice& gpu = device->Gpu();

    // ---- Adapter ---------------------------------------------------------------------------
    DxgiFactory factory(&gpu);
    std::unique_ptr<DxgiAdapter> adapter;
    assert(factory.EnumAdapters(0, &adapter) == S_OK && adapter);
    DXGI_ADAPTER_DESC1 ad{};
    assert(adapter->GetDesc1(&ad) == S_OK);
    assert(adapter->Name().find("Apple") != std::string::npos);
    assert(ad.Description[0] == u'A' && ad.VendorId == 0x106Bu && ad.DedicatedVideoMemory > 0);
    std::unique_ptr<DxgiAdapter> none;
    assert(factory.EnumAdapters(1, &none) == DXGI_ERROR_NOT_FOUND && !none);
    std::printf("[test_d3d12_metal4] adapter: %s, %.1f GB\n", adapter->Name().c_str(),
                double(ad.DedicatedVideoMemory) / (1024.0 * 1024.0 * 1024.0));

    // ---- Queue + swap chain (2 x 64x64 BGRA8, headless) -------------------------------------
    std::unique_ptr<D3D12CommandQueue> queue = device->CreateCommandQueue(D3D12_COMMAND_QUEUE_DESC{});
    assert(queue);

    DXGI_SWAP_CHAIN_DESC1 scd;
    scd.Width = scd.Height = kSize;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.BufferCount = 2;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    std::unique_ptr<DxgiSwapChain> swap;
    {
        DXGI_SWAP_CHAIN_DESC1 bad = scd;
        bad.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;   // bitblt model: rejected by D3D12
        assert(factory.CreateSwapChainForLayer(gpu, nullptr, bad, &swap) == DXGI_ERROR_INVALID_CALL);
        bad = scd;
        bad.BufferCount = 4;
        assert(factory.CreateSwapChainForLayer(gpu, nullptr, bad, &swap) == DXGI_ERROR_INVALID_CALL);
    }
    assert(factory.CreateSwapChainForLayer(gpu, nullptr, scd, &swap) == S_OK && swap);
    assert(!swap->HasLayer() && swap->BufferCount() == 2 && swap->GetCurrentBackBufferIndex() == 0);
    assert(swap->GetBuffer(0) && swap->GetBuffer(1) && swap->GetBuffer(0) != swap->GetBuffer(1) && !swap->GetBuffer(2));

    std::unique_ptr<D3D12Resource> bb[2];
    for (uint32_t i = 0; i < 2; ++i) {
        bb[i] = device->WrapSwapChainBackBuffer(*swap, i);
        assert(bb[i] && !bb[i]->OwnsGpuResource() && bb[i]->Texture() == swap->GetBuffer(i));
        assert(bb[i]->GetDesc().Format == DXGI_FORMAT_B8G8R8A8_UNORM && bb[i]->GetDesc().Width == kSize);
    }
    assert(swap->BufferRefs() == 2);

    // ---- RTV heap ---------------------------------------------------------------------------
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 2;
    std::unique_ptr<D3D12DescriptorHeap> rtv_heap = device->CreateDescriptorHeap(hd);
    assert(rtv_heap);
    {
        D3D12_DESCRIPTOR_HEAP_DESC vis = hd;
        vis.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        assert(!device->CreateDescriptorHeap(vis));   // RTV heaps cannot be shader visible
    }
    const uint32_t inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    assert(inc == rtv_heap->GetDescriptorHandleIncrementSize() && inc > 0);
    assert(rtv_heap->GetGPUDescriptorHandleForHeapStart().ptr == 0);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[2];
    for (uint32_t i = 0; i < 2; ++i) {
        rtv[i] = rtv_heap->GetCPUDescriptorHandleForHeapStart().Offset(int32_t(i), inc);
        device->CreateRenderTargetView(bb[i].get(), nullptr, rtv[i]);
        const D3D12Descriptor* d = rtv_heap->Resolve(rtv[i]);
        assert(d && d->kind == D3D12Descriptor::kRtv && d->texture == swap->GetBuffer(i));
    }
    assert(!rtv_heap->Resolve(rtv[0].Offset(2, inc)));

    // ---- Allocator, command list (created recording), fence ---------------------------------
    std::unique_ptr<D3D12CommandAllocator> alloc = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT);
    assert(alloc);
    std::unique_ptr<D3D12GraphicsCommandList> cl =
        device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), nullptr);
    assert(cl);
    assert(alloc->Reset() == E_FAIL);   // a list is recording from it
    std::unique_ptr<D3D12Fence> fence = device->CreateFence(0, 0);
    assert(fence && fence->GetCompletedValue() == 0);

    // ---- UPLOAD vertex buffer: one red triangle ---------------------------------------------
    D3D12_HEAP_PROPERTIES upload;
    upload.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd;
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 3 * sizeof(Vertex);
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    assert(!device->CreateCommittedResource(upload, 0, bd, D3D12_RESOURCE_STATE_COMMON, nullptr));   // must be GENERIC_READ
    std::unique_ptr<D3D12Resource> vb =
        device->CreateCommittedResource(upload, 0, bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr);
    assert(vb && vb->Buffer() && vb->GetGPUVirtualAddress());
    const Vertex tri[3] = {{{-0.5f, -0.5f}, {1, 0, 0, 1}}, {{0.5f, -0.5f}, {1, 0, 0, 1}}, {{0.0f, 0.5f}, {1, 0, 0, 1}}};
    void* mapped = nullptr;
    assert(vb->Map(0, nullptr, &mapped) == S_OK && mapped && vb->MapCount() == 1);
    std::memcpy(mapped, tri, sizeof(tri));
    vb->Unmap(0, nullptr);
    assert(vb->MapCount() == 0);

    // ---- Pipeline state (VS + PS MSL) ---------------------------------------------------------
    const D3D12_INPUT_ELEMENT_DESC elems[2] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, D3D12_APPEND_ALIGNED_ELEMENT,
         D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    pd.VS = {kMsl, "vs_main", 0};
    pd.PS = {kMsl, "ps_main", 0};
    pd.InputLayout = {elems, 2};
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    std::unique_ptr<D3D12PipelineState> pso = device->CreateGraphicsPipelineStateFromMsl(pd);
    assert(pso && pso->Pipeline(gpu::GpuPrimitive::Triangles));
    assert(!pso->Pipeline(gpu::GpuPrimitive::Lines));   // not the PSO topology type
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC bad = pd;
        bad.PS = {"not msl", "nope", 0};
        assert(!device->CreateGraphicsPipelineStateFromMsl(bad));
    }

    const D3D12_VIEWPORT vp = {0.0f, 0.0f, float(kSize), float(kSize), 0.0f, 1.0f};
    const D3D12_RECT sc = {0, 0, int32_t(kSize), int32_t(kSize)};
    const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    const float tint[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    D3D12_VERTEX_BUFFER_VIEW vbv;
    vbv.BufferLocation = vb->GetGPUVirtualAddress();
    vbv.SizeInBytes = sizeof(tri);
    vbv.StrideInBytes = sizeof(Vertex);

    // ---- Frame 1: barrier -> RT -> clear blue -> draw -> barrier -> readback ------------------
    std::vector<uint32_t> img(kSize * kSize, 0);
    {
        const D3D12_RESOURCE_BARRIER to_rt = D3D12_RESOURCE_BARRIER::MakeTransition(
            bb[0].get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cl->ResourceBarrier(1, &to_rt);
        assert(cl->PendingBarrierCount() == 1);
        cl->OMSetRenderTargets(1, &rtv[0], false, nullptr);
        cl->ClearRenderTargetView(rtv[0], blue, 0, nullptr);
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);   // D3D12 always scissors: no rect, no pixels
        cl->SetPipelineState(pso.get());
        cl->SetGraphicsRoot32BitConstants(0, 4, tint, 0);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->IASetVertexBuffers(0, 1, &vbv);
        cl->DrawInstanced(3, 1, 0, 0);
        const D3D12_RESOURCE_BARRIER to_present = D3D12_RESOURCE_BARRIER::MakeTransition(
            bb[0].get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        cl->ResourceBarrier(1, &to_present);
        cl->ReadbackTextureForTest(bb[0].get(), img.data(), kSize * sizeof(uint32_t));
        assert(cl->Close() == S_OK);
        assert(cl->Close() == E_FAIL);
        assert(cl->SkippedDraws() == 0);
        // The clear folded into the draw's loadAction: a single render pass, two barrier batches.
        assert(cl->RenderPasses() == 1);
        assert(cl->BarrierBatches() == 2);

        D3D12GraphicsCommandList* lists[] = {cl.get()};
        queue->ExecuteCommandLists(1, lists);
        assert(queue->Signal(fence.get(), 1) == S_OK);
        assert(fence->WaitForValue(1) == S_OK);
        assert(fence->GetCompletedValue() == 1);
        assert(gpu.CompletedValue() >= queue->LastSubmitted());
        CheckFrame(img, "frame 1 (DrawInstanced)");
    }

    // ---- Barrier folding + clear-only pass on back buffer 1 -----------------------------------
    std::vector<uint32_t> img1(kSize * kSize, 0);
    {
        assert(alloc->Reset() == S_OK);
        assert(cl->Reset(alloc.get(), pso.get()) == S_OK);
        D3D12_RESOURCE_BARRIER b[2] = {
            D3D12_RESOURCE_BARRIER::MakeTransition(bb[1].get(), D3D12_RESOURCE_STATE_PRESENT,
                                                   D3D12_RESOURCE_STATE_RENDER_TARGET),
            D3D12_RESOURCE_BARRIER::MakeTransition(bb[1].get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                   D3D12_RESOURCE_STATE_PRESENT),
        };
        cl->ResourceBarrier(2, b);   // A->B->A: nothing left
        assert(cl->PendingBarrierCount() == 0 && cl->FoldedBarriers() == 2);
        b[0] = D3D12_RESOURCE_BARRIER::MakeTransition(bb[1].get(), D3D12_RESOURCE_STATE_PRESENT,
                                                      D3D12_RESOURCE_STATE_COPY_SOURCE);
        b[1] = D3D12_RESOURCE_BARRIER::MakeTransition(bb[1].get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET);
        cl->ResourceBarrier(2, b);   // A->B->C = A->C
        assert(cl->PendingBarrierCount() == 1 && cl->FoldedBarriers() == 3);

        const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
        cl->ClearRenderTargetView(rtv[1], green, 0, nullptr);   // never drawn to: clear-only pass
        cl->ReadbackTextureForTest(bb[1].get(), img1.data(), kSize * sizeof(uint32_t));
        assert(cl->Close() == S_OK);
        assert(cl->RenderPasses() == 1 && cl->BarrierBatches() == 1);
        D3D12GraphicsCommandList* lists[] = {cl.get()};
        queue->ExecuteCommandLists(1, lists);
        queue->ExecuteCommandLists(1, lists);   // already executed: skipped, not resubmitted
        assert(queue->Signal(fence.get(), 2) == S_OK);
        assert(fence->WaitForValue(2) == S_OK && fence->GetCompletedValue() == 2);
        std::printf("[test_d3d12_metal4] folding: 4 barriers -> 1, clear-only pass %08X\n", Pixel(img1, 5, 5));
        for (uint32_t c : img1) assert(c == kGreen);
    }

    // ---- Frame 2: indexed draw from an UPLOAD index buffer, UPLOAD -> DEFAULT copy -------------
    {
        bd.Width = 3 * sizeof(uint16_t);
        std::unique_ptr<D3D12Resource> ib_up =
            device->CreateCommittedResource(upload, 0, bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr);
        D3D12_HEAP_PROPERTIES def;
        def.Type = D3D12_HEAP_TYPE_DEFAULT;
        std::unique_ptr<D3D12Resource> ib =
            device->CreateCommittedResource(def, 0, bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
        assert(ib_up && ib && !ib->Buffer()->cpu);
        void* p = nullptr;
        assert(ib->Map(0, nullptr, &p) == E_INVALIDARG && !p);   // DEFAULT heap: not mappable
        assert(ib_up->Map(0, nullptr, &p) == S_OK);
        const uint16_t idx[3] = {2, 0, 1};
        std::memcpy(p, idx, sizeof(idx));
        ib_up->Unmap(0, nullptr);

        assert(alloc->Reset() == S_OK && cl->Reset(alloc.get(), nullptr) == S_OK);
        cl->CopyBufferRegion(ib.get(), 0, ib_up.get(), 0, sizeof(idx));
        const D3D12_RESOURCE_BARRIER b[2] = {
            D3D12_RESOURCE_BARRIER::MakeTransition(ib.get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                                   D3D12_RESOURCE_STATE_INDEX_BUFFER),
            D3D12_RESOURCE_BARRIER::MakeTransition(bb[0].get(), D3D12_RESOURCE_STATE_PRESENT,
                                                   D3D12_RESOURCE_STATE_RENDER_TARGET),
        };
        cl->ResourceBarrier(2, b);
        cl->OMSetRenderTargets(1, &rtv[0], false, nullptr);
        cl->ClearRenderTargetView(rtv[0], blue, 0, nullptr);
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
        cl->SetPipelineState(pso.get());
        cl->SetGraphicsRoot32BitConstants(0, 4, tint, 0);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->IASetVertexBuffers(0, 1, &vbv);
        D3D12_INDEX_BUFFER_VIEW ibv;
        ibv.BufferLocation = ib->GetGPUVirtualAddress();
        ibv.SizeInBytes = sizeof(idx);
        ibv.Format = DXGI_FORMAT_R16_UINT;
        cl->IASetIndexBuffer(&ibv);
        cl->DrawIndexedInstanced(3, 1, 0, 0, 0);
        std::fill(img.begin(), img.end(), 0u);
        cl->ReadbackTextureForTest(bb[0].get(), img.data(), kSize * sizeof(uint32_t));
        assert(cl->Close() == S_OK && cl->SkippedDraws() == 0 && cl->RenderPasses() == 1);
        D3D12GraphicsCommandList* lists[] = {cl.get()};
        queue->ExecuteCommandLists(1, lists);
        assert(queue->Signal(fence.get(), 3) == S_OK);
        assert(fence->WaitForValue(3) == S_OK);
        CheckFrame(img, "frame 2 (DrawIndexedInstanced)");
    }

    // ---- Present rotation 0 -> 1 -> 0 -----------------------------------------------------------
    assert(swap->GetCurrentBackBufferIndex() == 0);
    assert(swap->Present(1, DXGI_PRESENT_TEST) == S_OK && swap->GetCurrentBackBufferIndex() == 0);
    assert(swap->Present(1, 0) == S_OK && swap->GetCurrentBackBufferIndex() == 1);
    assert(swap->Present(1, 0) == S_OK && swap->GetCurrentBackBufferIndex() == 0);
    assert(swap->Present(5, 0) == DXGI_ERROR_INVALID_CALL);
    assert(swap->Present(0, DXGI_PRESENT_ALLOW_TEARING) == DXGI_ERROR_INVALID_CALL);   // no tearing flag
    assert(swap->PresentCount() == 2);
    std::printf("[test_d3d12_metal4] present: back buffer 0 -> 1 -> 0\n");

    // ---- ResizeBuffers: refused while back buffers are wrapped -------------------------------
    assert(swap->ResizeBuffers(0, 32, 32, DXGI_FORMAT_UNKNOWN, 0) == DXGI_ERROR_INVALID_CALL);
    bb[0].reset();
    bb[1].reset();
    assert(swap->BufferRefs() == 0);
    assert(swap->ResizeBuffers(3, 32, 32, DXGI_FORMAT_UNKNOWN, 0) == S_OK);
    assert(swap->BufferCount() == 3 && swap->GetBuffer(2) && swap->GetBuffer(0)->desc.width == 32);
    assert(swap->GetCurrentBackBufferIndex() == 0);
    for (uint32_t i = 0; i < 3; ++i) {
        assert(swap->Present(0, 0) == S_OK);
        assert(swap->GetCurrentBackBufferIndex() == (i + 1) % 3);
    }

    // ---- Fence edge cases ---------------------------------------------------------------------
    assert(fence->WaitForValue(99) == E_FAIL);   // nothing queued reaches 99
    assert(fence->SignalFromCpu(5) == S_OK && fence->GetCompletedValue() == 5);
    assert(fence->WaitForValue(4) == S_OK);

    // ---- Device lost: macOS revokes GPU access after repeated hangs (last: there is no way back) -----
    {
        std::unique_ptr<D3D12Fence> after = device->CreateFence(0, 0);
        assert(!gpu.Lost());
        gpu.SimulateLossForTest();
        gpu.Submit(gpu.BeginCommandList());
        assert(queue->Signal(after.get(), 1) == S_OK);
        assert(after->GetCompletedValue() == 0 && !gpu.Lost());   // a failed submission alone is not a loss
        assert(swap->Present(0, 0) == S_OK);
        assert(after->WaitForValue(1) == S_OK);                   // used to wait forever
        assert(gpu.Lost() && after->GetCompletedValue() == UINT64_MAX);
        assert(swap->Present(0, 0) == DXGI_ERROR_DEVICE_REMOVED);
        std::printf("[test_d3d12_metal4] device lost: no wait hangs, Present answers DEVICE_REMOVED OK\n");
    }

    std::printf("[test_d3d12_metal4] OK (timeline %llu)\n", static_cast<unsigned long long>(gpu.CompletedValue()));
    return 0;
}
