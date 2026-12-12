---
summary: AoM Retold (aomretold-mac) tests in test_x64_hybrid.cpp that assert exact counts are valid only under the deterministic clock; MACKY_CLOCK=wall keeps the prologue stop but changes the exception-delivery count
tier: advisory
last_verified: 2026-12-12
review_by: 2027-06-12
sources:
  - publisher: macky-core PR #121, branch feat/x64-parity-with-x86 (tests/test_x64_hybrid.cpp, AoMRT prologue test)
    url: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/tests/test_x64_hybrid.cpp
---

# AoM Retold exact-count tests need the deterministic clock

> Game-specific (aomretold-mac has no KB folder of its own on 2026-12-12). Describes PR MackyGames/macky-core#121 (not merged); the line number may move.

## Exact counts
<!-- tags: topic=binary-translation,reverse-engineering; platform=macos,windows; concern=compatibility; keywords=aomrt, aom retold, anti-tamper, exception delivery, 96, deterministic, MACKY_CLOCK, thread scheduling, test, determinismo -->
- Tests that assert exact AoMRT counts (for example `exc.delivered == 96` with 96 #UD traps from the encrypted functions) are deterministic-only: run them with the default `kDeterministic` clock, not `MACKY_CLOCK=wall`. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/tests/test_x64_hybrid.cpp, around line 4176]
- Under `MACKY_CLOCK=wall` the AoMRT prologue reaches the same stop, but the exception-delivery count changes. The cause stated by the PR author is that the anti-tamper threads (started at 0x1437afe08 and 0x1437abd74) are scheduled by time, so a wall-synced clock reorders them; this was not isolated further. [macky-core: file:///Users/eloboguerrero/GitHub/MackyGames/macky-core/tests/test_x64_hybrid.cpp, comment before the `exc.delivered` assertion; cause is the author's inference]
- Do not "fix" such a count when it differs under `wall`: pin the policy to `kDeterministic` in the test, and assert only the stop (not the counts) if a `wall` run is wanted. Policy details: `knowledge/x64-recomp/clock-policy.md`. [macky-core: inference from the two rules above]
