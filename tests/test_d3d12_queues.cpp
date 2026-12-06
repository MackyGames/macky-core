// Queue waits across queues, fences and queries of the D3D12 frontend (synthetic, no game).
// A watchdog thread aborts the process if anything blocks: no test here may hang.
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>
#include "macky/d3d12/d3d12_device.hpp"
#include "macky/dxgi/dxgi_device.hpp"

using namespace macky;
using namespace macky::d3d12;
using namespace macky::dxgi;

namespace {

std::unique_ptr<D3D12Resource> Buf(D3D12Device& d, D3D12_HEAP_TYPE type, uint64_t bytes) {
    D3D12_HEAP_PROPERTIES hp;
    hp.Type = type;
    D3D12_RESOURCE_DESC bd;
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = bytes;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const auto state = type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST;
    auto r = d.CreateCommittedResource(hp, 0, bd, state, nullptr);
    assert(r && r->Buffer() && r->Buffer()->cpu);
    return r;
}

// One closed list of the given type that copies `bytes` from src to dst.
std::unique_ptr<D3D12GraphicsCommandList> CopyList(D3D12Device& d, D3D12CommandAllocator& a, D3D12_COMMAND_LIST_TYPE t,
                                                   D3D12Resource* dst, D3D12Resource* src, uint64_t bytes) {
    auto l = d.CreateCommandList(0, t, &a, nullptr);
    assert(l);
    l->CopyBufferRegion(dst, 0, src, 0, bytes);
    assert(l->Close() == S_OK);
    return l;
}

D3D12_COMMAND_QUEUE_DESC QDesc(D3D12_COMMAND_LIST_TYPE t) {
    D3D12_COMMAND_QUEUE_DESC q{};
    q.Type = t;
    return q;
}

} // namespace

