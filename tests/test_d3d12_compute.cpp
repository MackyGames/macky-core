// D3D12 batch 4 on a real Metal 4 GPU (headless, no game files):
//  - compute: a DXIL compute shader of our own (tests/fixtures/d3d12_compute, converted by Metal
//    Shader Converter) writes a UAV through a compute root signature (root constants + UAV table),
//    two dispatches ordered by a UAV barrier, read back through a READBACK buffer;
//  - ExecuteIndirect of dispatches: count buffer below and above MaxCommandCount, and none;
//  - ExecuteIndirect of DrawIndexed (count buffer, BaseVertexLocation in the record) and of Draw
//    with a count of 0;
//  - DrawInstanced / DrawIndexedInstanced with StartInstanceLocation != 0 ([[instance_id]] counts
//    from it, as SV_InstanceID + StartInstanceLocation addresses per-instance data on Windows).
// The DXIL comes from generate.sh next to the fixture; neither DXC nor the script runs here.

#undef NDEBUG
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "macky/d3d12/d3d12_device.hpp"
#include "macky/d3d12/dxil_translator.hpp"

using namespace macky;
using namespace macky::d3d12;
using namespace macky::dxgi;

namespace {

std::vector<uint8_t> ReadFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), {});
}

std::unique_ptr<D3D12Resource> Buffer(D3D12Device& dev, D3D12_HEAP_TYPE type, size_t bytes, uint32_t state) {
    D3D12_HEAP_PROPERTIES hp;
    hp.Type = type;
    D3D12_RESOURCE_DESC rd;
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (type == D3D12_HEAP_TYPE_DEFAULT) rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto r = dev.CreateCommittedResource(hp, 0, rd, state, nullptr);
    assert(r && r->Buffer());
    return r;
}

std::unique_ptr<D3D12Resource> Upload(D3D12Device& dev, const void* data, size_t bytes) {
    auto r = Buffer(dev, D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* p = nullptr;
    assert(r->Map(0, nullptr, &p) == S_OK);
    std::memcpy(p, data, bytes);
    r->Unmap(0, nullptr);
    return r;
}

void Run(D3D12Device& dev, D3D12GraphicsCommandList* list) {
    assert(list->Close() == S_OK);
    auto queue = dev.CreateCommandQueue(D3D12_COMMAND_QUEUE_DESC{});
    queue->ExecuteCommandLists(1, &list);
    dev.Gpu().Wait(queue->LastSubmitted());
    assert(dev.Gpu().GetFeedback().errors == 0);
}

D3D12_RESOURCE_BARRIER UavBarrier(D3D12Resource* r) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = r;
    return b;
}

// param 0: 2 root constants (b0), param 1: table with one UAV (u0); visible to all stages.
RootSignatureDesc ComputeRootSignature() {
    RootSignatureDesc d;
    d.version = kRootSignatureVersion1_1;
    RootParameter c;
    c.type = kRootParam32BitConstants;
    c.shader_register = 0;
    c.num_32bit_values = 2;
    RootParameter uav;
    uav.ranges.push_back({kRangeUav, 1, 0, 0, 0, 0});
    d.params = {c, uav};
    return d;
}

