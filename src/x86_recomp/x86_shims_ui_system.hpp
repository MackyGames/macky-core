#pragma once

#include "macky/x86_hybrid.hpp"

namespace macky {

// SystemParametersInfo, GetSystemMetrics, clipboard, GUID strings and special folders
// (x86_shims_ui_system.cpp). Called last from RegisterWin32UiShims so it replaces older stubs.
void RegisterUiSystemShims(X86HybridExecutor& exec);

// Guest-visible sticky/filter/toggle-keys settings and the like are process-wide; tests reset them.
void ResetUiSystemStateForTests();

} // namespace macky
