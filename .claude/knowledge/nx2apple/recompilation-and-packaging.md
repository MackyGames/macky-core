---
summary: NX2Apple ecosystem on code translation (nxnative's ARM64 rewriter, x86recomp's static x86 lifting in MacNativeGames), per-game data without game code, build seeds, Mac app packaging and signing, and diagnostics/benchmark tooling
tier: advisory
last_verified: 2026-11-30
review_by: 2027-05-30
sources:
  - publisher: NX2Apple (nxnative engine AGENTS.md)
    url: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/AGENTS.md
  - publisher: NX2Apple (nxnative engine docs, development.md)
    url: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md
  - publisher: NX2Apple (nxnative engine docs, reference/rewriter.md)
    url: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/reference/rewriter.md
  - publisher: NX2Apple (x86recomp ARCHITECTURE.md, in MacNativeGames windows_games/ra2)
    url: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/third_party/x86recomp/ARCHITECTURE.md
  - publisher: NX2Apple (MacNativeGames windows_games/ra2 lift.sh)
    url: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/scripts/lift.sh
  - publisher: NX2Apple (fork patch 0053, build seeds)
    url: file:///Users/eloboguerrero/GitHub/personal-projects/NX2Apple/patches/0053-build-add-persistent-build-seeds-and-fast-refres.patch
  - publisher: NX2Apple (launcher BUILDING.md)
    url: file:///Users/eloboguerrero/GitHub/personal-projects/NX2Apple/BUILDING.md
  - publisher: NX2Apple (dlopen probe notes)
    url: file:///Users/eloboguerrero/GitHub/personal-projects/NX2Apple/notes/probe-dlopen.md
---

# Recompilation, packaging and tooling in NX2Apple

> Facts only. What macky-core should do with them is in `docs/nx2apple-estudio.md`.
> nxnative does not translate an ISA (the Switch is ARM64); the x86 analogue is x86recomp,
> which MacNativeGames uses for Red Alert 2.

## nxnative rewriter and per-build patches
<!-- tags: topic=reverse-engineering; platform=macos,ios; concern=compatibility; keywords=rewriter, patch_nso, build id, function fingerprint, game profile, reescritor, parches por build, huella de función, perfil de juego -->
- The game's own ARM64 code runs as is, rewritten only where Apple's kernel requires it, on a host that answers Horizon's system calls and services. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/AGENTS.md]
- Each game's constants, shader tables and patches form a profile in `dm/games/<id>/`; per-game values go in the profile, not in code. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/AGENTS.md]
- Fixed-address patches are keyed by the module's build ID and never run on a build they were not found in. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/AGENTS.md]
- For unregistered builds a patch can locate its function by size and SHA-256 of the body with relocations normalized and direct callees checked; exactly one match applies it, anything else gives a red line and no change. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/reference/rewriter.md#function-matched-cuts-for-unregistered-builds]
- A patch spanning several functions applies whole or not at all, so code never disagrees about a shared constant. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/reference/rewriter.md#function-matched-cuts-for-unregistered-builds]
- Game files, keys and anything extracted from them stay in the game's own folder, never in the repository. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/AGENTS.md]
- Guest loops that only poll memory are found by the rewriter and routed through a spin gate that polls for 2 ms and then sleeps, cutting CPU from 93–129 % to 38–57 % of a core in one route. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#power]

## x86recomp static lifting
<!-- tags: topic=reverse-engineering; platform=macos,windows; concern=performance,compatibility; keywords=x86recomp, static recompilation, lifter, ghidra, x87, softfloat, recompilación estática, traductor x86, sin jit -->
- x86recomp translates a PE's x86 code ahead of time into C++ per function and basic block, linked against a runtime that reimplements Win32; the result has no interpreter, JIT or Wine. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/third_party/x86recomp/ARCHITECTURE.md#goals-and-hard-constraints]
- An indirect branch to an address that was not lifted is a fatal error reported with its VA so it can be added to the manifest, never a slow path. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/third_party/x86recomp/ARCHITECTURE.md#goals-and-hard-constraints]
- The function list comes from Ghidra's `functions.tsv` and jump tables plus exports and a per-game manifest of overrides (entries, names, resume sites, setjmp functions). [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/third_party/x86recomp/ARCHITECTURE.md#lifter-x86-32---portable-c]
- The guest arena is one 4 GiB reservation with guest VA A at host base + A, so constant addresses in the code stay valid. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/third_party/x86recomp/ARCHITECTURE.md#guest-arena]
- Guest flags are spilled as one 32-bit EFLAGS word so store-to-load forwarding works across calls; this removed 44 % of store-to-load conflicts on Zen 5. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/third_party/x86recomp/ARCHITECTURE.md#lifter-x86-32---portable-c]
- x87 is modelled exactly in 80 bits on Berkeley SoftFloat, tested bit for bit against a real x87, with straight-line x87 runs executed on host doubles. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/third_party/x86recomp/ARCHITECTURE.md#x87-full-80-bit-model]
- Lifted `lock`-prefixed instructions and `xchg` are seq_cst atomics, which compile to fully ordered `casal`/`ldaddal`/`swpal` on Apple targets. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/third_party/x86recomp/ARCHITECTURE.md#memory-ordering-on-weakly-ordered-hosts-macos-arm64]
- Every Win32 synchronization call (events, mutexes, waits, Interlocked*, CreateThread, Sleep) opens a `GuestSyncPoint` with a seq_cst fence on entry and exit, with no fence per instruction. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/third_party/x86recomp/ARCHITECTURE.md#memory-ordering-on-weakly-ordered-hosts-macos-arm64]
- Locks of GPU surfaces protect the surface's pages and read the GPU image back only on the first access fault, since games often lock without touching memory. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/third_party/x86recomp/ARCHITECTURE.md#lazy-guest-memory-locks-of-gpu-surfaces]
- DLLs the game loads itself are lifted in the same run at their preferred base, one dispatch table per module. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/third_party/x86recomp/ARCHITECTURE.md#multiple-modules]
- Published: the library and game projects (manifests, hooks, docs); never published: game EXEs, data, lifted C++, symbols dumps or Ghidra projects. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/third_party/x86recomp/ARCHITECTURE.md#distribution-users-bring-their-own-exe]
- The Red Alert 2 port commits Ghidra function and jump-table lists (addresses only) tied to the executable's SHA-256 and refuses to lift another executable unless the user exports their own lists. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/upstreams/macnativegames/windows_games/ra2/scripts/lift.sh]