void TestCompute(D3D12Device& dev) {
    if (!MetalShaderConverterLinked()) {
        std::printf("[test_d3d12_compute] Metal Shader Converter not linked: compute test skipped\n");
        return;
    }
    const std::string dir = MACKY_D3D12_COMPUTE_DIR;
    const std::vector<uint8_t> rmw = ReadFile(dir + "/compute_rmw.dxil");
    const std::vector<uint8_t> atomic = ReadFile(dir + "/compute_atomic.dxil");
    assert(!rmw.empty() && !atomic.empty());
    const RootSignatureDesc rsd = ComputeRootSignature();
    auto tr = CreateMetalShaderConverterTranslator("");
    const DxilTranslation t_rmw = tr->Translate(rmw.data(), rmw.size(), ShaderStage::Compute, &rsd);
    const DxilTranslation t_atomic = tr->Translate(atomic.data(), atomic.size(), ShaderStage::Compute, &rsd);
    if (!t_rmw.ok || !t_atomic.ok) std::fprintf(stderr, "rmw: %s\natomic: %s\n", t_rmw.error.c_str(), t_atomic.error.c_str());
    assert(t_rmw.ok && t_atomic.ok);
    // [numthreads(8, 1, 1)] from the converter's reflection.
    assert(t_rmw.threadgroup_size[0] == 8 && t_rmw.threadgroup_size[1] == 1 && t_rmw.threadgroup_size[2] == 1);

    D3D12MetallibPipelineDesc md;
    md.state.compute = 1;
    md.root_signature = &rsd;
    md.cs = &t_rmw;
    std::unique_ptr<D3D12PipelineState> pso_rmw = dev.CreatePipelineStateFromMetallib(md);
    md.cs = &t_atomic;
    std::unique_ptr<D3D12PipelineState> pso_atomic = dev.CreatePipelineStateFromMetallib(md);
    if (!pso_rmw->Usable()) std::fprintf(stderr, "rmw PSO: %s\n", pso_rmw->UnusableReason().c_str());
    assert(pso_rmw->Usable() && pso_rmw->IsCompute() && pso_rmw->ComputePipeline());
    assert(pso_atomic->Usable() && pso_atomic->ComputePipeline() != pso_rmw->ComputePipeline());
    auto root = dev.CreateRootSignature(rsd);
    assert(root && root->LayoutHash() == pso_rmw->RootLayoutHash());

    constexpr uint32_t kWords = 32;
    auto out = Buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kWords * 4, D3D12_RESOURCE_STATE_COPY_DEST);
    const std::vector<uint32_t> zeros(kWords, 0);
    auto zero_src = Upload(dev, zeros.data(), kWords * 4);
    auto readback = Buffer(dev, D3D12_HEAP_TYPE_READBACK, kWords * 4, D3D12_RESOURCE_STATE_COPY_DEST);

    D3D12_DESCRIPTOR_HEAP_DESC hd;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    auto heap = dev.CreateDescriptorHeap(hd);
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud;
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.u[2] = kWords;   // NumElements
    ud.u[3] = 4;        // StructureByteStride
    dev.CreateUnorderedAccessView(out.get(), &ud, heap->GetCPUDescriptorHandleForHeapStart());

    // Indirect dispatch records (stride 16: D3D12_DISPATCH_ARGUMENTS + 4 bytes of padding) and the
    // count buffer {2, 5}.
    const uint32_t records[3][4] = {{1, 1, 1, 0}, {2, 1, 1, 0}, {4, 1, 1, 0}};
    auto args = Upload(dev, records, sizeof(records));
    const uint32_t counts[2] = {2, 5};
    auto count = Upload(dev, counts, sizeof(counts));
    D3D12IndirectSignature dispatch_sig;
    dispatch_sig.kind = D3D12IndirectSignature::kDispatch;
    dispatch_sig.stride = 16;

    auto alloc = dev.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE);
    auto list = dev.CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, alloc.get(), pso_rmw.get());
    list->CopyBufferRegion(out.get(), 0, zero_src.get(), 0, kWords * 4);
    const D3D12_RESOURCE_BARRIER to_uav = D3D12_RESOURCE_BARRIER::MakeTransition(
        out.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->ResourceBarrier(1, &to_uav);

    const uint64_t drops_before = dev.Drops().Total();
    list->Dispatch(4, 1, 1);   // no compute root signature yet: dropped and counted
    assert(dev.Drops().Counts().at(kDropNoComputeRootSignature) == 1);

    D3D12DescriptorHeap* heaps[1] = {heap.get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(root.get());
    list->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
    const uint32_t first[2] = {1, 1};   // out = out * 1 + 1
    list->SetComputeRoot32BitConstants(0, 2, first, 0);
    list->Dispatch(4, 1, 1);   // 32 threads: every word = 1
    const D3D12_RESOURCE_BARRIER uav = UavBarrier(out.get());
    list->ResourceBarrier(1, &uav);
    const uint32_t second[2] = {3, 2};   // out = out * 3 + 2
    list->SetComputeRoot32BitConstants(0, 2, second, 0);
    list->Dispatch(2, 1, 1);   // words 0..15 = 5 only if the first dispatch is done
    list->ResourceBarrier(1, &uav);

    list->SetPipelineState(pso_atomic.get());
    const uint32_t add10[2] = {0, 10};   // InterlockedAdd(out[id], 10)
    list->SetComputeRoot32BitConstants(0, 2, add10, 0);
    // count 2 of 3: records 0 and 1 (words 0..7 twice, 8..15 once).
    list->ExecuteIndirect(dispatch_sig, 3, args.get(), 0, count.get(), 0);
    // count 5 > MaxCommandCount 3: the three records.
    list->ExecuteIndirect(dispatch_sig, 3, args.get(), 0, count.get(), 4);
    // No count buffer: MaxCommandCount (1) records.
    list->ExecuteIndirect(dispatch_sig, 1, args.get(), 0, nullptr, 0);

    const D3D12_RESOURCE_BARRIER to_copy = D3D12_RESOURCE_BARRIER::MakeTransition(
        out.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1, &to_copy);
    list->CopyBufferRegion(readback.get(), 0, out.get(), 0, kWords * 4);
    Run(dev, list.get());

    // rmw: 0..15 = 5, 16..31 = 1. Then +10 per record that covers the word:
    // first call 0..7 +20, 8..15 +10; second 0..7 +30, 8..15 +20, 16..31 +10; third 0..7 +10.
    void* p = nullptr;
    assert(readback->Map(0, nullptr, &p) == S_OK);
    const auto* w = static_cast<const uint32_t*>(p);
    for (uint32_t i = 0; i < kWords; ++i) {
        const uint32_t want = i < 8 ? 65u : i < 16 ? 35u : 11u;
        if (w[i] != want) std::fprintf(stderr, "word %u = %u, want %u\n", i, w[i], want);
        assert(w[i] == want);
    }
    readback->Unmap(0, nullptr);
    assert(dev.Drops().Total() == drops_before + 1);
    assert(!dev.Drops().Counts().count(kDropComputeNotImplemented));
    std::printf("[test_d3d12_compute] compute: DXIL CS writes a UAV (root constants + UAV table), UAV barrier "
                "orders two dispatches, ExecuteIndirect dispatch with count 2/3, 5>3 and no count OK\n");
}

const char* kMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VIn  { float2 pos [[attribute(0)]]; };
struct VOut { float4 pos [[position]]; float4 color; };

// The color says which instance drew the pixel: 0 green, 1 red, 2 blue, other white.
vertex VOut vs_main(VIn in [[stage_in]], uint iid [[instance_id]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0, 1.0);
    o.color = iid == 0 ? float4(0, 1, 0, 1) : iid == 1 ? float4(1, 0, 0, 1) : iid == 2 ? float4(0, 0, 1, 1) : float4(1);
    return o;
}

fragment float4 ps_main(VOut in [[stage_in]]) { return in.color; }
)MSL";

