#pragma once

#include <cstdint>

namespace macky {

class X64HybridExecutor;

/**
 * Win32 fibers and Fiber Local Storage for PE32+ guests (x64_shims_fibers.cpp). Imports are registered by
 * bare name, so they answer kernel32.dll, kernelbase.dll, api-ms-win-core-fibers-l2-1-0.dll,
 * api-ms-win-core-fibers-l1-1-0.dll and api-ms-win-core-fibers-l1-1-1.dll alike.
 *
 *   fibers    ConvertThreadToFiber[Ex], ConvertFiberToThread, CreateFiber[Ex], SwitchToFiber, DeleteFiber,
 *             GetCurrentFiber, GetFiberData, IsThreadAFiber
 *   FLS       FlsAlloc, FlsFree, FlsGetValue, FlsGetValue2, FlsSetValue
 *
 * Windows x64 ABI: GetCurrentFiber() reads gs:[0x20] (TEB.NtTib.FiberData) and GetFiberData() dereferences
 * that pointer (*(void**)fiber). Every fiber handle is therefore a real guest block whose first QWORD holds
 * lpParameter. SwitchToFiber is a pure X64CpuState switch through ResumeGuest: the outgoing fiber's state is
 * saved at the instruction after the import call (RIP = [RSP], RSP += 8) and the target's saved state is
 * loaded, with TEB+0x08 StackBase, TEB+0x10 StackLimit and TEB+0x20 FiberData updated. A newly created
 * fiber starts at lpStartAddress with RCX = lpParameter and RSP % 16 == 8.
 *
 * Registered by RegisterX64CrtAndKernelBaseShims.
 */
void RegisterX64FibersShims(X64HybridExecutor& ex);

} // namespace macky
