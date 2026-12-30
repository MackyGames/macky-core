// x64 shims: msvcp140 PPL task runtime (std::async / <ppltasks.h> on desktop). The "guest" callbacks are shims behind import
// trampolines, so the thread pool and _CallInContext reach them with CallGuest exactly as they would reach guest code.

#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_crt.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <functional>

using macky::X64CpuState;
using macky::X64HybridExecutor;
using macky::X64StopReason;
using E = X64HybridExecutor;

namespace {

constexpr uint64_t kCode = 0x10000, kScratch = 0x60000;

struct Rig {
    E ex;
    Rig() {
        assert(ex.Reset());
        assert(ex.MapRegion(kCode, 0x1000, "code") && ex.MapRegion(kScratch, 0x10000, "scratch"));
        macky::X64CrtShimConfig cfg;
        cfg.module_path = "C:\\Game\\game.exe";
        macky::RegisterX64CrtAndKernelBaseShims(ex, cfg);
        const uint8_t ret = 0xC3;
        assert(ex.WriteMem(kCode, &ret, 1));
        assert(ex.Run(kCode, 0).reason == X64StopReason::Returned);
    }
    uint64_t U64(uint64_t va) { uint64_t v = 0; assert(ex.ReadU64(va, v)); return v; }
    uint64_t Fn(const char* name, std::function<void(E&)> body) {
        ex.RegisterImport(name, [body](X64CpuState& cpu, E& e) {
            body(e);
            cpu.gpr[X64CpuState::RAX] = 0;
            return true;
        });
        return ex.AddImportTrampoline("test.dll", name);
    }
    uint64_t Call(const char* dll, const char* fn, std::initializer_list<uint64_t> a) {
        const uint64_t r = ex.CallGuest(ex.AddImportTrampoline(dll, fn), a);
        assert(!ex.GuestCallFailed());
        return r;
    }
    uint64_t P(const char* fn, std::initializer_list<uint64_t> a) { return Call("msvcp140.dll", fn, a); }
    void Main(std::function<void()> body) {
        const uint64_t entry = Fn("TestMain", [body](E&) { body(); });
        const auto r = ex.Run(entry, 500000000);
        if (r.reason != X64StopReason::Returned) std::fprintf(stderr, "run ended: reason=%d %s\n", static_cast<int>(r.reason), r.error.c_str());
        assert(r.reason == X64StopReason::Returned);
    }
};

void TestContextAndLogger() {
    Rig r;
    const uint64_t ctx = kScratch;
    for (int i = 0; i < 16; ++i) r.ex.WriteMem(ctx + i, "\x55", 1);
    assert(r.P("??0task_continuation_context@Concurrency@@AEAA@XZ", {ctx}) == ctx);
    assert(r.U64(ctx) == 0 && r.U64(ctx + 8) == 0);
    assert(r.P("?_IsCurrentOriginSTA@_ContextCallback@details@Concurrency@@CA_NXZ", {}) == 0);
    r.P("?_Capture@_ContextCallback@details@Concurrency@@AEAAXXZ", {ctx});
    r.P("?_LogScheduleTask@_TaskEventLogger@details@Concurrency@@QEAAX_N@Z", {ctx, 1});
    assert(r.U64(ctx) == 0);

    // _CallInContext(std::function<void()>): calls _Do_call (slot 2), then _Delete_this(!local) (slot 4) on the by-value copy.
    int called = 0;
    uint64_t del_this = 0, del_flag = 7;
    const uint64_t do_call = r.Fn("DoCall", [&](E& e) { ++called; assert(e.Arg(0) == kScratch + 0x100); });
    const uint64_t del = r.Fn("DeleteThis", [&](E& e) { del_this = e.Arg(0); del_flag = e.Arg(1); });
    const uint64_t vtbl = kScratch + 0x200, fn = kScratch + 0x100; // impl stored locally (inside the function object)
    const uint64_t slots[6] = {0, 0, do_call, 0, del, 0};
    r.ex.WriteMem(vtbl, slots, sizeof slots);
    r.ex.WriteU64(fn, vtbl);
    r.ex.WriteU64(fn + 56, fn);
    r.P("?_CallInContext@_ContextCallback@details@Concurrency@@QEBAXV?$function@$$A6AXXZ@std@@_N@Z", {ctx, fn, 0});
    assert(called == 1 && del_this == fn && del_flag == 0 && r.U64(fn + 56) == 0);
    assert(r.P("?GetCurrentThreadId@platform@details@Concurrency@@YAJXZ", {}) == r.ex.CurrentThreadId());
}

void TestScheduleChore() {
    Rig r;
    int runs = 0;
    uint64_t seen_data = 0;
    uint32_t main_tid = 0, cb_tid = 0;
    const uint64_t cb = r.Fn("ChoreCb", [&](E& e) { ++runs; seen_data = e.Arg(0); cb_tid = e.CurrentThreadId(); });
    const uint64_t chore = kScratch + 0x300;
    r.Main([&] {
        main_tid = r.ex.CurrentThreadId();
        r.ex.WriteU64(chore, 0);
        r.ex.WriteU64(chore + 8, cb);
        r.ex.WriteU64(chore + 16, 0xDA7A);
        assert(r.P("?_Schedule_chore@details@Concurrency@@YAHPEAU_Threadpool_chore@12@@Z", {chore}) == 0);
        const uint64_t work = r.U64(chore);
        assert(work != 0);
        r.Call("kernel32.dll", "WaitForThreadpoolWorkCallbacks", {work, 0});
        assert(runs == 1 && seen_data == 0xDA7A && cb_tid != main_tid);
        assert(r.P("?_Reschedule_chore@details@Concurrency@@YAHPEBU_Threadpool_chore@12@@Z", {chore}) == 0);
        r.Call("kernel32.dll", "WaitForThreadpoolWorkCallbacks", {work, 0});
        assert(runs == 2);
        r.P("?_Release_chore@details@Concurrency@@YAXPEAU_Threadpool_chore@12@@Z", {chore});
        assert(r.U64(chore) == 0);
    });
}

} // namespace

int main() {
    TestContextAndLogger();
    TestScheduleChore();
    std::puts("test_x64_msvcp140_ppl: ok");
    return 0;
}
