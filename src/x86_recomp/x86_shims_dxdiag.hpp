#pragma once

#include "macky/x86_hybrid.hpp"

namespace macky {

// DxDiag COM provider (CLSID_DxDiagProvider) and CoCreateInstance, x86_shims_dxdiag.cpp.
void RegisterDxDiagShims(X86HybridExecutor& exec);

} // namespace macky
