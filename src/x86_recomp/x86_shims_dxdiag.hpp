#pragma once

#include "macky/x86_hybrid.hpp"

#include <map>
#include <string>

namespace macky {

// DxDiag COM provider (CLSID_DxDiagProvider) and CoCreateInstance, x86_shims_dxdiag.cpp.
void RegisterDxDiagShims(X86HybridExecutor& exec);

// String properties of one container of the DxDiag tree, by dotted path ("DxDiag_SystemInfo",
// "DxDiag_DisplayDevices.0"); empty for an unknown path. What IDxDiagContainer::GetProp answers.
std::map<std::string, std::string> DxDiagStringProps(const std::string& path);

} // namespace macky
