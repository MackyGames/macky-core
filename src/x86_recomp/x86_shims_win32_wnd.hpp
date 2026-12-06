#pragma once

#include "macky/x86_hybrid.hpp"

namespace macky {

// Window classes, windows with guest window procedures, message queues, painting and timers
// (x86_shims_win32_wnd.cpp). Registered after the Win32 UI shims, whose window stubs it replaces.
//
// Host contract: the host reports the pointer leaving its window with
// PostHostWindowEvent(0x02A3 /* WM_MOUSELEAVE */, 0, 0). The shim turns it into a WM_MOUSELEAVE for the
// guest only when the guest asked with TrackMouseEvent(TME_LEAVE), once per request, like Windows.
void RegisterWindowShims(X86HybridExecutor& exec);

} // namespace macky
