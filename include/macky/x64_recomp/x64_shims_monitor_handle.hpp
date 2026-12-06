#pragma once

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>
#include <functional>

namespace macky {

// What DuplicateHandle / NtDuplicateObject need from the kernel-object table. The table is private
// to x64_shims_crt.cpp (State::handles); RegisterX64CrtAndKernelBaseShims builds this view of it and
// calls RegisterX64MonitorAndHandleShims, so a game never registers it by hand.
struct X64HandleOps {
    // The current-process pseudo handle (-1) or a real handle to this same process.
    std::function<bool(uint64_t handle)> is_current_process;
    // New handle to the object `source` names (pseudo handles -1 / -2 included) sharing its state;
    // close_source also closes `source`. Returns a Win32 error (0 = ok, *dst set). Only ERROR_INVALID_HANDLE.
    std::function<uint32_t(uint64_t source, bool close_source, uint64_t* dst)> duplicate;
    // Closes a handle (NULL target of a CLOSE_SOURCE duplicate). Win32 error.
    std::function<uint32_t(uint64_t handle)> close;
};

// Window rectangle (left, top, right, bottom) for MonitorFromWindow. Windows are not modelled yet:
// the default places every non-NULL window on the primary monitor. A future user32 window table
// plugs in here.
using X64WindowRectFn = std::function<bool(uint64_t hwnd, int32_t rect[4])>;

/**
 * user32 monitors + kernel32 DuplicateHandle for PE32+ guests:
 *  - MonitorFromPoint / MonitorFromRect / MonitorFromWindow, GetMonitorInfoA/W (MONITORINFO and
 *    MONITORINFOEX), EnumDisplayMonitors (also as api-ms-win-ntuser-sysparams-l1-1-0), GetSystemMetrics
 *    (screen / virtual screen / monitor-count entries). Monitors are DXGI's outputs
 *    (dxgi::EnumerateOutputs: same HMONITOR 0x00010001 + index, same "\\.\DISPLAYn", main display
 *    first, same pixel rectangle), so IDXGIOutput::GetDesc and these APIs name the same monitor.
 *  - DuplicateHandle (kernel32 and api-ms-win-core-handle-l1-1-0) and NtDuplicateObject.
 */
void RegisterX64MonitorAndHandleShims(X64HybridExecutor& ex, X64HandleOps handles, X64WindowRectFn window_rect = {});

} // namespace macky
