---
summary: Guest virtual clock of the x86 and x64 hybrid executors in macky-core: shared ClockPolicy (kDeterministic vs kWallSync), steps per virtual microsecond (x86 1000, x64 100), wall-sync caps, MACKY_CLOCK override, and how shim waits must be written so they do not spin
tier: advisory
last_verified: 2026-12-12
review_by: 2027-06-12
sources:
  - publisher: macky-core PR #121, branch feat/x64-parity-with-x86 (include/macky/clock_policy.hpp)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/clock_policy.hpp
  - publisher: macky-core PR #121, branch feat/x64-parity-with-x86 (src/x64_recomp/x64_hybrid.cpp)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/x64_recomp/x64_hybrid.cpp
  - publisher: macky-core PR #121, branch feat/x64-parity-with-x86 (include/macky/x64_recomp/x64_hybrid.hpp)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/x64_recomp/x64_hybrid.hpp
  - publisher: macky-core PR #121, branch feat/x64-parity-with-x86 (tests/test_x64_hybrid.cpp, TestClockPolicy)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/tests/test_x64_hybrid.cpp
---

# Virtual clock policy of the x86 and x64 executors

> Describes the code of PR MackyGames/macky-core#121 (branch `feat/x64-parity-with-x86`, not merged on 2026-12-12). The paths below resolve on `main` once it lands; re-verify then.

## Policy and step rate
<!-- tags: topic=binary-translation; platform=macos; concern=performance,compatibility; keywords=clock policy, virtual clock, kWallSync, kDeterministic, MACKY_CLOCK, steps per microsecond, QueryPerformanceCounter, reloj virtual, política de reloj -->
- `ClockPolicy`, `ClockSyncStats` and the wall-sync caps live in one header shared by `X86HybridExecutor` and `X64HybridExecutor`: same names, same semantics, same caps; only the step rate differs. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/clock_policy.hpp]
- The default is `kDeterministic` on both executors: virtual microseconds are guest steps divided by the rate (plus a +1 us bump per clock read in x64), the host clock is never read, and when every thread idles the clock jumps to the next event. Tests rely on it for reproducible runs. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/clock_policy.hpp]
- `MACKY_CLOCK=det|wall` overrides the policy the game asked for on both executors; any other value keeps the requested one. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/clock_policy.hpp]
- `kWallSync` adds three rules to the same clock: (1) behind the wall, catch up at every time query, wait and scheduler switch; (2) all threads idle, wait on the host until the wall reaches the next event; (3) busy and ahead of the wall, take the lead back, because a faster host is a faster CPU, not a faster clock. The clock never moves backwards. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/clock_policy.hpp]
- Caps: one catch-up adds at most 250 ms (a longer host hitch is forgiven), an idle lead over 250 ms is forgiven instead of freezing the guest, a busy lead over 1 ms is held back, one idle host sleep is 2 ms while a wait may be satisfied, and 10 ms slices when every thread sleeps (to honor `RequestStop`). [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/clock_policy.hpp]
- The x64 executor counts 100 guest steps per virtual microsecond; the x86 executor counts 1000. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/x64_recomp/x64_hybrid.cpp, `VirtualMicros`; x86 rate from the header comment of file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/clock_policy.hpp]
- Consequence under `kWallSync` (reported by the PR author, not re-measured here): the headless x64 interpreter runs about 18 steps per microsecond, well under 100, so its virtual clock usually lags and rule (1) catches it up to the wall; native (recompiled) code runs far above 100 steps per microsecond, so rule (3) holds it back to the wall plus 1 ms. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/src/x64_recomp/x64_hybrid.cpp, `HoldLeadToWall` and its comment; file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/tests/test_x64_hybrid.cpp, `TestFastHostDoesNotRunClockAhead`]

## Writing waits in shims
<!-- tags: topic=binary-translation; platform=macos; concern=performance,compatibility; keywords=IdleUntil, BlockCurrentThread, AdvanceVirtualClock, Sleep, wait, spin, busy wait, espera activa -->
- A shim that waits must use `IdleUntil(deadline_us)` or `BlockCurrentThread(...)`, which wait on the host under `kWallSync`; `AdvanceVirtualClock(us)` adds to the offset at once and rule (3) takes it back immediately, so a guest loop built on it spins. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/x64_recomp/x64_hybrid.hpp, comments on `AdvanceVirtualClock` and `IdleUntil`]
- `IdleUntil` under `kWallSync` is one bounded host sleep (at most 2 ms) and the clock moves to `min(deadline, wall)`; the caller loops and re-checks its wake condition, since host input may arrive meanwhile. Under `kDeterministic` the clock jumps straight to the deadline. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/include/macky/x64_recomp/x64_hybrid.hpp, comment on `IdleUntil`]
- Test both policies for any new time-related shim: `TestClockPolicy` runs the sleep, fast-host, QPC busy-wait, timed-wait, hitch-cap and single-clock cases on the x64 executor; it unsets `MACKY_CLOCK` first so the environment cannot change the policy under test. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/tests/test_x64_hybrid.cpp, `TestClockPolicy`]
