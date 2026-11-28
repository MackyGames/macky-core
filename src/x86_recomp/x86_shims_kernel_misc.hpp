#pragma once

#include "macky/x86_hybrid.hpp"

namespace macky {

// Smaller KERNEL32/OLEAUT32 imports: environment, PE resources, console, disks (x86_shims_kernel_misc.cpp).
void RegisterKernelMiscShims(X86HybridExecutor& exec);

} // namespace macky
