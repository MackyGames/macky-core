#pragma once

#include "macky/x86_hybrid.hpp"

namespace macky {

// WINMM mmio* (RIFF/WAV parsing over VFS files or memory blocks), x86_shims_winmm_mmio.cpp.
void RegisterMmioShims(X86HybridExecutor& exec);

} // namespace macky
