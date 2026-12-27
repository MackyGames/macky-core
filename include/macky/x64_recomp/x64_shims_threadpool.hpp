#pragma once

#include <cstdint>
#include <functional>

namespace macky {

class X64HybridExecutor;

/**
 * Windows thread pool for PE32+ guests (x64_shims_threadpool.cpp), registered by bare name so it answers kernel32.dll,
 * kernelbase.dll, api-ms-win-core-threadpool-l1-2-0.dll and api-ms-win-core-threadpool-legacy-l1-1-0.dll alike:
 *
 *   pools     CreateThreadpool, CloseThreadpool, SetThreadpoolThreadMaximum / Minimum
 *   groups    CreateThreadpoolCleanupGroup, CloseThreadpoolCleanupGroup, CloseThreadpoolCleanupGroupMembers
 *   work      CreateThreadpoolWork, SubmitThreadpoolWork, WaitForThreadpoolWorkCallbacks, CloseThreadpoolWork
 *   timer     CreateThreadpoolTimer, SetThreadpoolTimer[Ex], IsThreadpoolTimerSet, WaitForThreadpoolTimerCallbacks, CloseThreadpoolTimer
 *   wait      CreateThreadpoolWait, SetThreadpoolWait[Ex], WaitForThreadpoolWaitCallbacks, CloseThreadpoolWait
 *   simple    TrySubmitThreadpoolCallback, QueueUserWorkItem
 *   legacy    RegisterWaitForSingleObject[Ex], UnregisterWait[Ex]
 *   instance  CallbackMayRunLong, DisassociateCurrentThreadFromCallback, SetEventWhenCallbackReturns
 *
 * (CreateTimerQueue and siblings live in x64_shims_crt.cpp, next to the other kernel objects.)
 *
 * Threading model. Every callback is guest code (PTP_WORK_CALLBACK, PTP_TIMER_CALLBACK, PTP_WAIT_CALLBACK,
 * PTP_SIMPLE_CALLBACK, WAITORTIMERCALLBACK) and runs through X64HybridExecutor::CallGuest on a real *guest thread* of the
 * executor (own TEB, stack and TLS, the execution token respected). Worker threads of a pool are created on demand (one per
 * queued item up to min(ThreadMaximum, kMaxWorkersPerPool)) and start at a private import, so their start routine is a shim.
 * One more guest thread, the dispatcher, serves every timer and wait of the process: it blocks on the virtual clock and on the
 * kernel objects (BlockCurrentThread, so the token goes to other threads while it waits) and only *queues* callbacks onto the
 * owning pool. Nothing is spawned on a host thread of our own: StopThreads kills and joins every guest thread when the
 * executor stops, so a pool alive at that moment leaves nothing hanging. A worker or the dispatcher that the scheduler reports
 * as deadlocked (every thread waits forever) simply leaves and is started again by the next Submit / Set call.
 *
 * Every WaitForThreadpool*Callbacks blocks with BlockCurrentThread: the token is released while it waits, so a callback that
 * needs it (or needs the waiter's progress) runs.
 *
 * Deviations: SetThreadpoolThreadMinimum only records the value (workers are made on demand); WT_* flags and
 * msWindowLength are accepted and have no further effect; a mutex a wait object acquires is owned by the dispatcher thread
 * (the callback cannot release it); only SetEventWhenCallbackReturns of the *WhenCallbackReturns family is implemented.
 */
struct X64ThreadpoolHooks {
    // Kernel object table access (owned by x64_shims_crt.cpp), called with the token held.
    // try_acquire(handle, tid): -1 invalid handle, -2 not signaled, otherwise the wait status the acquire gives
    // (0 = WAIT_OBJECT_0, 0x80 = WAIT_ABANDONED_0) after its side effect (auto-reset event reset, semaphore count down...).
    std::function<int32_t(uint64_t handle, uint32_t tid)> try_acquire;
    std::function<void(uint64_t handle)> set_event; // SetEvent (no-op for a handle that is not an event)
};

inline constexpr uint32_t kThreadpoolMaxWorkersPerPool = 16;

// Registers the imports by bare name. RegisterX64CrtAndKernelBaseShims calls it.
void RegisterX64ThreadpoolShims(X64HybridExecutor& ex, X64ThreadpoolHooks hooks);

} // namespace macky
