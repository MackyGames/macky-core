// Several D3D12 command lists recorded at the same time (synthetic, no game files):
//  - timed: lists of copy + compute (root constants in the ring) + render, one at a time;
//  - two and three lists recorded at once and interleaved, on one queue and on three;
//  - a list held by a queue Wait while other lists record, submit and finish, released afterwards:
//    its root constants live in the ring, so ring blocks shared with the others would corrupt it;
//  - many lists, and a burst of lists open together: the pool of Metal command allocators and
//    the ring stay bounded and the idle allocators are collected.
// Every case checks the UAV words, the pixels and GPU feedback errors (run it with MTL_DEBUG_LAYER=1).
// A watchdog aborts the process if anything blocks.

#undef NDEBUG
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "macky/d3d12/d3d12_device.hpp"
#include "macky/d3d12/dxil_translator.hpp"

using namespace macky;
using namespace macky::d3d12;
using namespace macky::dxgi;

namespace {

constexpr uint32_t kWords = 32;
constexpr uint32_t kW = 8, kH = 4;
constexpr uint32_t kRed = 0xFF0000FFu, kGreen = 0xFF00FF00u, kBlue = 0xFFFF0000u;   // RGBA8 in memory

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

const char* kMsl = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct VIn  { float2 pos [[attribute(0)]]; };
struct VOut { float4 pos [[position]]; float4 color; };
// The instance picks the color: 0 green, 1 red, 2 blue.
vertex VOut vs_main(VIn in [[stage_in]], uint iid [[instance_id]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0, 1.0);
    o.color = iid == 0 ? float4(0, 1, 0, 1) : iid == 1 ? float4(1, 0, 0, 1) : float4(0, 0, 1, 1);
    return o;
}
fragment float4 ps_main(VOut in [[stage_in]]) { return in.color; }
)MSL";

// Shared state: compute PSO (cs_rmw: Out[i] = Out[i] * mul + add), root signature, graphics PSO.
struct Shared {
    D3D12Device* dev = nullptr;
    RootSignatureDesc rsd;
    std::unique_ptr<D3D12PipelineState> cs, gfx;
    std::unique_ptr<D3D12RootSignature> root;
    std::unique_ptr<D3D12Resource> zero, vb;
    bool compute = false;
};

// One unit of work in three steps, so that several lists can be recorded interleaved:
//   0: zero the UAV (copy), dispatch {1, add} on all 32 words, UAV barrier, {3, 2} on words 0..15
//   1: render pass: clear to black, full-screen quad with instance `color` (left half red over it)
//   2: copy the UAV to a READBACK buffer, read the render target back
// Expected: words 0..15 = 3 * add + 2, 16..31 = add; pixels left half red, right half by `color`.
// kind COMPUTE skips step 1; kind COPY only copies a pattern (step 2).
struct Job {
    Shared* s = nullptr;
    D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    uint32_t add = 0, color = 0;
    std::unique_ptr<D3D12CommandAllocator> alloc;
    std::unique_ptr<D3D12GraphicsCommandList> list;
    std::unique_ptr<D3D12Resource> out, readback, rt, pattern;
    std::unique_ptr<D3D12DescriptorHeap> heap, rtvs;
    std::vector<uint32_t> px;

    void Init(Shared& sh, D3D12_COMMAND_LIST_TYPE t, uint32_t a, uint32_t c) {
        s = &sh;
        type = t;
        add = a;
        color = c;
        D3D12Device& dev = *s->dev;
        alloc = dev.CreateCommandAllocator(t);
        out = Buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kWords * 4, D3D12_RESOURCE_STATE_COPY_DEST);
        readback = Buffer(dev, D3D12_HEAP_TYPE_READBACK, kWords * 4, D3D12_RESOURCE_STATE_COPY_DEST);
        std::memset(readback->Buffer()->cpu, 0xCD, kWords * 4);
        if (t == D3D12_COMMAND_LIST_TYPE_COPY) {
            std::vector<uint32_t> p(kWords);
            for (uint32_t i = 0; i < kWords; ++i) p[i] = a * 1000 + i;
            pattern = Upload(dev, p.data(), kWords * 4);
            return;
        }
        D3D12_DESCRIPTOR_HEAP_DESC hd;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 1;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        heap = dev.CreateDescriptorHeap(hd);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.u[2] = kWords;
        ud.u[3] = 4;
        dev.CreateUnorderedAccessView(out.get(), &ud, heap->GetCPUDescriptorHandleForHeapStart());
        if (t != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
        D3D12_HEAP_PROPERTIES def;
        D3D12_RESOURCE_DESC td;
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = kW;
        td.Height = kH;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        rt = dev.CreateCommittedResource(def, 0, td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr);
        assert(rt);
        D3D12_DESCRIPTOR_HEAP_DESC rd;
        rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rd.NumDescriptors = 1;
        rtvs = dev.CreateDescriptorHeap(rd);
        dev.CreateRenderTargetView(rt.get(), nullptr, rtvs->GetCPUDescriptorHandleForHeapStart());
    }

