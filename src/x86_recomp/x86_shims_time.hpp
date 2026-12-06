#pragma once

#include "macky/x86_hybrid.hpp"

namespace macky {

// FILETIME/SYSTEMTIME, local time, GetTimeZoneInformation, GetProcessTimes, Get/SetFileTime
// (x86_shims_time.cpp). Registered after every other shim so these replace the older ones.
void RegisterTimeShims(X86HybridExecutor& exec);

} // namespace macky
