#pragma once

// How a guest's virtual clock relates to the host's, shared by the x86 (X86HybridExecutor) and the
// x64 (X64HybridExecutor) executors: same names, same semantics, same caps. Each executor counts its
// own steps per microsecond (x86 1000, x64 100); the rules below are on top of that count.
//
// kDeterministic (default; tests, MACKY_CLOCK=det): steps / rate plus jumps to the next event when
// every thread idles. Never reads the host clock, so a run is reproducible, but a host slower than
// the virtual CPU plays everything (video, audio, timers) in slow motion, and an idle guest runs
// ahead of real time.
// kWallSync (live play, MACKY_CLOCK=wall): same clock, three rules on top.
// (1) Behind: at every time query, every wait and every scheduler switch the clock catches up to
//     the host's monotonic clock (time is the wall's, the CPU just gets fewer instructions per
//     second). One catch-up adds at most kMaxCatchUpUs; a longer host hitch is forgiven.
// (2) Idle ahead: when every thread idles, the jump to the next event waits on the host until the
//     wall reaches it; a lead over kMaxLeadUs is forgiven instead of freezing the guest.
// (3) Busy ahead: at the same points as (1), a lead built by a host faster than the virtual CPU
//     (native code) is taken back past kMaxBusyLeadUs: a faster host is a faster CPU, not a faster
//     clock. The clock never moves backwards (it stops until the wall catches up).
// docs/sintomas.md, rows on intro videos in slow motion and on music that crackles.

#include <cstdint>
#include <cstdlib>
#include <cstring>

#include <mach/mach_time.h>

namespace macky {

enum class ClockPolicy { kDeterministic, kWallSync };

struct ClockSyncStats {
    uint64_t catchups = 0, catchup_us = 0;       // rule (1): count and virtual time added
    uint64_t forgiven_us = 0;                    // hitches / leads beyond the caps
    uint64_t held_us = 0;                        // rule (3): busy lead taken back (host faster than the guest CPU)
    uint64_t idle_waits = 0, idle_wait_us = 0;   // rule (2): host sleeps and their length
};

namespace clock_sync {

constexpr uint64_t kMaxCatchUpUs = 250000;     // rule (1): one catch-up at most (a frame clamp)
constexpr uint64_t kMaxLeadUs = 250000;        // rule (2): idle lead forgiven beyond this
constexpr uint64_t kMaxBusyLeadUs = 1000;      // rule (3): busy lead allowed before it is held back
constexpr uint64_t kIdleChunkUs = 2000;        // one host sleep while a blocked wait may be satisfied
constexpr uint64_t kIdleSleepSliceUs = 10000;  // all asleep: wake this often to honor RequestStop

// Host monotonic microseconds (mach_absolute_time, ~13 ns per read).
inline int64_t HostMicros() {
    static const mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t t{};
        mach_timebase_info(&t);
        return t;
    }();
    const uint64_t ticks = mach_absolute_time();
    return static_cast<int64_t>(static_cast<unsigned __int128>(ticks) * tb.numer / (static_cast<uint64_t>(tb.denom) * 1000u));
}

// MACKY_CLOCK=det|wall overrides what the game asked for; anything else keeps `requested`.
inline ClockPolicy PolicyFromEnv(ClockPolicy requested) {
    const char* v = std::getenv("MACKY_CLOCK");
    if (!v) return requested;
    if (std::strcmp(v, "det") == 0) return ClockPolicy::kDeterministic;
    if (std::strcmp(v, "wall") == 0) return ClockPolicy::kWallSync;
    return requested;
}

} // namespace clock_sync
} // namespace macky
