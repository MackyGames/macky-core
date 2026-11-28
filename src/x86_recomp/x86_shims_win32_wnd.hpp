#pragma once

#include "macky/x86_hybrid.hpp"

namespace macky {

// Window classes, windows with guest window procedures, message queues, painting and timers
// (x86_shims_win32_wnd.cpp). Registered after the Win32 UI shims, whose window stubs it replaces.
void RegisterWindowShims(X86HybridExecutor& exec);

} // namespace macky
