#pragma once

#include "macky/x86_hybrid.hpp"

#include <cstdint>

namespace macky {

// Registers events, semaphores, mutexes and the Wait* family (x86_shims_sync.cpp).
void RegisterSyncShims(X86HybridExecutor& exec);

// True for handles created by RegisterSyncShims (CloseHandle accepts them).
bool IsSyncHandle(uint32_t h);

} // namespace macky