int main() {
    std::atomic<bool> done{false};
    std::thread watchdog([&] {
        for (int i = 0; i < 300 && !done; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!done) { std::fprintf(stderr, "[test_d3d12_queues] TIMEOUT (30 s): something blocks\n"); std::_Exit(2); }
    });

    std::unique_ptr<D3D12Device> dev = D3D12Device::Create();
    if (!dev) {
        std::printf("[test_d3d12_queues] no Metal 4 device: skipped\n");
        done = true; watchdog.join();
        return 0;
    }
    gpu::GpuDevice& gpu = dev->Gpu();
    auto direct = dev->CreateCommandQueue(QDesc(D3D12_COMMAND_LIST_TYPE_DIRECT));
    auto compute = dev->CreateCommandQueue(QDesc(D3D12_COMMAND_LIST_TYPE_COMPUTE));
    auto copy = dev->CreateCommandQueue(QDesc(D3D12_COMMAND_LIST_TYPE_COPY));
    assert(direct && compute && copy);
    auto alloc_d = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT);
    auto alloc_c = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE);
    auto alloc_x = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY);
    assert(alloc_d && alloc_c && alloc_x);

    auto src = Buf(*dev, D3D12_HEAP_TYPE_UPLOAD, 256);
    uint8_t pattern[256];
    for (int i = 0; i < 256; ++i) pattern[i] = static_cast<uint8_t>(i * 5 + 1);
    std::memcpy(src->Buffer()->cpu, pattern, 256);
    auto zero = [](D3D12Resource* r) { std::memset(r->Buffer()->cpu, 0, 256); };

    // gpu::GpuDevice allows one open (recorded, not yet submitted) command buffer per command
    // allocator, so these tests keep at most one list recorded or held by a queue at a time.

    // ---- 1. Wait copy -> direct registered BEFORE the copy queue signals ------------------------
    {
        auto out = Buf(*dev, D3D12_HEAP_TYPE_READBACK, 256);
        zero(out.get());
        auto fence = dev->CreateFence(0, 0), done_fence = dev->CreateFence(0, 0);
        auto ld = CopyList(*dev, *alloc_d, D3D12_COMMAND_LIST_TYPE_DIRECT, out.get(), src.get(), 256);

        const gpu::GpuTimeline before = gpu.SubmittedValue();
        assert(direct->Wait(fence.get(), 1) == S_OK);        // nobody has signaled value 1
        D3D12GraphicsCommandList* dl[] = {ld.get()};
        direct->ExecuteCommandLists(1, dl);
        assert(direct->Signal(done_fence.get(), 1) == S_OK);
        assert(direct->HeldOperations() == 3);                // wait + list + signal, nothing submitted
        assert(gpu.SubmittedValue() == before);
        assert(done_fence->GetCompletedValue() == 0);
        assert(done_fence->WaitForValue(1) == E_FAIL);        // would deadlock a CPU wait: refused, not hung
        assert(std::memcmp(out->Buffer()->cpu, pattern, 256) != 0);

        assert(copy->Signal(fence.get(), 1) == S_OK);         // releases the direct queue, in order
        assert(direct->HeldOperations() == 0);
        assert(gpu.SubmittedValue() == before + 1);
        assert(done_fence->WaitForValue(1) == S_OK && done_fence->GetCompletedValue() == 1);
        assert(std::memcmp(out->Buffer()->cpu, pattern, 256) == 0);
        std::printf("[test_d3d12_queues] copy -> direct Wait before Signal OK\n");
    }

    // ---- 2. Three chained queues, issued in the reverse order ---------------------------------
    {
        auto m1 = Buf(*dev, D3D12_HEAP_TYPE_READBACK, 256), m2 = Buf(*dev, D3D12_HEAP_TYPE_READBACK, 256);
        zero(m1.get()); zero(m2.get());
        auto fa = dev->CreateFence(0, 0), fb = dev->CreateFence(0, 0), fc = dev->CreateFence(0, 0);
        auto l1 = CopyList(*dev, *alloc_x, D3D12_COMMAND_LIST_TYPE_COPY, m1.get(), src.get(), 256);
        D3D12GraphicsCommandList* p1[] = {l1.get()};
        copy->ExecuteCommandLists(1, p1);                     // copy queue works first, signals last

        assert(direct->Wait(fb.get(), 7) == S_OK);
        direct->Signal(fc.get(), 1);
        auto l2 = CopyList(*dev, *alloc_c, D3D12_COMMAND_LIST_TYPE_COMPUTE, m2.get(), m1.get(), 256);
        D3D12GraphicsCommandList* p2[] = {l2.get()};
        assert(compute->Wait(fa.get(), 3) == S_OK);
        compute->ExecuteCommandLists(1, p2);
        compute->Signal(fb.get(), 7);
        assert(fc->GetCompletedValue() == 0 && direct->HeldOperations() == 2 && compute->HeldOperations() == 3);
        copy->Signal(fa.get(), 3);                            // releases compute, which releases direct
        assert(direct->HeldOperations() == 0 && compute->HeldOperations() == 0);
        assert(fc->WaitForValue(1) == S_OK);
        assert(fa->GetCompletedValue() == 3 && fb->GetCompletedValue() == 7 && fc->GetCompletedValue() == 1);
        assert(std::memcmp(m2->Buffer()->cpu, pattern, 256) == 0);
        std::printf("[test_d3d12_queues] three chained queues OK\n");
    }

    // ---- 3. The CPU signal releases a queue; a fence that goes away drops what waits on it -----
    {
        auto out = Buf(*dev, D3D12_HEAP_TYPE_READBACK, 256);
        zero(out.get());
        auto fcpu = dev->CreateFence(0, 0), fdone = dev->CreateFence(0, 0);
        auto l = CopyList(*dev, *alloc_d, D3D12_COMMAND_LIST_TYPE_DIRECT, out.get(), src.get(), 256);
        D3D12GraphicsCommandList* pl[] = {l.get()};
        direct->Wait(fcpu.get(), 5);
        direct->ExecuteCommandLists(1, pl);
        direct->Signal(fdone.get(), 1);
        assert(fdone->GetCompletedValue() == 0);
        assert(fcpu->SignalFromCpu(4) == S_OK && direct->HeldOperations() == 3);   // not enough
        assert(fcpu->SignalFromCpu(5) == S_OK && direct->HeldOperations() == 0);
        assert(fdone->WaitForValue(1) == S_OK);
        assert(std::memcmp(out->Buffer()->cpu, pattern, 256) == 0);

        // GetCompletedValue is one coherent value however many queues signaled it.
        assert(copy->Signal(fcpu.get(), 9) == S_OK && fcpu->WaitForValue(9) == S_OK && fcpu->GetCompletedValue() == 9);
        assert(compute->Signal(fcpu.get(), 10) == S_OK && fcpu->WaitForValue(10) == S_OK);
        assert(fcpu->SignalFromCpu(20) == S_OK && fcpu->GetCompletedValue() == 20);   // the CPU overtakes later queue signals

        auto gone = dev->CreateFence(0, 0);
        direct->Wait(gone.get(), 1);
        direct->Signal(fdone.get(), 2);
        assert(direct->HeldOperations() == 2);
        gone.reset();
        assert(direct->HeldOperations() == 0);                // the wait went with its fence; the signal ran
        std::printf("[test_d3d12_queues] CPU signal and fence lifetime OK\n");
    }

    // ---- 4. Timestamps ----------------------------------------------------------------------
    {
        uint64_t freq = 0, gpu0 = 0, cpu0 = 0, gpu1 = 0, cpu1 = 0;
        assert(direct->GetTimestampFrequency(&freq) == S_OK && freq == 10000000ull);
        assert(direct->GetTimestampFrequency(nullptr) == E_INVALIDARG);
        assert(direct->GetClockCalibration(&gpu0, &cpu0) == S_OK);

        auto heap = dev->CreateQueryHeap(1, 2);
        assert(heap && heap->Type() == 1 && heap->Count() == 2);
        assert(!dev->CreateQueryHeap(9, 1) && !dev->CreateQueryHeap(1, 0));
        auto dst = Buf(*dev, D3D12_HEAP_TYPE_READBACK, 256);
        zero(dst.get());
        auto fence = dev->CreateFence(0, 0);
        auto l = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc_d.get(), nullptr);
        l->EndQuery(heap.get(), 2, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        l->EndQuery(heap.get(), 2, 1);
        l->ResolveQueryData(heap.get(), 2, 0, 2, dst.get(), 8);   // offset 8: results land at 8 and 16
        assert(l->Close() == S_OK);
        D3D12GraphicsCommandList* pl[] = {l.get()};
        direct->ExecuteCommandLists(1, pl);
        direct->Signal(fence.get(), 1);
        assert(fence->WaitForValue(1) == S_OK);
        assert(direct->GetClockCalibration(&gpu1, &cpu1) == S_OK);

        uint64_t t[3];
        std::memcpy(t, dst->Buffer()->cpu, sizeof(t));
        assert(t[0] == 0);                                    // untouched before the offset
        assert(t[1] > cpu0 && t[2] > t[1] && t[2] < cpu1);    // increasing, between the two calibrations
        assert(gpu1 > gpu0 && cpu1 > cpu0 && gpu0 == cpu0);
        const double ms = double(t[2] - t[1]) * 1000.0 / double(freq);   // slept 2 ms: coherent with the frequency
        assert(ms >= 1.5 && ms < 500.0);

        // PIPELINE_STATISTICS: 88 bytes of zeros per query. OCCLUSION: a value the app can use.
        auto ph = dev->CreateQueryHeap(2, 1);
        auto oh = dev->CreateQueryHeap(0, 2);
        assert(ph && oh);
        std::memset(dst->Buffer()->cpu, 0xAB, 256);
        auto l2 = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc_d.get(), nullptr);
        l2->BeginQuery(ph.get(), 3, 0);
        l2->EndQuery(ph.get(), 3, 0);
        l2->ResolveQueryData(ph.get(), 3, 0, 1, dst.get(), 0);
        l2->BeginQuery(oh.get(), 1, 0);
        l2->EndQuery(oh.get(), 1, 0);
        l2->ResolveQueryData(oh.get(), 1, 0, 1, dst.get(), 96);
        l2->ResolveQueryData(heap.get(), 3, 0, 1, dst.get(), 0);  // type does not fit the heap: ignored
        assert(l2->Close() == S_OK);
        D3D12GraphicsCommandList* pl2[] = {l2.get()};
        direct->ExecuteCommandLists(1, pl2);
        direct->Signal(fence.get(), 2);
        assert(fence->WaitForValue(2) == S_OK);
        const uint8_t* b = static_cast<const uint8_t*>(dst->Buffer()->cpu);
        for (int i = 0; i < 88; ++i) assert(b[i] == 0);
        assert(b[88] == 0xAB);
        uint64_t occ;
        std::memcpy(&occ, b + 96, 8);
        assert(occ <= 1);                                     // binary occlusion
        std::printf("[test_d3d12_queues] timestamps, calibration and statistics OK\n");
    }

    done = true;
    watchdog.join();
    std::printf("[test_d3d12_queues] OK\n");
    return 0;
}