    void Begin() {
        if (!list) list = s->dev->CreateCommandList(0, type, alloc.get(), nullptr);
        else assert(list->Reset(alloc.get(), nullptr) == S_OK);
        assert(list);
        std::memset(readback->Buffer()->cpu, 0xCD, kWords * 4);
        px.assign(kW * kH, 0xDEADBEEFu);
    }

    void Step(int n) {
        D3D12GraphicsCommandList* l = list.get();
        if (type == D3D12_COMMAND_LIST_TYPE_COPY) {
            if (n == 2) l->CopyBufferRegion(readback.get(), 0, pattern.get(), 0, kWords * 4);
            return;
        }
        if (n == 0) {
            l->CopyBufferRegion(out.get(), 0, s->zero.get(), 0, kWords * 4);
            if (!s->compute) return;
            const D3D12_RESOURCE_BARRIER to_uav = D3D12_RESOURCE_BARRIER::MakeTransition(
                out.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            l->ResourceBarrier(1, &to_uav);
            l->SetPipelineState(s->cs.get());
            D3D12DescriptorHeap* heaps[1] = {heap.get()};
            l->SetDescriptorHeaps(1, heaps);
            l->SetComputeRootSignature(s->root.get());
            l->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
            const uint32_t first[2] = {1, add};
            l->SetComputeRoot32BitConstants(0, 2, first, 0);
            l->Dispatch(4, 1, 1);
            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.UAV.pResource = out.get();
            l->ResourceBarrier(1, &uav);
            const uint32_t second[2] = {3, 2};
            l->SetComputeRoot32BitConstants(0, 2, second, 0);
            l->Dispatch(2, 1, 1);
            const D3D12_RESOURCE_BARRIER to_copy = D3D12_RESOURCE_BARRIER::MakeTransition(
                out.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            l->ResourceBarrier(1, &to_copy);
        } else if (n == 1) {
            if (type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
            l->SetPipelineState(s->gfx.get());
            const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
            l->OMSetRenderTargets(1, &rtv, false, nullptr);
            const float black[4] = {0, 0, 0, 0};
            l->ClearRenderTargetView(rtv, black, 0, nullptr);
            const D3D12_VIEWPORT vp = {0.0f, 0.0f, float(kW), float(kH), 0.0f, 1.0f};
            const D3D12_RECT sc = {0, 0, int32_t(kW), int32_t(kH)};
            l->RSSetViewports(1, &vp);
            l->RSSetScissorRects(1, &sc);
            l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            const D3D12_VERTEX_BUFFER_VIEW vbv{s->vb->GetGPUVirtualAddress(), 12 * 8, 8};
            l->IASetVertexBuffers(0, 1, &vbv);
            l->DrawInstanced(6, 1, 0, color);   // full screen
            l->DrawInstanced(6, 1, 6, 1);       // left half red
        } else {
            if (!s->compute) {
                const D3D12_RESOURCE_BARRIER to_copy = D3D12_RESOURCE_BARRIER::MakeTransition(
                    out.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                l->ResourceBarrier(1, &to_copy);
            }
            l->CopyBufferRegion(readback.get(), 0, out.get(), 0, kWords * 4);
            if (type == D3D12_COMMAND_LIST_TYPE_DIRECT) l->ReadbackTextureForTest(rt.get(), px.data(), kW * 4);
        }
    }

    void Record() {
        Begin();
        for (int n = 0; n < 3; ++n) Step(n);
        assert(list->Close() == S_OK);
    }

    void Check(const char* what) const {
        const auto* w = static_cast<const uint32_t*>(readback->Buffer()->cpu);
        for (uint32_t i = 0; i < kWords; ++i) {
            uint32_t want;
            if (type == D3D12_COMMAND_LIST_TYPE_COPY) want = add * 1000 + i;
            else if (!s->compute) want = 0;
            else want = i < 16 ? 3 * add + 2 : add;
            if (w[i] != want) {
                std::fprintf(stderr, "[test_d3d12_concurrent_lists] %s: word %u = %u, want %u (add %u)\n", what, i,
                             w[i], want, add);
                std::abort();
            }
        }
        if (type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
        const uint32_t right = color == 0 ? kGreen : color == 1 ? kRed : kBlue;
        for (uint32_t y = 0; y < kH; ++y)
            for (uint32_t x = 0; x < kW; ++x) {
                const uint32_t want = x < kW / 2 ? kRed : right;
                if (px[y * kW + x] != want) {
                    std::fprintf(stderr, "[test_d3d12_concurrent_lists] %s: pixel %u,%u = %08x, want %08x\n", what,
                                 x, y, px[y * kW + x], want);
                    std::abort();
                }
            }
    }
};

D3D12_COMMAND_QUEUE_DESC QDesc(D3D12_COMMAND_LIST_TYPE t) {
    D3D12_COMMAND_QUEUE_DESC q{};
    q.Type = t;
    return q;
}

void Execute(D3D12CommandQueue& q, Job& j) {
    D3D12GraphicsCommandList* l[] = {j.list.get()};
    q.ExecuteCommandLists(1, l);
}

void Finish(D3D12Device& dev) {
    gpu::GpuDevice& g = dev.Gpu();
    if (g.SubmittedValue()) g.Wait(g.SubmittedValue());
    assert(g.GetFeedback().errors == 0);
}

} // namespace

int main() {
    std::atomic<bool> done{false};
    std::thread watchdog([&] {
        for (int i = 0; i < 600 && !done; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!done) {
            std::fprintf(stderr, "[test_d3d12_concurrent_lists] TIMEOUT (60 s): something blocks\n");
            std::_Exit(2);
        }
    });
    std::unique_ptr<D3D12Device> dev = D3D12Device::Create();
    if (!dev) {
        std::printf("[test_d3d12_concurrent_lists] no Metal 4 device: skipped\n");
        done = true;
        watchdog.join();
        return 0;
    }
    gpu::GpuDevice& gpu = dev->Gpu();

    Shared sh;
    sh.dev = dev.get();
    sh.rsd.version = kRootSignatureVersion1_1;
    {
        RootParameter c;
        c.type = kRootParam32BitConstants;
        c.shader_register = 0;
        c.num_32bit_values = 2;
        RootParameter uav;
        uav.ranges.push_back({kRangeUav, 1, 0, 0, 0, 0});
        sh.rsd.params = {c, uav};
    }
    sh.compute = MetalShaderConverterLinked();
    if (sh.compute) {
        const std::vector<uint8_t> rmw = ReadFile(std::string(MACKY_D3D12_COMPUTE_DIR) + "/compute_rmw.dxil");
        assert(!rmw.empty());
        auto tr = CreateMetalShaderConverterTranslator("");
        const DxilTranslation t = tr->Translate(rmw.data(), rmw.size(), ShaderStage::Compute, &sh.rsd);
        assert(t.ok);
        D3D12MetallibPipelineDesc md;
        md.state.compute = 1;
        md.root_signature = &sh.rsd;
        md.cs = &t;
        sh.cs = dev->CreatePipelineStateFromMetallib(md);
        assert(sh.cs && sh.cs->Usable());
        sh.root = dev->CreateRootSignature(sh.rsd);
        assert(sh.root);
    } else {
        std::printf("[test_d3d12_concurrent_lists] Metal Shader Converter not linked: copies and draws only\n");
    }
    {
        const D3D12_INPUT_ELEMENT_DESC elems[1] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
        pd.VS = {kMsl, "vs_main", 0};
        pd.PS = {kMsl, "ps_main", 0};
        pd.InputLayout = {elems, 1};
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        sh.gfx = dev->CreateGraphicsPipelineStateFromMsl(pd);
        assert(sh.gfx);
        const float verts[12][2] = {
            {-1, -1}, {1, -1}, {-1, 1}, {-1, 1}, {1, -1}, {1, 1},   // full screen
            {-1, -1}, {0, -1}, {-1, 1}, {-1, 1}, {0, -1}, {0, 1},   // left half
        };
        sh.vb = Upload(*dev, verts, sizeof(verts));
        const std::vector<uint32_t> zeros(kWords, 0);
        sh.zero = Upload(*dev, zeros.data(), kWords * 4);
    }

    auto direct = dev->CreateCommandQueue(QDesc(D3D12_COMMAND_LIST_TYPE_DIRECT));
    auto compute = dev->CreateCommandQueue(QDesc(D3D12_COMMAND_LIST_TYPE_COMPUTE));
    auto copy = dev->CreateCommandQueue(QDesc(D3D12_COMMAND_LIST_TYPE_COPY));
    assert(direct && compute && copy);

    // ---- 0. Timed: one list at a time (copy + compute + render), at most 3 in flight ----------------
    {
        constexpr int kLists = 600;
        Job jobs[3];
        for (int i = 0; i < 3; ++i) jobs[i].Init(sh, D3D12_COMMAND_LIST_TYPE_DIRECT, 7 + i, i);
        double best = 1e9;
        for (int rep = 0; rep < 5; ++rep) {
            gpu::GpuTimeline fence[3] = {};
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < kLists; ++i) {
                Job& j = jobs[i % 3];
                if (fence[i % 3]) gpu.Wait(fence[i % 3]);
                j.Record();
                Execute(*direct, j);
                fence[i % 3] = direct->LastSubmitted();
            }
            Finish(*dev);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (ms < best) best = ms;
        }
        for (Job& j : jobs) j.Check("timed");
        std::printf("[test_d3d12_concurrent_lists] timed: %d lists (copy+compute+render), best of 5 = %.2f ms "
                    "(%.1f us per list)\n",
                    kLists, best, best * 1000.0 / kLists);
    }

    // ---- 1. Two lists recorded at once, interleaved, one queue ---------------------------------------
    {
        Job a, b;
        a.Init(sh, D3D12_COMMAND_LIST_TYPE_DIRECT, 11, 0);
        b.Init(sh, D3D12_COMMAND_LIST_TYPE_DIRECT, 22, 2);
        a.Begin();
        b.Begin();
        for (int n = 0; n < 3; ++n) {
            b.Step(n);
            a.Step(n);
        }
        assert(b.list->Close() == S_OK && a.list->Close() == S_OK);
        Execute(*direct, b);   // the second one opened is submitted first
        Execute(*direct, a);
        Finish(*dev);
        a.Check("two lists, a");
        b.Check("two lists, b");
        std::printf("[test_d3d12_concurrent_lists] two lists recorded at once on one queue OK\n");
    }

    // ---- 2. Three lists recorded at once on three queues -------------------------------------------
    {
        Job d, c, x;
        d.Init(sh, D3D12_COMMAND_LIST_TYPE_DIRECT, 31, 1);
        c.Init(sh, D3D12_COMMAND_LIST_TYPE_COMPUTE, 32, 0);
        x.Init(sh, D3D12_COMMAND_LIST_TYPE_COPY, 33, 0);
        x.Begin();
        d.Begin();
        c.Begin();
        for (int n = 0; n < 3; ++n) {
            c.Step(n);
            x.Step(n);
            d.Step(n);
        }
        assert(x.list->Close() == S_OK && c.list->Close() == S_OK && d.list->Close() == S_OK);
        Execute(*copy, x);
        Execute(*direct, d);
        Execute(*compute, c);
        Finish(*dev);
        d.Check("three queues, direct");
        c.Check("three queues, compute");
        x.Check("three queues, copy");
        std::printf("[test_d3d12_concurrent_lists] three lists recorded at once on direct, compute and copy OK\n");
    }

    // ---- 3. A list held by a Wait while others record, submit and finish ---------------------------
    {
        auto gate = dev->CreateFence(0, 0), held_done = dev->CreateFence(0, 0);
        Job held, open;
        held.Init(sh, D3D12_COMMAND_LIST_TYPE_DIRECT, 41, 2);
        open.Init(sh, D3D12_COMMAND_LIST_TYPE_DIRECT, 42, 0);
        open.Begin();
        open.Step(0);                             // stays open across the whole case
        held.Record();
        assert(direct->Wait(gate.get(), 1) == S_OK);
        Execute(*direct, held);
        assert(direct->Signal(held_done.get(), 1) == S_OK);
        assert(direct->HeldOperations() == 3);

        // Other lists on the compute queue and on a second direct queue, each finished before the
        // next: ring blocks and allocators are recycled while `held` and `open` still hold theirs.
        auto direct2 = dev->CreateCommandQueue(QDesc(D3D12_COMMAND_LIST_TYPE_DIRECT));
        Job others[2];
        others[0].Init(sh, D3D12_COMMAND_LIST_TYPE_COMPUTE, 50, 0);
        others[1].Init(sh, D3D12_COMMAND_LIST_TYPE_DIRECT, 51, 1);
        for (int i = 0; i < 40; ++i) {
            Job& o = others[i % 2];
            D3D12CommandQueue& q = o.type == D3D12_COMMAND_LIST_TYPE_DIRECT ? *direct2 : *compute;
            o.add = 100 + i;
            o.Record();
            Execute(q, o);
            gpu.Wait(q.LastSubmitted());
            o.Check("others while held");
            if (i == 20) open.Step(1);            // the open list keeps recording in between
        }
        assert(direct->HeldOperations() == 3 && held_done->GetCompletedValue() == 0);
        assert(gate->SignalFromCpu(1) == S_OK);   // releases `held`
        assert(direct->HeldOperations() == 0);
        assert(held_done->WaitForValue(1) == S_OK);
        held.Check("held by a Wait");
        open.Step(2);
        assert(open.list->Close() == S_OK);
        Execute(*direct, open);
        Finish(*dev);
        open.Check("open across the held case");
        std::printf("[test_d3d12_concurrent_lists] list held by a Wait while 40 others finish, released after OK\n");
    }

    // ---- 3b. Several threads at once, each on its own list; only Begin, Close and Execute take turns -------------
    {
        constexpr int kThreads = 6, kRounds = 150;
        constexpr uint32_t kViews = 64;
        auto shared = Buffer(*dev, D3D12_HEAP_TYPE_DEFAULT, 64 * kViews, D3D12_RESOURCE_STATE_COMMON);
        std::vector<std::atomic<uint64_t>> ids(kRounds * kViews);   // the texture buffer of each view, the same for every thread
        std::vector<std::unique_ptr<D3D12Resource>> buffers;
        for (int i = 0; i < kRounds; ++i) buffers.push_back(Buffer(*dev, D3D12_HEAP_TYPE_DEFAULT, 64 * kViews, D3D12_RESOURCE_STATE_COMMON));
        std::vector<Job> jobs(kThreads);
        for (int i = 0; i < kThreads; ++i) jobs[i].Init(sh, D3D12_COMMAND_LIST_TYPE_DIRECT, 400 + i, i % 3);
        std::mutex turn;
        std::atomic<int> wrong{0}, ready{0};
        std::vector<std::thread> ts;
        for (int i = 0; i < kThreads; ++i)
            ts.emplace_back([&, i] {
                Job& j = jobs[i];
                D3D12_DESCRIPTOR_HEAP_DESC hd;
                hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
                hd.NumDescriptors = 2 * kViews;
                std::unique_ptr<D3D12DescriptorHeap> heap;
                { const std::lock_guard<std::mutex> l(turn); heap = dev->CreateDescriptorHeap(hd); }
                const size_t at = heap->GetCPUDescriptorHandleForHeapStart().ptr;
                const auto* e = reinterpret_cast<const D3D12GpuDescriptor*>(at);
                for (int round = 0; round < kRounds; ++round) {
                    ++ready;
                    while (ready < kThreads * (round + 1)) std::this_thread::yield();   // the same new buffer at the same time
                    gpu::GpuCommandList* raw;
                    { const std::lock_guard<std::mutex> l(turn); j.Begin(); raw = gpu.BeginCommandList(); }
                    std::vector<const uint8_t*> mine;
                    for (uint32_t v = 0; v < kViews; ++v) {
                        D3D12_UNORDERED_ACCESS_VIEW_DESC ud;
                        ud.Format = DXGI_FORMAT_R32_UINT;
                        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                        ud.u[0] = 16 * v;
                        ud.u[2] = 16;
                        dev->CreateUnorderedAccessView(buffers[round].get(), &ud, {at + v * sizeof(D3D12GpuDescriptor)});
                        uint64_t none = 0;
                        const uint64_t id = e[v].texture_view_id;
                        if (!id || (!ids[round * kViews + v].compare_exchange_strong(none, id) && none != id)) ++wrong;
                        gpu::GpuAllocation a = raw->Ring().Allocate(16 << 10, 256);   // blocks come and go between the lists
                        std::memset(a.cpu, i + 1, 16 << 10);
                        mine.push_back(static_cast<const uint8_t*>(a.cpu));
                    }
                    dev->CopyDescriptorsSimple(kViews, {at + kViews * sizeof(D3D12GpuDescriptor)}, {at}, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    if (std::memcmp(e, e + kViews, kViews * sizeof(D3D12GpuDescriptor)) != 0) ++wrong;
                    for (int n = 0; n < 3; ++n) j.Step(n);
                    for (const uint8_t* m : mine)
                        for (size_t b = 0; b < (16 << 10); b += 512) if (m[b] != i + 1) ++wrong;
                    gpu::GpuTimeline done;
                    {
                        const std::lock_guard<std::mutex> l(turn);
                        gpu.Submit(raw);
                        assert(j.list->Close() == S_OK);
                        Execute(*direct, j);
                        done = direct->LastSubmitted();
                        gpu.Wait(done);
                    }
                    j.Check("threads");
                }
            });
        for (std::thread& t : ts) t.join();
        Finish(*dev);
        assert(wrong == 0);
        std::printf("[test_d3d12_concurrent_lists] %d threads recorded %d lists each at once OK\n", kThreads, kRounds);
    }

    // ---- 4. Many lists: the allocator pool and the ring stay bounded ---------------------------------
    {
        constexpr int kOpen = 12;
        std::vector<Job> burst(kOpen);
        for (int i = 0; i < kOpen; ++i) burst[i].Init(sh, D3D12_COMMAND_LIST_TYPE_DIRECT, 200 + i, i % 3);
        for (Job& j : burst) j.Begin();          // twelve lists open at the same time
        for (int n = 0; n < 3; ++n)
            for (Job& j : burst) j.Step(n);
        for (Job& j : burst) assert(j.list->Close() == S_OK);
        for (int i = kOpen - 1; i >= 0; --i) Execute(*direct, burst[i]);
        Finish(*dev);
        for (Job& j : burst) j.Check("burst");
        const size_t after_burst = gpu.CommandAllocatorCount();
        assert(after_burst >= size_t(kOpen));
        std::printf("[test_d3d12_concurrent_lists] %d lists open at once: %zu command allocators\n", kOpen,
                    after_burst);

        // 3 lists open at a time, 300 rounds, no CPU wait in between except to bound the readbacks.
        Job trio[3];
        for (int i = 0; i < 3; ++i) trio[i].Init(sh, D3D12_COMMAND_LIST_TYPE_DIRECT, 300 + i, i);
        size_t peak = 0, peak_blocks = 0;
        for (int round = 0; round < 300; ++round) {
            for (Job& j : trio) j.Begin();
            for (int n = 0; n < 3; ++n)
                for (Job& j : trio) j.Step(n);
            for (Job& j : trio) {
                assert(j.list->Close() == S_OK);
                Execute(*direct, j);
            }
            gpu.Wait(direct->LastSubmitted());
            for (Job& j : trio) j.Check("rounds of three");
            peak = std::max(peak, gpu.CommandAllocatorCount());
            peak_blocks = std::max(peak_blocks, gpu.RingBlockCount());
        }
        const size_t settled = gpu.CommandAllocatorCount();
        std::printf("[test_d3d12_concurrent_lists] 300 rounds of 3 open lists: allocators peak %zu, now %zu; "
                    "ring blocks peak %zu\n",
                    peak, settled, peak_blocks);
        assert(peak <= after_burst);              // never grows past the burst
        assert(settled <= 6);                     // the idle ones from the burst were collected
        assert(peak_blocks <= 2 * size_t(kOpen) + 4);
    }

    Finish(*dev);
    std::printf("[test_d3d12_concurrent_lists] all tests passed\n");
    done = true;
    watchdog.join();
    return 0;
}
