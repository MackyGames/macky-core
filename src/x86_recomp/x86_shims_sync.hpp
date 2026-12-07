#pragma once

#include "macky/x86_hybrid.hpp"

#include <cstdint>

namespace macky {

// Registers events, semaphores, mutexes and the Wait* family (x86_shims_sync.cpp).
void RegisterSyncShims(X86HybridExecutor& exec);

// True for handles created by RegisterSyncShims (CloseHandle accepts them).
bool IsSyncHandle(uint32_t h);

// Sets / clears a guest event created by CreateEvent (the I/O manager does this to the hEvent of
// an OVERLAPPED). False for a handle that is not an event of this executor. Signaling also asks
// the scheduler to yield, like SetEvent.
bool SignalGuestEvent(X86HybridExecutor& exec, uint32_t handle);
bool ResetGuestEvent(X86HybridExecutor& exec, uint32_t handle);

} // namespace macky
