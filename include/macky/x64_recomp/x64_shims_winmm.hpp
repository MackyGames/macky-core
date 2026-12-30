#pragma once

// winmm.dll multimedia timer family for PE32+ guests: timeBeginPeriod, timeEndPeriod, timeGetTime, timeGetDevCaps and
// timeGetSystemTime. AoMRT_s.exe imports only timeBeginPeriod and timeEndPeriod; the rest is the family around them.
// The clock is the executor's virtual clock (the one GetTickCount and QueryPerformanceCounter read), so every timer agrees.
// Resolution requests are only counted per period (a guest cannot change the host's timer): nothing is slept or scaled.

#include "macky/x64_recomp/x64_hybrid.hpp"

#include <cstdint>

namespace macky {

namespace winmm {

inline constexpr uint32_t kTimerrNoError = 0, kTimerrNoCandidate = 97, kTimerrStruct = 33;
inline constexpr uint32_t kPeriodMin = 1, kPeriodMax = 1000000;
inline constexpr uint32_t kTimeMs = 1;              // MMTIME wType TIME_MS
inline constexpr uint32_t kSizeofTimeCaps = 8;      // TIMECAPS { UINT wPeriodMin, wPeriodMax }
inline constexpr uint32_t kSizeofMmTime = 12;       // MMTIME is packed: UINT wType + 8-byte union

} // namespace winmm

void RegisterX64WinmmShims(X64HybridExecutor& ex);

} // namespace macky
