#pragma once

#include "macky/win32_registry.hpp"
#include "macky/x64_recomp/x64_hybrid.hpp"
#include "macky/x64_recomp/x64_shims_monitor_handle.hpp"
#include "macky/x64_recomp/x64_shims_user32_windows.hpp"

#include <functional>

namespace macky {

// Who the seeded registry says the machine is. Default: the DXGI adapter's Description and
// VendorId (DxgiFactory::EnumAdapters(0)), the host CPU brand and model.
using X64RegistryIdentityFn = std::function<WindowsRegistryIdentity()>;

/**
 * advapi32 registry + user32 window / DPI shims for PE32+ guests.
 *  - Registry: RegOpenKeyEx{A,W}, RegCreateKeyEx{A,W}, RegQueryValueEx{A,W}, RegSetValueEx{A,W},
 *    RegEnumKeyEx{A,W}, RegEnumValue{A,W}, RegQueryInfoKey{A,W}, RegGetValue{A,W}, RegCloseKey,
 *    RegOpenCurrentUser, RegConnectRegistry{A,W} (local machine only), GetUserName{A,W}. All on the
 *    one store of macky/win32_registry.hpp, the same the x86 shims use. Root keys arrive
 *    sign-extended (0xFFFFFFFF80000002). The first registry call seeds SeedWindowsRegistry(identity()).
 *    Every key or value read that does not exist is logged once ("[registro] falta ...").
 *  - DPI: SetProcessDPIAware, SetProcessDpiAwarenessContext, SetThreadDpiAwarenessContext,
 *    GetDpiForSystem, GetDpiForWindow (the primary output's dpi once aware, 96 before).
 *    shcore.dll is not provided: LoadLibrary("shcore.dll") stays NULL (x64_shims_crt.cpp).
 *  - Windows: GetClientRect, GetWindowRect, ClientToScreen, ScreenToClient, MapWindowPoints,
 *    AdjustWindowRect(Ex), IsRectEmpty, SetRectEmpty, IsIconic, GetDesktopWindow. Rectangles are in
 *    physical pixels, from `window_rect` (the X64WindowRectFn MonitorFromWindow uses) or, without
 *    it, the primary output of dxgi::EnumerateOutputs() (a borderless full-screen window). No
 *    window table yet: client area = window rectangle.
 */
void RegisterX64User32AndRegistryShims(X64HybridExecutor& ex, X64WindowRectFn window_rect = {},
                                       X64RegistryIdentityFn identity = {});

// Seeds the store with this executor's identity if no registry call has yet (the NT registry
// syscalls call it before reading). Idempotent.
void X64EnsureRegistrySeeded(const X64HybridExecutor& ex);

} // namespace macky