void TestDraws(D3D12Device& dev) {
    const D3D12_INPUT_ELEMENT_DESC elems[1] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    pd.VS = {kMsl, "vs_main", 0};
    pd.PS = {kMsl, "ps_main", 0};
    pd.InputLayout = {elems, 1};
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    std::unique_ptr<D3D12PipelineState> pso = dev.CreateGraphicsPipelineStateFromMsl(pd);
    assert(pso);

    // 8x4 target: top half = two quads (left, right), bottom half only under the full-screen pair.
    constexpr uint32_t kW = 8, kH = 4;
    D3D12_HEAP_PROPERTIES def;
    D3D12_RESOURCE_DESC td;
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = kW;
    td.Height = kH;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    auto rt = dev.CreateCommittedResource(def, 0, td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr);
    assert(rt);
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    auto rtvs = dev.CreateDescriptorHeap(hd);
    dev.CreateRenderTargetView(rt.get(), nullptr, rtvs->GetCPUDescriptorHandleForHeapStart());

    const float verts[14][2] = {
        {-1, 0}, {0, 0}, {-1, 1}, {0, 1},                      // 0..3 left quad, top half
        {0, 0},  {1, 0}, {0, 1},  {1, 1},                      // 4..7 right quad, top half
        {-1, -1}, {1, -1}, {-1, 1}, {-1, 1}, {1, -1}, {1, 1},  // 8..13 full screen
    };
    auto vb = Upload(dev, verts, sizeof(verts));
    const uint16_t idx[6] = {0, 1, 2, 2, 1, 3};   // one quad; the right one is BaseVertexLocation 4
    auto ib = Upload(dev, idx, sizeof(idx));
    // DrawIndexed records {IndexCount, InstanceCount, StartIndex, BaseVertex, StartInstance}: the
    // right quad as instance 0 (green), then the left quad as instance 2 (blue) that count 1 skips.
    const int32_t indexed_records[2][5] = {{6, 1, 0, 4, 0}, {6, 1, 0, 0, 2}};
    auto indexed_args = Upload(dev, indexed_records, sizeof(indexed_records));
    // Draw record {VertexCount, InstanceCount, StartVertex, StartInstance}: full screen, count 0.
    const uint32_t draw_record[4] = {6, 1, 8, 3};
    auto draw_args = Upload(dev, draw_record, sizeof(draw_record));
    const uint32_t counts[2] = {1, 0};
    auto count = Upload(dev, counts, sizeof(counts));

    auto alloc = dev.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT);
    auto list = dev.CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.get(), pso.get());
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    list->OMSetRenderTargets(1, &rtv, false, nullptr);
    const float black[4] = {0, 0, 0, 0};
    list->ClearRenderTargetView(rtv, black, 0, nullptr);
    const D3D12_VIEWPORT vp = {0.0f, 0.0f, float(kW), float(kH), 0.0f, 1.0f};
    const D3D12_RECT sc = {0, 0, int32_t(kW), int32_t(kH)};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
    list->IASetVertexBuffers(0, 1, &vbv);
    const D3D12_INDEX_BUFFER_VIEW ibv{ib->GetGPUVirtualAddress(), sizeof(idx), DXGI_FORMAT_R16_UINT};
    list->IASetIndexBuffer(&ibv);

    list->DrawInstanced(6, 1, 8, 2);              // full screen, StartInstance 2: blue
    list->DrawIndexedInstanced(6, 1, 0, 0, 1);    // left quad, StartInstance 1: red
    D3D12IndirectSignature sig;
    sig.kind = D3D12IndirectSignature::kDrawIndexed;
    sig.stride = 20;
    list->ExecuteIndirect(sig, 2, indexed_args.get(), 0, count.get(), 0);   // right quad green only
    sig.kind = D3D12IndirectSignature::kDraw;
    sig.stride = 16;
    list->ExecuteIndirect(sig, 1, draw_args.get(), 0, count.get(), 4);      // count 0: nothing
    D3D12IndirectSignature with_constants = sig;
    with_constants.other_arguments = true;
    with_constants.arg_offset = 0;
    const uint64_t drops = dev.Drops().Total();
    list->ExecuteIndirect(with_constants, 1, draw_args.get(), 0, nullptr, 0);   // per-command root changes
    assert(dev.Drops().Total() == drops + 1 && dev.Drops().Counts().at(kDropIndirectRootChanges) == 1);

    std::vector<uint32_t> px(kW * kH, 0xDEADBEEFu);
    list->ReadbackTextureForTest(rt.get(), px.data(), kW * 4);
    assert(list->SkippedDraws() == 1);
    Run(dev, list.get());

    constexpr uint32_t kRed = 0xFF0000FFu, kGreen = 0xFF00FF00u, kBlue = 0xFFFF0000u;   // RGBA8 in memory
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            const uint32_t want = y >= kH / 2 ? kBlue : x < kW / 2 ? kRed : kGreen;
            if (px[y * kW + x] != want) std::fprintf(stderr, "pixel %u,%u = %08x, want %08x\n", x, y, px[y * kW + x], want);
            assert(px[y * kW + x] == want);
        }
    std::printf("[test_d3d12_compute] draws: StartInstance 1/2 (indexed and not), ExecuteIndirect DrawIndexed "
                "with count 1 of 2 and BaseVertex 4, Draw with count 0, per-command root changes dropped OK\n");
}

} // namespace

int main() {
    std::unique_ptr<D3D12Device> dev = D3D12Device::Create();
    if (!dev) {
        std::printf("[test_d3d12_compute] no Metal 4 device: skipped\n");
        return 0;
    }
    TestCompute(*dev);
    TestDraws(*dev);
    std::printf("[test_d3d12_compute] all tests passed\n");
    return 0;
}
