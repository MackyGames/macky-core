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

// A full-screen D3D9 device (CreateDevice / Reset with Windowed = FALSE) makes its device window cover
// the display mode: x,y = 0,0 and the back buffer's size. No message is sent to the guest. `pp` is
// D3DPRESENT_PARAMETERS (14 dwords); a windowed one, or an unknown window, changes nothing.
void FitFullscreenDeviceWindow(X86HybridExecutor& exec, const uint32_t* pp, uint32_t focus_hwnd);

} // namespace macky
