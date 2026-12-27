// msvcp140.dll PPL task runtime for PE32+ guests (see the header).

#include "macky/x64_recomp/x64_shims_msvcp140_ppl.hpp"

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdio>

namespace macky {

namespace {

using E = X64HybridExecutor;
using R = X64CpuState;

void Ret(R& cpu, uint64_t v) { cpu.gpr[R::RAX] = v; }

constexpr uint32_t kStatusStackBufferOverrun = 0xC0000409u; // __fastfail
constexpr const char* kSchedulerCallback = "__macky_ppl_task_scheduler_callback";

uint64_t CallImport(E& e, const char* dll, const char* fn, std::initializer_list<uint64_t> args) {
    return e.CallGuest(e.AddImportTrampoline(dll, fn), args);
}

} // namespace

void RegisterX64Msvcp140PplShims(X64HybridExecutor& ex) {
    auto reg = [&](const char* name, X64HybridExecutor::ImportHandler h) { ex.RegisterImport(name, std::move(h)); };
    auto ret0 = [](R& cpu, E&) { Ret(cpu, 0); return true; };
    auto noop = [](R&, E&) { return true; };

    // task_continuation_context::task_continuation_context() (private): returns this.
    reg("??0task_continuation_context@Concurrency@@AEAA@XZ", [](R& cpu, E& e) {
        const uint8_t zero[16] = {};
        if (!e.WriteMem(e.Arg(0), zero, sizeof(zero))) return false;
        Ret(cpu, e.Arg(0));
        return true;
    });
    reg("?_Capture@_ContextCallback@details@Concurrency@@AEAAXXZ", noop);
    reg("?_Reset@_ContextCallback@details@Concurrency@@AEAAXXZ", noop);
    reg("?_Assign@_ContextCallback@details@Concurrency@@AEAAXPEAX@Z", noop);
    reg("?_IsCurrentOriginSTA@_ContextCallback@details@Concurrency@@CA_NXZ", ret0);
    reg("?_IsNonBlockingThread@_Task_impl_base@details@Concurrency@@SA_NXZ", ret0);
    // void _CallInContext(std::function<void()> _Func, bool) const: rcx this, rdx -> the caller's temporary copy.
    reg("?_CallInContext@_ContextCallback@details@Concurrency@@QEBAXV?$function@$$A6AXXZ@std@@_N@Z", [](R&, E& e) {
        const uint64_t fn = e.Arg(1);
        uint64_t impl = 0, vtbl = 0, do_call = 0, del = 0;
        if (!e.ReadU64(fn + 56, impl)) return false;
        if (!impl) {
            std::fprintf(stderr, "[x64 msvcp140] pending: _CallInContext with an empty std::function (std::bad_function_call)\n");
            return false;
        }
        if (!e.ReadU64(impl, vtbl) || !e.ReadU64(vtbl + 16, do_call) || !e.ReadU64(vtbl + 32, del)) return false;
        e.CallGuest(do_call, {impl});
        if (e.GuestCallFailed()) return false;
        e.CallGuest(del, {impl, impl != fn ? 1u : 0u}); // _Tidy: _Delete_this(!_Local())
        if (e.GuestCallFailed()) return false;
        e.WriteU64(fn + 56, 0);
        return true;
    });
    for (const char* n : {"?_LogScheduleTask@_TaskEventLogger@details@Concurrency@@QEAAX_N@Z",
                          "?_LogCancelTask@_TaskEventLogger@details@Concurrency@@QEAAXXZ",
                          "?_LogTaskCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",
                          "?_LogTaskExecutionCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",
                          "?_LogWorkItemStarted@_TaskEventLogger@details@Concurrency@@QEAAXXZ",
                          "?_LogWorkItemCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ"})
        reg(n, noop);
    reg("?GetCurrentThreadId@platform@details@Concurrency@@YAJXZ", [](R& cpu, E& e) {
        Ret(cpu, e.CurrentThreadId());
        return true;
    });
    auto fastfail = [](const char* who) {
        return [who](R&, E& e) {
            std::fprintf(stderr, "[x64 msvcp140] %s: __fastfail(FAST_FAIL_INVALID_ARG), process ends with 0xC0000409\n", who);
            e.RequestExit(kStatusStackBufferOverrun);
            return true;
        };
    };
    reg("?_ReportUnobservedException@details@Concurrency@@YAXXZ", fastfail("_ReportUnobservedException"));
    reg("?ReportUnhandledError@_ExceptionHolder@details@Concurrency@@AEAAXXZ", fastfail("_ExceptionHolder::ReportUnhandledError"));

    // The threadpool work callback (instance, context = chore, work): _M_callback(_M_data).
    reg(kSchedulerCallback, [](R&, E& e) {
        const uint64_t chore = e.Arg(1);
        uint64_t cb = 0, data = 0;
        if (!e.ReadU64(chore + 8, cb) || !e.ReadU64(chore + 16, data) || !cb) return false;
        e.CallGuest(cb, {data});
        return !e.GuestCallFailed();
    });
    // Arguments are read before any nested CallGuest: the nested call reuses the argument registers.
    auto submit = [](R& cpu, E& e, uint64_t chore) {
        uint64_t work = 0;
        if (!e.ReadU64(chore, work)) return false;
        CallImport(e, "kernel32.dll", "SubmitThreadpoolWork", {work});
        Ret(cpu, 0);
        return !e.GuestCallFailed();
    };
    reg("?_Reschedule_chore@details@Concurrency@@YAHPEBU_Threadpool_chore@12@@Z", [submit](R& cpu, E& e) { return submit(cpu, e, e.Arg(0)); });
    reg("?_Schedule_chore@details@Concurrency@@YAHPEAU_Threadpool_chore@12@@Z", [submit](R& cpu, E& e) {
        const uint64_t chore = e.Arg(0);
        const uint64_t cb = e.AddImportTrampoline("msvcp140.dll", kSchedulerCallback);
        const uint64_t work = CallImport(e, "kernel32.dll", "CreateThreadpoolWork", {cb, chore, 0});
        if (e.GuestCallFailed()) return false;
        if (!e.WriteU64(chore, work)) return false;
        if (!work) {
            uint32_t err = 0;
            e.ReadU32(e.Teb() + 0x68, err);
            Ret(cpu, err);
            return true;
        }
        return submit(cpu, e, chore);
    });
    reg("?_Release_chore@details@Concurrency@@YAXPEAU_Threadpool_chore@12@@Z", [](R&, E& e) {
        const uint64_t chore = e.Arg(0);
        uint64_t work = 0;
        if (!e.ReadU64(chore, work)) return false;
        if (work) {
            CallImport(e, "kernel32.dll", "CloseThreadpoolWork", {work});
            if (e.GuestCallFailed()) return false;
            e.WriteU64(chore, 0);
        }
        return true;
    });
}

} // namespace macky