## Build seeds
<!-- tags: topic=development-process; platform=macos,ios; concern=performance; keywords=build seed, fast refresh, batch refresh, engine update, semilla de build, refresco rápido, actualización del motor -->
- After a build, derived artifacts (rewritten modules, packed MSL sources, RomFS identity, `seed.json` with chain and inputs digest) are kept in `~/Library/Application Support/nxnative/build-seeds/<id>/`. [NX2Apple: file:///Users/eloboguerrero/GitHub/personal-projects/NX2Apple/patches/0053-build-add-persistent-build-seeds-and-fast-refres.patch]
- A seed lets the launcher rebuild a game after an engine update without the original packages or keys. [NX2Apple: file:///Users/eloboguerrero/GitHub/personal-projects/NX2Apple/patches/0053-build-add-persistent-build-seeds-and-fast-refres.patch]
- A seed is staged atomically with rollback, bounded by a 500,000-entry and 32 GiB quota, and checked against the RomFS identity. [NX2Apple: file:///Users/eloboguerrero/GitHub/personal-projects/NX2Apple/patches/0053-build-add-persistent-build-seeds-and-fast-refres.patch]

## Mac app packaging and signing
<!-- tags: topic=development-process; platform=macos; concern=security,performance; keywords=app bundle, codesign, posix_spawn, data bundle, apfs clone, hardened runtime, firma, empaquetado, bundle de datos -->
- The Mac app's executable is a small C launcher that starts the host as a child with `posix_spawn`; a launcher that `exec`ed the host got EPERM on every open on external drives (TCC). [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#a-mac-app]
- Large items sit in nested data bundles signed on their own, so a pack that changes only the host does not re-sign the game data (38 GB app: 7–8 min down to about 1 s). [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#a-mac-app]
- Big files are APFS clones (`cp -c`) of the build's files, and the app is written as `<app>.partial` and replaces the old one only when complete. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#a-mac-app]
- The app is never signed with the hardened runtime because it refuses the executable memory the host maps for game code, so it is not notarized. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#a-mac-app]
- Saves, `pso_user.tsv` and temporary files go to `~/Library/Application Support/nxnative/<title ID>/`, and the log to `~/Library/Logs/nxnative/<title ID>.log` with the previous run kept. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#a-mac-app]
- On iPhone a sideloaded shell app can `dlopen` a signed framework from its own bundle; NX2Apple verified this on iOS 27.0.1 before building one shell with per-game frameworks. [NX2Apple: file:///Users/eloboguerrero/GitHub/personal-projects/NX2Apple/notes/probe-dlopen.md]
- nxkit releases install only when `SHA256SUMS.sig` verifies with the launcher's Ed25519 key and the ZIP and both programs match their sums. [NX2Apple: file:///Users/eloboguerrero/GitHub/personal-projects/NX2Apple/BUILDING.md]

## Diagnostics and benchmarks
<!-- tags: topic=testing; platform=macos; concern=performance,quality; keywords=benchmark, regression harness, log summary, input recording, frame capture, metal hud, banco de pruebas, regresión, medición, grabación de entrada -->
- Every 300 frames the log has a `pipelines up to frame` line: pipeline and library time on the submit thread, archive hits, specializations, base compiles, hybrid draws and the draws that waited with the reason. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#hybrid-pipelines]
- `DM_PSO_WAITLOG=1` logs every pipeline wait over 20 ms with its shader pair. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#hybrid-pipelines]
- Every 300 frames a `power` line gives CPU energy per frame, CPU time, wakeups, thermal state and the threads that yield most. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#power]
- Log lines for something unimplemented or wrong start with `[RED] `. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/AGENTS.md]
- `scripts/bench.py` runs a fixed input route from a copy of the same save, runs variants in turn several times and reports medians with their range for frame time p50/p95/p99, GPU time and dropped frames. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#a-benchmark-on-the-mac]
- Variants of one bench run are compared with each other rather than across separate runs, because load on the Mac moves the numbers. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#a-benchmark-on-the-mac]
- `scripts/regress.py` compares two revisions on every local game and writes a report of numbers, hashes and normalized red lines only, so it can go into a pull request. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#the-regression-harness]
- `DM_REC=<file>` records player input as frame-stamped steps at the game's own reads, which replay deterministically with the same build, clock step and save. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#recording-input-dm_rec]
- A captured frame is game data and stays in the game's work folder; only digests and timings may go into a repository or report. [NX2Apple: file:///Users/eloboguerrero/Library/Application%20Support/NX2Apple/engine/34a7b06a96d930b6b1a97464c525104c750b7efd-5238bc98ae48/docs/development.md#frame-capture-and-replay]
