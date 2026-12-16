---
summary: BareMetalVI dropped its Rosetta host in December 2026 - the macOS host is arm64 only and runs the title's x86-64 code lifted ahead of time to arm64 in its own process, with a ~40 minute lift per game build kept outside the repo, Rosetta-era figures removed, and no interpreter yet behind the unresolved-address fallback
tier: advisory
last_verified: 2026-12-15
review_by: 2027-06-15
sources:
  - publisher: BareMetalVI (docs/status.md)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/7ba21984b1aa06dc86d6679b767d71b416d927d5/docs/status.md
  - publisher: BareMetalVI (README.md)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/7ba21984b1aa06dc86d6679b767d71b416d927d5/README.md
  - publisher: BareMetalVI (docs/recompiler.md)
    url: https://github.com/BareMetalVI/BareMetalVI/blob/7ba21984b1aa06dc86d6679b767d71b416d927d5/docs/recompiler.md
---

# BareMetalVI: arm64 lift-only host, no Rosetta

> Facts only, from BareMetalVI/BareMetalVI `main` at 7ba21984 (2026-12-10, GPL-3.0). Nothing was built
> or run here. VIvid's earlier "Rosetta today, arm64 recompiler planned" state is in
> `vivid/cpu-and-windows-hle.md`.

## Rosetta removed
<!-- tags: topic=binary-translation; platform=macos; concern=performance,compatibility; keywords=rosetta 2, arm64, aot, ahead of time, static recompilation, lift, x86-64 to arm64, sin rosetta, recompilación estática -->
- The macOS host is arm64 only: Rosetta support was removed and the title's x86-64 code, lifted ahead of time to arm64, is the only way to run on a Mac. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/7ba21984b1aa06dc86d6679b767d71b416d927d5/docs/status.md#L3]
- Lifted code runs in the project's own process with no Windows layer and no Rosetta underneath; the project reports it clearly faster than the old Rosetta host in its A/B runs. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/7ba21984b1aa06dc86d6679b767d71b416d927d5/README.md#L77-L83]
- The Rosetta-host rows in the status table (2.5 and 4.7 fps) were deleted because they measure a host that no longer exists. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/7ba21984b1aa06dc86d6679b767d71b416d927d5/docs/status.md#L3]
- The README's hand-measured figure for the lifted build is 82.5 ms per frame (about 12 fps) headless in the "house" scene on an M5 Max. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/7ba21984b1aa06dc86d6679b767d71b416d927d5/README.md#L144]

## The lift as a prepare step
<!-- tags: topic=binary-translation; platform=macos; concern=usability,governance; keywords=lift-all.sh, first run, prepare, application support, no game code in repo, preparar el juego -->
- `tools/macos/lift-all.sh` lifts the title; the run script does it on first run and the launcher's Build button does the same, taking about 40 minutes once per game build. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/7ba21984b1aa06dc86d6679b767d71b416d927d5/README.md#L142]
- The lift holds code made from the game, so it lives under the user's Application Support folder, outside the repository, and is never shared. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/7ba21984b1aa06dc86d6679b767d71b416d927d5/README.md#L142]

## No interpreter behind the fallback yet
<!-- tags: topic=binary-translation; platform=macos; concern=compatibility; keywords=rt_unresolved, fallback, interpreter, missed function, jit, coverage, intérprete de respaldo -->
- An address the lifted table does not know goes to `rt_unresolved`; for an address inside `.text` the plan is an interpreter fallback, but there is no interpreter yet: the arm64 host installs a fallback that logs the target. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/7ba21984b1aa06dc86d6679b767d71b416d927d5/docs/recompiler.md#L88-L90]
- A separate x86-64 helper process under Rosetta for run-time generated code is ruled out since Rosetta was removed (#196); static analysis shows no JIT in the title. [BareMetalVI: https://github.com/BareMetalVI/BareMetalVI/blob/7ba21984b1aa06dc86d6679b767d71b416d927d5/docs/recompiler.md#L91]
