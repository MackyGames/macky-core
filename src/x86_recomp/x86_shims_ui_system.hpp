#pragma once

#include "macky/x86_hybrid.hpp"

namespace macky {

// SystemParametersInfo, GetSystemMetrics, clipboard, GUID strings and special folders
// (x86_shims_ui_system.cpp). Called last from RegisterWin32UiShims so it replaces older stubs.
void RegisterUiSystemShims(X86HybridExecutor& exec);

// From the message pump (PeekMessage / GetMessage / WaitMessage): when another Mac app changed the
// pasteboard since the guest last looked, the clipboard viewer chain gets WM_DRAWCLIPBOARD, as on
// Windows. Reads the host counter at most every Clipboard::kHostPollMs and only while the guest
// has a viewer (without one, GetClipboardData reads the pasteboard live anyway).
void PollHostClipboard(X86HybridExecutor& exec);

// Guest-visible sticky/filter/toggle-keys settings and the like are process-wide; tests reset them.
void ResetUiSystemStateForTests();

} // namespace macky
